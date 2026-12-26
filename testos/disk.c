/* A driver for the virtio disk. */
#include "kernel.h"

#define REG_CAPACITY         0x100
#define FEATURE_READ_ONLY    (1u << 5)
#define FEATURE_FLUSH        (1u << 9)
#define PIECES               8u            /* descriptors for each slot */

struct header {
    uint32_t type, reserved;
    uint64_t sector;
};

_Static_assert(DISK_SLOTS * PIECES == QUEUE_SIZE, "every slot has its pieces");

static struct virtio_queue queue __attribute__((aligned(4096)));

static struct {
    struct header header;
    volatile uint8_t status;
    bool     running;
    uint32_t bytes;                        /* the answer should have */
} slots[DISK_SLOTS];

static uint64_t base;                      /* of the registers */
static uint32_t features;
static uint64_t sectors;
volatile uint64_t disk_interrupts;

/* Called for the disk's interrupt. */
static void disk_interrupt(void)
{
    virtio_acknowledge(base);
    disk_interrupts++;
}

/* Bring the device up, or reset it and bring it up again. */
bool disk_start(void)
{
    if (!virtio_begin(base, FEATURE_FLUSH | FEATURE_READ_ONLY, &features))
        return false;
    memset(slots, 0, sizeof slots);
    if (!virtio_queue_start(base, 0, &queue))
        return false;
    sectors = *virtio_reg(base, REG_CAPACITY) |
              (uint64_t)*virtio_reg(base, REG_CAPACITY + 4) << 32;
    return virtio_ready(base);
}

bool disk_init(uint64_t devices)
{
    base = virtio_find(devices, 2, disk_interrupt);
    return base != 0 && disk_start();
}

uint64_t disk_registers(void)
{
    return base;
}

uint64_t disk_sectors(void)
{
    return sectors;
}

bool disk_read_only(void)
{
    return features & FEATURE_READ_ONLY;
}

/* ---- Requests ------------------------------------------------------------ */

/*
 * Start a request in a free slot. The data is split into up to "split" pieces
 * of odd sizes, because the standard allows a driver to do that.
 */
void disk_begin(unsigned slot, uint32_t type, uint64_t sector, void *data,
                uint32_t bytes, unsigned split)
{
    struct virtio_desc *desc = queue.desc;
    unsigned first = slot * PIECES, n = first;
    uint16_t to_us = type == DISK_READ || type == DISK_ID ? VIRTIO_DESC_WRITE : 0;

    slots[slot].header = (struct header){ .type = type, .sector = sector };
    slots[slot].status = 0xEE;
    slots[slot].running = true;
    slots[slot].bytes = 1 + (to_us ? bytes : 0);

    desc[n++] = (struct virtio_desc){ (uintptr_t)&slots[slot].header,
                               sizeof(struct header), VIRTIO_DESC_NEXT,
                               (uint16_t)(first + 1) };
    if (split < 1)
        split = 1;
    if (split > PIECES - 2)
        split = PIECES - 2;
    uint8_t *p = data;
    for (unsigned i = 0; i < split && bytes > 0; i++) {
        uint32_t size = bytes / 3 + 1;
        if (i == split - 1 || size > bytes)
            size = bytes;
        desc[n] = (struct virtio_desc){ (uintptr_t)p, size,
                                 (uint16_t)(to_us | VIRTIO_DESC_NEXT),
                                 (uint16_t)(n + 1) };
        n++;
        p += size;
        bytes -= size;
    }
    desc[n] = (struct virtio_desc){ (uintptr_t)&slots[slot].status, 1, VIRTIO_DESC_WRITE, 0 };

    virtio_send(base, 0, &queue, (uint16_t)first);
}

/* Take a finished request. Returns its slot, or -1 if none is finished. */
int disk_finished(uint8_t *status)
{
    uint32_t id, length;
    if (!virtio_finished(&queue, &id, &length))
        return -1;

    unsigned slot = id / PIECES;
    if (id % PIECES || slot >= DISK_SLOTS || !slots[slot].running)
        panic("the disk answered a request that we never sent");
    slots[slot].running = false;
    *status = slots[slot].status;
    if (*status == 0 && length != slots[slot].bytes)
        panic("the disk reported a wrong length");
    return (int)slot;
}

/* Sleep until some request is finished. */
int disk_wait(uint8_t *status)
{
    uint64_t start = timer_ticks;
    for (;;) {
        interrupts_off();
        int slot = disk_finished(status);
        if (slot >= 0) {
            interrupts_on();
            return slot;
        }
        /* These two run as one step, so no interrupt can slip in between. */
        __asm__ volatile("sti; hlt" : : : "memory");
        if (timer_ticks - start > 30 * TIMER_HZ)
            panic("the disk did not answer for 30 seconds");
    }
}

/* One request, start to finish. Returns the disk's result, 0 for success. */
uint8_t disk_do(uint32_t type, uint64_t sector, void *data, uint32_t bytes,
                unsigned split)
{
    uint8_t status;
    disk_begin(0, type, sector, data, bytes, split);
    disk_wait(&status);
    return status;
}
