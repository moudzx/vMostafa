/* Creating and destroying a virtual machine. */
#define _GNU_SOURCE
#include "virtio.h"
#include "vm.h"
#include "disk.h"
#include "net.h"
#include "vmm_abi.h"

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

#define GUARD_SIZE            (1ull << 20)

#define MSR_MTRR_DEF_TYPE     0x2FF
#define MTRR_ENABLE           (1u << 11)
#define MTRR_WRITE_BACK       6u

_Static_assert(MAX_DEVICES == VIRTIO_MOST, "every device has an address");

/* Another host may want to know what went wrong here. */
static __thread char last_error[256];
static __thread bool silent;

/* For this thread only */
bool error_silent(bool on)
{
    bool before = silent;
    silent = on;
    return before;
}

const char *error_last(void)
{
    return last_error;
}

int error_errno(const char *what)
{
    snprintf(last_error, sizeof last_error, "%s: %s", what, strerror(errno));
    if (!silent)
        fprintf(stderr, "vmostafa-run: %s\n", last_error);
    return -1;
}

int error_msg(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vsnprintf(last_error, sizeof last_error, format, args);
    va_end(args);
    if (silent)
        return -1;
    va_start(args, format);
    fputs("vmostafa-run: ", stderr);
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

static int register_memory(struct vm *vm, bool log)
{
    struct kvm_userspace_memory_region region = {
        .slot            = 0,
        .flags           = log ? KVM_MEM_LOG_DIRTY_PAGES : 0,
        .guest_phys_addr = 0,
        .memory_size     = vm->ram_size,
        .userspace_addr  = (uint64_t)(uintptr_t)vm->ram,
    };
    if (ioctl(vm->vm_fd, KVM_SET_USER_MEMORY_REGION, &region) < 0)
        return error_errno("KVM_SET_USER_MEMORY_REGION");
    return 0;
}

size_t vm_bitmap_words(const struct vm *vm)
{
    return (size_t)((vm->ram_size / VM_PAGE + 63) / 64);
}

/* From now on, remember every page that changes, or stop doing that. */
int vm_log_changes(struct vm *vm, bool on)
{
    if (on && !vm->changed) {
        vm->changed = calloc(vm_bitmap_words(vm), sizeof *vm->changed);
        if (!vm->changed)
            return error_errno("calloc");
    }
    if (on)
        memset(vm->changed, 0, vm_bitmap_words(vm) * sizeof *vm->changed);
    /* The CPU's thread writes the results of hypercalls. While it is paused,
     * it cannot miss the change of this flag. */
    bool was_paused = vcpu_is_paused();
    vcpu_pause();
    __atomic_store_n(&vm->logging, on, __ATOMIC_SEQ_CST);
    int result = register_memory(vm, on);
    if (!was_paused)
        vcpu_resume();
    /* The same for the devices: whoever holds a lock now may not have seen
     * the flag. Afterwards, everybody has. */
    for (unsigned i = 0; i < vm->device_count; i++)
        virtio_barrier(vm->devices[i]);
    return result;
}

int vm_take_changes(struct vm *vm, uint64_t *pages)
{
    size_t words = vm_bitmap_words(vm);
    uint64_t *log = calloc(words, sizeof *log);
    if (!log)
        return error_errno("calloc");
    struct kvm_dirty_log request = { .slot = 0, .dirty_bitmap = log };
    if (ioctl(vm->vm_fd, KVM_GET_DIRTY_LOG, &request) < 0) {
        free(log);
        return error_errno("KVM_GET_DIRTY_LOG");
    }
    for (size_t i = 0; i < words; i++)
        pages[i] |= log[i] |
                    __atomic_exchange_n(&vm->changed[i], 0, __ATOMIC_ACQ_REL);
    free(log);
    return 0;
}

static int create_memory(struct vm *vm, uint64_t ram_size)
{
    /* First reserve the whole range without any access, then open the middle.
     * If a bug ever made us leave guest memory, we would crash immediately
     * instead of damaging our own data. */
    uint8_t *range = mmap(NULL, ram_size + 2 * GUARD_SIZE, PROT_NONE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (range == MAP_FAILED)
        return error_errno("cannot allocate guest memory");
    uint8_t *ram = range + GUARD_SIZE;
    vm->ram = ram;
    vm->ram_size = ram_size;
    /* Linux provides the pages only when the guest first touches them. */
    if (mprotect(ram, ram_size, PROT_READ | PROT_WRITE) < 0)
        return error_errno("cannot allocate guest memory");
    return register_memory(vm, false);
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

/*
 * KVM reports what this computer supports, including which of its many CPUs
 * we happen to run on. Our VM has exactly one CPU, with number 0, so every
 * value that describes the number of CPUs has to be corrected.
 */
static void fix_cpuid(struct vm *vm, struct kvm_cpuid2 *cpuid)
{
    bool deadline_timer = ioctl(vm->kvm_fd, KVM_CHECK_EXTENSION,
                                KVM_CAP_TSC_DEADLINE_TIMER) > 0;

    for (uint32_t i = 0; i < cpuid->nent; i++) {
        struct kvm_cpuid_entry2 *e = &cpuid->entries[i];
        switch (e->function) {
        case 0x1:
            e->ebx = (e->ebx & 0x0000FF00u) | (1u << 16);  /* CPU 0 of 1   */
            e->edx &= ~(1u << 28);                /* no hyper-threading    */
            e->ecx |= 1u << 31;                   /* "you are in a VM"     */
            e->ecx &= ~(1u << 5);                 /* Intel: no VMs in VMs  */
            if (deadline_timer)
                e->ecx |= 1u << 24;               /* precise timer         */
            break;
        case 0x4:                                 /* Intel: caches, cores  */
            e->eax &= 0x00003FFFu;
            break;
        case 0x7:                                 /* no mix of core types  */
            if (e->index == 0)
                e->edx &= ~(1u << 15);
            break;
        case 0xA:                                 /* performance counters  */
        case 0xB:                                 /* CPU numbering         */
        case 0x1A:                                /* core type             */
        case 0x1F:                                /* CPU numbering         */
            e->eax = e->ebx = e->ecx = e->edx = 0;
            break;
        case 0x80000001:                          /* AMD: several cores    */
            e->ecx &= ~((1u << 1) | (1u << 22));
            e->ecx &= ~(1u << 2);                 /* AMD: no VMs in VMs    */
            break;
        case 0x80000008:                          /* AMD: number of cores  */
            e->ecx = 0;
            break;
        case 0x8000001D:                          /* AMD: shared caches    */
            e->eax &= 0x00003FFFu;
            break;
        case 0x8000001E:                          /* AMD: CPU numbering    */
            e->eax = e->ebx = e->ecx = 0;
            break;
        }
    }
}

/* What a guest on this computer can have. The caller frees it. */
static struct kvm_cpuid2 *possible_cpuid(struct vm *vm)
{
    struct kvm_cpuid2 *cpuid =
        calloc(1, sizeof *cpuid + VM_MOST_CPUID * sizeof cpuid->entries[0]);
    if (!cpuid) {
        error_errno("calloc");
        return NULL;
    }
    cpuid->nent = VM_MOST_CPUID;
    if (ioctl(vm->kvm_fd, KVM_GET_SUPPORTED_CPUID, cpuid) < 0) {
        error_errno("KVM_GET_SUPPORTED_CPUID");
        free(cpuid);
        return NULL;
    }
    fix_cpuid(vm, cpuid);
    return cpuid;
}

/* Tell the guest which CPU features it has. */
static int set_cpuid(struct vm *vm)
{
    vm->cpuid = possible_cpuid(vm);
    if (!vm->cpuid)
        return -1;
    if (ioctl(vm->vcpu_fd, KVM_SET_CPUID2, vm->cpuid) < 0)
        return error_errno("KVM_SET_CPUID2");
    return 0;
}

/* In these answers, each bit is a feature that the guest may be using. */
static const struct { uint32_t function, index; bool a, b, c, d; } features[] = {
    { 0x00000001, 0, false, false, true,  true  },
    { 0x00000007, 0, false, true,  true,  true  },
    { 0x00000007, 1, true,  false, false, true  },
    { 0x0000000D, 0, true,  false, false, true  },   /* vector registers */
    { 0x0000000D, 1, true,  false, false, false },
    { 0x40000001, 0, true,  false, false, false },   /* of KVM itself    */
    { 0x80000001, 0, false, false, true,  true  },
    { 0x80000007, 0, false, false, false, true  },
    { 0x80000008, 0, false, true,  false, false },
};

static const struct kvm_cpuid_entry2 *find_cpuid(
    const struct kvm_cpuid_entry2 *entries, uint32_t count, uint32_t function,
    uint32_t index)
{
    for (uint32_t i = 0; i < count; i++)
        if (entries[i].function == function && entries[i].index == index)
            return &entries[i];
    return NULL;
}

/* Would a guest with these features run here? */
static bool cpu_is_enough(const struct kvm_cpuid_entry2 *entries,
                          uint32_t count, const struct kvm_cpuid2 *here)
{
    static const struct kvm_cpuid_entry2 none;
    const struct kvm_cpuid_entry2 *a = find_cpuid(entries, count, 0, 0),
                                  *b = find_cpuid(here->entries, here->nent,
                                                  0, 0);
    if (!a || !b || a->ebx != b->ebx || a->ecx != b->ecx || a->edx != b->edx)
        return false;                        /* another manufacturer */
    for (size_t i = 0; i < sizeof features / sizeof features[0]; i++) {
        a = find_cpuid(entries, count, features[i].function,
                       features[i].index);
        b = find_cpuid(here->entries, here->nent, features[i].function,
                       features[i].index);
        a = a ? a : &none;
        b = b ? b : &none;
        if ((features[i].a && (a->eax & ~b->eax)) ||
            (features[i].b && (a->ebx & ~b->ebx)) ||
            (features[i].c && (a->ecx & ~b->ecx)) ||
            (features[i].d && (a->edx & ~b->edx)))
            return false;
    }
    /* How many bits an address in memory may have */
    a = find_cpuid(entries, count, 0x80000008, 0);
    b = find_cpuid(here->entries, here->nent, 0x80000008, 0);
    return (a ? a->eax & 0xFF : 36) <= (b ? b->eax & 0xFF : 36);
}

int vm_set_cpuid(struct vm *vm, const struct kvm_cpuid_entry2 *entries,
                 uint32_t count)
{
    struct kvm_cpuid2 *here = possible_cpuid(vm);
    if (!here)
        return -1;
    bool enough = cpu_is_enough(entries, count, here);
    free(here);
    if (!enough)
        return error_msg("cannot restore: this computer's CPU lacks features "
                         "that the VM was using");
    vm->cpuid->nent = count;                 /* there is space for the most */
    memcpy(vm->cpuid->entries, entries, count * sizeof entries[0]);
    if (ioctl(vm->vcpu_fd, KVM_SET_CPUID2, vm->cpuid) < 0)
        return error_errno("KVM_SET_CPUID2");
    return 0;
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

/* Normally firmware does this: say that all memory may be cached. */
static int enable_caching(struct vm *vm)
{
    struct {
        struct kvm_msrs header;
        struct kvm_msr_entry entry;
    } msrs = {
        .header.nmsrs = 1,
        .entry = { .index = MSR_MTRR_DEF_TYPE,
                   .data = MTRR_ENABLE | MTRR_WRITE_BACK },
    };
    if (ioctl(vm->vcpu_fd, KVM_SET_MSRS, &msrs) != 1)
        return error_msg("cannot set the memory type of the guest");
    return 0;
}

int vm_create(struct vm *vm, uint64_t ram_size, bool is_demo)
{
    memset(vm, 0, sizeof *vm);
    vm->kvm_fd = vm->vm_fd = vm->vcpu_fd = -1;
    vm->guest = is_demo ? GUEST_DEMO : GUEST_TEST_OS;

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
    if (!is_demo && (set_cpuid(vm) < 0 || enable_caching(vm) < 0))
        return -1;
    return serial_create(vm);
}

/* ---- Devices ------------------------------------------------------------- */

unsigned vm_device_irq(unsigned index)
{
    static const uint8_t irqs[VIRTIO_MOST] = VIRTIO_IRQS;
    return irqs[index];
}

static uint64_t next_address(const struct vm *vm)
{
    return VIRTIO_ADDR + vm->device_count * VIRTIO_STEP;
}

int vm_add_net(struct vm *vm, const char *tap, const uint8_t mac[6])
{
    if (vm->net || vm->device_count == MAX_DEVICES)
        return error_msg("a VM can have only one network card");
    vm->net = net_create(vm, tap, mac, next_address(vm),
                         vm_device_irq(vm->device_count));
    if (!vm->net)
        return -1;
    vm->devices[vm->device_count++] = net_device(vm->net);
    return 0;
}

int vm_add_disk(struct vm *vm, const char *path, bool read_only)
{
    if (vm->disk_count == MAX_DISKS)
        return error_msg("a VM can have at most %d disks", MAX_DISKS);
    struct disk *disk = disk_create(vm, path, read_only, next_address(vm),
                                    vm_device_irq(vm->device_count));
    if (!disk)
        return -1;
    vm->disks[vm->disk_count++] = disk;
    vm->devices[vm->device_count++] = disk_device(disk);
    return 0;
}

void vm_destroy(struct vm *vm)
{
    /* First, because its threads use everything else. */
    for (unsigned i = 0; i < vm->disk_count; i++)
        disk_destroy(vm->disks[i]);
    if (vm->net)
        net_destroy(vm->net);
    serial_destroy(vm);
    free(vm->cpuid);
    free(vm->changed);
    if (vm->run)
        munmap(vm->run, vm->run_size);
    if (vm->vcpu_fd >= 0)
        close(vm->vcpu_fd);
    if (vm->vm_fd >= 0)
        close(vm->vm_fd);
    if (vm->ram)
        munmap(vm->ram - GUARD_SIZE, vm->ram_size + 2 * GUARD_SIZE);
    if (vm->kvm_fd >= 0)
        close(vm->kvm_fd);
    memset(vm, 0, sizeof *vm);
    vm->kvm_fd = vm->vm_fd = vm->vcpu_fd = -1;
}
