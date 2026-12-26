/* Everything the parts of the test OS share. */
#ifndef KERNEL_H
#define KERNEL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "vmm_abi.h"

#define PAGE_SIZE   4096ull
#define HUGE_PAGE   (2ull * 1024 * 1024)
#define TIMER_HZ    100u

/* ---- CPU instructions that C cannot express ------------------------------ */

static inline void outb(uint16_t port, uint8_t value)
{
    __asm__ volatile("outb %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t value;
    __asm__ volatile("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static inline void outl(uint16_t port, uint32_t value)
{
    __asm__ volatile("outl %0, %1" : : "a"(value), "Nd"(port) : "memory");
}

static inline void interrupts_on(void)  { __asm__ volatile("sti" : : : "memory"); }
static inline void interrupts_off(void) { __asm__ volatile("cli" : : : "memory"); }

/* Sleep until the next interrupt. */
static inline void wait_for_interrupt(void)
{
    __asm__ volatile("hlt" : : : "memory");
}

static inline uint64_t read_msr(uint32_t number)
{
    uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(number));
    return ((uint64_t)high << 32) | low;
}

static inline void write_msr(uint32_t number, uint64_t value)
{
    __asm__ volatile("wrmsr" : : "c"(number), "a"((uint32_t)value),
                                 "d"((uint32_t)(value >> 32)));
}

#define MSR_EFER 0xC0000080u

/* ---- lib.c: text and memory helpers -------------------------------------- */

void *memset(void *target, int value, size_t size);
void *memcpy(void *target, const void *source, size_t size);
void *memmove(void *target, const void *source, size_t size);
int   memcmp(const void *a, const void *b, size_t size);
bool  text_equal(const char *a, const char *b);

/* Supports %s %c %d %u %x, with l for 64-bit and 0N for zero padding. */
void  print(const char *format, ...) __attribute__((format(printf, 1, 2)));

/* Tell the hypervisor how we ended. Never returns. */
_Noreturn void finish(uint8_t result);
_Noreturn void panic(const char *message);

/* Ask the hypervisor for something. See vmm_abi.h for the numbers. */
int64_t hypercall(uint64_t number, uint64_t a, uint64_t b, uint64_t c);

/* ---- interrupts.c: exceptions, interrupts and the timer ------------------ */

/* The registers of the interrupted code, in the order boot.S saves them. */
struct interrupt_frame {
    uint64_t r15, r14, r13, r12, r11, r10, r9, r8;
    uint64_t rbp, rdi, rsi, rdx, rcx, rbx, rax;
    uint64_t vector, error;
    uint64_t rip, cs, rflags, rsp, ss;          /* pushed by the CPU */
};

/* Lets a test cause an exception on purpose and continue afterwards. */
struct expected_fault {
    bool     armed, caught;
    uint64_t vector, resume_at;
    uint64_t error, address;                    /* filled in when caught */
};
extern volatile struct expected_fault expected_fault;
extern volatile uint64_t timer_ticks;
extern volatile uint64_t breakpoints;

void interrupts_init(void);
void timer_init(void);
void sleep_ticks(uint64_t ticks);

/* ---- memory.c: pages ----------------------------------------------------- */

#define PAGE_PRESENT  (1ull << 0)
#define PAGE_WRITE    (1ull << 1)
#define PAGE_HUGE     (1ull << 7)
#define PAGE_NO_EXEC  (1ull << 63)

/* A free part of the virtual address space, for tests to map pages in. */
#define TEST_WINDOW   0x4000000000ull           /* 256 GB */

void     memory_init(uint64_t ram_size);
uint64_t memory_size(void);
uint64_t memory_free_pages(void);
void    *page_alloc(void);                      /* zeroed, or NULL        */
void     page_free(void *page);
void    *pages_alloc_contiguous(uint64_t count);/* not zeroed, or NULL    */
void     page_map(uint64_t virtual_addr, uint64_t physical, uint64_t flags);
void     page_unmap(uint64_t virtual_addr);

/* ---- selftest.c ---------------------------------------------------------- */

_Noreturn void selftest(void);

#endif
