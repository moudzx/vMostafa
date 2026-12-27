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
void interrupt_allow(unsigned line, void (*handler)(void));

/* ---- memory.c: pages ----------------------------------------------------- */

#define PAGE_PRESENT  (1ull << 0)
#define PAGE_WRITE    (1ull << 1)
#define PAGE_NO_CACHE (1ull << 4)               /* for device registers   */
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

/* ---- virtio.c: common parts of the device drivers ------------------------ */

#define QUEUE_SIZE                 128u
#define VIRTIO_DESC_NEXT           1u           /* flags of a descriptor  */
#define VIRTIO_DESC_WRITE          2u

#define VIRTIO_REG_QUEUE           0x030
#define VIRTIO_REG_QUEUE_SIZE      0x038
#define VIRTIO_REG_QUEUE_READY     0x044
#define VIRTIO_REG_NOTIFY          0x050
#define VIRTIO_REG_INTERRUPT       0x060
#define VIRTIO_REG_INTERRUPT_ACK   0x064
#define VIRTIO_REG_DESC            0x080
#define VIRTIO_REG_AVAIL           0x090
#define VIRTIO_REG_USED            0x0A0

struct virtio_desc {
    uint64_t address;
    uint32_t length;
    uint16_t flags, next;
};
struct virtio_avail {
    uint16_t flags, index, ring[QUEUE_SIZE];
    uint16_t event;                 /* interrupt us when passing this  */
};
struct virtio_used {
    uint16_t flags, index;
    struct { uint32_t id, length; } ring[QUEUE_SIZE];
    uint16_t event;                 /* notify the device at this index */
};
struct virtio_queue {
    struct virtio_desc  desc[QUEUE_SIZE] __attribute__((aligned(16)));
    struct virtio_avail avail __attribute__((aligned(16)));
    struct virtio_used  used __attribute__((aligned(16)));
    uint16_t            next_used;
};

/* Use the "event index" feature, if the device offers it. */
extern bool virtio_use_events;

volatile uint32_t *virtio_reg(uint64_t base, unsigned offset);
uint64_t virtio_find(uint64_t devices, uint32_t id, void (*handler)(void));
void     virtio_reset(uint64_t base);
bool     virtio_begin(uint64_t base, uint32_t wanted, uint32_t *offered);
bool     virtio_queue_start(uint64_t base, unsigned index,
                            struct virtio_queue *q);
bool     virtio_ready(uint64_t base);
void     virtio_send(uint64_t base, unsigned index, struct virtio_queue *q,
                     uint16_t first);
bool     virtio_finished(struct virtio_queue *q, uint32_t *first,
                         uint32_t *length);
void     virtio_acknowledge(uint64_t base);

/* ---- net.c: the virtio network card, ARP and ping ------------------------ */

bool     net_init(uint64_t devices, uint8_t host_number);
bool     net_start(void);
uint64_t net_registers(void);
const uint8_t *net_mac(void);
bool     net_ping(uint32_t bytes, uint16_t number);

/* ---- disk.c: the virtio disk --------------------------------------------- */

#define DISK_READ         0u
#define DISK_WRITE        1u
#define DISK_FLUSH        4u                    /* save everything so far */
#define DISK_ID           8u
#define DISK_ERROR        1u                    /* results                */
#define DISK_UNSUPPORTED  2u
#define DISK_SLOTS        16u                   /* requests at one time   */

extern volatile uint64_t disk_interrupts;

bool     disk_init(uint64_t devices);
bool     disk_start(void);
uint64_t disk_registers(void);
uint64_t disk_sectors(void);
bool     disk_read_only(void);
void     disk_begin(unsigned slot, uint32_t type, uint64_t sector, void *data,
                    uint32_t bytes, unsigned split);
int      disk_finished(uint8_t *status);
int      disk_wait(uint8_t *status);
uint8_t  disk_do(uint32_t type, uint64_t sector, void *data, uint32_t bytes,
                 unsigned split);

/* ---- disktest.c: programs that check the disk ---------------------------- */

void io_basic(void);
void io_verify(uint64_t area_mb, uint64_t total_mb, uint64_t seed);
void io_log(uint64_t run);
void io_replay(uint64_t run, uint64_t count);
void io_speed(uint64_t seconds);

/* ---- nettest.c and abuse.c: check the network, attack the devices -------- */

void net_check(uint64_t count);
void disk_abuse(uint64_t seed, uint64_t rounds);
void net_abuse(uint64_t seed, uint64_t rounds);

/* The same seed always gives the same numbers. In lib.c. */
void     random_seed(uint64_t seed);
uint64_t random(void);

/* ---- lib.c: test data ----------------------------------------------------- */

/* The value that belongs at one position, for one version of one page. */
uint64_t pattern(uint64_t page, uint64_t version, uint64_t position);

/* ---- selftest.c ---------------------------------------------------------- */

_Noreturn void selftest(void);

#endif
