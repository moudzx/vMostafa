/*
 * A driver for the virtio disk. It is written from the virtio standard, not
 * from the hypervisor's code, so the two can check each other.
 */
#include "kernel.h"

/* Registers, as offsets into the device's page */
#define REG_MAGIC            0x000
#define REG_VERSION          0x004
#define REG_DEVICE           0x008
#define REG_OFFERED          0x010
#define REG_OFFERED_PAGE     0x014
#define REG_ACCEPTED         0x020
#define REG_ACCEPTED_PAGE    0x024
#define REG_QUEUE            0x030
#define REG_QUEUE_MAX        0x034
#define REG_QUEUE_SIZE       0x038
#define REG_QUEUE_READY      0x044
#define REG_NOTIFY           0x050
#define REG_INTERRUPT        0x060
#define REG_INTERRUPT_ACK    0x064
#define REG_STATUS           0x070
#define REG_DESC             0x080
#define REG_AVAIL            0x090
#define REG_USED             0x0A0
#define REG_CAPACITY         0x100

#define STATUS_FOUND         1u
#define STATUS_DRIVER        2u
#define STATUS_READY         4u
#define STATUS_FEATURES_OK   8u

#define FEATURE_READ_ONLY    (1u << 5)
#define FEATURE_FLUSH        (1u << 9)
#define FEATURE_VERSION_1    (1u << 0)     /* on page 1 */

#define QUEUE_SIZE           128u
#define PIECES               8u            /* descriptors for each slot */

#define DESC_NEXT            1u
#define DESC_WRITE           2u

struct desc {
    uint64_t address;
    uint32_t length;
    uint16_t flags, next;
};
struct avail {
    uint16_t flags, index, ring[QUEUE_SIZE];
};
struct used {
    uint16_t flags, index;
    struct { uint32_t id, length; } ring[QUEUE_SIZE];
};
struct header {
    uint32_t type, reserved;
    uint64_t sector;
};

_Static_assert(DISK_SLOTS * PIECES == QUEUE_SIZE, "every slot has its pieces");

static struct desc desc[QUEUE_SIZE] __attribute__((aligned(16)));
static struct avail avail __attribute__((aligned(16)));
static volatile struct used used __attribute__((aligned(16)));

static struct {
    struct header header;
    volatile uint8_t status;
    bool     running;
    uint32_t bytes;                        /* the answer should have */
} slots[DISK_SLOTS];

static uint16_t next_used;
static uint32_t features;
static uint64_t sectors;
volatile uint64_t disk_interrupts;

static volatile uint32_t *reg(unsigned offset)
{
    return (volatile uint32_t *)(uintptr_t)(VIRTIO_ADDR + offset);
}

static void barrier(void)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

/* Called for the disk's interrupt. */
void disk_interrupt(void)
{
    *reg(REG_INTERRUPT_ACK) = *reg(REG_INTERRUPT);
    disk_interrupts++;
}

/* ---- Setup --------------------------------------------------------------- */

static void set_address(unsigned offset, volatile const void *memory)
{
    *reg(offset) = (uint32_t)(uintptr_t)memory;
    *reg(offset + 4) = (uint32_t)((uintptr_t)memory >> 32);
}

void disk_reset(void)
{
    *reg(REG_STATUS) = 0;
}

/* Bring the device up, following the steps of the standard. */
bool disk_start(void)
{
    if (*reg(REG_MAGIC) != 0x74726976 || *reg(REG_VERSION) != 2 ||
        *reg(REG_DEVICE) != 2)
        return false;

    disk_reset();
    *reg(REG_STATUS) = STATUS_FOUND;
    *reg(REG_STATUS) = STATUS_FOUND | STATUS_DRIVER;

    *reg(REG_OFFERED_PAGE) = 0;
    features = *reg(REG_OFFERED);
    *reg(REG_OFFERED_PAGE) = 1;
    if (!(*reg(REG_OFFERED) & FEATURE_VERSION_1))
        return false;
    *reg(REG_ACCEPTED_PAGE) = 0;
    *reg(REG_ACCEPTED) = features & (FEATURE_FLUSH | FEATURE_READ_ONLY);
    *reg(REG_ACCEPTED_PAGE) = 1;
    *reg(REG_ACCEPTED) = FEATURE_VERSION_1;
    *reg(REG_STATUS) = STATUS_FOUND | STATUS_DRIVER | STATUS_FEATURES_OK;
    if (!(*reg(REG_STATUS) & STATUS_FEATURES_OK))
        return false;

    memset(desc, 0, sizeof desc);
    memset(&avail, 0, sizeof avail);
    memset((void *)&used, 0, sizeof used);
    memset(slots, 0, sizeof slots);
    next_used = 0;

    *reg(REG_QUEUE) = 0;
    if (*reg(REG_QUEUE_MAX) < QUEUE_SIZE)
        return false;
    *reg(REG_QUEUE_SIZE) = QUEUE_SIZE;
    set_address(REG_DESC, desc);
    set_address(REG_AVAIL, &avail);
    set_address(REG_USED, &used);
    *reg(REG_QUEUE_READY) = 1;
    if (*reg(REG_QUEUE_READY) != 1)
        return false;

    sectors = *reg(REG_CAPACITY) | (uint64_t)*reg(REG_CAPACITY + 4) << 32;
    *reg(REG_STATUS) = STATUS_FOUND | STATUS_DRIVER | STATUS_FEATURES_OK |
                       STATUS_READY;
    return *reg(REG_STATUS) == (STATUS_FOUND | STATUS_DRIVER |
                                STATUS_FEATURES_OK | STATUS_READY);
}

bool disk_init(uint64_t devices)
{
    if (devices == 0)
        return false;
    for (uint64_t i = 0; i < devices; i++)
        page_map(VIRTIO_ADDR + i * VIRTIO_STEP, VIRTIO_ADDR + i * VIRTIO_STEP,
                 PAGE_WRITE | PAGE_NO_CACHE | PAGE_NO_EXEC);
    static const uint8_t irqs[] = VIRTIO_IRQS;
    interrupt_allow(irqs[0], disk_interrupt);
    return disk_start();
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
    unsigned first = slot * PIECES, n = first;
    uint16_t to_us = type == DISK_READ || type == DISK_ID ? DESC_WRITE : 0;

    slots[slot].header = (struct header){ .type = type, .sector = sector };
    slots[slot].status = 0xEE;
    slots[slot].running = true;
    slots[slot].bytes = 1 + (to_us ? bytes : 0);

    desc[n++] = (struct desc){ (uintptr_t)&slots[slot].header,
                               sizeof(struct header), DESC_NEXT,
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
        desc[n] = (struct desc){ (uintptr_t)p, size,
                                 (uint16_t)(to_us | DESC_NEXT),
                                 (uint16_t)(n + 1) };
        n++;
        p += size;
        bytes -= size;
    }
    desc[n] = (struct desc){ (uintptr_t)&slots[slot].status, 1, DESC_WRITE, 0 };

    avail.ring[avail.index % QUEUE_SIZE] = (uint16_t)first;
    barrier();                             /* the entry before the index */
    *(volatile uint16_t *)&avail.index = (uint16_t)(avail.index + 1);
    barrier();
    *reg(REG_NOTIFY) = 0;
}

/* Take a finished request. Returns its slot, or -1 if none is finished. */
int disk_finished(uint8_t *status)
{
    if (used.index == next_used)
        return -1;
    barrier();
    uint32_t id = used.ring[next_used % QUEUE_SIZE].id;
    uint32_t length = used.ring[next_used % QUEUE_SIZE].length;
    next_used++;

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
