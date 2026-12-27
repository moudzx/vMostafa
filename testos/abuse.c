/*
 * Hostile drivers for the virtio devices.
 *
 * Break every rule of virtio at random. The hypervisor must survive, must not
 * touch anything outside guest memory, and must work again after a reset.
 *
 * The device may write wherever a request points, so valid-looking addresses
 * only point into the last 2 MB of RAM, which nothing else uses. Whatever
 * runs over its end leaves guest memory, and must be refused.
 */
#include "kernel.h"

#define PLAYGROUND HUGE_PAGE

/* What differs between the devices. */
struct victim {
    uint64_t base;                         /* of its registers           */
    unsigned queues;
    bool   (*start)(void);                 /* reset, and drive it well   */
    void   (*make_header)(uint8_t *place); /* the start of a request     */
    bool   (*works)(uint64_t round, uint64_t seed);
};

static uint64_t strange_address(void)
{
    uint64_t base = memory_size() - PLAYGROUND;
    switch (random() % 10) {
    case 0:  return memory_size() - random() % 64;
    case 1:  return memory_size() + random() % 4096;
    case 2:  return ~0ull - random() % 4096;
    case 3:  return random() | 1ull << 63;
    case 4:  return VIRTIO_ADDR + random() % 512;
    default: return base + random() % PLAYGROUND;
    }
}

static uint32_t strange_number(void)
{
    switch (random() % 6) {
    case 0:  return 0;
    case 1:  return (uint32_t)random();
    case 2:  return 0xFFFFFFFFu - (uint32_t)(random() % 8);
    case 3:  return 1u << random() % 32;
    default: return (uint32_t)(random() % 600);
    }
}

static void abuse_registers(const struct victim *v)
{
    static const uint16_t safe[] = {       /* all but the queue addresses */
        0x000, 0x004, 0x008, 0x00C, 0x010, 0x014, 0x020, 0x024, 0x030, 0x034,
        0x038, 0x044, 0x050, 0x060, 0x064, 0x070, 0x0AC, 0x0B0, 0x0FC, 0x100,
        0x104, 0x10C, 0x114, 0x1F0, 0x800, 0xFFC,
    };
    for (unsigned i = 0; i < 12; i++) {
        unsigned offset = safe[random() % (sizeof safe / sizeof safe[0])];
        uintptr_t address = v->base + offset;
        switch (random() % 6) {            /* also in wrong sizes */
        case 0: (void)*(volatile uint8_t *)(address + random() % 3); break;
        case 1: (void)*(volatile uint16_t *)(address + random() % 2); break;
        case 2: *(volatile uint8_t *)address = (uint8_t)random(); break;
        case 3: (void)*(volatile uint32_t *)address; break;
        default: *(volatile uint32_t *)address = strange_number(); break;
        }
    }
}

/* Build a queue in the playground, with a mix of sense and nonsense. */
static void abuse_queue(const struct victim *v)
{
    uint8_t *base = (uint8_t *)(memory_size() - PLAYGROUND);
    unsigned size = 1u << random() % 9;
    uint64_t desc = (uintptr_t)base + (random() % 64) * 16;
    uint64_t avail = (uintptr_t)base + 8192 + (random() % 64) * 2;
    uint64_t used = (uintptr_t)base + 16384 + (random() % 64) * 4;

    struct { uint64_t address; uint32_t length; uint16_t flags, next; } *d =
        (void *)desc;
    for (unsigned i = 0; i < size; i++) {
        d[i].address = strange_address();
        d[i].length = random() % 3 ? (uint32_t)(random() % 5000)
                                   : strange_number();
        d[i].flags = (uint16_t)(random() % 8 ? random() % 4 : random());
        d[i].next = (uint16_t)(random() % 8 ? random() % size : random());
    }
    /* Often make the start of a request correct, to get deeper. */
    uint8_t *header = base + 32768;
    v->make_header(header);
    if (size >= 4 && random() % 3) {
        for (unsigned i = 0; i < 3; i++) {
            d[i].next = (uint16_t)(i + 1);
            d[i].flags = 1;
        }
        d[0].address = (uintptr_t)header;
        d[0].length = random() % 4 ? 16 : (uint32_t)(random() % 100);
        d[1].address = (uintptr_t)base + 65536 + random() % 4096;
        d[1].length = (uint32_t)(random() % 9) * 512;
        d[1].flags = (uint16_t)(random() % 2 ? 3 : 1);
        if (v->queues > 1 && random() % 2)     /* a buffer to receive in */
            d[0].flags = d[1].flags = 3;
        d[2].address = random() % 4 ? (uintptr_t)base + 40000
                                    : strange_address();
        d[2].length = random() % 4 ? 1 : strange_number();
        d[2].flags = 2;
    }
    uint16_t *a = (uint16_t *)avail;
    for (unsigned i = 0; i < size; i++)
        a[2 + i] = (uint16_t)(random() % 4 ? random() % (size < 4 ? size : 4)
                                           : random());
    a[0] = (uint16_t)(random() % 2);
    a[1] = (uint16_t)(random() % 4 ? random() % (size + 1) : random());

    if (random() % 8 == 0)
        desc = strange_address();
    if (random() % 8 == 0)
        avail = strange_address();
    if (random() % 8 == 0)
        used = strange_address();
    unsigned queue = (unsigned)(random() % v->queues);
    virtio_use_events = random() % 2;
    v->start();                            /* a clean start, then ours */
    *virtio_reg(v->base, 0x030) = queue;
    *virtio_reg(v->base, 0x044) = 0;
    *virtio_reg(v->base, 0x038) = random() % 8 ? size : strange_number();
    *virtio_reg(v->base, 0x080) = (uint32_t)desc;
    *virtio_reg(v->base, 0x084) = (uint32_t)(desc >> 32);
    *virtio_reg(v->base, 0x090) = (uint32_t)avail;
    *virtio_reg(v->base, 0x094) = (uint32_t)(avail >> 32);
    *virtio_reg(v->base, 0x0A0) = (uint32_t)used;
    *virtio_reg(v->base, 0x0A4) = (uint32_t)(used >> 32);
    *virtio_reg(v->base, 0x044) = 1;
    *virtio_reg(v->base, 0x050) = queue;

    /* Change things while the device is reading them. */
    for (unsigned i = 0; i < 200; i++) {
        unsigned n = (unsigned)(random() % size);
        ((volatile uint32_t *)&d[n].length)[0] = strange_number();
        ((volatile uint64_t *)&d[n].address)[0] = strange_address();
        if (i % 50 == 0) {
            a[1]++;
            *virtio_reg(v->base, 0x050) = queue;
        }
    }
}

static void abuse(const struct victim *v, uint64_t seed, uint64_t rounds)
{
    random_seed(seed);
    for (uint64_t round = 1; round <= rounds; round++) {
        if (random() % 2)
            abuse_registers(v);
        abuse_queue(v);
        if (random() % 2)
            abuse_registers(v);

        /* Now behave: the device must work as if nothing had happened. */
        virtio_use_events = random() % 2;
        if (!v->start() || !v->works(round, seed)) {
            print("ring_abuse: the device is broken after round %lu\n", round);
            finish(RESULT_FAIL);
        }
    }
    print("ring_abuse: survived %lu rounds with seed %lu\n", rounds, seed);
}

/* ---- The disk ------------------------------------------------------------ */

static void make_disk_header(uint8_t *place)
{
    struct { uint32_t type, reserved; uint64_t sector; } header = {
        .type = random() % 4 ? (uint32_t)(random() % 10) : strange_number(),
        .sector = random() % 4 ? random() % disk_sectors() : random(),
    };
    memcpy(place, &header, sizeof header);
}

static bool disk_works(uint64_t round, uint64_t seed)
{
    static uint64_t data[512], copy[512];
    for (uint64_t i = 0; i < 512; i++)
        data[i] = pattern(round, seed, i);
    memset(copy, 0, sizeof copy);
    return disk_do(DISK_WRITE, 8, data, sizeof data, 1) == 0 &&
           disk_do(DISK_READ, 8, copy, sizeof copy, 1) == 0 &&
           memcmp(data, copy, sizeof data) == 0;
}

/* ring_abuse [SEED] [ROUNDS] */
void disk_abuse(uint64_t seed, uint64_t rounds)
{
    if (disk_sectors() < 64 || disk_read_only())
        panic("this program needs a larger disk that it can write to");
    const struct victim disk = { disk_registers(), 1, disk_start,
                                 make_disk_header, disk_works };
    abuse(&disk, seed, rounds);
}

/* ---- The network card ---------------------------------------------------- */

/* A packet from our own address, but with strange wishes about splitting it
 * and about checksums. The host's kernel has to check those. */
static void make_net_header(uint8_t *place)
{
    static const uint8_t kinds[] = { 0, 1, 3, 4, 5, 0x81 };
    memset(place, 0, 128);
    place[0] = (uint8_t)(random() % 4);                      /* flags */
    place[1] = kinds[random() % sizeof kinds];
    for (unsigned i = 2; i < 12; i++)
        place[i] = (uint8_t)(random() % 3 ? random() % 64 : random());
    memset(place + 12, 0xFF, 6);                             /* to all  */
    memcpy(place + 18, net_mac(), 6);
    place[24] = 0x08;                                        /* IPv4    */
    place[26] = 0x45;
    for (unsigned i = 27; i < 128; i++)
        place[i] = (uint8_t)random();
}

static bool net_works(uint64_t round, uint64_t seed)
{
    (void)seed;
    for (unsigned i = 0; i < 5; i++)       /* a packet may get lost */
        if (net_ping(100, (uint16_t)round))
            return true;
    return false;
}

/* net_abuse [SEED] [ROUNDS] [HOST_NUMBER] */
void net_abuse(uint64_t seed, uint64_t rounds)
{
    const struct victim net = { net_registers(), 2, net_start,
                                make_net_header, net_works };
    abuse(&net, seed, rounds);
}
