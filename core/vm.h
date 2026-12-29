/* Internal interface of the hypervisor process (vmostafa-run). */
#ifndef VM_H
#define VM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <linux/kvm.h>

#include "counters.h"

/* What runs in the VM. It decides how strict the hypervisor is. */
enum guest_type {
    GUEST_DEMO,                  /* 16-bit program from milestone 1        */
    GUEST_TEST_OS,               /* our own OS: any odd access is an error */
    GUEST_LINUX,                 /* probes for hardware that is not there  */
};

struct serial;
struct disk;
struct net;
struct virtio_device;

#define VM_MOST_MEMORY (3072ull << 20)
#define VM_MOST_CPUID  256u

#define MAX_DISKS   4
#define MAX_DEVICES 5             /* four disks and a network card          */

struct vm {
    int             kvm_fd;      /* /dev/kvm                               */
    int             vm_fd;       /* this virtual machine                   */
    int             vcpu_fd;     /* its one virtual CPU                    */
    uint8_t        *ram;         /* guest memory, as seen by this process  */
    uint64_t        ram_size;
    struct kvm_run *run;         /* page shared with KVM: why did we exit? */
    size_t          run_size;
    struct kvm_cpuid2 *cpuid;    /* the CPU features that the guest sees   */
    struct serial  *serial;      /* the serial port, COM1                  */
    struct disk    *disks[MAX_DISKS];
    unsigned        disk_count;
    struct net     *net;         /* the network card, or NULL              */
    struct virtio_device *devices[MAX_DEVICES];     /* all of them, in the */
    unsigned        device_count;                   /* order of addresses  */
    enum guest_type guest;
    uint32_t        pci_address; /* what the guest wants to know about PCI */
    bool            incoming;    /* it arrives from another host: do not   */
                                 /* use its disks and network yet          */
    bool            logging;     /* remember which memory was changed      */
    uint64_t       *changed;     /* by our devices, one bit for each page  */
    int             tsc_khz;     /* set before the guest runs: afterwards, */
                                 /* asking KVM would wait for the guest    */
    unsigned long   exits;       /* VM exits handled by this process       */
};

/* vm.c: create and destroy */
int   vm_create(struct vm *vm, uint64_t ram_size, bool is_demo);
void  vm_destroy(struct vm *vm);
int   vm_add_disk(struct vm *vm, const char *path, bool read_only);
int   vm_add_net(struct vm *vm, const char *tap, const uint8_t mac[6]);
unsigned vm_device_irq(unsigned index);
/* Give the guest the features it had before. Fails if this CPU lacks one. */
int   vm_set_cpuid(struct vm *vm, const struct kvm_cpuid_entry2 *entries,
                   uint32_t count);
void *vm_guest_ptr(struct vm *vm, uint64_t address, uint64_t length);

/*
 * Live migration has to know which pages change. KVM notices what the guest
 * writes, but not what our own devices write. So after every write to guest
 * memory, a device has to call vm_wrote, while it holds its lock.
 */
#define VM_PAGE 4096u
static inline void vm_wrote(struct vm *vm, const void *start, size_t size)
{
    if (!__atomic_load_n(&vm->logging, __ATOMIC_RELAXED) || size == 0)
        return;
    uint64_t at = (uint64_t)((const uint8_t *)start - vm->ram);
    for (uint64_t p = at / VM_PAGE; p <= (at + size - 1) / VM_PAGE; p++)
        __atomic_fetch_or(&vm->changed[p / 64], 1ull << (p % 64),
                          __ATOMIC_RELEASE);
}
int   vm_log_changes(struct vm *vm, bool on);
/* Add the pages that changed since the last call to "pages". */
int   vm_take_changes(struct vm *vm, uint64_t *pages);
size_t vm_bitmap_words(const struct vm *vm);

/* boot.c: 64-bit kernels, both our test OS and Linux */
int   boot_kernel(struct vm *vm, const char *kernel, const char *initrd,
                  const char *cmdline);
int   boot_read_file(const char *what, const char *path, size_t min,
                     size_t max, uint8_t **data, size_t *size);

/* linux.c: the Linux boot protocol */
bool  linux_is_kernel(const uint8_t *image, size_t size);
int   linux_load(struct vm *vm, const uint8_t *image, size_t size,
                 const char *initrd, const char *cmdline, uint64_t *entry);

/* demo.c: the 16-bit programs from milestone 1 */
bool  demo_exists(const char *name);
int   demo_load(struct vm *vm, const char *name);
void  demo_report_exception(struct vm *vm);

/* serial.c: a 16550A serial port, connected to stdin and stdout */
int   serial_create(struct vm *vm);
void  serial_destroy(struct vm *vm);
int   serial_write(struct vm *vm, unsigned reg, uint8_t value);
uint8_t serial_read(struct vm *vm, unsigned reg);
int   serial_start_input(struct vm *vm);
int   serial_print(const void *data, size_t size);
size_t serial_input(struct vm *vm, const uint8_t *data, size_t size);
bool  serial_send_sysrq(struct vm *vm, char key);
struct state_buffer;
struct state_cursor;
void  serial_save(struct vm *vm, struct state_buffer *buffer);
bool  serial_load(struct vm *vm, struct state_cursor *cursor);
void  serial_continue(struct vm *vm);

/* terminal.c: pass every key to the guest while it runs */
int   terminal_enter_raw(void);
bool  terminal_is_raw(void);
void  terminal_restore(void);

/* vcpu.c: run the guest. Returns 0 if the guest passed, -1 if not. */
int   vcpu_prepare(struct vm *vm, unsigned cpu_percent);
int   vcpu_run(struct vm *vm, unsigned timeout_seconds);
/* These are safe from any thread, after vcpu_prepare. */
void  vcpu_request_stop(void);
bool  vcpu_was_stopped(void);
void  vcpu_pause(void);          /* returns when the guest has stopped */
void  vcpu_resume(void);
bool  vcpu_is_paused(void);
void  vcpu_start_paused(void);   /* before vcpu_run */
/* Slower than it is now: "used" is the CPU time that it usually takes, per
 * mille of one CPU. 0 percent: full speed again. */
void  vcpu_slow_down(unsigned percent, unsigned used);
bool  vcpu_has_stopped(void);    /* paused, and really not running     */
uint64_t vcpu_time_ns(void);     /* CPU time that the guest used       */
int   vcpu_set_limit(unsigned percent);  /* 100: no limit */
void  vcpu_dump(struct vm *vm);

/* control.c: never NULL, but nobody sees it if the VM has no folder */
extern struct vm_counters *counters;

/* vm.c: error messages. The first two return -1, so callers can return them. */
int   error_errno(const char *what);
int   error_msg(const char *format, ...) __attribute__((format(printf, 1, 2)));
bool error_silent(bool on);      /* only remember them. Returns the old value */
const char *error_last(void);    /* the last message */

#endif
