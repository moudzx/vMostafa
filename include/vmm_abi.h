/*
 * The contract between the hypervisor and our test OS.
 * Both sides include this file, so they cannot disagree.
 */
#ifndef VMM_ABI_H
#define VMM_ABI_H

#include <stdint.h>

/* ---- Guest physical memory map ------------------------------------------ */

#define GUEST_GDT_ADDR      0x00000500u  /* segment table, built by the host  */
#define GUEST_BOOT_ADDR     0x00007000u  /* struct vmm_boot_info              */
#define GUEST_STACK_TOP     0x00008FF0u  /* stack used for the first moments  */
#define GUEST_PML4_ADDR     0x00009000u  /* first page tables: 3 pages        */
#define GUEST_CMDLINE_ADDR  0x00020000u  /* command line text                 */
#define GUEST_CMDLINE_MAX   4096u        /* including the final zero byte     */
#define GUEST_KERNEL_ADDR   0x00100000u  /* the kernel image, at 1 MB         */
#define GUEST_KERNEL_LIMIT  0x00400000u  /* the test OS must end below 4 MB   */

/* Virtio devices: each has one page of registers and one interrupt line. */
#define VIRTIO_ADDR         0xD0000000u
#define VIRTIO_STEP         0x1000u
#define VIRTIO_MOST         5u
#define VIRTIO_IRQS         { 5, 6, 7, 9, 10 }

/* ---- I/O ports ---------------------------------------------------------- */

#define PORT_SERIAL         0x3F8        /* 0x3F8 to 0x3FF, text output       */
#define PORT_RESULT         0x600        /* 1 byte: 0 = passed, else failed   */
#define PORT_HYPERCALL      0x604        /* 4 bytes: address of the request   */

#define RESULT_PASS         0x00
#define RESULT_FAIL         0x01
#define RESULT_CRASH        0xFF

/* ---- Information given to the kernel at startup (RSI points to it) ------- */

#define VMM_BOOT_MAGIC      0x544F4F424D4D56ull   /* "VMMBOOT" */

struct vmm_boot_info {
    uint64_t magic;
    uint64_t ram_size;       /* bytes, a multiple of 2 MB */
    uint64_t cmdline;        /* guest address of the text */
    uint64_t devices;        /* number of virtio devices  */
};

/* ---- Header at the start of the test OS image ---------------------------- */

#define VMM_IMAGE_MAGIC     "VMMTOS01"
#define VMM_IMAGE_VERSION   1u

struct vmm_image_header {
    uint8_t  jump[8];        /* the first instruction jumps over the header */
    char     magic[8];
    uint32_t version;
    uint32_t file_size;      /* bytes in the image file                     */
    uint32_t memory_end;     /* guest address after the last byte in use    */
    uint32_t crc32;          /* of the whole file, with this field as zero  */
};

/* ---- Hypercalls ---------------------------------------------------------- */

/*
 * The guest fills in this structure and writes its physical address to
 * PORT_HYPERCALL. The host stores the answer in "result". An I/O port is
 * used because KVM handles the vmcall instruction itself.
 */
struct vmm_hypercall {
    uint64_t number;
    uint64_t arg[3];
    int64_t  result;         /* 0 or more: success. Negative: error. */
};

#define HC_VERSION          1    /* -> interface version                   */
#define HC_TIME_NS          2    /* -> host clock, in nanoseconds          */
#define HC_PRINT            3    /* (address, length) -> bytes printed     */

#define HC_INTERFACE        1    /* the value HC_VERSION returns           */
#define HC_PRINT_MAX        4096u

#define HC_ERR_BAD_ADDRESS  (-14)
#define HC_ERR_BAD_ARGUMENT (-22)
#define HC_ERR_UNKNOWN      (-38)

/* ---- CRC-32, used to detect damaged images ------------------------------- */

static inline uint32_t vmm_crc32(uint32_t crc, const void *data, uint64_t size)
{
    const uint8_t *p = (const uint8_t *)data;
    crc = ~crc;
    while (size--) {
        crc ^= *p++;
        for (int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

_Static_assert(sizeof(struct vmm_boot_info) == 32, "shared format");
_Static_assert(sizeof(struct vmm_image_header) == 32, "shared format");
_Static_assert(sizeof(struct vmm_hypercall) == 40, "shared format");

#endif
