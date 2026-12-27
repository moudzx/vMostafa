/* The part of virtio that all devices share. See virtio.h. */
#define _GNU_SOURCE
#include "virtio.h"

#include <errno.h>
#include <linux/virtio_config.h>
#include <linux/virtio_mmio.h>
#include <linux/virtio_ring.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define MAGIC_VALUE   0x74726976u    /* "virt" */
#define VENDOR        0x204D4D56u    /* "VMM " */

/* ---- State --------------------------------------------------------------- */

bool virtio_running(const struct virtio_device *dev)
{
    return (dev->status & VIRTIO_CONFIG_S_DRIVER_OK) &&
           !(dev->status & VIRTIO_CONFIG_S_NEEDS_RESET);
}

bool virtio_accepted(const struct virtio_device *dev, unsigned feature)
{
    return dev->accepted >> feature & 1;
}

static void signal_guest(struct virtio_device *dev, uint32_t cause)
{
    __atomic_fetch_or(&dev->interrupt_status, cause, __ATOMIC_SEQ_CST);
    if (eventfd_write(dev->irq_fd, 1) < 0)
        error_errno("cannot interrupt the guest");
}

/*
 * The guest broke the rules. Only this device stops, until the guest resets
 * it. The VM itself goes on.
 */
void virtio_broken(struct virtio_device *dev, const char *reason)
{
    if (dev->status & VIRTIO_CONFIG_S_NEEDS_RESET)
        return;
    if (dev->vm->guest == GUEST_LINUX)      /* our test OS does it on purpose */
        error_msg("virtio device %u stopped: %s", dev->id, reason);
    dev->status |= VIRTIO_CONFIG_S_NEEDS_RESET;
    signal_guest(dev, VIRTIO_MMIO_INT_CONFIG);
}

static void reset(struct virtio_device *dev)
{
    /* Requests that are still running write to guest memory. The guest may
     * use that memory for something else as soon as the reset is done. */
    dev->status = 0;
    if (dev->finish_all)
        dev->finish_all(dev);
    __atomic_store_n(&dev->interrupt_status, 0, __ATOMIC_SEQ_CST);
    dev->accepted = 0;
    dev->features_page = dev->accepted_page = dev->queue_index = 0;
    for (unsigned i = 0; i < dev->queue_count; i++) {
        int fd = dev->queues[i].notify_fd;
        dev->queues[i] = (struct virtio_queue){ .notify_fd = fd,
                                                .listening = true };
    }
}

/* ---- Queues in guest memory ---------------------------------------------- */

static struct vring_desc *descriptors(struct virtio_device *dev,
                                      const struct virtio_queue *q)
{
    return vm_guest_ptr(dev->vm, q->desc_addr, 16ull * q->size);
}

/* Both rings end with one more number, for "event index" below. */
static struct vring_avail *available(struct virtio_device *dev,
                                     const struct virtio_queue *q)
{
    return vm_guest_ptr(dev->vm, q->avail_addr, 6 + 2ull * q->size);
}

static struct vring_used *used(struct virtio_device *dev,
                               const struct virtio_queue *q)
{
    return vm_guest_ptr(dev->vm, q->used_addr, 6 + 8ull * q->size);
}

/* The size and addresses are checked once. They cannot change afterwards,
 * so the three pointers above are never NULL for a queue that is ready. */
static bool queue_is_valid(struct virtio_device *dev,
                           const struct virtio_queue *q)
{
    return q->size > 0 && q->size <= VIRTIO_QUEUE_SIZE &&
           (q->size & (q->size - 1)) == 0 &&
           q->desc_addr % 16 == 0 && q->avail_addr % 2 == 0 &&
           q->used_addr % 4 == 0 && descriptors(dev, q) &&
           available(dev, q) && used(dev, q);
}

/*
 * Take the next request. The guest may change its memory at any moment, so
 * every value is copied once and only the copy is checked and used.
 */
int virtio_take(struct virtio_device *dev, struct virtio_queue *q,
                struct virtio_chain *chain)
{
    if (!q->ready || !virtio_running(dev) || dev->frozen)
        return 0;

    const struct vring_avail *avail = available(dev, q);
    const struct vring_desc *table = descriptors(dev, q);

    /* "Acquire": see everything the guest wrote before raising the index. */
    uint16_t index = __atomic_load_n(&avail->idx, __ATOMIC_ACQUIRE);
    uint16_t waiting = (uint16_t)(index - q->next_avail);
    q->last_seen = index;
    if (waiting == 0)
        return 0;
    if (waiting > q->size) {
        virtio_broken(dev, "more requests than the queue can hold");
        return -1;
    }

    uint16_t number = __atomic_load_n(&avail->ring[q->next_avail % q->size],
                                      __ATOMIC_RELAXED);
    chain->head = number;
    chain->readable = chain->writable = 0;

    for (uint32_t steps = 0; ; steps++) {
        if (number >= q->size || steps == q->size) {
            virtio_broken(dev, "a request has a bad or endless chain");
            return -1;
        }
        struct vring_desc d;
        memcpy(&d, (const void *)&table[number], sizeof d);

        if (d.flags & VRING_DESC_F_INDIRECT) {
            virtio_broken(dev, "a request uses a feature we do not offer");
            return -1;
        }
        void *memory = vm_guest_ptr(dev->vm, d.addr, d.len);
        if (!memory) {
            virtio_broken(dev, "a request points outside guest memory");
            return -1;
        }
        if (d.flags & VRING_DESC_F_WRITE) {
            chain->writable++;
        } else if (chain->writable) {
            virtio_broken(dev, "a request has its parts in the wrong order");
            return -1;
        } else {
            chain->readable++;
        }
        chain->iov[steps] = (struct iovec){ memory, d.len };

        if (!(d.flags & VRING_DESC_F_NEXT))
            break;
        number = d.next;
    }
    q->next_avail++;
    return 1;
}

/* Copy "size" bytes from the front of a list of pieces, and remove them. */
bool virtio_copy_front(struct iovec **iov, unsigned *count, void *target,
                       size_t size)
{
    uint8_t *out = target;
    while (size > 0) {
        if (*count == 0)
            return false;
        size_t n = (*iov)->iov_len < size ? (*iov)->iov_len : size;
        memcpy(out, (*iov)->iov_base, n);
        out += n;
        size -= n;
        (*iov)->iov_base = (uint8_t *)(*iov)->iov_base + n;
        (*iov)->iov_len -= n;
        if ((*iov)->iov_len == 0) {
            (*iov)++;
            (*count)--;
        }
    }
    return true;
}

/* Write one answer into the used ring. The guest cannot see it yet. */
void virtio_fill(struct virtio_device *dev, struct virtio_queue *q,
                 unsigned offset, uint16_t head, uint32_t written)
{
    struct vring_used_elem *entry =
        &used(dev, q)->ring[(uint16_t)(q->next_used + offset) % q->size];
    __atomic_store_n(&entry->id, head, __ATOMIC_RELAXED);
    __atomic_store_n(&entry->len, written, __ATOMIC_RELAXED);
    vm_wrote(dev->vm, entry, sizeof *entry);
}

/* Show the guest the next "count" answers. */
void virtio_publish(struct virtio_device *dev, struct virtio_queue *q,
                    unsigned count)
{
    q->next_used = (uint16_t)(q->next_used + count);
    /* "Release": the guest sees the entries before it sees the new index. */
    __atomic_store_n(&used(dev, q)->idx, q->next_used, __ATOMIC_RELEASE);
    vm_wrote(dev->vm, used(dev, q), 4);      /* flags and index */
}

/* Tell the guest that a request is done, and how much we wrote for it. */
void virtio_give(struct virtio_device *dev, struct virtio_queue *q,
                 uint16_t head, uint32_t written)
{
    virtio_fill(dev, q, 0, head, written);
    virtio_publish(dev, q, 1);
}

/*
 * Signals are expensive: a notification stops the virtual CPU, and an
 * interrupt stops the program in the guest. So each side tells the other when
 * it does not need one.
 *
 * The simple way is a flag. With the feature "event index", it is a number
 * instead: "signal me when your index passes this one".
 */

/* Interrupt the guest after giving answers, unless it does not need it. */
void virtio_interrupt(struct virtio_device *dev, struct virtio_queue *q)
{
    const struct vring_avail *avail = available(dev, q);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (virtio_accepted(dev, VIRTIO_RING_F_EVENT_IDX)) {
        uint16_t event = __atomic_load_n(&avail->ring[q->size],
                                         __ATOMIC_RELAXED);
        uint16_t before = q->last_interrupt;
        q->last_interrupt = q->next_used;
        if (!vring_need_event(event, q->next_used, before))
            return;
    } else if (__atomic_load_n(&avail->flags, __ATOMIC_RELAXED) &
               VRING_AVAIL_F_NO_INTERRUPT) {
        return;
    }
    signal_guest(dev, VIRTIO_MMIO_INT_VRING);
}

/* We look at the queue anyway, so the guest need not notify us. With event
 * index, it is enough not to move the number any further. */
void virtio_ignore(struct virtio_device *dev, struct virtio_queue *q)
{
    if (!q->listening || !q->ready || !virtio_running(dev) || dev->frozen)
        return;
    q->listening = false;
    if (!virtio_accepted(dev, VIRTIO_RING_F_EVENT_IDX)) {
        __atomic_store_n(&used(dev, q)->flags, VRING_USED_F_NO_NOTIFY,
                         __ATOMIC_RELAXED);
        vm_wrote(dev->vm, used(dev, q), 4);
    }
}

/*
 * Ask for a notification about the next request. Call this before sleeping.
 * Returns true if there is something new already: the guest may have added
 * it just before it saw our wish, and then it does not notify us.
 */
bool virtio_listen(struct virtio_device *dev, struct virtio_queue *q)
{
    if (!q->ready || !virtio_running(dev) || dev->frozen)
        return false;
    q->listening = true;
    struct vring_used *u = used(dev, q);
    if (virtio_accepted(dev, VIRTIO_RING_F_EVENT_IDX))
        __atomic_store_n((uint16_t *)&u->ring[q->size], q->last_seen,
                         __ATOMIC_RELAXED);
    else
        __atomic_store_n(&u->flags, 0, __ATOMIC_RELAXED);
    vm_wrote(dev->vm, u, 4);
    vm_wrote(dev->vm, &u->ring[q->size], 2);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    return __atomic_load_n(&available(dev, q)->idx, __ATOMIC_ACQUIRE) !=
           q->last_seen;
}

/* ---- Registers ----------------------------------------------------------- */

static struct virtio_queue *selected_queue(struct virtio_device *dev)
{
    return dev->queue_index < dev->queue_count ? &dev->queues[dev->queue_index]
                                               : NULL;
}

static uint32_t read_register(struct virtio_device *dev, uint64_t offset)
{
    struct virtio_queue *q = selected_queue(dev);

    switch (offset) {
    case VIRTIO_MMIO_MAGIC_VALUE:
        return MAGIC_VALUE;
    case VIRTIO_MMIO_VERSION:
        return 2;
    case VIRTIO_MMIO_DEVICE_ID:
        return dev->id;
    case VIRTIO_MMIO_VENDOR_ID:
        return VENDOR;
    case VIRTIO_MMIO_DEVICE_FEATURES:
        return dev->features_page < 2
                   ? (uint32_t)(dev->features >> (32 * dev->features_page)) : 0;
    case VIRTIO_MMIO_QUEUE_NUM_MAX:
        return q ? VIRTIO_QUEUE_SIZE : 0;
    case VIRTIO_MMIO_QUEUE_READY:
        return q ? q->ready : 0;
    case VIRTIO_MMIO_STATUS:
        return dev->status;
    case VIRTIO_MMIO_SHM_LEN_LOW:            /* no shared memory: all ones */
    case VIRTIO_MMIO_SHM_LEN_HIGH:
    case VIRTIO_MMIO_SHM_BASE_LOW:
    case VIRTIO_MMIO_SHM_BASE_HIGH:
        return 0xFFFFFFFFu;
    default:
        return 0;
    }
}

static void write_status(struct virtio_device *dev, uint32_t value)
{
    if (value == 0) {
        reset(dev);
        return;
    }
    /* The driver may only add bits. "Needs reset" belongs to us. */
    uint32_t added = value & ~dev->status & 0xFFu &
                     ~(uint32_t)VIRTIO_CONFIG_S_NEEDS_RESET;

    if (added & VIRTIO_CONFIG_S_FEATURES_OK) {
        bool ok = (dev->accepted & ~dev->features) == 0 &&
                  virtio_accepted(dev, VIRTIO_F_VERSION_1);
        if (!ok)                             /* the driver will notice */
            added &= ~(uint32_t)VIRTIO_CONFIG_S_FEATURES_OK;
    }
    if ((added & VIRTIO_CONFIG_S_DRIVER_OK) &&
        !((dev->status | added) & VIRTIO_CONFIG_S_FEATURES_OK)) {
        virtio_broken(dev, "the driver started without agreeing on features");
        return;
    }
    dev->status |= added;
    if ((added & VIRTIO_CONFIG_S_DRIVER_OK) && dev->started)
        dev->started(dev);
}

static void set_half(uint64_t *address, bool high, uint32_t value)
{
    unsigned shift = high ? 32 : 0;
    *address = (*address & ~(0xFFFFFFFFull << shift)) | (uint64_t)value << shift;
}

static void write_queue_register(struct virtio_device *dev, uint64_t offset,
                                 uint32_t value)
{
    struct virtio_queue *q = selected_queue(dev);
    if (!q)
        return;
    if (offset == VIRTIO_MMIO_QUEUE_READY) {
        if (value == 0) {
            if (q->ready && dev->finish_all)
                dev->finish_all(dev);
            q->ready = false;
        } else if (!q->ready) {
            if (!queue_is_valid(dev, q)) {
                virtio_broken(dev, "a queue has a bad size or address");
                return;
            }
            q->next_avail = q->next_used = 0;
            q->last_seen = q->last_interrupt = 0;
            q->listening = true;
            q->ready = true;
        }
        return;
    }
    if (q->ready)                            /* now fixed, as checked */
        return;
    switch (offset) {
    case VIRTIO_MMIO_QUEUE_NUM:        q->size = value; break;
    case VIRTIO_MMIO_QUEUE_DESC_LOW:   set_half(&q->desc_addr, false, value); break;
    case VIRTIO_MMIO_QUEUE_DESC_HIGH:  set_half(&q->desc_addr, true, value); break;
    case VIRTIO_MMIO_QUEUE_AVAIL_LOW:  set_half(&q->avail_addr, false, value); break;
    case VIRTIO_MMIO_QUEUE_AVAIL_HIGH: set_half(&q->avail_addr, true, value); break;
    case VIRTIO_MMIO_QUEUE_USED_LOW:   set_half(&q->used_addr, false, value); break;
    case VIRTIO_MMIO_QUEUE_USED_HIGH:  set_half(&q->used_addr, true, value); break;
    }
}

static void write_register(struct virtio_device *dev, uint64_t offset,
                           uint32_t value)
{
    switch (offset) {
    case VIRTIO_MMIO_DEVICE_FEATURES_SEL:
        dev->features_page = value;
        break;
    case VIRTIO_MMIO_DRIVER_FEATURES:
        /* Fixed once the features are agreed. */
        if (dev->accepted_page < 2 &&
            !(dev->status & VIRTIO_CONFIG_S_FEATURES_OK))
            set_half(&dev->accepted, dev->accepted_page == 1, value);
        break;
    case VIRTIO_MMIO_DRIVER_FEATURES_SEL:
        dev->accepted_page = value;
        break;
    case VIRTIO_MMIO_QUEUE_SEL:
        dev->queue_index = value;
        break;
    case VIRTIO_MMIO_STATUS:
        write_status(dev, value);
        break;
    case VIRTIO_MMIO_QUEUE_NOTIFY:           /* normally KVM handles this */
        break;
    default:
        write_queue_register(dev, offset, value);
        break;
    }
}

void virtio_access(struct virtio_device *dev, uint64_t offset, uint8_t *data,
                   uint32_t size, bool is_write)
{
    if (!is_write)
        memset(data, 0, size);

    /* The guest uses these two for every interrupt. They need no lock, so the
     * virtual CPU never has to wait for the thread of the device. */
    if (size == 4 && (offset == VIRTIO_MMIO_INTERRUPT_STATUS ||
                      offset == VIRTIO_MMIO_INTERRUPT_ACK)) {
        uint32_t value;
        if (is_write) {
            memcpy(&value, data, sizeof value);
            if (offset == VIRTIO_MMIO_INTERRUPT_ACK)
                __atomic_fetch_and(&dev->interrupt_status, ~value,
                                   __ATOMIC_SEQ_CST);
        } else if (offset == VIRTIO_MMIO_INTERRUPT_STATUS) {
            value = __atomic_load_n(&dev->interrupt_status, __ATOMIC_SEQ_CST);
            memcpy(data, &value, sizeof value);
        }
        return;
    }

    pthread_mutex_lock(&dev->lock);
    if (offset >= VIRTIO_MMIO_CONFIG) {      /* any size is allowed here */
        uint64_t start = offset - VIRTIO_MMIO_CONFIG;
        for (uint32_t i = 0; i < size && !is_write; i++)
            if (start + i < dev->config_size)
                data[i] = ((const uint8_t *)dev->config)[start + i];
    } else if (size == 4 && offset % 4 == 0) {
        uint32_t value;
        if (is_write) {
            memcpy(&value, data, sizeof value);
            write_register(dev, offset, value);
        } else {
            value = read_register(dev, offset);
            memcpy(data, &value, sizeof value);
        }
    }
    pthread_mutex_unlock(&dev->lock);
}

/* ---- Saving and loading --------------------------------------------------- */

struct saved_queue {
    uint64_t desc_addr, avail_addr, used_addr;
    uint32_t size, ready;
    uint16_t next_avail, next_used, last_interrupt, reserved;
};
struct saved_device {
    uint32_t id, status, interrupt_status;
    uint32_t features_page, accepted_page, queue_index;
    uint64_t accepted;
    struct saved_queue queues[VIRTIO_MAX_QUEUES];
};

void virtio_freeze(struct virtio_device *dev)
{
    pthread_mutex_lock(&dev->lock);
    dev->frozen = true;
    if (dev->finish_all)
        dev->finish_all(dev);
    pthread_mutex_unlock(&dev->lock);
}

/* The guest may have notified us in the meantime, so look at every queue. */
static void look_again(struct virtio_device *dev)
{
    for (unsigned i = 0; i < dev->queue_count; i++)
        if (eventfd_write(dev->queues[i].notify_fd, 1) < 0)
            error_errno("eventfd_write");
}

void virtio_barrier(struct virtio_device *dev)
{
    pthread_mutex_lock(&dev->lock);
    pthread_mutex_unlock(&dev->lock);
}

void virtio_thaw(struct virtio_device *dev)
{
    pthread_mutex_lock(&dev->lock);
    dev->frozen = false;
    pthread_mutex_unlock(&dev->lock);
    look_again(dev);
}

void virtio_save(struct virtio_device *dev, struct state_buffer *b)
{
    pthread_mutex_lock(&dev->lock);
    struct saved_device s;
    memset(&s, 0, sizeof s);
    s.id = dev->id;
    s.status = dev->status;
    s.interrupt_status = __atomic_load_n(&dev->interrupt_status,
                                         __ATOMIC_SEQ_CST);
    s.features_page = dev->features_page;
    s.accepted_page = dev->accepted_page;
    s.queue_index = dev->queue_index;
    s.accepted = dev->accepted;
    for (unsigned i = 0; i < dev->queue_count; i++) {
        const struct virtio_queue *q = &dev->queues[i];
        s.queues[i] = (struct saved_queue){
            .desc_addr = q->desc_addr, .avail_addr = q->avail_addr,
            .used_addr = q->used_addr, .size = q->size, .ready = q->ready,
            .next_avail = q->next_avail, .next_used = q->next_used,
            .last_interrupt = q->last_interrupt,
        };
    }
    state_put(b, &s, sizeof s);
    if (dev->save)
        dev->save(dev, b);
    pthread_mutex_unlock(&dev->lock);
}

/* The values come from a file, so they are checked like those of a guest. */
bool virtio_load(struct virtio_device *dev, struct state_cursor *c)
{
    struct saved_device s;
    if (!state_take(c, &s, sizeof s) || s.id != dev->id ||
        (s.accepted & ~dev->features))
        return false;

    pthread_mutex_lock(&dev->lock);
    dev->frozen = true;                  /* until virtio_continue */
    dev->status = s.status & 0xFFu;
    dev->accepted = s.accepted;
    dev->features_page = s.features_page;
    dev->accepted_page = s.accepted_page;
    dev->queue_index = s.queue_index;
    __atomic_store_n(&dev->interrupt_status, s.interrupt_status,
                     __ATOMIC_SEQ_CST);
    bool ok = true;
    for (unsigned i = 0; i < dev->queue_count; i++) {
        const struct saved_queue *from = &s.queues[i];
        struct virtio_queue *q = &dev->queues[i];
        q->size = from->size;
        q->desc_addr = from->desc_addr;
        q->avail_addr = from->avail_addr;
        q->used_addr = from->used_addr;
        q->next_avail = q->last_seen = from->next_avail;
        q->next_used = from->next_used;
        q->last_interrupt = from->last_interrupt;
        q->listening = true;
        ok = ok && (!from->ready || queue_is_valid(dev, q));
        q->ready = from->ready && ok;
    }
    ok = ok && (!dev->load || dev->load(dev, c)) && c->left == 0;
    pthread_mutex_unlock(&dev->lock);
    return ok;
}

/*
 * The guest will run in a moment. Requests may be waiting, and an interrupt
 * may have been on its way when the VM was saved. One too many does no harm.
 */
void virtio_continue(struct virtio_device *dev)
{
    pthread_mutex_lock(&dev->lock);
    dev->frozen = false;
    if (virtio_running(dev) && dev->continued)
        dev->continued(dev);
    else if (virtio_running(dev) && dev->started)
        dev->started(dev);
    if (__atomic_load_n(&dev->interrupt_status, __ATOMIC_SEQ_CST) &&
        eventfd_write(dev->irq_fd, 1) < 0)
        error_errno("cannot interrupt the guest");
    pthread_mutex_unlock(&dev->lock);
    look_again(dev);
}

/* ---- Create and destroy -------------------------------------------------- */

/*
 * Connect the device to KVM. Afterwards, a guest write to the notify register
 * only signals notify_fd, and writing to irq_fd interrupts the guest. Neither
 * needs the vCPU to stop and run our code.
 */
int virtio_create(struct virtio_device *dev, struct vm *vm)
{
    dev->vm = vm;
    dev->irq_fd = -1;
    for (unsigned i = 0; i < VIRTIO_MAX_QUEUES; i++)
        dev->queues[i].notify_fd = -1;
    pthread_mutex_init(&dev->lock, NULL);

    dev->irq_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (dev->irq_fd < 0)
        return error_errno("eventfd");
    struct kvm_irqfd irq = { .fd = (uint32_t)dev->irq_fd, .gsi = dev->irq };
    if (ioctl(vm->vm_fd, KVM_IRQFD, &irq) < 0)
        return error_errno("KVM_IRQFD");

    for (unsigned i = 0; i < dev->queue_count; i++) {
        int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (fd < 0)
            return error_errno("eventfd");
        dev->queues[i].notify_fd = fd;
        struct kvm_ioeventfd notify = {
            .addr = dev->address + VIRTIO_MMIO_QUEUE_NOTIFY,
            .len = 4, .fd = fd, .datamatch = i,
            .flags = KVM_IOEVENTFD_FLAG_DATAMATCH,
        };
        if (ioctl(vm->vm_fd, KVM_IOEVENTFD, &notify) < 0)
            return error_errno("KVM_IOEVENTFD");
    }
    return 0;
}

void virtio_destroy(struct virtio_device *dev)
{
    for (unsigned i = 0; i < VIRTIO_MAX_QUEUES; i++)
        if (dev->queues[i].notify_fd >= 0)
            close(dev->queues[i].notify_fd);
    if (dev->irq_fd >= 0)
        close(dev->irq_fd);
    pthread_mutex_destroy(&dev->lock);
}
