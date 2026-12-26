/* Checks, one feature at a time, that the hypervisor behaves like a PC. */
#include "kernel.h"

static unsigned passed, failed;

static void check(const char *name, bool ok)
{
    print("  [%s] %s\n", ok ? " ok " : "FAIL", name);
    if (ok)
        passed++;
    else
        failed++;
}

/*
 * Run one instruction that should cause the given exception, then continue
 * after it. True if exactly that exception happened. Details are in
 * expected_fault. The instruction may use RAX, RCX and RDX.
 */
#define CAUSES(number, instruction, ...) ({                                  \
    expected_fault.vector = (number);                                        \
    expected_fault.caught = false;                                           \
    expected_fault.armed  = true;                                            \
    __asm__ volatile("leaq 1f(%%rip), %%rax\n\t"                             \
                     "movq %%rax, %[resume]\n\t"                             \
                     instruction "\n"                                        \
                     "1:"                                                    \
                     : [resume] "=m"(expected_fault.resume_at)               \
                     : __VA_ARGS__                                           \
                     : "rax", "rcx", "rdx", "memory", "cc");                 \
    expected_fault.armed = false;                                            \
    expected_fault.caught; })

static const uint64_t read_only_value = 0x1122334455667788ull;
static uint8_t data_not_code[16] = { 0xC3 };     /* a "ret" instruction */
static uint64_t must_start_as_zero[64];
static uint64_t must_keep_value = 0xCAFEF00Dull;

static void test_startup(void)
{
    bool zero = true;
    for (unsigned i = 0; i < 64; i++)
        zero = zero && ((volatile uint64_t *)must_start_as_zero)[i] == 0;
    check("the CPU is in 64-bit mode", read_msr(MSR_EFER) & (1u << 10));
    check("data was loaded and cleared correctly",
          zero && *(volatile uint64_t *)&must_keep_value == 0xCAFEF00Dull);
}

static void test_exceptions(void)
{
    uint64_t before = breakpoints;
    __asm__ volatile("int3; int3; int3");
    check("breakpoints return to the program", breakpoints == before + 3);

    check("divide by zero is caught",
          CAUSES(0, "xorl %%edx, %%edx; movl $1, %%eax; xorl %%ecx, %%ecx; "
                    "divl %%ecx", "i"(0)));
    check("an invalid instruction is caught", CAUSES(6, "ud2", "i"(0)));
    check("an impossible address is caught",
          CAUSES(13, "movb (%[a]), %%al", [a] "r"(1ull << 63)));
}

static void test_protection(void)
{
    check("reading address 8 causes a page fault",
          CAUSES(14, "movb (%[a]), %%al", [a] "r"(8ull)) &&
          expected_fault.address == 8 && expected_fault.error == 0);
    check("read-only data cannot be changed",
          CAUSES(14, "movq $0, (%[a])", [a] "r"(&read_only_value)) &&
          expected_fault.address == (uintptr_t)&read_only_value &&
          expected_fault.error == 3 &&
          *(const volatile uint64_t *)&read_only_value ==
              0x1122334455667788ull);
    check("data cannot be run as code",
          CAUSES(14, "jmp *%[a]", [a] "r"(data_not_code)) &&
          expected_fault.address == (uintptr_t)data_not_code &&
          expected_fault.error == 0x11);
}

static void test_memory(void)
{
    uint64_t free_before = memory_free_pages();
    uint64_t *a = page_alloc(), *b = page_alloc();
    if (!a || !b) {
        check("pages can be allocated", false);
        return;
    }
    bool ok = a != b && (uintptr_t)a % PAGE_SIZE == 0 &&
              (uintptr_t)b % PAGE_SIZE == 0;
    memset(a, 0xAA, PAGE_SIZE);
    for (unsigned i = 0; i < 512; i++)
        ok = ok && b[i] == 0;
    page_free(a);
    uint64_t *again = page_alloc();
    ok = ok && again == a && again[0] == 0 && again[511] == 0;
    page_free(again);
    page_free(b);
    check("pages are separate, cleared and reusable",
          ok && memory_free_pages() == free_before);

    /* Two different virtual addresses for one physical page. */
    uint64_t *page = page_alloc();
    volatile uint64_t *first  = (volatile uint64_t *)TEST_WINDOW;
    volatile uint64_t *second = (volatile uint64_t *)(TEST_WINDOW + 5 * PAGE_SIZE);
    page_map((uintptr_t)first,  (uintptr_t)page, PAGE_WRITE | PAGE_NO_EXEC);
    page_map((uintptr_t)second, (uintptr_t)page, PAGE_NO_EXEC);
    first[7] = 0x1234;
    check("one page can appear at two addresses",
          second[7] == 0x1234 && ((volatile uint64_t *)page)[7] == 0x1234);
    page_unmap((uintptr_t)first);
    page_unmap((uintptr_t)second);
    check("an unmapped page can no longer be used",
          CAUSES(14, "movb (%[a]), %%al", [a] "r"(first)) &&
          expected_fault.address == TEST_WINDOW);
    page_free(page);

    /* The last bytes of RAM must work too. */
    volatile uint64_t *last = (volatile uint64_t *)(memory_size() - 8);
    *last = 0x5A5A5A5A5A5A5A5Aull;
    check("all of the memory is there", *last == 0x5A5A5A5A5A5A5A5Aull);
}

/*
 * Heavy use of registers: any register an interrupt damages changes this.
 * The barriers stop the compiler from moving the work out of the section
 * that is being timed.
 */
static __attribute__((noinline)) uint64_t mix(uint64_t rounds)
{
    __asm__ volatile("" : "+r"(rounds) : : "memory");
    uint64_t a = 1, b = 2, c = 3, d = 4, e = 5, f = 6, g = 7, h = 8;
    while (rounds--) {
        a += b ^ (h << 7);  b ^= c + (a >> 9);
        c += d ^ (b << 11); d ^= e + (c >> 5);
        e += f ^ (d << 3);  f ^= g + (e >> 13);
        g += h ^ (f << 17); h ^= a + (g >> 21);
    }
    a ^= b ^ c ^ d ^ e ^ f ^ g ^ h;
    __asm__ volatile("" : "+r"(a) : : "memory");
    return a;
}

static void test_timer(void)
{
    /* Start exactly on a tick, then measure 20 ticks with the host clock. */
    sleep_ticks(1);
    int64_t start = hypercall(HC_TIME_NS, 0, 0, 0);
    sleep_ticks(20);
    int64_t ms = (hypercall(HC_TIME_NS, 0, 0, 0) - start) / 1000000;
    bool ok = ms >= 150 && ms <= 600;
    check("the timer runs at the right speed", ok);
    if (!ok)
        print("         20 ticks took %ld ms instead of 200 ms\n", ms);

    /* Compare a calculation without interrupts to one with several. */
    interrupts_off();
    uint64_t rounds = 1000, expected;
    for (;;) {
        start = hypercall(HC_TIME_NS, 0, 0, 0);
        expected = mix(rounds);
        if (hypercall(HC_TIME_NS, 0, 0, 0) - start > 50000000)
            break;                               /* longer than 5 ticks */
        rounds *= 2;
    }
    uint64_t ticks = timer_ticks;
    start = hypercall(HC_TIME_NS, 0, 0, 0);
    while (hypercall(HC_TIME_NS, 0, 0, 0) - start < 50000000)
        ;
    check("no interrupts arrive while they are off", timer_ticks == ticks);
    interrupts_on();
    uint64_t result = mix(rounds);
    check("interrupts do not disturb the program",
          result == expected && timer_ticks > ticks);
}

static void test_hypercalls(void)
{
    static const char text[] = "  (printed through a hypercall)\n";

    check("the hypervisor answers hypercalls",
          hypercall(HC_VERSION, 0, 0, 0) == HC_INTERFACE);
    check("text can be sent in one call",
          hypercall(HC_PRINT, (uintptr_t)text, sizeof text - 1, 0) ==
              (int64_t)sizeof text - 1);
    check("bad addresses are refused",
          hypercall(HC_PRINT, memory_size() - 4, 8, 0) == HC_ERR_BAD_ADDRESS &&
          hypercall(HC_PRINT, ~0ull, 8, 0) == HC_ERR_BAD_ADDRESS &&
          hypercall(HC_PRINT, 0x1000, ~0ull, 0) == HC_ERR_BAD_ARGUMENT);
    check("unknown hypercalls are refused",
          hypercall(999, 0, 0, 0) == HC_ERR_UNKNOWN);
}

_Noreturn void selftest(void)
{
    print("selftest:\n");
    test_startup();
    test_exceptions();
    test_protection();
    test_memory();
    test_timer();
    test_hypercalls();
    print("selftest: %u passed, %u failed\n", passed, failed);
    finish(failed == 0 ? RESULT_PASS : RESULT_FAIL);
}
