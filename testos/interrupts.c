/* Exceptions (caused by our own code) and interrupts (from the timer). */
#include "kernel.h"

#define SEL_CODE        0x08
#define SEL_TSS         0x18

#define VECTOR_BREAKPOINT    3
#define VECTOR_DOUBLE_FAULT  8
#define VECTOR_PAGE_FAULT   14
#define VECTOR_TIMER        32      /* first interrupt line */
#define VECTOR_SPURIOUS_1   39
#define VECTOR_SPURIOUS_2   47

#define PIC1_COMMAND    0x20
#define PIC1_DATA       0x21
#define PIC2_COMMAND    0xA0
#define PIC2_DATA       0xA1
#define PIC_DONE        0x20

#define PIT_CHANNEL_0   0x40
#define PIT_COMMAND     0x43
#define PIT_FREQUENCY   1193182u

struct table_pointer {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

struct idt_entry {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t  stack;                 /* 0: keep the current stack */
    uint8_t  type;
    uint16_t offset_middle;
    uint32_t offset_high;
    uint32_t reserved;
};

struct tss {
    uint32_t reserved0;
    uint64_t rsp[3];
    uint64_t reserved1;
    uint64_t ist[7];                /* emergency stacks */
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t io_map;
} __attribute__((packed));

_Static_assert(sizeof(struct idt_entry) == 16, "set by the CPU");
_Static_assert(sizeof(struct tss) == 104, "set by the CPU");

extern const uint8_t interrupt_stubs[];         /* boot.S, 16 bytes each */
void load_gdt(const struct table_pointer *gdt); /* boot.S */
void interrupt_dispatch(struct interrupt_frame *frame);

volatile struct expected_fault expected_fault;
volatile uint64_t timer_ticks;
volatile uint64_t breakpoints;

static void (*line_handlers[16])(void);          /* of the devices */
static struct idt_entry idt[256];
static struct tss tss;
static uint8_t emergency_stack[8192] __attribute__((aligned(16)));

static uint64_t gdt[5] = {
    0,
    0x00AF9B000000FFFFull,          /* 0x08: 64-bit code */
    0x00CF93000000FFFFull,          /* 0x10: data        */
    0, 0,                           /* 0x18: TSS, 16 bytes, filled in below */
};

static const char *const exception_names[32] = {
    [0]  = "divide by zero",          [1]  = "debug",
    [2]  = "non-maskable interrupt",  [3]  = "breakpoint",
    [4]  = "overflow",                [5]  = "bound range",
    [6]  = "invalid instruction",     [7]  = "no floating point",
    [8]  = "double fault",            [10] = "invalid TSS",
    [11] = "segment not present",     [12] = "stack segment fault",
    [13] = "general protection fault",[14] = "page fault",
    [16] = "floating point error",    [17] = "alignment check",
    [18] = "machine check",           [19] = "SIMD error",
};

/* ---- Handling ------------------------------------------------------------ */

static uint64_t fault_address(void)
{
    uint64_t value;
    __asm__ volatile("movq %%cr2, %0" : "=r"(value));
    return value;
}

static _Noreturn void report_crash(const struct interrupt_frame *f)
{
    const char *name = f->vector < 32 ? exception_names[f->vector] : NULL;

    print("\n*** CRASH: %s (vector %lu, error 0x%lx)\n",
          name ? name : "unexpected interrupt", f->vector, f->error);
    if (f->vector == VECTOR_PAGE_FAULT)
        print("    cannot %s address 0x%lx\n",
              f->error & 16 ? "execute" : f->error & 2 ? "write to" : "read",
              fault_address());
    print("    rip %016lx  rflags %016lx\n", f->rip, f->rflags);
    print("    rsp %016lx  rbp    %016lx\n", f->rsp, f->rbp);
    print("    rax %016lx  rbx    %016lx\n", f->rax, f->rbx);
    print("    rcx %016lx  rdx    %016lx\n", f->rcx, f->rdx);
    print("    rsi %016lx  rdi    %016lx\n", f->rsi, f->rdi);
    finish(RESULT_CRASH);
}

/* Called by boot.S for every exception and interrupt. */
void interrupt_dispatch(struct interrupt_frame *f)
{
    if (f->vector == VECTOR_TIMER) {
        timer_ticks++;
        outb(PIC1_COMMAND, PIC_DONE);
        return;
    }
    if (f->vector > VECTOR_TIMER && f->vector < VECTOR_TIMER + 16 &&
        line_handlers[f->vector - VECTOR_TIMER]) {
        line_handlers[f->vector - VECTOR_TIMER]();
        if (f->vector >= VECTOR_TIMER + 8)
            outb(PIC2_COMMAND, PIC_DONE);
        outb(PIC1_COMMAND, PIC_DONE);
        return;
    }
    /* The interrupt chip may report a line that went quiet again. */
    if (f->vector == VECTOR_SPURIOUS_1)
        return;
    if (f->vector == VECTOR_SPURIOUS_2) {
        outb(PIC1_COMMAND, PIC_DONE);
        return;
    }
    if (f->vector == VECTOR_BREAKPOINT) {
        breakpoints++;
        return;
    }
    if (expected_fault.armed && f->vector == expected_fault.vector) {
        expected_fault.armed   = false;
        expected_fault.caught  = true;
        expected_fault.error   = f->error;
        expected_fault.address =
            f->vector == VECTOR_PAGE_FAULT ? fault_address() : 0;
        f->rip = expected_fault.resume_at;
        return;
    }
    report_crash(f);
}

/* ---- Setup --------------------------------------------------------------- */

static void setup_gdt(void)
{
    /* A double fault often means the stack is unusable, so that exception
     * gets a stack of its own. */
    tss.ist[0] = (uintptr_t)emergency_stack + sizeof emergency_stack;
    tss.io_map = sizeof tss;

    uint64_t base = (uintptr_t)&tss;
    gdt[3] = (sizeof tss - 1) | ((base & 0xFFFFFF) << 16) |
             (0x89ull << 40) | (((base >> 24) & 0xFF) << 56);
    gdt[4] = base >> 32;

    const struct table_pointer pointer = { sizeof gdt - 1, (uintptr_t)gdt };
    load_gdt(&pointer);
    __asm__ volatile("ltr %w0" : : "r"(SEL_TSS));
}

static void setup_idt(void)
{
    for (unsigned i = 0; i < 256; i++) {
        uint64_t address = (uintptr_t)interrupt_stubs + i * 16;
        idt[i] = (struct idt_entry){
            .offset_low    = (uint16_t)address,
            .offset_middle = (uint16_t)(address >> 16),
            .offset_high   = (uint32_t)(address >> 32),
            .selector      = SEL_CODE,
            .stack         = i == VECTOR_DOUBLE_FAULT ? 1 : 0,
            .type          = 0x8E,           /* present, interrupts off */
        };
    }
    const struct table_pointer pointer = { sizeof idt - 1, (uintptr_t)idt };
    __asm__ volatile("lidt %0" : : "m"(pointer));
}

void interrupts_init(void)
{
    setup_gdt();
    setup_idt();
}

void timer_init(void)
{
    /* Move the 16 interrupt lines to vectors 32-47. Their default place
     * collides with the CPU's exceptions. */
    outb(PIC1_COMMAND, 0x11);
    outb(PIC2_COMMAND, 0x11);
    outb(PIC1_DATA, VECTOR_TIMER);
    outb(PIC2_DATA, VECTOR_TIMER + 8);
    outb(PIC1_DATA, 4);                      /* chip 2 is on line 2 */
    outb(PIC2_DATA, 2);
    outb(PIC1_DATA, 1);
    outb(PIC2_DATA, 1);
    outb(PIC1_DATA, 0xFE);                   /* allow only the timer */
    outb(PIC2_DATA, 0xFF);

    const uint32_t divisor = (PIT_FREQUENCY + TIMER_HZ / 2) / TIMER_HZ;
    outb(PIT_COMMAND, 0x34);                 /* channel 0, repeat forever */
    outb(PIT_CHANNEL_0, (uint8_t)divisor);
    outb(PIT_CHANNEL_0, (uint8_t)(divisor >> 8));
}

/* Let a device interrupt us through one of the 16 lines. */
void interrupt_allow(unsigned line, void (*handler)(void))
{
    line_handlers[line] = handler;
    if (line >= 8) {
        outb(PIC2_DATA, inb(PIC2_DATA) & (uint8_t)~(1u << (line - 8)));
        line = 2;                            /* chip 2 reports through it */
    }
    outb(PIC1_DATA, inb(PIC1_DATA) & (uint8_t)~(1u << line));
}

void sleep_ticks(uint64_t ticks)
{
    uint64_t start = timer_ticks;
    while (timer_ticks - start < ticks)
        wait_for_interrupt();
}
