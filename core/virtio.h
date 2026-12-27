/*
 * Virtio devices with memory-mapped registers, following version 1.2 of the
 * virtio standard. This part is the same for every device. A disk or network
 * card adds its own features, settings and request handling.
 *
 * Nothing that comes from the guest is trusted: not the registers, not the
 * queues in its memory, and not the requests in those queues.
 */
#ifndef VIRTIO_H
#define VIRTIO_H

#include "state.h"
#include "vm.h"

#include <pthread.h>
#include <sys/uio.h>

#define VIRTIO_QUEUE_SIZE  256       /* most requests in one queue        */
#define VIRTIO_MAX_QUEUES  2

/* One queue. The guest owns the memory, we only keep pointers into it. */
struct virtio_queue {
    uint32_t size;
    bool     ready;
    uint64_t desc_addr, avail_addr, used_addr;
    uint16_t next_avail;             /* next request to take              */
    uint16_t next_used;              /* next answer to give               */
    uint16_t last_seen;              /* the guest's index at the last look */
    uint16_t last_interrupt;         /* next_used when we last decided    */
    bool     listening;              /* the guest shall notify us         */
    int      notify_fd;              /* KVM signals this: "look at me"    */
};

/* A request taken from a queue: pieces of guest memory, already checked. */
struct virtio_chain {
    uint16_t     head;               /* identifies the request            */
    unsigned     readable;           /* pieces with data from the guest   */
    unsigned     writable;           /* pieces for our answer, after them */
    struct iovec iov[VIRTIO_QUEUE_SIZE];
};

struct virtio_device {
    struct vm      *vm;
    uint32_t        id;              /* 1: network card, 2: disk          */
    uint64_t        address;         /* of the registers                  */
    unsigned        irq;
    int             irq_fd;          /* writing here interrupts the guest */
    uint64_t        features;        /* what we offer                     */
    const void     *config;          /* device settings, read-only        */
    size_t          config_size;
    unsigned        queue_count;

    pthread_mutex_t lock;            /* protects everything below         */
    struct virtio_queue queues[VIRTIO_MAX_QUEUES];
    uint64_t        accepted;        /* features the driver chose         */
    uint32_t        status;
    uint32_t        interrupt_status;               /* atomic, no lock    */
    uint32_t        features_page, accepted_page, queue_index;
    bool            frozen;          /* leave guest memory alone          */

    /* Called with the lock held. */
    void (*started)(struct virtio_device *dev);
    /* The guest goes on after a restore. NULL: the same as started. */
    void (*continued)(struct virtio_device *dev);
    void (*finish_all)(struct virtio_device *dev);  /* wait for requests  */
    /* What a device has to save beyond the common part. May be NULL. */
    void (*save)(struct virtio_device *dev, struct state_buffer *b);
    bool (*load)(struct virtio_device *dev, struct state_cursor *c);
};

int  virtio_create(struct virtio_device *dev, struct vm *vm);
void virtio_destroy(struct virtio_device *dev);

/* Handle a guest access to the registers. */
void virtio_access(struct virtio_device *dev, uint64_t offset, uint8_t *data,
                   uint32_t size, bool is_write);

/* While a VM is saved, its devices are frozen: they finish what they have
 * started, take nothing new and write nothing to guest memory. */
void virtio_freeze(struct virtio_device *dev);
void virtio_thaw(struct virtio_device *dev);
void virtio_save(struct virtio_device *dev, struct state_buffer *b);
bool virtio_load(struct virtio_device *dev, struct state_cursor *c);
void virtio_continue(struct virtio_device *dev);     /* after everything */
void virtio_barrier(struct virtio_device *dev);      /* see vm_log_changes */

/* All of these need the lock. */
bool virtio_running(const struct virtio_device *dev);
bool virtio_accepted(const struct virtio_device *dev, unsigned feature);
int  virtio_take(struct virtio_device *dev, struct virtio_queue *q,
                 struct virtio_chain *chain);   /* 1: taken, 0: none, -1: bad */
void virtio_give(struct virtio_device *dev, struct virtio_queue *q,
                 uint16_t head, uint32_t written);
void virtio_fill(struct virtio_device *dev, struct virtio_queue *q,
                 unsigned offset, uint16_t head, uint32_t written);
void virtio_publish(struct virtio_device *dev, struct virtio_queue *q,
                    unsigned count);
bool virtio_copy_front(struct iovec **iov, unsigned *count, void *target,
                       size_t size);
void virtio_interrupt(struct virtio_device *dev, struct virtio_queue *q);
void virtio_ignore(struct virtio_device *dev, struct virtio_queue *q);
bool virtio_listen(struct virtio_device *dev, struct virtio_queue *q);
void virtio_broken(struct virtio_device *dev, const char *reason);

#endif
