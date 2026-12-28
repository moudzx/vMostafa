/*
 * A virtio disk, backed by an image file on the host.
 *
 * Each disk has a thread. It waits for work, passes requests on to io_uring
 * and reports the results to the guest. The virtual CPU keeps running all
 * the time.
 */
#define _GNU_SOURCE
#include "disk.h"
#include "uring.h"
#include "virtio.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/virtio_blk.h>
#include <linux/virtio_config.h>
#include <linux/virtio_ring.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#define SECTOR          512u
#define MOST_SEGMENTS   (VIRTIO_QUEUE_SIZE - 2)  /* + header and status */
#define MOST_BYTES      0x7FFFF000u              /* Linux's limit per call */
#define SPIN_NS         32000                    /* see wait_for_work */

/* One request, from the moment it is taken until it is answered. */
struct request {
    bool     busy;
    int64_t  started;                    /* when the guest asked */
    uint32_t type;
    uint64_t offset;                     /* in the image, in bytes */
    uint32_t bytes;                      /* of data, read or written */
    uint8_t *status;                     /* where the result goes  */
    struct iovec *data;                  /* inside chain.iov       */
    unsigned pieces;
    struct virtio_chain chain;
};

struct disk {
    struct virtio_device dev;            /* first: we cast between them */
    struct virtio_blk_config config;
    bool     read_only;
    uint64_t size;                       /* bytes */
    char     path[256];                  /* for messages */
    int      fd;                         /* through the host's cache */
    int      direct_fd;                  /* around it, or -1         */
    uint32_t alignment;                  /* that direct_fd needs     */

    struct uring    ring;
    int             done_fd, stop_fd;
    pthread_t       thread;
    bool            thread_running;
    pthread_cond_t  idle;                /* no request is running    */
    unsigned        running;
    uint64_t        read_bytes, written_bytes;     /* by the guest   */
    struct request  requests[VIRTIO_QUEUE_SIZE];   /* by chain.head  */
    struct disk_counters *count;         /* for whoever measures us  */
};

static int64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* How long did this one take, from the guest's point of view? */
static void count_request(struct disk *d, const struct request *r)
{
    struct disk_counters *c = d->count;
    int64_t now = now_ns();
    uint64_t took = now > r->started ? (uint64_t)(now - r->started) : 0;
    if (r->type == VIRTIO_BLK_T_FLUSH) {
        count_add(&c->flush_ns, took);
        count_add(&c->flushes, 1);
    } else if (r->bytes > 0) {
        uint64_t us = took / 1000;
        unsigned i = us <= 1 ? 0 : 64 - (unsigned)__builtin_clzll(us - 1);
        count_add(&c->times[i < COUNTERS_TIMES ? i : COUNTERS_TIMES - 1], 1);
        count_add(&c->bytes, r->bytes);
        count_add(&c->time_ns, took);
        count_add(&c->requests, 1);
    }
    count_set(&c->since_ns, (uint64_t)now);
}

/* ---- Finishing requests -------------------------------------------------- */

static void finish(struct disk *d, struct request *r, uint8_t status)
{
    uint32_t written = 1;
    if (r->type != VIRTIO_BLK_T_OUT && status == VIRTIO_BLK_S_OK)
        written += r->bytes;
    if (status == VIRTIO_BLK_S_OK && r->type == VIRTIO_BLK_T_IN)
        d->read_bytes += r->bytes;
    if (status == VIRTIO_BLK_S_OK && r->type == VIRTIO_BLK_T_OUT)
        d->written_bytes += r->bytes;
    *r->status = status;
    vm_wrote(d->dev.vm, r->status, 1);
    /* Also after an error: a part may have arrived. */
    for (unsigned i = 0; r->type != VIRTIO_BLK_T_OUT && i < r->pieces; i++)
        vm_wrote(d->dev.vm, r->data[i].iov_base, r->data[i].iov_len);
    count_request(d, r);
    r->busy = false;
    virtio_give(&d->dev, &d->dev.queues[0], r->chain.head, written);
}

/* Slow but simple: used when io_uring is missing or gave a partial result. */
static uint8_t do_directly(struct disk *d, struct request *r, bool durable)
{
    if (r->type == VIRTIO_BLK_T_FLUSH)
        return fdatasync(d->fd) == 0 ? VIRTIO_BLK_S_OK : VIRTIO_BLK_S_IOERR;

    uint64_t offset = r->offset;
    for (unsigned i = 0; i < r->pieces; i++) {
        uint8_t *p = r->data[i].iov_base;
        size_t left = r->data[i].iov_len;
        while (left > 0) {
            ssize_t n = r->type == VIRTIO_BLK_T_IN
                            ? pread(d->fd, p, left, (off_t)offset)
                            : pwrite(d->fd, p, left, (off_t)offset);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                return VIRTIO_BLK_S_IOERR;
            p += n;
            offset += (uint64_t)n;
            left -= (size_t)n;
        }
    }
    if (durable && fdatasync(d->fd) < 0)
        return VIRTIO_BLK_S_IOERR;
    return VIRTIO_BLK_S_OK;
}

/* ---- Starting requests --------------------------------------------------- */

/* Without the flush feature, the driver expects every write to be safe on
 * disk as soon as it is done. */
static bool writes_must_be_durable(const struct disk *d)
{
    return !virtio_accepted(&d->dev, VIRTIO_BLK_F_FLUSH);
}

static bool can_go_direct(const struct disk *d, const struct request *r)
{
    if (d->direct_fd < 0 || r->offset % d->alignment)
        return false;
    for (unsigned i = 0; i < r->pieces; i++)
        if ((uintptr_t)r->data[i].iov_base % d->alignment ||
            r->data[i].iov_len % d->alignment)
            return false;
    return true;
}

static void start_io(struct disk *d, struct request *r)
{
    bool durable = r->type == VIRTIO_BLK_T_OUT && writes_must_be_durable(d);
    if (d->ring.fd < 0) {
        finish(d, r, do_directly(d, r, durable));
        return;
    }
    struct io_uring_sqe *sqe = uring_next(&d->ring);
    sqe->user_data = r->chain.head;
    if (r->type == VIRTIO_BLK_T_FLUSH) {
        sqe->opcode = IORING_OP_FSYNC;
        sqe->fd = d->fd;
        sqe->fsync_flags = IORING_FSYNC_DATASYNC;
    } else {
        bool in = r->type == VIRTIO_BLK_T_IN;
        if (r->pieces == 1) {                /* the usual case, and faster */
            sqe->opcode = in ? IORING_OP_READ : IORING_OP_WRITE;
            sqe->addr = (uintptr_t)r->data[0].iov_base;
            sqe->len = (uint32_t)r->data[0].iov_len;
        } else {
            sqe->opcode = in ? IORING_OP_READV : IORING_OP_WRITEV;
            sqe->addr = (uintptr_t)r->data;
            sqe->len = r->pieces;
        }
        sqe->fd = can_go_direct(d, r) ? d->direct_fd : d->fd;
        sqe->off = r->offset;
        if (durable)
            sqe->rw_flags = RWF_DSYNC;
    }
    d->running++;
}

/*
 * A disk request is a header, the data, and one byte for the result. The
 * standard allows any split into pieces, so nothing is assumed about them.
 */
static void start_request(struct disk *d, struct request *r)
{
    struct virtio_chain *c = &r->chain;
    struct iovec *in = c->iov, *out = c->iov + c->readable;
    unsigned ins = c->readable, outs = c->writable;
    struct virtio_blk_outhdr header;

    while (outs > 0 && out[outs - 1].iov_len == 0)
        outs--;
    if (outs == 0 || !virtio_copy_front(&in, &ins, &header, sizeof header)) {
        r->busy = false;
        virtio_broken(&d->dev, "a disk request has no header or no result");
        return;
    }
    struct iovec *last = &out[outs - 1];     /* the result is the last byte */
    last->iov_len--;
    r->status = (uint8_t *)last->iov_base + last->iov_len;
    if (last->iov_len == 0)
        outs--;

    r->type = header.type;
    r->bytes = 0;
    bool is_write = header.type == VIRTIO_BLK_T_OUT;
    r->data = is_write ? in : out;
    r->pieces = is_write ? ins : outs;
    uint64_t bytes = 0;
    for (unsigned i = 0; i < r->pieces; i++)
        bytes += r->data[i].iov_len;

    switch (header.type) {
    case VIRTIO_BLK_T_IN:
    case VIRTIO_BLK_T_OUT:
        /* Written so that huge sector numbers cannot overflow. */
        if (bytes % SECTOR || bytes > MOST_BYTES || bytes > d->size ||
            header.sector > (d->size - bytes) / SECTOR ||
            (is_write && d->read_only)) {
            finish(d, r, VIRTIO_BLK_S_IOERR);
            return;
        }
        r->offset = header.sector * SECTOR;
        r->bytes = (uint32_t)bytes;
        if (bytes == 0)
            finish(d, r, VIRTIO_BLK_S_OK);
        else
            start_io(d, r);
        return;

    case VIRTIO_BLK_T_FLUSH:
        start_io(d, r);
        return;

    case VIRTIO_BLK_T_GET_ID: {
        static const char name[VIRTIO_BLK_ID_BYTES] = "vmm-disk";
        size_t done = 0;
        for (unsigned i = 0; i < r->pieces && done < sizeof name; i++) {
            size_t n = r->data[i].iov_len < sizeof name - done
                           ? r->data[i].iov_len : sizeof name - done;
            memcpy(r->data[i].iov_base, name + done, n);
            done += n;
        }
        r->bytes = (uint32_t)done;
        finish(d, r, VIRTIO_BLK_S_OK);
        return;
    }
    default:
        finish(d, r, VIRTIO_BLK_S_UNSUPP);
        return;
    }
}

/* ---- The thread ---------------------------------------------------------- */

static void collect_results(struct disk *d)
{
    uint64_t head;
    int32_t result;
    while (d->ring.fd >= 0 && uring_result(&d->ring, &head, &result)) {
        struct request *r = &d->requests[head];
        uint8_t status = VIRTIO_BLK_S_OK;
        if (r->type == VIRTIO_BLK_T_FLUSH) {
            if (result < 0)
                status = VIRTIO_BLK_S_IOERR;
        } else if (result != (int32_t)r->bytes) {
            /* Rare: interrupted, or only part was done. Do it again. */
            status = do_directly(d, r, r->type == VIRTIO_BLK_T_OUT &&
                                           writes_must_be_durable(d));
        }
        finish(d, r, status);
        d->running--;
    }
}

static void start_new_requests(struct disk *d)
{
    struct virtio_queue *q = &d->dev.queues[0];
    static __thread struct virtio_chain chain;

    while (virtio_take(&d->dev, q, &chain) == 1) {
        struct request *r = &d->requests[chain.head];
        if (r->busy) {
            virtio_broken(&d->dev, "a request was sent twice");
            break;
        }
        r->chain.head = chain.head;
        r->chain.readable = chain.readable;
        r->chain.writable = chain.writable;
        memcpy(r->chain.iov, chain.iov,
               (chain.readable + chain.writable) * sizeof chain.iov[0]);
        r->busy = true;
        r->started = now_ns();
        start_request(d, r);
    }
    if (d->ring.fd >= 0 && uring_submit(&d->ring) < 0) {
        error_errno("io_uring_enter");
        abort();                 /* the kernel may still use our memory */
    }
}

static void drain(int fd)
{
    eventfd_t count;
    while (eventfd_read(fd, &count) < 0 && errno == EINTR)
        ;
}

/* Do everything that can be done now. Returns false if there was nothing. */
static bool work(struct disk *d, bool stopping)
{
    struct virtio_queue *q = &d->dev.queues[0];
    uint16_t used_before = q->next_used, taken_before = q->next_avail;
    unsigned running_before = d->running;

    collect_results(d);
    if (!stopping)
        start_new_requests(d);
    if (running_before == 0 && d->running > 0)
        count_set(&d->count->since_ns, (uint64_t)now_ns());
    count_set(&d->count->running, d->running);
    if (q->next_used != used_before && q->ready)
        virtio_interrupt(&d->dev, q);
    if (d->running == 0)
        pthread_cond_broadcast(&d->idle);
    return q->next_used != used_before || q->next_avail != taken_before ||
           d->running != running_before;
}

/*
 * Falling asleep and waking up again takes longer than a fast SSD needs for a
 * request. So after some work, keep looking for more for a few microseconds.
 * Meanwhile, neither the guest nor the kernel has to signal us.
 *
 * "spin" is how long that is worth it. It adapts: if we had to sleep long
 * anyway, looking was a waste, and next time it is shorter.
 */
static void *disk_thread(void *argument)
{
    struct disk *d = argument;
    struct virtio_queue *q = &d->dev.queues[0];
    struct pollfd fds[] = {
        { .fd = q->notify_fd, .events = POLLIN },
        { .fd = d->done_fd,   .events = POLLIN },
        { .fd = d->stop_fd,   .events = POLLIN },
    };
    const int64_t most = sysconf(_SC_NPROCESSORS_ONLN) > 1 ? SPIN_NS : 0;
    int64_t spin = most, last_work = 0;
    bool stopping = false;

    for (;;) {
        pthread_mutex_lock(&d->dev.lock);
        if (work(d, stopping))
            last_work = now_ns();
        bool finished = stopping && d->running == 0;
        bool sleep = !finished && now_ns() - last_work >= spin;
        if (sleep) {
            /* Ask for signals, then look once more. */
            if (d->ring.fd >= 0)
                uring_signal(&d->ring, true);
            if (!stopping)
                virtio_listen(&d->dev, q);
            if (work(d, stopping)) {
                last_work = now_ns();
                sleep = false;
                finished = stopping && d->running == 0;
            }
        }
        if (!sleep) {
            virtio_ignore(&d->dev, q);
            if (d->ring.fd >= 0)
                uring_signal(&d->ring, false);
        }
        pthread_mutex_unlock(&d->dev.lock);
        if (finished)
            return NULL;
        if (!sleep) {
            __builtin_ia32_pause();
            continue;
        }

        /* Once stopping, wait only for the requests that still run. */
        int64_t start = now_ns();
        if (poll(fds, stopping ? 2 : 3, -1) < 0 && errno != EINTR) {
            error_errno("poll");
            abort();
        }
        int64_t slept = now_ns() - start;
        spin = slept < most ? most : spin / 2;
        if (fds[0].revents)
            drain(fds[0].fd);
        if (fds[1].revents)
            drain(fds[1].fd);
        if (!stopping && fds[2].revents)
            stopping = true;
    }
}

/* The driver is ready: look at requests it may have queued already. */
static void started(struct virtio_device *dev)
{
    if (eventfd_write(dev->queues[0].notify_fd, 1) < 0)
        error_errno("eventfd_write");
}

static void finish_all(struct virtio_device *dev)
{
    struct disk *d = (struct disk *)dev;
    while (d->running > 0)
        pthread_cond_wait(&d->idle, &dev->lock);
}

/* ---- The image file ------------------------------------------------------ */

/* Find out if the file can be used without the host's cache, and which
 * alignment that needs. */
static void open_direct(struct disk *d, const char *path, int mode)
{
    d->alignment = SECTOR;
    d->direct_fd = open(path, mode | O_CLOEXEC | O_DIRECT);
    if (d->direct_fd < 0)
        return;                          /* fine: some file systems refuse */

    /* Both descriptors must mean the same file. */
    struct stat a, b;
    void *buffer = NULL;
    bool ok = fstat(d->fd, &a) == 0 && fstat(d->direct_fd, &b) == 0 &&
              a.st_dev == b.st_dev && a.st_ino == b.st_ino &&
              posix_memalign(&buffer, 4096, 4096) == 0;
    if (ok && pread(d->direct_fd, buffer, SECTOR, 0) != (ssize_t)SECTOR) {
        d->alignment = 4096;
        ok = d->size >= 4096 && pread(d->direct_fd, buffer, 4096, 0) == 4096;
    }
    free(buffer);
    if (!ok) {
        close(d->direct_fd);
        d->direct_fd = -1;
        d->alignment = SECTOR;
    }
}

/* Two VMs that write to one disk would destroy its file system. */
static int take_lock(struct disk *d)
{
    if (flock(d->fd, (d->read_only ? LOCK_SH : LOCK_EX) | LOCK_NB) == 0)
        return 0;
    if (errno == EWOULDBLOCK)
        return error_msg("the disk is in use by another VM: %s", d->path);
    return error_errno("flock");
}

static int open_image(struct disk *d, const char *path)
{
    int mode = d->read_only ? O_RDONLY : O_RDWR;
    struct stat st;

    d->fd = open(path, mode | O_CLOEXEC | O_NONBLOCK);
    if (d->fd < 0)
        return error_msg("cannot open the disk %s: %s", path, strerror(errno));
    if (fstat(d->fd, &st) < 0)
        return error_errno("fstat");
    if (!S_ISREG(st.st_mode) && !S_ISBLK(st.st_mode))
        return error_msg("the disk is not a file or block device: %s", path);

    /* When a VM arrives from another host, its old copy has the lock. */
    snprintf(d->path, sizeof d->path, "%s", path);
    if (!d->dev.vm->incoming && take_lock(d) < 0)
        return -1;

    off_t size = lseek(d->fd, 0, SEEK_END);
    if (size < 0)
        return error_errno("lseek");
    if (size == 0 || size % SECTOR != 0)
        return error_msg("the disk size must be a multiple of %u bytes, "
                         "but %s has %lld", SECTOR, path, (long long)size);
    d->size = (uint64_t)size;
    open_direct(d, path, mode);
    return 0;
}

/* ---- Create and destroy -------------------------------------------------- */

struct disk *disk_create(struct vm *vm, const char *path, bool read_only,
                         uint64_t address, unsigned irq)
{
    struct disk *d = calloc(1, sizeof *d);
    if (!d) {
        error_errno("calloc");
        return NULL;
    }
    d->count = &counters->disks[vm->disk_count % COUNTERS_DISKS];
    /* Use all of it now. Otherwise, the memory of this process would grow for
     * a long time, each time a request reaches a new place in the table. */
    for (size_t i = 0; i < sizeof *d; i += 4096)
        ((volatile uint8_t *)d)[i] = 0;
    d->fd = d->direct_fd = d->done_fd = d->stop_fd = d->ring.fd = -1;
    d->read_only = read_only;
    pthread_cond_init(&d->idle, NULL);

    d->dev.id = 2;                       /* disk */
    d->dev.address = address;
    d->dev.irq = irq;
    d->dev.queue_count = 1;
    d->dev.config = &d->config;
    d->dev.config_size = sizeof d->config;
    d->dev.started = started;
    d->dev.finish_all = finish_all;
    d->dev.features = 1ull << VIRTIO_F_VERSION_1 |
                      1ull << VIRTIO_RING_F_EVENT_IDX |
                      1ull << VIRTIO_BLK_F_SEG_MAX |
                      1ull << VIRTIO_BLK_F_BLK_SIZE |
                      1ull << VIRTIO_BLK_F_FLUSH;
    if (read_only)
        d->dev.features |= 1ull << VIRTIO_BLK_F_RO;

    if (virtio_create(&d->dev, vm) < 0 || open_image(d, path) < 0)
        goto failed;
    d->config.capacity = d->size / SECTOR;
    d->config.seg_max = MOST_SEGMENTS;
    d->config.blk_size = SECTOR;

    d->done_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    d->stop_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (d->done_fd < 0 || d->stop_fd < 0) {
        error_errno("eventfd");
        goto failed;
    }
    /* If io_uring is not allowed here, requests are done one by one. */
    if (getenv("VMM_NO_URING") ||
        uring_create(&d->ring, VIRTIO_QUEUE_SIZE, d->done_fd) < 0)
        d->ring.fd = -1;

    /* Signals must reach the vCPU thread, so block them in this one. */
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    int error = pthread_create(&d->thread, NULL, disk_thread, d);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (error) {
        errno = error;
        error_errno("pthread_create");
        goto failed;
    }
    d->thread_running = true;
    return d;

failed:
    disk_destroy(d);
    return NULL;
}

struct virtio_device *disk_device(struct disk *d)
{
    return &d->dev;
}

/* Is no request waiting for the image file? */
bool disk_is_idle(struct disk *d)
{
    pthread_mutex_lock(&d->dev.lock);
    bool idle = d->running == 0;
    pthread_mutex_unlock(&d->dev.lock);
    return idle;
}

bool disk_is_read_only(const struct disk *d)
{
    return d->read_only;
}

uint64_t disk_size(const struct disk *d)
{
    return d->size;
}

int disk_file(const struct disk *d)
{
    return d->fd;
}

int disk_lock(struct disk *d)
{
    return take_lock(d);
}

/* Another host has written to this disk. What our cache knows about it may be
 * old. */
void disk_forget_cache(struct disk *d)
{
    posix_fadvise(d->fd, 0, 0, POSIX_FADV_DONTNEED);
}

void disk_unlock(struct disk *d)
{
    flock(d->fd, LOCK_UN);
}

int disk_describe(struct disk *d, struct saved_disk *info)
{
    struct stat st;
    if ((!d->read_only && fsync(d->fd) < 0) || fstat(d->fd, &st) < 0)
        return error_errno("cannot save the disk");
    info->size = d->size;
    /* The time of a block device says nothing about its content. */
    info->mtime_s = S_ISBLK(st.st_mode) ? 0 : st.st_mtim.tv_sec;
    info->mtime_ns = S_ISBLK(st.st_mode) ? 0 : st.st_mtim.tv_nsec;
    return 0;
}

void disk_count_bytes(struct disk *d, uint64_t *read_bytes,
                      uint64_t *written_bytes)
{
    pthread_mutex_lock(&d->dev.lock);
    *read_bytes = d->read_bytes;
    *written_bytes = d->written_bytes;
    pthread_mutex_unlock(&d->dev.lock);
}

void disk_destroy(struct disk *d)
{
    if (!d)
        return;
    if (d->thread_running) {
        if (eventfd_write(d->stop_fd, 1) < 0)
            error_errno("eventfd_write");
        pthread_join(d->thread, NULL);
        if (!d->read_only && fdatasync(d->fd) < 0)
            error_errno("cannot save the disk");
    }
    uring_destroy(&d->ring);
    if (d->done_fd >= 0)
        close(d->done_fd);
    if (d->stop_fd >= 0)
        close(d->stop_fd);
    if (d->direct_fd >= 0)
        close(d->direct_fd);
    if (d->fd >= 0)
        close(d->fd);                    /* also releases the lock */
    virtio_destroy(&d->dev);
    pthread_cond_destroy(&d->idle);
    free(d);
}
