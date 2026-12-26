/* Internal interface of the hypervisor process (vmm-run). */
#ifndef VM_H
#define VM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <linux/kvm.h>

struct vm {
    int             kvm_fd;      /* /dev/kvm                               */
    int             vm_fd;       /* this virtual machine                   */
    int             vcpu_fd;     /* its one virtual CPU                    */
    uint8_t        *ram;         /* guest memory, as seen by this process  */
    uint64_t        ram_size;
    struct kvm_run *run;         /* page shared with KVM: why did we exit? */
    size_t          run_size;
    bool            is_demo;     /* 16-bit demo from milestone 1           */
    unsigned long   exits;       /* VM exits handled by this process       */
};

/* vm.c: create and destroy */
int   vm_create(struct vm *vm, uint64_t ram_size, bool is_demo);
void  vm_destroy(struct vm *vm);
void *vm_guest_ptr(struct vm *vm, uint64_t address, uint64_t length);

/* boot.c: 64-bit kernels */
int   boot_test_os(struct vm *vm, const char *path, const char *cmdline);

/* demo.c: the 16-bit programs from milestone 1 */
bool  demo_exists(const char *name);
int   demo_load(struct vm *vm, const char *name);
void  demo_report_exception(struct vm *vm);

/* vcpu.c: run the guest. Returns 0 if the guest passed, -1 if not. */
int   vcpu_run(struct vm *vm, unsigned timeout_seconds);
void  vcpu_dump(struct vm *vm);

/* vm.c: error messages. Both return -1, so callers can return them. */
int   error_errno(const char *what);
int   error_msg(const char *format, ...) __attribute__((format(printf, 1, 2)));

#endif
