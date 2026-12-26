/*
 * Loading Linux, following the kernel's documented 64-bit boot protocol:
 * Documentation/arch/x86/boot.rst in the kernel source.
 */
#define _GNU_SOURCE
#include "vm.h"
#include "vmm_abi.h"

#include <asm/bootparam.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SECTOR              512u
#define PAGE                4096ull
#define HEADER_OFFSET       0x1F1u         /* of struct setup_header       */
#define ENTRY_64            0x200u         /* 64-bit entry, after the start */
#define OLDEST_PROTOCOL     0x020Cu        /* first one with a 64-bit entry */
#define BOOT_FLAG           0xAA55u

#define LOW_RAM_END         0x0009FC00ull  /* the MP table starts here     */
#define HIGH_RAM_START      0x00100000ull  /* 1 MB                         */
#define MAPPED_END          0x40000000ull  /* our page tables cover 1 GB   */

static const char base_cmdline[] = "console=ttyS0 reboot=k panic=1";

/* ---- The MP table: which CPUs and interrupt lines exist ------------------ */

#define IOAPIC_ADDR         0xFEC00000u
#define LOCAL_APIC_ADDR     0xFEE00000u
#define IOAPIC_ID           1
#define ISA_LINES           16

struct mp_pointer {
    char     signature[4];                 /* "_MP_" */
    uint32_t table;
    uint8_t  length, version, checksum, features[5];
} __attribute__((packed));

struct mp_table {
    char     signature[4];                 /* "PCMP" */
    uint16_t length;
    uint8_t  version, checksum;
    char     maker[8], product[12];
    uint32_t oem_table;
    uint16_t oem_size, entries;
    uint32_t local_apic;
    uint16_t extended_length;
    uint8_t  extended_checksum, reserved;

    struct {
        uint8_t  type, id, version, flags;
        uint32_t signature, features, reserved[2];
    } __attribute__((packed)) cpu;
    struct {
        uint8_t type, id;
        char    name[6];
    } __attribute__((packed)) bus;
    struct {
        uint8_t  type, id, version, flags;
        uint32_t address;
    } __attribute__((packed)) ioapic;
    struct mp_line {
        uint8_t  type, kind;
        uint16_t flags;
        uint8_t  source_bus, source_line, target, target_line;
    } __attribute__((packed)) lines[ISA_LINES + 2];
} __attribute__((packed));

_Static_assert(sizeof(struct mp_pointer) == 16, "fixed by the MP standard");
_Static_assert(offsetof(struct mp_table, cpu) == 44, "fixed by the MP standard");
_Static_assert(LOW_RAM_END + sizeof(struct mp_pointer) +
               sizeof(struct mp_table) <= 0xA0000, "the table must fit");

/* The value that makes all bytes add up to zero. */
static uint8_t checksum(const void *data, size_t size)
{
    const uint8_t *p = data;
    uint8_t sum = 0;
    while (size--)
        sum = (uint8_t)(sum + *p++);
    return (uint8_t)(0 - sum);
}

static void write_mp_table(struct vm *vm)
{
    struct mp_table table = {
        .signature = "PCMP", .version = 4,
        .maker = { 'V', 'M', 'M', ' ', ' ', ' ', ' ', ' ' },
        .product = { 'V', 'M', 'M', ' ', ' ', ' ', ' ', ' ', ' ', ' ',
                     ' ', ' ' },
        .local_apic = LOCAL_APIC_ADDR,
        /* type 0: processor. flags: enabled, and the one that boots */
        .cpu = { .type = 0, .id = 0, .version = 0x14, .flags = 3,
                 .signature = 0x600, .features = 0x201 },
        .bus = { .type = 1, .id = 0,
                 .name = { 'I', 'S', 'A', ' ', ' ', ' ' } },
        .ioapic = { .type = 2, .id = IOAPIC_ID, .version = 0x11, .flags = 1,
                    .address = IOAPIC_ADDR },
    };
    table.length = sizeof table;
    table.entries = 3 + ISA_LINES + 2;

    for (uint8_t i = 0; i < ISA_LINES; i++)       /* type 3: device line */
        table.lines[i] = (struct mp_line){
            .type = 3, .kind = 0, .source_bus = 0, .source_line = i,
            .target = IOAPIC_ID, .target_line = i,
        };
    /* type 4: lines into the CPU itself. LINT0: old chips, LINT1: NMI */
    table.lines[ISA_LINES] = (struct mp_line){
        .type = 4, .kind = 3, .target = 0, .target_line = 0 };
    table.lines[ISA_LINES + 1] = (struct mp_line){
        .type = 4, .kind = 1, .target = 0xFF, .target_line = 1 };
    table.checksum = checksum(&table, sizeof table);

    struct mp_pointer pointer = {
        .table = (uint32_t)LOW_RAM_END + sizeof(struct mp_pointer),
        .length = 1, .version = 4,
    };
    memcpy(pointer.signature, "_MP_", 4);
    pointer.checksum = checksum(&pointer, sizeof pointer);

    memcpy(vm->ram + LOW_RAM_END, &pointer, sizeof pointer);
    memcpy(vm->ram + LOW_RAM_END + sizeof pointer, &table, sizeof table);
}

/* ---- The kernel ---------------------------------------------------------- */

bool linux_is_kernel(const uint8_t *image, size_t size)
{
    return size >= 0x206 && memcmp(image + 0x202, "HdrS", 4) == 0;
}

/* Copy the header out of the file and check that we can boot this kernel. */
static int read_header(const uint8_t *image, size_t size,
                       struct setup_header *header, size_t *setup_size)
{
    if (size < HEADER_OFFSET + sizeof *header)
        return error_msg("damaged Linux kernel: the file is too short");
    memcpy(header, image + HEADER_OFFSET, sizeof *header);

    if (header->boot_flag != BOOT_FLAG)
        return error_msg("damaged Linux kernel: wrong boot signature");
    if (header->version < OLDEST_PROTOCOL)
        return error_msg("this Linux kernel is too old: boot protocol %u.%02u",
                         header->version >> 8, header->version & 0xFFu);
    if (!(header->xloadflags & XLF_KERNEL_64))
        return error_msg("this Linux kernel is not a 64-bit kernel");
    if (!(header->loadflags & LOADED_HIGH) ||
        header->pref_address < HIGH_RAM_START ||
        header->pref_address % PAGE != 0)
        return error_msg("this Linux kernel wants an unusual load address");

    unsigned sectors = header->setup_sects ? header->setup_sects : 4;
    *setup_size = (sectors + 1) * (size_t)SECTOR;
    /* syssize counts units of 16 bytes and may round up by one unit */
    uint64_t kernel_size = (uint64_t)header->syssize * 16;
    if (kernel_size == 0 || *setup_size >= size ||
        kernel_size > size - *setup_size + 15)
        return error_msg("damaged Linux kernel: the file is incomplete");
    return 0;
}

/* Put the initramfs as high as possible, away from the growing kernel. */
static int load_initrd(struct vm *vm, const char *path, uint64_t kernel_end,
                       struct setup_header *header)
{
    uint8_t *data;
    size_t size;
    uint64_t top = vm->ram_size < MAPPED_END ? vm->ram_size : MAPPED_END;
    if (top > (uint64_t)header->initrd_addr_max + 1)
        top = (uint64_t)header->initrd_addr_max + 1;

    if (boot_read_file("initramfs", path, 1, top, &data, &size) < 0)
        return -1;
    uint64_t address = (top - size) & ~(PAGE - 1);
    if (address < kernel_end) {
        free(data);
        return error_msg("not enough memory for the kernel and the initramfs: "
                         "use a larger --mem");
    }
    memcpy(vm->ram + address, data, size);
    free(data);
    header->ramdisk_image = (uint32_t)address;
    header->ramdisk_size = (uint32_t)size;
    return 0;
}

/* Our options, then where the devices are, then the user's own options. */
static int write_cmdline(struct vm *vm, const char *extra,
                         const struct setup_header *header)
{
    char *target = (char *)vm->ram + GUEST_CMDLINE_ADDR;
    size_t limit = GUEST_CMDLINE_MAX;
    if (header->cmdline_size + 1ull < limit)
        limit = header->cmdline_size + 1ull;

    int length = snprintf(target, limit, "%s", base_cmdline);
    for (unsigned i = 0; i < vm->device_count && (size_t)length < limit; i++)
        length += snprintf(target + length, limit - (size_t)length,
                           " virtio_mmio.device=4K@0x%x:%u",
                           VIRTIO_ADDR + i * VIRTIO_STEP, vm_device_irq(i));
    if ((size_t)length < limit && *extra)
        length += snprintf(target + length, limit - (size_t)length, " %s",
                           extra);
    if ((size_t)length >= limit)
        return error_msg("the command line is too long");
    return 0;
}

int linux_load(struct vm *vm, const uint8_t *image, size_t size,
               const char *initrd, const char *cmdline, uint64_t *entry)
{
    struct boot_params params;               /* Linux calls it "zero page" */
    memset(&params, 0, sizeof params);
    struct setup_header *header = &params.hdr;
    size_t setup_size = 0;

    if (read_header(image, size, header, &setup_size) < 0)
        return -1;

    /* Load the kernel where it prefers to be. It unpacks itself there and
     * needs init_size bytes, all of it RAM that our page tables cover. */
    size_t kernel_size = size - setup_size;
    uint64_t start = header->pref_address;
    uint64_t space = header->init_size > kernel_size ? header->init_size
                                                     : kernel_size;
    if (start > MAPPED_END || space > MAPPED_END - start ||
        start + space > vm->ram_size)
        return error_msg("this Linux kernel needs at least %llu MB of memory",
                         (unsigned long long)((start + space) >> 20) + 1);
    uint64_t end = start + space;
    memcpy(vm->ram + start, image + setup_size, kernel_size);

    if (initrd && load_initrd(vm, initrd, end, header) < 0)
        return -1;
    if (write_cmdline(vm, cmdline, header) < 0)
        return -1;
    write_mp_table(vm);

    header->type_of_loader = 0xFF;           /* "not a registered loader" */
    header->cmd_line_ptr = GUEST_CMDLINE_ADDR;
    params.e820_table[0] = (struct boot_e820_entry){
        .addr = 0, .size = LOW_RAM_END, .type = 1 };           /* 1: RAM */
    params.e820_table[1] = (struct boot_e820_entry){
        .addr = LOW_RAM_END, .size = 0xA0000 - LOW_RAM_END, .type = 2 };
    params.e820_table[2] = (struct boot_e820_entry){
        .addr = HIGH_RAM_START, .size = vm->ram_size - HIGH_RAM_START,
        .type = 1 };
    params.e820_entries = 3;
    memcpy(vm->ram + GUEST_BOOT_ADDR, &params, sizeof params);

    *entry = start + ENTRY_64;
    return 0;
}
