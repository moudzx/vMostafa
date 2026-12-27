/* Starts the test OS and runs the program named on the command line. */
#include "kernel.h"

#define MAX_ARGS 4

void kernel_main(const struct vmm_boot_info *info);

static uint64_t arg[MAX_ARGS];                   /* numbers after the name */
static unsigned arg_count;

static uint64_t arg_or(unsigned index, uint64_t fallback)
{
    return index < arg_count ? arg[index] : fallback;
}

/* ---- Programs ------------------------------------------------------------ */

/* counter [COUNT] [MILLISECONDS]: any gap in the output is a bug. */
static void counter(void)
{
    uint64_t count = arg_or(0, 0), pause = arg_or(1, 1000) * TIMER_HZ / 1000;
    for (uint64_t i = 1; count == 0 || i <= count; i++) {
        print("count %lu\n", i);
        sleep_ticks(pause ? pause : 1);
    }
}

/* cpu_burn [SECONDS]: keep the CPU completely busy. */
static void cpu_burn(void)
{
    uint64_t end = timer_ticks + arg_or(0, 5) * TIMER_HZ;
    uint64_t rounds = 0, value = 1;
    while (timer_ticks < end) {
        for (unsigned i = 0; i < 100000; i++)
            value = value * 6364136223846793005ull + 1442695040888963407ull;
        __asm__ volatile("" : : "r"(value));     /* keep the calculation */
        rounds++;
    }
    print("cpu_burn: %lu rounds\n", rounds);
}

/*
 * memcheck [MEGABYTES] [MB_PER_SECOND] [SECONDS]: keep changing memory at a
 * chosen rate, and check every page before changing it.
 */
static void memcheck(void)
{
    uint64_t pages = arg_or(0, 16) * 256;
    uint64_t rate = arg_or(1, 50) * 256;         /* pages per second */
    uint64_t seconds = arg_or(2, 5);
    uint64_t *version = pages_alloc_contiguous((pages * 8 + PAGE_SIZE - 1) /
                                               PAGE_SIZE);
    uint64_t *area = pages_alloc_contiguous(pages);
    if (!version || !area)
        panic("memcheck: not enough memory");

    for (uint64_t p = 0; p < pages; p++) {
        version[p] = 0;
        for (uint64_t i = 0; i < 512; i++)
            area[p * 512 + i] = pattern(p, 0, i);
    }

    uint64_t next = 0, checked = 0, wrong = 0, start = timer_ticks;
    for (uint64_t second = 1; seconds == 0 || second <= seconds; second++) {
        while (timer_ticks - start < second * TIMER_HZ) {
            if (checked >= rate * (timer_ticks - start + 1) / TIMER_HZ) {
                wait_for_interrupt();            /* ahead of the target */
                continue;
            }
            uint64_t *page = &area[next * 512];
            uint64_t old = version[next]++;
            bool good = true;
            for (uint64_t i = 0; i < 512; i++) {
                good = good && page[i] == pattern(next, old, i);
                page[i] = pattern(next, old + 1, i);
            }
            if (!good) {
                wrong++;
                print("memcheck: page %lu is WRONG\n", next);
            }
            checked++;
            next = (next + 1) % pages;
        }
        print("memcheck: %lu s, %lu MB checked, %lu wrong pages\n",
              second, checked / 256, wrong);
    }
    if (wrong || checked == 0)
        finish(RESULT_FAIL);
}

static void crash_opcode(void)
{
    __asm__ volatile("ud2");
}

static void crash_page(void)
{
    *(volatile uint64_t *)(TEST_WINDOW + 0x123000) = 1;
}

/* Read just after the end of RAM: the hypervisor must notice. */
static void crash_outside(void)
{
    page_map(TEST_WINDOW, memory_size(), PAGE_NO_EXEC);
    (void)*(volatile uint64_t *)TEST_WINDOW;
}

/* Use up the whole stack until the guard page is hit. */
static void crash_stack(void)
{
    __asm__ volatile("1: pushq $0; jmp 1b");
}

/* With no interrupt table, the CPU cannot report the exception at all. */
static void crash_triple(void)
{
    const struct { uint16_t limit; uint64_t base; }
        __attribute__((packed)) empty = { 0, 0 };
    __asm__ volatile("lidt %0; int3" : : "m"(empty));
}

/* The disk programs need a disk. */
static uint64_t devices;

static void need_disk(void)
{
    if (!disk_init(devices))
        panic("there is no working disk: start vmm-run with --disk");
}

static void run_io_basic(void)  { need_disk(); io_basic(); }
static void run_io_log(void)    { need_disk(); io_log(arg_or(0, 1)); }
static void run_io_speed(void)  { need_disk(); io_speed(arg_or(0, 3)); }
static void run_io_replay(void)
{
    need_disk();
    io_replay(arg_or(0, 1), arg_or(1, 1));
}
static void run_io_verify(void)
{
    virtio_use_events = arg_or(2, 1) % 2;  /* an even seed: without them */
    need_disk();
    io_verify(arg_or(0, 16), arg_or(1, 200), arg_or(2, 1));
}
static void run_ring_abuse(void)
{
    need_disk();
    disk_abuse(arg_or(0, 1), arg_or(1, 100));
}

static void need_net(uint64_t host_number)
{
    if (!net_init(devices, (uint8_t)host_number))
        panic("there is no working network card: start vmm-run with --net");
}

/* net_check [COUNT] [HOST_NUMBER]: we are 10.77.0.HOST_NUMBER. */
static void run_net_check(void)
{
    need_net(arg_or(1, 11));
    net_check(arg_or(0, 1000));
}
static void run_net_abuse(void)
{
    need_net(arg_or(2, 11));
    net_abuse(arg_or(0, 1), arg_or(1, 100));
}

static const struct { const char *name; void (*run)(void); } programs[] = {
    { "net_check",     run_net_check  },
    { "net_abuse",     run_net_abuse  },
    { "io_basic",      run_io_basic   },
    { "io_verify",     run_io_verify  },
    { "io_log",        run_io_log     },
    { "io_replay",     run_io_replay  },
    { "io_speed",      run_io_speed   },
    { "ring_abuse",    run_ring_abuse },
    { "counter",       counter       },
    { "cpu_burn",      cpu_burn      },
    { "memcheck",      memcheck      },
    { "crash_opcode",  crash_opcode  },
    { "crash_page",    crash_page    },
    { "crash_outside", crash_outside },
    { "crash_stack",   crash_stack   },
    { "crash_triple",  crash_triple  },
};

/* ---- Startup ------------------------------------------------------------- */

/* Split "name 12 34" into a name and its numbers. */
static const char *parse_command(const char *text)
{
    static char name[32];
    unsigned length = 0;

    while (*text == ' ')
        text++;
    while (*text && *text != ' ') {
        if (length == sizeof name - 1)
            panic("the program name is too long");
        name[length++] = *text++;
    }
    for (;;) {
        while (*text == ' ')
            text++;
        if (!*text)
            return name;
        if (arg_count == MAX_ARGS)
            panic("too many arguments");
        uint64_t value = 0;
        while (*text && *text != ' ') {
            if (*text < '0' || *text > '9' || value > 1000000000)
                panic("arguments must be whole numbers");
            value = value * 10 + (uint64_t)(*text++ - '0');
        }
        arg[arg_count++] = value;
    }
}

void kernel_main(const struct vmm_boot_info *info)
{
    interrupts_init();
    if (info->magic != VMM_BOOT_MAGIC)
        panic("the boot information is missing");
    const char *name = parse_command((const char *)info->cmdline);
    devices = info->devices;
    memory_init(info->ram_size);
    timer_init();
    interrupts_on();

    print("vmm test OS: %lu MB of memory, %lu pages free\n",
          memory_size() / (1024 * 1024), memory_free_pages());

    if (text_equal(name, "") || text_equal(name, "selftest"))
        selftest();
    for (unsigned i = 0; i < sizeof programs / sizeof programs[0]; i++) {
        if (text_equal(name, programs[i].name)) {
            programs[i].run();
            finish(RESULT_PASS);
        }
    }
    print("unknown program: %s\n", name);
    finish(RESULT_FAIL);
}
