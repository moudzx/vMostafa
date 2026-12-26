/* Internal interface of the hypervisor process (vmm-run). */
#ifndef VM_H
#define VM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <linux/kvm.h>

/* What runs in the VM. It decides how strict the hypervisor is. */
enum guest_type {
    GUEST_DEMO,                  /* 16-bit program from milestone 1        */
    GUEST_TEST_OS,               /* our own OS: any odd access is an error */
    GUEST_LINUX,                 /* probes for hardware that is not there  */
};

struct serial;
struct disk;

#define MAX_DISKS 4

struct vm {
    int             kvm_fd;      /* /dev/kvm                               */
    int             vm_fd;       /* this virtual machine                   */
    int             vcpu_fd;     /* its one virtual CPU                    */
    uint8_t        *ram;         /* guest memory, as seen by this process  */
    uint64_t        ram_size;
    struct kvm_run *run;         /* page shared with KVM: why did we exit? */
    size_t          run_size;
    struct serial  *serial;      /* the serial port, COM1                  */
    struct disk    *disks[MAX_DISKS];
    unsigned        disk_count;
    enum guest_type guest;
    unsigned long   exits;       /* VM exits handled by this process       */
};

/* vm.c: create and destroy */
int   vm_create(struct vm *vm, uint64_t ram_size, bool is_demo);
void  vm_destroy(struct vm *vm);
int   vm_add_disk(struct vm *vm, const char *path, bool read_only);
unsigned vm_device_irq(unsigned index);
void *vm_guest_ptr(struct vm *vm, uint64_t address, uint64_t length);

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

/* terminal.c: pass every key to the guest while it runs */
int   terminal_enter_raw(void);
bool  terminal_is_raw(void);
void  terminal_restore(void);

/* vcpu.c: run the guest. Returns 0 if the guest passed, -1 if not. */
int   vcpu_run(struct vm *vm, unsigned timeout_seconds);
void  vcpu_request_stop(void);   /* safe from any thread */
void  vcpu_dump(struct vm *vm);

/* vm.c: error messages. Both return -1, so callers can return them. */
int   error_errno(const char *what);
int   error_msg(const char *format, ...) __attribute__((format(printf, 1, 2)));

#endif
