/* Programs that check the virtual disk. They overwrite its content. */
#include "kernel.h"

#define SECTOR        512u
#define BLOCK         4096u
#define BLOCK_SECTORS (BLOCK / SECTOR)
#define MOST_BLOCKS   16u                  /* in one request: 64 KB */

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
    random_seed(seed);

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
