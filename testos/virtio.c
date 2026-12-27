/*
 * What the drivers for virtio devices have in common. It is written from the
 * virtio standard, not from the hypervisor's code, so the two can check each
 * other.
 */
#include "kernel.h"

#define REG_MAGIC            0x000
#define REG_VERSION          0x004
#define REG_DEVICE           0x008
#define REG_OFFERED          0x010
#define REG_OFFERED_PAGE     0x014
#define REG_ACCEPTED         0x020
#define REG_ACCEPTED_PAGE    0x024
#define REG_QUEUE_MAX        0x034
#define REG_STATUS           0x070

#define STATUS_FOUND         1u
#define STATUS_DRIVER        2u
#define STATUS_READY         4u
#define STATUS_FEATURES_OK   8u
#define FEATURE_VERSION_1    (1u << 0)     /* on page 1 */
#define FEATURE_EVENTS       (1u << 29)

bool virtio_use_events = true;
static bool events;                        /* agreed with the device */

/* Did the index pass the number after which a signal is wanted? */
static bool passed(uint16_t wanted, uint16_t before, uint16_t now)
{
    return (uint16_t)(now - before) > (uint16_t)(wanted - before);
}

volatile uint32_t *virtio_reg(uint64_t base, unsigned offset)
{
    return (volatile uint32_t *)(uintptr_t)(base + offset);
}

/* Look for a device of one kind. Returns its address, or 0. */
uint64_t virtio_find(uint64_t devices, uint32_t id, void (*handler)(void))
{
    static const uint8_t irqs[] = VIRTIO_IRQS;
    for (uint64_t i = 0; i < devices && i < VIRTIO_MOST; i++) {
        uint64_t base = VIRTIO_ADDR + i * VIRTIO_STEP;
        page_map(base, base, PAGE_WRITE | PAGE_NO_CACHE | PAGE_NO_EXEC);
        if (*virtio_reg(base, REG_MAGIC) == 0x74726976 &&
            *virtio_reg(base, REG_VERSION) == 2 &&
            *virtio_reg(base, REG_DEVICE) == id) {
            interrupt_allow(irqs[i], handler);
            return base;
        }
    }
    return 0;
}

void virtio_reset(uint64_t base)
{
    *virtio_reg(base, REG_STATUS) = 0;
}

/* Reset, then agree on features. Returns what the device offered. */
bool virtio_begin(uint64_t base, uint32_t wanted, uint32_t *offered)
{
    virtio_reset(base);
    *virtio_reg(base, REG_STATUS) = STATUS_FOUND;
    *virtio_reg(base, REG_STATUS) = STATUS_FOUND | STATUS_DRIVER;

    *virtio_reg(base, REG_OFFERED_PAGE) = 0;
    *offered = *virtio_reg(base, REG_OFFERED);
    *virtio_reg(base, REG_OFFERED_PAGE) = 1;
    if (!(*virtio_reg(base, REG_OFFERED) & FEATURE_VERSION_1))
        return false;
    events = virtio_use_events && (*offered & FEATURE_EVENTS);
    if (events)
        wanted |= FEATURE_EVENTS;
    *virtio_reg(base, REG_ACCEPTED_PAGE) = 0;
    *virtio_reg(base, REG_ACCEPTED) = *offered & wanted;
    *virtio_reg(base, REG_ACCEPTED_PAGE) = 1;
    *virtio_reg(base, REG_ACCEPTED) = FEATURE_VERSION_1;
    *virtio_reg(base, REG_STATUS) = STATUS_FOUND | STATUS_DRIVER |
                                    STATUS_FEATURES_OK;
    return *virtio_reg(base, REG_STATUS) & STATUS_FEATURES_OK;
}

static void set_address(uint64_t base, unsigned offset,
                        volatile const void *memory)
{
    *virtio_reg(base, offset) = (uint32_t)(uintptr_t)memory;
    *virtio_reg(base, offset + 4) = (uint32_t)((uintptr_t)memory >> 32);
}

/* Clear a queue and give it to the device. */
bool virtio_queue_start(uint64_t base, unsigned index, struct virtio_queue *q)
{
    memset(q, 0, sizeof *q);
    *virtio_reg(base, VIRTIO_REG_QUEUE) = index;
    if (*virtio_reg(base, REG_QUEUE_MAX) < QUEUE_SIZE)
        return false;
    *virtio_reg(base, VIRTIO_REG_QUEUE_SIZE) = QUEUE_SIZE;
    set_address(base, VIRTIO_REG_DESC, q->desc);
    set_address(base, VIRTIO_REG_AVAIL, &q->avail);
    set_address(base, VIRTIO_REG_USED, &q->used);
    *virtio_reg(base, VIRTIO_REG_QUEUE_READY) = 1;
    return *virtio_reg(base, VIRTIO_REG_QUEUE_READY) == 1;
}

bool virtio_ready(uint64_t base)
{
    uint32_t all = STATUS_FOUND | STATUS_DRIVER | STATUS_FEATURES_OK |
                   STATUS_READY;
    *virtio_reg(base, REG_STATUS) = all;
    return *virtio_reg(base, REG_STATUS) == all;
}

/* Hand a chain of descriptors to the device. */
void virtio_send(uint64_t base, unsigned index, struct virtio_queue *q,
                 uint16_t first)
{
    uint16_t before = q->avail.index;
    q->avail.ring[before % QUEUE_SIZE] = first;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);     /* the entry before the index */
    *(volatile uint16_t *)&q->avail.index = (uint16_t)(before + 1);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    /* Notify the device only if it wants to know. If it says so wrongly, it
     * never answers, and the program ends with an error. */
    volatile struct virtio_used *used = &q->used;
    if (events ? passed(used->event, before, (uint16_t)(before + 1))
               : !(used->flags & 1))
        *virtio_reg(base, VIRTIO_REG_NOTIFY) = index;
}

/* Take a chain that the device is finished with. False if there is none. */
bool virtio_finished(struct virtio_queue *q, uint32_t *first, uint32_t *length)
{
    volatile struct virtio_used *used = &q->used;
    if (used->index == q->next_used) {
        /* Ask for an interrupt, then look once more. */
        *(volatile uint16_t *)&q->avail.event = q->next_used;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (used->index == q->next_used)
            return false;
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *first = q->used.ring[q->next_used % QUEUE_SIZE].id;
    *length = q->used.ring[q->next_used % QUEUE_SIZE].length;
    q->next_used++;
    return true;
}

void virtio_acknowledge(uint64_t base)
{
    *virtio_reg(base, VIRTIO_REG_INTERRUPT_ACK) =
        *virtio_reg(base, VIRTIO_REG_INTERRUPT);
}
