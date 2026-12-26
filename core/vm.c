/* Creating and destroying a virtual machine. */
#define _GNU_SOURCE
#include "vm.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

/* Four pages below 4 GB that KVM needs for itself on Intel CPUs. */
#define KVM_IDENTITY_MAP_ADDR 0xFFFBC000ull
#define KVM_TSS_ADDR          0xFFFBD000ul

#define MAX_CPUID_ENTRIES     256

int error_errno(const char *what)
{
    fprintf(stderr, "vmm-run: %s: %s\n", what, strerror(errno));
    return -1;
}

int error_msg(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    fputs("vmm-run: ", stderr);
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    va_end(args);
    return -1;
}

/*
 * Turn a guest address into a pointer, or return NULL if any part of the
 * range lies outside guest RAM. Every address that comes from a guest must
 * pass through here. The comparison is written so that it cannot overflow.
 */
void *vm_guest_ptr(struct vm *vm, uint64_t address, uint64_t length)
{
    if (length > vm->ram_size || address > vm->ram_size - length)
        return NULL;
    return vm->ram + address;
}

static int open_kvm(struct vm *vm)
{
    vm->kvm_fd = open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (vm->kvm_fd < 0) {
        int reason = errno;
        error_errno("cannot open /dev/kvm");
        if (reason == ENOENT)
            fprintf(stderr, "  Turn on VT-x or AMD-V in the BIOS, then load "
                            "the kvm_intel or kvm_amd module.\n");
        else if (reason == EACCES)
            fprintf(stderr, "  Run: sudo usermod -aG kvm $USER   "
                            "then log out and in again.\n");
        return -1;
    }

    int version = ioctl(vm->kvm_fd, KVM_GET_API_VERSION, 0);
    if (version < 0)
        return error_errno("KVM_GET_API_VERSION");
    if (version != KVM_API_VERSION)
        return error_msg("KVM API version is %d, expected %d",
                         version, KVM_API_VERSION);
    return 0;
}

static int create_memory(struct vm *vm, uint64_t ram_size)
{
    /* Linux provides the pages only when the guest first touches them. */
    void *ram = mmap(NULL, ram_size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (ram == MAP_FAILED)
        return error_errno("cannot allocate guest memory");
    vm->ram = ram;
    vm->ram_size = ram_size;

    struct kvm_userspace_memory_region region = {
        .slot            = 0,
        .guest_phys_addr = 0,
        .memory_size     = ram_size,
        .userspace_addr  = (uint64_t)(uintptr_t)ram,
    };
    if (ioctl(vm->vm_fd, KVM_SET_USER_MEMORY_REGION, &region) < 0)
        return error_errno("KVM_SET_USER_MEMORY_REGION");
    return 0;
}

/* KVM itself provides the interrupt controllers and the timer chip. */
static int create_platform(struct vm *vm)
{
    uint64_t identity_map = KVM_IDENTITY_MAP_ADDR;
    if (ioctl(vm->vm_fd, KVM_SET_IDENTITY_MAP_ADDR, &identity_map) < 0)
        return error_errno("KVM_SET_IDENTITY_MAP_ADDR");
    if (ioctl(vm->vm_fd, KVM_SET_TSS_ADDR, KVM_TSS_ADDR) < 0)
        return error_errno("KVM_SET_TSS_ADDR");
    if (ioctl(vm->vm_fd, KVM_CREATE_IRQCHIP, 0) < 0)
        return error_errno("KVM_CREATE_IRQCHIP");

    struct kvm_pit_config pit;
    memset(&pit, 0, sizeof pit);
    if (ioctl(vm->vm_fd, KVM_CREATE_PIT2, &pit) < 0)
        return error_errno("KVM_CREATE_PIT2");
    return 0;
}

/* Tell the guest which CPU features it has: everything KVM supports. */
static int set_cpuid(struct vm *vm)
{
    size_t size = sizeof(struct kvm_cpuid2) +
                  MAX_CPUID_ENTRIES * sizeof(struct kvm_cpuid_entry2);
    struct kvm_cpuid2 *cpuid = calloc(1, size);
    if (!cpuid)
        return error_errno("calloc");

    int result = 0;
    cpuid->nent = MAX_CPUID_ENTRIES;
    if (ioctl(vm->kvm_fd, KVM_GET_SUPPORTED_CPUID, cpuid) < 0)
        result = error_errno("KVM_GET_SUPPORTED_CPUID");
    else if (ioctl(vm->vcpu_fd, KVM_SET_CPUID2, cpuid) < 0)
        result = error_errno("KVM_SET_CPUID2");
    free(cpuid);
    return result;
}

static int create_vcpu(struct vm *vm)
{
    vm->vcpu_fd = ioctl(vm->vm_fd, KVM_CREATE_VCPU, 0);
    if (vm->vcpu_fd < 0)
        return error_errno("KVM_CREATE_VCPU");

    int size = ioctl(vm->kvm_fd, KVM_GET_VCPU_MMAP_SIZE, 0);
    if (size < 0)
        return error_errno("KVM_GET_VCPU_MMAP_SIZE");
    if ((size_t)size < sizeof(struct kvm_run))
        return error_msg("the kvm_run area is too small");

    void *run = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED,
                     vm->vcpu_fd, 0);
    if (run == MAP_FAILED)
        return error_errno("mmap kvm_run");
    vm->run = run;
    vm->run_size = (size_t)size;
    return 0;
}

int vm_create(struct vm *vm, uint64_t ram_size, bool is_demo)
{
    memset(vm, 0, sizeof *vm);
    vm->kvm_fd = vm->vm_fd = vm->vcpu_fd = -1;
    vm->is_demo = is_demo;

    if (open_kvm(vm) < 0)
        return -1;

    vm->vm_fd = ioctl(vm->kvm_fd, KVM_CREATE_VM, 0);
    if (vm->vm_fd < 0)
        return error_errno("KVM_CREATE_VM");

    if (create_memory(vm, ram_size) < 0)
        return -1;
    /* The platform must exist before the virtual CPU is created. */
    if (!is_demo && create_platform(vm) < 0)
        return -1;
    if (create_vcpu(vm) < 0)
        return -1;
    if (!is_demo && set_cpuid(vm) < 0)
        return -1;
    return 0;
}

void vm_destroy(struct vm *vm)
{
    if (vm->run)
        munmap(vm->run, vm->run_size);
    if (vm->vcpu_fd >= 0)
        close(vm->vcpu_fd);
    if (vm->vm_fd >= 0)
        close(vm->vm_fd);
    if (vm->ram)
        munmap(vm->ram, vm->ram_size);
    if (vm->kvm_fd >= 0)
        close(vm->kvm_fd);
    memset(vm, 0, sizeof *vm);
    vm->kvm_fd = vm->vm_fd = vm->vcpu_fd = -1;
}
