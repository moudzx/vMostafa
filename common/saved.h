/*
 * The file format of a saved VM. Live migration will send the same data over
 * the network.
 *
 *   header | section | section | ... | END section
 *
 * Each section has a type, a length, and checksums over its header and its
 * content. The END section has the number of sections and a checksum over all
 * their headers. So damage is always noticed, also a missing section.
 */
#ifndef SAVED_H
#define SAVED_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/uio.h>

#define SAVED_MAGIC     "VMMSAVED"
#define SAVED_VERSION   1u

struct saved_header {
    char     magic[8];
    uint32_t version;
    uint32_t crc;                    /* of this header, with crc = 0 */
};

struct saved_section {
    uint32_t type;
    uint16_t version;                /* of the content                 */
    uint16_t flags;
    uint64_t length;                 /* of the content                 */
    uint32_t crc;                    /* of the content                 */
    uint32_t header_crc;             /* of this, with header_crc = 0   */
};

#define SAVED_REQUIRED  1u           /* refuse the file if it is not known */

enum saved_type {
    SAVED_VM_CONFIG = 1,             /* text for the vmm command, optional */
    SAVED_CONFIG    = 2,             /* memory size, CPU features          */
    SAVED_DISKS     = 3,             /* struct saved_disk for each one     */
    SAVED_MEMORY    = 4,             /* address, then the data. Many.      */
    SAVED_VCPU      = 5,
    SAVED_PLATFORM  = 6,             /* interrupt chips, timer, clock      */
    SAVED_SERIAL    = 7,
    SAVED_DEVICE    = 8,             /* one for each virtio device         */
    SAVED_END       = 255,
};

/* The CPU features follow it. */
struct saved_config {
    uint64_t ram_size;
    uint32_t guest;                  /* enum guest_type in core/vm.h */
    uint32_t device_count;           /* the disks, and the network card */
    uint32_t pci_address, tsc_khz;
    uint32_t cpuid_count, reserved;
};

/* What a disk must look like to belong to this saved VM. */
struct saved_disk {
    uint64_t size;
    int64_t  mtime_s, mtime_ns;      /* of the original file */
    uint32_t copied;                 /* 1: there is a copy next to the file */
    uint32_t copy_crc;
};

struct saved_end {
    uint32_t sections;
    uint32_t headers_crc;
};

uint32_t crc32c(uint32_t crc, const void *data, size_t size);

/* All functions below return 0 or -1. After -1, "error" says what is wrong. */

struct saved_writer {
    int         fd;
    uint32_t    sections, headers_crc;
    uint64_t    bytes;
    const char *error;
};
int saved_write_start(struct saved_writer *w, int fd);
int saved_write(struct saved_writer *w, enum saved_type type, uint16_t flags,
                const struct iovec *pieces, unsigned count);
int saved_write_end(struct saved_writer *w);

struct saved_reader {
    int         fd;
    uint32_t    sections, headers_crc;
    struct saved_section section;    /* the current one */
    uint32_t    crc;                 /* of the content that was read so far */
    uint64_t    left;                /* of the content */
    const char *error;
};
int saved_read_start(struct saved_reader *r, int fd);
int saved_next(struct saved_reader *r);
int saved_read(struct saved_reader *r, void *data, size_t size);
int saved_finish(struct saved_reader *r);    /* after the whole content */
int saved_skip(struct saved_reader *r);
int saved_check_end(struct saved_reader *r); /* content of the END section */

/*
 * Copy a disk image. Blocks of zeros become holes. The checksum does not
 * depend on where the holes are. "to" may be -1 to calculate only that.
 */
int saved_copy_disk(int from, int to, uint64_t size, uint32_t *crc);

/* The name of the copy of a disk: "FILE.disk1" */
void saved_disk_path(const char *file, unsigned index, char *path, size_t size);

#endif
