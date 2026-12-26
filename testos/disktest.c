/* Programs that check the virtual disk. They overwrite its content. */
#include "kernel.h"

#define SECTOR        512u
#define BLOCK         4096u
#define BLOCK_SECTORS (BLOCK / SECTOR)
#define MOST_BLOCKS   16u                  /* in one request: 64 KB */

static uint64_t random_state = 1;

static uint64_t random(void)
{
    random_state ^= random_state << 13;
    random_state ^= random_state >> 7;
    random_state ^= random_state << 17;
    return random_state;
}

static void need_writable_disk(uint64_t sectors)
{
    if (disk_sectors() < sectors)
        panic("this program needs a larger disk");
    if (disk_read_only())
        panic("this program needs a disk it can write to");
}

static void fill(uint64_t *data, uint64_t block, uint64_t version)
{
    for (uint64_t i = 0; i < BLOCK / 8; i++)
        data[i] = pattern(block, version, i);
}

static bool is_filled(const uint64_t *data, uint64_t block, uint64_t version)
{
    for (uint64_t i = 0; i < BLOCK / 8; i++)
        if (data[i] != pattern(block, version, i))
            return false;
    return true;
}

/* ---- io_basic: every kind of request ------------------------------------- */

static unsigned failed;

static void check(const char *name, bool ok)
{
    print("  [%s] %s\n", ok ? " ok " : "FAIL", name);
    if (!ok)
        failed++;
}

void io_basic(void)
{
    uint8_t *area = pages_alloc_contiguous(8);
    if (!area)
        panic("not enough memory");
    uint64_t *a = (uint64_t *)area, *b = (uint64_t *)(area + 4 * PAGE_SIZE);
    uint64_t last = disk_sectors() - 1;

    print("io_basic: %lu sectors%s\n", disk_sectors(),
          disk_read_only() ? ", read-only" : "");
    if (disk_read_only()) {
        check("reading works", disk_do(DISK_READ, 0, a, SECTOR, 1) == 0);
        check("writing is refused",
              disk_do(DISK_WRITE, 0, a, SECTOR, 1) == DISK_ERROR);
        finish(failed ? RESULT_FAIL : RESULT_PASS);
    }

    fill(a, 7, 1);
    memset(b, 0, BLOCK);
    check("4 KB is written and read back",
          disk_do(DISK_WRITE, 8, a, BLOCK, 1) == 0 &&
          disk_do(DISK_READ, 8, b, BLOCK, 1) == 0 && memcmp(a, b, BLOCK) == 0);
    memset(b, 0, BLOCK);
    check("requests can be split into odd pieces",
          disk_do(DISK_WRITE, 16, a, BLOCK, 6) == 0 &&
          disk_do(DISK_READ, 16, b, BLOCK, 5) == 0 && memcmp(a, b, BLOCK) == 0);

    uint8_t *odd = area + 6 * PAGE_SIZE + 3;
    memcpy(odd, a, BLOCK);
    memset(b, 0, BLOCK);
    check("memory at odd addresses works",
          disk_do(DISK_WRITE, 24, odd, BLOCK, 1) == 0 &&
          disk_do(DISK_READ, 24, b, BLOCK, 1) == 0 && memcmp(a, b, BLOCK) == 0);

    memset(b, 0, BLOCK);
    fill(a, 8, 1);
    check("the last sector works",
          disk_do(DISK_WRITE, last, a, SECTOR, 1) == 0 &&
          disk_do(DISK_READ, last, b, SECTOR, 1) == 0 &&
          memcmp(a, b, SECTOR) == 0 && b[SECTOR / 8] == 0);
    check("saving works", disk_do(DISK_FLUSH, 0, NULL, 0, 1) == 0);
    memset(b, 0, BLOCK);
    check("the disk has a name",
          disk_do(DISK_ID, 0, b, 20, 1) == 0 &&
          text_equal((const char *)b, "vmm-disk"));

    check("requests past the end are refused",
          disk_do(DISK_READ, last + 1, b, SECTOR, 1) == DISK_ERROR &&
          disk_do(DISK_READ, last, b, 2 * SECTOR, 1) == DISK_ERROR &&
          disk_do(DISK_WRITE, ~0ull, b, SECTOR, 1) == DISK_ERROR &&
          disk_do(DISK_WRITE, 1ull << 55, b, SECTOR, 1) == DISK_ERROR);
    check("half a sector is refused",
          disk_do(DISK_READ, 0, b, 100, 1) == DISK_ERROR);
    check("unknown requests are refused",
          disk_do(77, 0, NULL, 0, 1) == DISK_UNSUPPORTED);
    check("the disk interrupts us", disk_interrupts > 0);

    /* Requests are running while the device is reset. */
    for (unsigned i = 0; i < DISK_SLOTS; i++)
        disk_begin(i, DISK_READ, i * 8, area, SECTOR, 1);
    check("a reset works at any time", disk_start() &&
          disk_do(DISK_READ, 8, b, BLOCK, 1) == 0 && is_filled(b, 7, 1));
    finish(failed ? RESULT_FAIL : RESULT_PASS);
}

/* ---- io_verify [MB] [TOTAL_MB] [SEED]: correct data under heavy load ------ */

void io_verify(uint64_t area_mb, uint64_t total_mb, uint64_t seed)
{
    uint64_t blocks = area_mb * 256;
    need_writable_disk(blocks * BLOCK_SECTORS);
    random_state = seed * 2 + 1;

    uint32_t *version = pages_alloc_contiguous(blocks * 4 / PAGE_SIZE + 1);
    uint8_t *busy = pages_alloc_contiguous(blocks / PAGE_SIZE + 1);
    uint8_t *memory = pages_alloc_contiguous(DISK_SLOTS * (MOST_BLOCKS + 1));
    if (!version || !busy || !memory || blocks < 1024)
        panic("io_verify: not enough memory, or an area below 4 MB");
    memset(version, 0, blocks * 4);
    memset(busy, 0, blocks);

    struct {
        uint64_t first;
        uint32_t count, type;
        uint8_t *data;
    } job[DISK_SLOTS];
    unsigned running = 0, free_slots = (1u << DISK_SLOTS) - 1;
    uint64_t filled = 0, done = 0, wanted = total_mb * 256;
    uint64_t wrong = 0, errors = 0, flushes = 0;

    while (done < wanted || running > 0) {
        if (free_slots && done + running < wanted) {
            unsigned s = (unsigned)__builtin_ctz(free_slots);
            uint32_t count = (uint32_t)(random() % MOST_BLOCKS) + 1;
            uint64_t first;
            uint32_t type;

            if (filled < blocks) {               /* first write it all once */
                first = filled;
                if (count > blocks - filled)
                    count = (uint32_t)(blocks - filled);
                filled += count;
                type = DISK_WRITE;
            } else {
                first = random() % (blocks - count + 1);
                type = random() % 2 ? DISK_WRITE : DISK_READ;
                if (random() % 64 == 0)
                    type = DISK_FLUSH;
            }
            bool clash = false;
            for (uint32_t i = 0; i < count && type != DISK_FLUSH; i++)
                clash = clash || busy[first + i];
            if (!clash) {
                /* Sometimes the memory does not start on a page. */
                uint8_t *data = memory + s * (MOST_BLOCKS + 1) * PAGE_SIZE +
                                (random() % 4 ? 0 : (random() % 8) * 512 +
                                 (random() % 2 ? 0 : 8));
                job[s].first = first;
                job[s].count = type == DISK_FLUSH ? 0 : count;
                job[s].type = type;
                job[s].data = data;
                for (uint32_t i = 0; i < job[s].count; i++) {
                    busy[first + i] = 1;
                    if (type == DISK_WRITE)
                        fill((uint64_t *)(data + i * BLOCK), first + i,
                             ++version[first + i]);
                }
                if (type == DISK_READ)
                    memset(data, 0, count * BLOCK);
                disk_begin(s, type, first * BLOCK_SECTORS, data,
                           job[s].count * BLOCK, 1 + random() % 6);
                free_slots &= ~(1u << s);
                running++;
                continue;
            }
        }
        if (running == 0)
            continue;
        uint8_t status;
        unsigned s = (unsigned)disk_wait(&status);
        free_slots |= 1u << s;
        running--;
        if (status != 0)
            errors++;
        if (job[s].type == DISK_FLUSH)
            flushes++;
        for (uint32_t i = 0; i < job[s].count; i++) {
            uint64_t block = job[s].first + i;
            busy[block] = 0;
            if (job[s].type == DISK_READ &&
                !is_filled((uint64_t *)(job[s].data + i * BLOCK), block,
                           version[block]))
                wrong++;
        }
        done += job[s].count;
    }

    /* Read everything once more. */
    for (uint64_t b = 0; b < blocks; b++) {
        if (version[b] == 0)
            continue;
        if (disk_do(DISK_READ, b * BLOCK_SECTORS, memory, BLOCK, 1) != 0)
            errors++;
        else if (!is_filled((uint64_t *)memory, b, version[b]))
            wrong++;
    }
    print("io_verify: %lu MB, %lu flushes, %lu errors, %lu wrong blocks\n",
          done / 256, flushes, errors, wrong);
    finish(wrong || errors ? RESULT_FAIL : RESULT_PASS);
}

/* ---- io_log and io_replay: nothing that was saved may be lost ------------- */

/* Write numbered blocks. Report a number only after the disk said that it is
 * saved. The hypervisor gets killed while this runs. */
void io_log(uint64_t run)
{
    need_writable_disk(BLOCK_SECTORS * 64);
    uint64_t blocks = disk_sectors() / BLOCK_SECTORS;
    uint64_t *data = page_alloc();
    for (uint64_t i = 1; i < blocks; i++) {
        fill(data, i, run);
        if (disk_do(DISK_WRITE, i * BLOCK_SECTORS, data, BLOCK, 1) != 0 ||
            disk_do(DISK_FLUSH, 0, NULL, 0, 1) != 0)
            panic("io_log: the disk reported an error");
        print("saved %lu\n", i);
    }
}

void io_replay(uint64_t run, uint64_t count)
{
    uint64_t *data = page_alloc();
    uint64_t lost = 0;
    for (uint64_t i = 1; i <= count; i++)
        if (disk_do(DISK_READ, i * BLOCK_SECTORS, data, BLOCK, 1) != 0 ||
            !is_filled(data, i, run))
            lost++;
    print("io_replay: %lu blocks, %lu lost\n", count, lost);
    finish(lost ? RESULT_FAIL : RESULT_PASS);
}

/* ---- io_speed [SECONDS]: random 4 KB requests ----------------------------- */

void io_speed(uint64_t seconds)
{
    uint64_t blocks = disk_sectors() / BLOCK_SECTORS;
    uint8_t *memory = pages_alloc_contiguous(DISK_SLOTS);
    if (!memory || blocks == 0)
        panic("io_speed: not enough memory or disk");
    static const struct { const char *name; uint32_t type; } kinds[] = {
        { "reads", DISK_READ }, { "writes", DISK_WRITE },
    };
    for (unsigned k = 0; k < (disk_read_only() ? 1 : 2); k++) {
        uint64_t count = 0, errors = 0;
        int64_t start = hypercall(HC_TIME_NS, 0, 0, 0), now = start;
        for (unsigned s = 0; s < DISK_SLOTS; s++)
            disk_begin(s, kinds[k].type, random() % blocks * BLOCK_SECTORS,
                       memory + s * PAGE_SIZE, BLOCK, 1);
        unsigned running = DISK_SLOTS;
        uint64_t end = timer_ticks + seconds * TIMER_HZ;
        while (running > 0) {
            uint8_t status;
            unsigned s = (unsigned)disk_wait(&status);
            count++;
            errors += status != 0;
            if (timer_ticks < end)
                disk_begin(s, kinds[k].type, random() % blocks * BLOCK_SECTORS,
                           memory + s * PAGE_SIZE, BLOCK, 1);
            else
                running--;
        }
        now = hypercall(HC_TIME_NS, 0, 0, 0);
        print("io_speed: %lu random 4 KB %s per second, %lu errors\n",
              count * 1000000000 / (uint64_t)(now - start), kinds[k].name,
              errors);
    }
}

/* ---- ring_abuse [SEED] [ROUNDS]: a hostile driver ------------------------- */

/*
 * Break every rule of virtio at random. The hypervisor must survive, must not
 * touch anything outside guest memory, and must work again after a reset.
 *
 * The device may write wherever a request points, so valid-looking addresses
 * only point into the last 2 MB of RAM, which nothing else uses. Whatever
 * runs over its end leaves guest memory, and must be refused.
 */
#define PLAYGROUND HUGE_PAGE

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

static volatile uint32_t *disk_register(unsigned offset)
{
    return (volatile uint32_t *)(uintptr_t)(VIRTIO_ADDR + offset);
}

static void abuse_registers(void)
{
    static const uint16_t safe[] = {       /* all but the queue addresses */
        0x000, 0x004, 0x008, 0x00C, 0x010, 0x014, 0x020, 0x024, 0x030, 0x034,
        0x038, 0x044, 0x050, 0x060, 0x064, 0x070, 0x0AC, 0x0B0, 0x0FC, 0x100,
        0x104, 0x10C, 0x114, 0x1F0, 0x800, 0xFFC,
    };
    for (unsigned i = 0; i < 12; i++) {
        unsigned offset = safe[random() % (sizeof safe / sizeof safe[0])];
        uintptr_t address = VIRTIO_ADDR + offset;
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
static void abuse_queue(void)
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
    struct { uint32_t type, reserved; uint64_t sector; } *header =
        (void *)(base + 32768);
    header->type = random() % 4 ? (uint32_t)(random() % 10) : strange_number();
    header->sector = random() % 4 ? random() % disk_sectors() : random();
    if (size >= 4 && random() % 3) {
        for (unsigned i = 0; i < 3; i++) {
            d[i].next = (uint16_t)(i + 1);
            d[i].flags = 1;
        }
        d[0].address = (uintptr_t)header;
        d[0].length = 16;
        d[1].address = (uintptr_t)base + 65536 + random() % 4096;
        d[1].length = (uint32_t)(random() % 9) * 512;
        d[1].flags = (uint16_t)(random() % 2 ? 3 : 1);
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
    disk_start();                          /* a clean start, then ours */
    *disk_register(0x030) = 0;
    *disk_register(0x044) = 0;
    *disk_register(0x038) = random() % 8 ? size : strange_number();
    *disk_register(0x080) = (uint32_t)desc;
    *disk_register(0x084) = (uint32_t)(desc >> 32);
    *disk_register(0x090) = (uint32_t)avail;
    *disk_register(0x094) = (uint32_t)(avail >> 32);
    *disk_register(0x0A0) = (uint32_t)used;
    *disk_register(0x0A4) = (uint32_t)(used >> 32);
    *disk_register(0x044) = 1;
    *disk_register(0x050) = 0;

    /* Change things while the device is reading them. */
    for (unsigned i = 0; i < 200; i++) {
        unsigned n = (unsigned)(random() % size);
        ((volatile uint32_t *)&d[n].length)[0] = strange_number();
        ((volatile uint64_t *)&d[n].address)[0] = strange_address();
        if (i % 50 == 0) {
            a[1]++;
            *disk_register(0x050) = 0;
        }
    }
}

void ring_abuse(uint64_t seed, uint64_t rounds)
{
    need_writable_disk(64);
    random_state = seed * 0x9E3779B97F4A7C15ull | 1;
    uint64_t *data = page_alloc(), *copy = page_alloc();

    for (uint64_t round = 1; round <= rounds; round++) {
        if (random() % 2)
            abuse_registers();
        abuse_queue();
        if (random() % 2)
            abuse_registers();

        /* Now behave: the disk must work as if nothing had happened. */
        fill(data, round, seed);
        memset(copy, 0, BLOCK);
        if (!disk_start() ||
            disk_do(DISK_WRITE, 8, data, BLOCK, 1) != 0 ||
            disk_do(DISK_READ, 8, copy, BLOCK, 1) != 0 ||
            memcmp(data, copy, BLOCK) != 0) {
            print("ring_abuse: the disk is broken after round %lu\n", round);
            finish(RESULT_FAIL);
        }
    }
    print("ring_abuse: survived %lu rounds with seed %lu\n", rounds, seed);
}
