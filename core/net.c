/*
 * A virtio network card. Its other end is a TAP device: a network interface
 * of the host whose cable ends in this program. Whatever the guest sends, we
 * write to the TAP, and whatever arrives there, we give to the guest.
 *
 * Packets may be much larger than the 1,500 bytes of a real network. The
 * guest and the host then agree to split them, or to calculate checksums,
 * only if they ever reach real hardware. That saves most of the work.
 */
#define _GNU_SOURCE
#include "net.h"
#include "virtio.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/if_tun.h>
#include <linux/virtio_config.h>
#include <linux/virtio_mmio.h>
#include <linux/virtio_net.h>
#include <linux/virtio_ring.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define QUEUE_RECEIVE  0
#define QUEUE_SEND     1
#define ETHERNET       14u                   /* bytes of its header          */
#define HEADER         sizeof(struct virtio_net_hdr_v1)
#define MOST_BYTES     (HEADER + ETHERNET + 4 + 65535)
#define BATCH          256                   /* packets before we look around */

struct net {
    struct virtio_device dev;                /* first: we cast between them */
    struct virtio_net_config config;
    char      tap[2 * IF_NAMESIZE];          /* one name, or two with a "+". */
                                             /* "none": no cable plugged in */
    char      used_tap[IF_NAMESIZE];
    int       tap_fd, stop_fd;
    bool      unplug;                        /* the thread shall close it   */
    pthread_cond_t unplugged;
    pthread_t thread;
    bool      thread_running;
    bool      waiting;                       /* the guest has no buffer free */
    size_t    pending;                       /* size of the packet below     */
    uint8_t   packet[MOST_BYTES];
    struct net_counters count;
};

/* For whoever measures this VM. All this happens with the lock held. */
static void publish(const struct net *n)
{
    count_set(&counters->sent, n->count.sent);
    count_set(&counters->sent_bytes, n->count.sent_bytes);
    count_set(&counters->received, n->count.received);
    count_set(&counters->received_bytes, n->count.received_bytes);
    count_set(&counters->dropped, n->count.dropped);
    count_set(&counters->full,
              n->waiting && n->dev.queues[QUEUE_RECEIVE].ready);
}

/* ---- From the guest to the host ------------------------------------------ */

static void send_packet(struct net *n, struct virtio_chain *c)
{
    struct {
        struct virtio_net_hdr_v1 header;
        uint8_t ethernet[ETHERNET];
    } start;
    struct iovec *data = c->iov;
    unsigned pieces = c->readable;

    /* These two are copied, so the guest cannot change them after the check. */
    if (!virtio_copy_front(&data, &pieces, &start, HEADER + ETHERNET)) {
        n->count.dropped++;
        return;
    }
    if (!virtio_accepted(&n->dev, VIRTIO_NET_F_CSUM))
        memset(&start.header, 0, sizeof start.header);
    /* Nobody may pretend to be another VM. */
    if (memcmp(start.ethernet + 6, n->config.mac, 6) != 0) {
        n->count.dropped++;
        return;
    }

    struct iovec out[VIRTIO_QUEUE_SIZE + 1];
    out[0] = (struct iovec){ &start, HEADER + ETHERNET };
    memcpy(out + 1, data, pieces * sizeof data[0]);

    /* The kernel checks the header. A packet that it refuses is lost, as on
     * a real network. */
    ssize_t sent;
    do
        sent = writev(n->tap_fd, out, (int)pieces + 1);
    while (sent < 0 && errno == EINTR);
    if (sent < 0) {
        n->count.dropped++;
    } else {
        n->count.sent++;
        n->count.sent_bytes += (uint64_t)sent - HEADER;
    }
}

/* Returns true if there may be more to send. */
static bool send_all(struct net *n)
{
    struct virtio_queue *q = &n->dev.queues[QUEUE_SEND];
    static __thread struct virtio_chain chain;
    unsigned done = 0;

    while (done < BATCH && virtio_take(&n->dev, q, &chain) == 1) {
        send_packet(n, &chain);
        virtio_give(&n->dev, q, chain.head, 0);
        done++;
    }
    if (done > 0)
        publish(n);
    if (done > 0 && q->ready)
        virtio_interrupt(&n->dev, q);
    if (done == BATCH) {
        virtio_ignore(&n->dev, q);           /* we come back anyway */
        return true;
    }
    return virtio_listen(&n->dev, q);
}

/* ---- From the host to the guest ------------------------------------------ */

enum delivery { DELIVERED, DROPPED, NO_BUFFER };

/*
 * Give the pending packet to the guest. A large one may need several of the
 * guest's buffers. If there are not enough, everything is taken back, and
 * the packet waits.
 */
static enum delivery deliver(struct net *n)
{
    struct virtio_queue *q = &n->dev.queues[QUEUE_RECEIVE];
    static __thread struct virtio_chain chain;
    struct { uint16_t head; uint32_t bytes; } used[VIRTIO_QUEUE_SIZE];
    bool may_split = virtio_accepted(&n->dev, VIRTIO_NET_F_MRG_RXBUF);
    uint16_t before = q->next_avail;
    uint8_t *count_field = NULL;
    size_t done = 0;
    unsigned buffers = 0;

    while (done < n->pending) {
        if (buffers > 0 && (!may_split || buffers >= q->size)) {
            q->next_avail = before;          /* it can never fit */
            return DROPPED;
        }
        int result = virtio_take(&n->dev, q, &chain);
        if (result != 1) {
            if (result == 0)
                q->next_avail = before;
            return NO_BUFFER;
        }
        size_t start = done;
        for (unsigned i = 0; i < chain.writable && done < n->pending; i++) {
            struct iovec *iov = &chain.iov[chain.readable + i];
            size_t size = iov->iov_len < n->pending - done
                              ? iov->iov_len : n->pending - done;
            /* The number of buffers goes into the header at the end. */
            size_t field = offsetof(struct virtio_net_hdr_v1, num_buffers);
            if (buffers == 0 && done <= field && done + size >= field + 2)
                count_field = (uint8_t *)iov->iov_base + (field - done);
            memcpy(iov->iov_base, n->packet + done, size);
            vm_wrote(n->dev.vm, iov->iov_base, size);
            done += size;
        }
        if (buffers == 0 && !count_field) {
            virtio_broken(&n->dev, "a buffer is too small for a packet");
            return NO_BUFFER;
        }
        used[buffers].head = chain.head;
        used[buffers].bytes = (uint32_t)(done - start);
        buffers++;
    }

    uint16_t count = (uint16_t)buffers;
    memcpy(count_field, &count, sizeof count);
    vm_wrote(n->dev.vm, count_field, sizeof count);
    for (unsigned i = 0; i < buffers; i++)
        virtio_fill(&n->dev, q, i, used[i].head, used[i].bytes);
    virtio_publish(&n->dev, q, buffers);     /* all of them at once */
    return DELIVERED;
}

/* Returns true if there may be more to receive. */
static bool receive_all(struct net *n)
{
    struct virtio_queue *q = &n->dev.queues[QUEUE_RECEIVE];
    unsigned done = 0;
    bool more = true, gave = false;

    while (done < BATCH) {
        if (!q->ready || !virtio_running(&n->dev)) {
            n->waiting = true;
            more = false;
            break;
        }
        if (n->pending == 0) {
            ssize_t size = read(n->tap_fd, n->packet, sizeof n->packet);
            if (size < 0 && errno == EINTR)
                continue;
            if (size < (ssize_t)(HEADER + ETHERNET)) {
                more = false;                /* nothing left */
                break;
            }
            n->pending = (size_t)size;
        }
        enum delivery result = deliver(n);
        if (result == NO_BUFFER) {
            /* Only now do we need to know when the guest adds buffers. */
            if (virtio_listen(&n->dev, q)) {
                done++;                      /* so this ends in any case */
                continue;
            }
            n->waiting = true;
            more = false;
            break;
        }
        if (result == DELIVERED) {
            gave = true;
            n->count.received++;
            n->count.received_bytes += n->pending - HEADER;
        } else {
            n->count.dropped++;
        }
        n->pending = 0;
        done++;
    }
    if (!n->waiting)
        virtio_ignore(&n->dev, q);
    publish(n);
    if (gave && q->ready)
        virtio_interrupt(&n->dev, q);
    return more;
}

/* ---- The thread ---------------------------------------------------------- */

static void drain(int fd)
{
    eventfd_t count;
    while (eventfd_read(fd, &count) < 0 && errno == EINTR)
        ;
}

static void *net_thread(void *argument)
{
    struct net *n = argument;
    bool send_more = false, receive_more = false;

    for (;;) {
        /* While the guest has no free buffer, do not look at the TAP: it
         * would tell us again and again that a packet is there. */
        struct pollfd fds[] = {
            { .fd = n->dev.queues[QUEUE_SEND].notify_fd,    .events = POLLIN },
            { .fd = n->dev.queues[QUEUE_RECEIVE].notify_fd, .events = POLLIN },
            { .fd = n->stop_fd,                             .events = POLLIN },
            { .fd = n->waiting ? -1 : n->tap_fd,            .events = POLLIN },
        };
        int timeout = send_more || receive_more ? 0 : -1;
        if (poll(fds, 4, timeout) < 0 && errno != EINTR) {
            error_errno("poll");
            abort();
        }
        if (fds[2].revents)
            return NULL;
        if (fds[0].revents) {
            drain(fds[0].fd);
            send_more = true;
        }
        if (fds[1].revents) {
            drain(fds[1].fd);
            n->waiting = false;
            receive_more = true;
        }
        if (fds[3].revents & POLLIN)
            receive_more = true;
        else if (fds[3].revents)             /* the interface was removed */
            n->waiting = true;

        pthread_mutex_lock(&n->dev.lock);
        if (n->unplug) {
            /* Only this thread waits for the TAP, so only it can close it
             * for good. */
            close(n->tap_fd);
            n->tap_fd = -1;
            n->unplug = false;
            pthread_cond_broadcast(&n->unplugged);
        }
        if (send_more)
            send_more = send_all(n);
        if (receive_more)
            receive_more = receive_all(n);
        pthread_mutex_unlock(&n->dev.lock);
    }
}

/* Tell the TAP what kind of packets the driver understands, and look at the
 * queues. */
static void continued(struct virtio_device *dev)
{
    struct net *n = (struct net *)dev;
    unsigned offload = 0;
    if (virtio_accepted(dev, VIRTIO_NET_F_GUEST_CSUM)) {
        offload |= TUN_F_CSUM;
        if (virtio_accepted(dev, VIRTIO_NET_F_GUEST_TSO4))
            offload |= TUN_F_TSO4;
        if (virtio_accepted(dev, VIRTIO_NET_F_GUEST_TSO6))
            offload |= TUN_F_TSO6;
    }
    if (n->tap_fd >= 0 && ioctl(n->tap_fd, TUNSETOFFLOAD, offload) < 0)
        error_errno("TUNSETOFFLOAD");
    for (unsigned i = 0; i < 2; i++)
        if (eventfd_write(dev->queues[i].notify_fd, 1) < 0)
            error_errno("eventfd_write");
}

/* The driver is ready. */
static void started(struct virtio_device *dev)
{
    struct net *n = (struct net *)dev;
    continued(dev);
    /* Packets from before are old, and may be of the wrong kind. */
    n->pending = 0;
    for (unsigned i = 0; n->tap_fd >= 0 && i < 2000; i++)
        if (read(n->tap_fd, n->packet, sizeof n->packet) < 0 && errno != EINTR)
            break;
}

/* ---- Saving and loading --------------------------------------------------- */

static void save(struct virtio_device *dev, struct state_buffer *b)
{
    struct net *n = (struct net *)dev;
    state_put(b, n->config.mac, sizeof n->config.mac);
    state_put(b, &n->config.status, sizeof n->config.status);
}

static bool load(struct virtio_device *dev, struct state_cursor *c)
{
    struct net *n = (struct net *)dev;
    uint8_t mac[6];
    uint16_t status;
    if (!state_take(c, mac, sizeof mac) ||
        !state_take(c, &status, sizeof status))
        return false;
    if (memcmp(mac, n->config.mac, sizeof mac) != 0) {
        error_msg("the network card of the saved VM had another address");
        return false;
    }
    /* Tell the guest if its cable was plugged in or pulled out. */
    if (status != n->config.status)
        __atomic_fetch_or(&dev->interrupt_status, VIRTIO_MMIO_INT_CONFIG,
                          __ATOMIC_SEQ_CST);
    return true;
}

/* ---- Create and destroy -------------------------------------------------- */

static int open_one_tap(struct net *n, const char *name)
{
    struct ifreq request;
    memset(&request, 0, sizeof request);
    n->tap_fd = open("/dev/net/tun", O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (n->tap_fd < 0)
        return error_errno("cannot open /dev/net/tun");

    /* Without root rights, this works only for a TAP that was made for us. */
    request.ifr_flags = IFF_TAP | IFF_NO_PI | IFF_VNET_HDR;
    strcpy(request.ifr_name, name);
    if (ioctl(n->tap_fd, TUNSETIFF, &request) < 0) {
        if (errno == EBUSY)
            return error_msg("the network interface %s is used by another VM",
                             name);
        if (errno == EPERM)
            return error_msg("there is no network interface %s for you: "
                             "run 'sudo vmostafa network up'", name);
        return error_msg("cannot use the network interface %s: %s", name,
                         strerror(errno));
    }
    int size = HEADER, little = 1;
    if (ioctl(n->tap_fd, TUNSETVNETHDRSZ, &size) < 0 ||
        ioctl(n->tap_fd, TUNSETVNETLE, &little) < 0)
        return error_errno("cannot prepare the network interface");
    snprintf(n->used_tap, sizeof n->used_tap, "%s", name);
    return 0;
}

static int try_tap(struct net *n, const char *name, bool quiet)
{
    bool before = error_silent(quiet || n->dev.vm->incoming);
    int result = open_one_tap(n, name);
    error_silent(before);
    if (result < 0 && n->tap_fd >= 0) {
        close(n->tap_fd);
        n->tap_fd = -1;
    }
    return result;
}

static int open_tap(struct net *n)
{
    if (strcmp(n->tap, "none") == 0)
        return 0;                            /* the cable is not plugged in */
    char first[sizeof n->tap];
    strcpy(first, n->tap);
    char *second = strchr(first, '+');
    if (second)
        *second++ = '\0';
    if (strlen(first) >= IF_NAMESIZE ||
        (second && strlen(second) >= IF_NAMESIZE))
        return error_msg("the name of the network interface is too long: %s",
                         n->tap);
    /* If both fail, the reason of the first one is the interesting one. */
    if (second && (try_tap(n, first, true) == 0 ||
                   try_tap(n, second, true) == 0))
        return 0;
    return try_tap(n, first, false);
}

/* ---- Moving to another host ---------------------------------------------- */

void net_unplug(struct net *n)
{
    pthread_mutex_lock(&n->dev.lock);
    if (n->tap_fd >= 0) {
        n->unplug = true;
        if (eventfd_write(n->dev.queues[QUEUE_SEND].notify_fd, 1) < 0)
            error_errno("eventfd_write");
        while (n->unplug)
            pthread_cond_wait(&n->unplugged, &n->dev.lock);
    }
    pthread_mutex_unlock(&n->dev.lock);
}

int net_plug(struct net *n)
{
    pthread_mutex_lock(&n->dev.lock);
    int result = n->tap_fd < 0 ? open_tap(n) : 0;
    if (result == 0 && virtio_running(&n->dev))
        continued(&n->dev);
    pthread_mutex_unlock(&n->dev.lock);
    return result;
}

bool net_is_plugged(const struct net *n)
{
    return strcmp(n->tap, "none") != 0;
}

bool net_has_cable(const struct net *n)
{
    return n->tap_fd >= 0;
}

/* Linux may need up to a second to notice that a cable is plugged in. Before
 * that, the bridge ignores it. */
void net_wait_for_link(struct net *n)
{
    struct ifreq request;
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    memset(&request, 0, sizeof request);
    strcpy(request.ifr_name, n->used_tap);
    for (unsigned i = 0; fd >= 0 && n->tap_fd >= 0 && i < 150; i++) {
        if (ioctl(fd, SIOCGIFFLAGS, &request) < 0 ||
            (request.ifr_flags & IFF_RUNNING))
            break;
        nanosleep(&(struct timespec){ .tv_nsec = 10000000 }, NULL);
    }
    if (fd >= 0)
        close(fd);
}

/* The bridges remember behind which cable each address is. So send something
 * from here: a request that asks for nothing (RARP). */
void net_announce(struct net *n)
{
    struct {
        struct virtio_net_hdr_v1 header;
        uint8_t to[6], from[6], type[2];
        uint8_t fixed[8], sender[6], sender_ip[4], target[6], target_ip[4];
        uint8_t padding[18];
    } p;
    memset(&p, 0, sizeof p);
    memset(p.to, 0xFF, sizeof p.to);
    memcpy(p.from, n->config.mac, 6);
    memcpy(p.type, "\x80\x35", 2);
    memcpy(p.fixed, "\0\1\x08\0\6\4\0\3", 8);
    memcpy(p.sender, n->config.mac, 6);
    memcpy(p.target, n->config.mac, 6);
    if (n->tap_fd >= 0 && write(n->tap_fd, &p, sizeof p) < 0)
        error_errno("cannot announce the VM in the network");
}

struct net *net_create(struct vm *vm, const char *tap, const uint8_t mac[6],
                       uint64_t address, unsigned irq)
{
    struct net *n = calloc(1, sizeof *n);
    if (!n) {
        error_errno("calloc");
        return NULL;
    }
    n->tap_fd = n->stop_fd = -1;
    pthread_cond_init(&n->unplugged, NULL);
    memcpy(n->config.mac, mac, 6);
    n->config.status = strcmp(tap, "none") == 0 ? 0 : VIRTIO_NET_S_LINK_UP;
    if (strlen(tap) >= sizeof n->tap) {
        error_msg("the name of the network interface is too long: %s", tap);
        free(n);
        return NULL;
    }
    strcpy(n->tap, tap);
    n->dev.id = 1;                           /* a network card */
    n->dev.address = address;
    n->dev.irq = irq;
    n->dev.queue_count = 2;
    n->dev.config = &n->config;
    n->dev.config_size = sizeof n->config;
    n->dev.started = started;
    n->dev.continued = continued;
    n->dev.save = save;
    n->dev.load = load;
    n->dev.features = 1ull << VIRTIO_F_VERSION_1 |
                      1ull << VIRTIO_RING_F_EVENT_IDX |
                      1ull << VIRTIO_NET_F_MAC |
                      1ull << VIRTIO_NET_F_STATUS |
                      1ull << VIRTIO_NET_F_MRG_RXBUF |
                      1ull << VIRTIO_NET_F_CSUM |
                      1ull << VIRTIO_NET_F_HOST_TSO4 |
                      1ull << VIRTIO_NET_F_HOST_TSO6 |
                      1ull << VIRTIO_NET_F_GUEST_CSUM |
                      1ull << VIRTIO_NET_F_GUEST_TSO4 |
                      1ull << VIRTIO_NET_F_GUEST_TSO6;

    /* When a VM arrives from another host, its old copy may have the only
     * TAP. Then it comes later. */
    error_silent(vm->incoming);
    int opened = virtio_create(&n->dev, vm) < 0 ? -2 : open_tap(n);
    error_silent(false);
    if (opened == -2 || (opened < 0 && !vm->incoming))
        goto failed;
    n->stop_fd = eventfd(0, EFD_CLOEXEC);
    if (n->stop_fd < 0) {
        error_errno("eventfd");
        goto failed;
    }
    /* Signals must reach the vCPU thread, so block them in this one. */
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    int error = pthread_create(&n->thread, NULL, net_thread, n);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (error) {
        errno = error;
        error_errno("pthread_create");
        goto failed;
    }
    n->thread_running = true;
    return n;

failed:
    net_destroy(n);
    return NULL;
}

void net_destroy(struct net *n)
{
    if (n->thread_running) {
        if (eventfd_write(n->stop_fd, 1) < 0)
            error_errno("eventfd_write");
        pthread_join(n->thread, NULL);
    }
    if (n->stop_fd >= 0)
        close(n->stop_fd);
    if (n->tap_fd >= 0)
        close(n->tap_fd);
    virtio_destroy(&n->dev);
    free(n);
}

struct virtio_device *net_device(struct net *n)
{
    return &n->dev;
}

void net_count(struct net *n, struct net_counters *result)
{
    pthread_mutex_lock(&n->dev.lock);
    *result = n->count;
    pthread_mutex_unlock(&n->dev.lock);
}
