/* Loading a kernel and starting it directly in 64-bit mode. */
#define _GNU_SOURCE
#include "vm.h"
#include "vmm_abi.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

/* Page table entry bits */
#define PTE_PRESENT   (1ull << 0)
#define PTE_WRITE     (1ull << 1)
#define PTE_HUGE      (1ull << 7)      /* this entry maps 2 MB */

/* Control register bits */
#define CR0_PE        (1ull << 0)      /* protected mode                     */
#define CR0_MP        (1ull << 1)
#define CR0_ET        (1ull << 4)
#define CR0_NE        (1ull << 5)
#define CR0_WP        (1ull << 16)     /* kernels obey read-only pages too   */
#define CR0_AM        (1ull << 18)
#define CR0_PG        (1ull << 31)     /* paging                             */
#define CR4_PAE       (1ull << 5)      /* needed for 64-bit page tables      */
#define EFER_LME      (1ull << 8)      /* 64-bit mode enabled                */
#define EFER_LMA      (1ull << 10)     /* 64-bit mode active                 */

/* Segment selectors, the same ones the Linux boot protocol uses */
#define SEL_CODE      0x10
#define SEL_DATA      0x18

#define MAX_KERNEL    (256ull * 1024 * 1024)

/* ---- Files --------------------------------------------------------------- */

/*
 * Read a whole file into new memory, which the caller frees. "what" names it
 * in error messages. Files smaller than min or larger than max are refused.
 */
int boot_read_file(const char *what, const char *path, size_t min, size_t max,
                   uint8_t **data, size_t *size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        return error_msg("cannot open the %s %s: %s", what, path,
                         strerror(errno));

    int result = -1;
    uint8_t *buffer = NULL;
    struct stat st;
    if (fstat(fd, &st) < 0) {
        error_errno("fstat");
    } else if (!S_ISREG(st.st_mode)) {
        error_msg("the %s is not a regular file: %s", what, path);
    } else if ((uint64_t)st.st_size < min || (uint64_t)st.st_size > max) {
        error_msg("the %s file has an impossible size: %lld bytes", what,
                  (long long)st.st_size);
    } else if (!(buffer = malloc((size_t)st.st_size))) {
        error_errno("malloc");
    } else {
        size_t done = 0, total = (size_t)st.st_size;
        while (done < total) {
            ssize_t n = read(fd, buffer + done, total - done);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                break;
            done += (size_t)n;
        }
        if (done == total) {
            *data = buffer;
            *size = total;
            buffer = NULL;
            result = 0;
        } else {
            error_msg("cannot read all of the %s %s", what, path);
        }
    }
    free(buffer);
    close(fd);
    return result;
}

/* ---- The test OS --------------------------------------------------------- */

static bool is_test_os(const uint8_t *image, size_t size)
{
    return size >= sizeof(struct vmm_image_header) &&
           memcmp(image + offsetof(struct vmm_image_header, magic),
                  VMM_IMAGE_MAGIC, 8) == 0;
}

/* Check everything in the header before trusting any of it. */
static int check_image(struct vm *vm, const uint8_t *image, size_t size)
{
    struct vmm_image_header header;
    memcpy(&header, image, sizeof header);

    if (header.version != VMM_IMAGE_VERSION)
        return error_msg("unsupported kernel image version %u", header.version);
    if (header.file_size != size)
        return error_msg("damaged kernel: the file has %zu bytes, but its "
                         "header says %u", size, header.file_size);

    uint32_t expected = header.crc32;
    header.crc32 = 0;
    uint32_t crc = vmm_crc32(0, &header, sizeof header);
    crc = vmm_crc32(crc, image + sizeof header, size - sizeof header);
    if (crc != expected)
        return error_msg("damaged kernel: wrong checksum");

    if (size > GUEST_KERNEL_LIMIT - GUEST_KERNEL_ADDR ||
        header.memory_end < GUEST_KERNEL_ADDR + size ||
        header.memory_end > GUEST_KERNEL_LIMIT ||
        header.memory_end > vm->ram_size)
        return error_msg("the kernel does not fit in guest memory");
    return 0;
}

static int load_test_os(struct vm *vm, const uint8_t *image, size_t size,
                        const char *cmdline)
{
    if (check_image(vm, image, size) < 0)
        return -1;
    memcpy(vm->ram + GUEST_KERNEL_ADDR, image, size);

    size_t length = strlen(cmdline) + 1;
    if (length > GUEST_CMDLINE_MAX)
        return error_msg("the command line is longer than %u characters",
                         GUEST_CMDLINE_MAX - 1);
    memcpy(vm->ram + GUEST_CMDLINE_ADDR, cmdline, length);

    const struct vmm_boot_info info = {
        .magic    = VMM_BOOT_MAGIC,
        .ram_size = vm->ram_size,
        .cmdline  = GUEST_CMDLINE_ADDR,
        .devices  = vm->device_count,
    };
    memcpy(vm->ram + GUEST_BOOT_ADDR, &info, sizeof info);
    return 0;
}

/* ---- 64-bit mode --------------------------------------------------------- */

static void write_gdt(struct vm *vm)
{
    static const uint64_t gdt[] = {
        0,
        0,
        0x00AF9B000000FFFFull,       /* 0x10: 64-bit code */
        0x00CF93000000FFFFull,       /* 0x18: data        */
    };
    memcpy(vm->ram + GUEST_GDT_ADDR, gdt, sizeof gdt);
}

/*
 * 64-bit mode requires page tables. These make every virtual address equal
 * to the physical address, for the first 1 GB, using 2 MB pages.
 */
static void write_page_tables(struct vm *vm)
{
    const uint64_t pml4 = GUEST_PML4_ADDR;
    const uint64_t pdpt = pml4 + 0x1000;
    const uint64_t pd   = pml4 + 0x2000;
    uint64_t entry;

    entry = pdpt | PTE_PRESENT | PTE_WRITE;
    memcpy(vm->ram + pml4, &entry, sizeof entry);
    entry = pd | PTE_PRESENT | PTE_WRITE;
    memcpy(vm->ram + pdpt, &entry, sizeof entry);

    for (uint64_t i = 0; i < 512; i++) {
        entry = (i << 21) | PTE_PRESENT | PTE_WRITE | PTE_HUGE;
        memcpy(vm->ram + pd + i * sizeof entry, &entry, sizeof entry);
    }
}

static int set_registers(struct vm *vm, uint64_t entry)
{
    struct kvm_sregs sregs;
    if (ioctl(vm->vcpu_fd, KVM_GET_SREGS, &sregs) < 0)
        return error_errno("KVM_GET_SREGS");

    const struct kvm_segment code = {
        .base = 0, .limit = 0xFFFFFFFF, .selector = SEL_CODE,
        .type = 11, .present = 1, .dpl = 0, .s = 1,
        .l = 1, .db = 0, .g = 1,                       /* l: 64-bit code */
    };
    struct kvm_segment data = code;
    data.selector = SEL_DATA;
    data.type = 3;
    data.l = 0;
    data.db = 1;

    sregs.cs = code;
    sregs.ds = sregs.es = sregs.fs = sregs.gs = sregs.ss = data;
    sregs.gdt.base  = GUEST_GDT_ADDR;
    sregs.gdt.limit = 4 * 8 - 1;
    sregs.idt.base  = 0;
    sregs.idt.limit = 0;             /* the kernel must install its own */

    sregs.cr3  = GUEST_PML4_ADDR;
    sregs.cr4  = CR4_PAE;
    sregs.cr0  = CR0_PE | CR0_MP | CR0_ET | CR0_NE | CR0_WP | CR0_AM | CR0_PG;
    sregs.efer = EFER_LME | EFER_LMA;
    if (ioctl(vm->vcpu_fd, KVM_SET_SREGS, &sregs) < 0)
        return error_errno("KVM_SET_SREGS");

    const struct kvm_regs regs = {
        .rip    = entry,
        .rsp    = GUEST_STACK_TOP,
        .rsi    = GUEST_BOOT_ADDR,
        .rflags = 0x2,               /* interrupts off */
    };
    if (ioctl(vm->vcpu_fd, KVM_SET_REGS, &regs) < 0)
        return error_errno("KVM_SET_REGS");
    return 0;
}

/* ---- Entry point --------------------------------------------------------- */

int boot_kernel(struct vm *vm, const char *kernel, const char *initrd,
                const char *cmdline)
{
    uint8_t *image;
    size_t size;
    if (boot_read_file("kernel", kernel, 1, MAX_KERNEL, &image, &size) < 0)
        return -1;

    int result;
    uint64_t entry = GUEST_KERNEL_ADDR;
    if (is_test_os(image, size)) {
        vm->guest = GUEST_TEST_OS;
        result = initrd ? error_msg("the test OS kernel takes no --initrd")
                        : load_test_os(vm, image, size, cmdline);
    } else if (linux_is_kernel(image, size)) {
        vm->guest = GUEST_LINUX;
        result = linux_load(vm, image, size, initrd, cmdline, &entry);
    } else {
        result = error_msg("this kernel file is neither a test OS image nor "
                           "a Linux bzImage: %s", kernel);
    }
    free(image);
    if (result < 0)
        return -1;

    write_gdt(vm);
    write_page_tables(vm);
    return set_registers(vm, entry);
}
