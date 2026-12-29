/* Reading and writing the format of saved VMs. See saved.h. */
#define _GNU_SOURCE
#include "saved.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---- Checksum ------------------------------------------------------------ */

/* CRC-32C, because CPUs since 2008 have an instruction for it. */
__attribute__((target("sse4.2")))
static uint32_t crc_hardware(uint32_t crc, const uint8_t *p, size_t size)
{
    uint64_t c = crc;
    for (; size >= 8; size -= 8, p += 8) {
        uint64_t value;
        memcpy(&value, p, 8);
        c = __builtin_ia32_crc32di(c, value);
    }
    for (; size > 0; size--)
        c = __builtin_ia32_crc32qi((uint32_t)c, *p++);
    return (uint32_t)c;
}

static uint32_t crc_software(uint32_t crc, const uint8_t *p, size_t size)
{
    while (size--) {
        crc ^= *p++;
        for (int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1u)));
    }
    return crc;
}

uint32_t crc32c(uint32_t crc, const void *data, size_t size)
{
    return ~(__builtin_cpu_supports("sse4.2")
                 ? crc_hardware(~crc, data, size)
                 : crc_software(~crc, data, size));
}

/* ---- Writing ------------------------------------------------------------- */

static int write_all(struct saved_writer *w, const void *data, size_t size)
{
    const uint8_t *p = data;
    while (size > 0) {
        size_t part = size < (1u << 30) ? size : 1u << 30;
        ssize_t n = write(w->fd, p, part);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            w->error = n < 0 ? strerror(errno) : "nothing was written";
            return -1;
        }
        p += n;
        size -= (size_t)n;
        w->bytes += (uint64_t)n;
    }
    return 0;
}

int saved_write_start(struct saved_writer *w, int fd)
{
    *w = (struct saved_writer){ .fd = fd };
    struct saved_header h = { .version = SAVED_VERSION };
    memcpy(h.magic, SAVED_MAGIC, sizeof h.magic);
    h.crc = crc32c(0, &h, sizeof h);
    return write_all(w, &h, sizeof h);
}

int saved_write(struct saved_writer *w, enum saved_type type, uint16_t flags,
                const struct iovec *pieces, unsigned count)
{
    struct saved_section s = { .type = type, .version = 1, .flags = flags };
    for (unsigned i = 0; i < count; i++) {
        s.length += pieces[i].iov_len;
        s.crc = crc32c(s.crc, pieces[i].iov_base, pieces[i].iov_len);
    }
    s.header_crc = crc32c(0, &s, sizeof s);
    if (type != SAVED_END) {
        w->sections++;
        w->headers_crc = crc32c(w->headers_crc, &s, sizeof s);
    }
    if (write_all(w, &s, sizeof s) < 0)
        return -1;
    for (unsigned i = 0; i < count; i++)
        if (write_all(w, pieces[i].iov_base, pieces[i].iov_len) < 0)
            return -1;
    return 0;
}

int saved_write_end(struct saved_writer *w)
{
    struct saved_end end = { w->sections, w->headers_crc };
    struct iovec piece = { &end, sizeof end };
    return saved_write(w, SAVED_END, SAVED_REQUIRED, &piece, 1);
}

/* ---- Reading ------------------------------------------------------------- */

static int read_all(struct saved_reader *r, void *data, size_t size)
{
    uint8_t *p = data;
    while (size > 0) {
        size_t part = size < (1u << 30) ? size : 1u << 30;
        ssize_t n = read(r->fd, p, part);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            r->error = n < 0 ? strerror(errno) : "the file is not complete";
            return -1;
        }
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

int saved_read_start(struct saved_reader *r, int fd)
{
    *r = (struct saved_reader){ .fd = fd };
    struct saved_header h;
    if (read_all(r, &h, sizeof h) < 0)
        return -1;
    if (memcmp(h.magic, SAVED_MAGIC, sizeof h.magic) != 0) {
        r->error = "this is not a saved VM";
        return -1;
    }
    uint32_t crc = h.crc;
    h.crc = 0;
    if (crc != crc32c(0, &h, sizeof h)) {
        r->error = "the file is damaged";
        return -1;
    }
    if (h.version != SAVED_VERSION) {
        r->error = "the file is from another version of vmostafa";
        return -1;
    }
    return 0;
}

int saved_next(struct saved_reader *r)
{
    struct saved_section *s = &r->section;
    if (read_all(r, s, sizeof *s) < 0)
        return -1;
    struct saved_section copy = *s;
    copy.header_crc = 0;
    if (s->header_crc != crc32c(0, &copy, sizeof copy)) {
        r->error = "the file is damaged";
        return -1;
    }
    if (s->type != SAVED_END) {
        r->sections++;
        r->headers_crc = crc32c(r->headers_crc, s, sizeof *s);
    }
    if (s->version != 1 && (s->flags & SAVED_REQUIRED)) {
        r->error = "the file is from a newer version of vmostafa";
        return -1;
    }
    r->left = s->length;
    r->crc = 0;
    return 0;
}

int saved_read(struct saved_reader *r, void *data, size_t size)
{
    if (size > r->left) {
        r->error = "the file is damaged";
        return -1;
    }
    if (read_all(r, data, size) < 0)
        return -1;
    r->crc = crc32c(r->crc, data, size);
    r->left -= size;
    return 0;
}

int saved_finish(struct saved_reader *r)
{
    if (r->left == 0 && r->crc == r->section.crc)
        return 0;
    r->error = "the file is damaged";
    return -1;
}

int saved_skip(struct saved_reader *r)
{
    uint8_t buffer[4096];
    while (r->left > 0)
        if (saved_read(r, buffer, r->left < sizeof buffer
                                      ? (size_t)r->left : sizeof buffer) < 0)
            return -1;
    return saved_finish(r);
}

/* Were all sections there, and is this really the end? */
int saved_check_end(struct saved_reader *r)
{
    struct saved_end end;
    char more;
    if (r->section.length != sizeof end) {
        r->error = "the file is damaged";
        return -1;
    }
    if (saved_read(r, &end, sizeof end) < 0 || saved_finish(r) < 0)
        return -1;
    if (end.sections != r->sections || end.headers_crc != r->headers_crc) {
        r->error = "parts of the file are missing";
        return -1;
    }
    if (read(r->fd, &more, 1) == 1) {
        r->error = "there is something after the end of the file";
        return -1;
    }
    return 0;
}

/* ---- Disks --------------------------------------------------------------- */

#define COPY_BLOCK 65536u

static bool is_zero(const uint8_t *p, size_t size)
{
    return size == 0 || (p[0] == 0 && memcmp(p, p + 1, size - 1) == 0);
}

/* Read or write a whole block at one position of a file. */
static bool move_block(int fd, uint8_t *p, size_t left, uint64_t at, bool out)
{
    while (left > 0) {
        ssize_t n = out ? pwrite(fd, p, left, (off_t)at)
                        : pread(fd, p, left, (off_t)at);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0 || (size_t)n > left) {
            if (n == 0)
                errno = EIO;                 /* the file became shorter */
            return false;
        }
        p += n;
        at += (uint64_t)n;
        left -= (size_t)n;
    }
    return true;
}

int saved_copy_disk(int from, int to, uint64_t size, uint32_t *crc)
{
    int result = -1;
    uint8_t *buffer = malloc(COPY_BLOCK);
    if (!buffer || (to >= 0 && ftruncate(to, (off_t)size) < 0))
        goto out;
    *crc = 0;
    for (uint64_t at = 0; at < size; at += COPY_BLOCK) {
        /* Jump over holes, if the file system can tell where they are. */
        off_t data = lseek(from, (off_t)at, SEEK_DATA);
        if (data < 0 && errno == ENXIO)
            break;                           /* only holes until the end */
        if (data > (off_t)at) {
            at = (uint64_t)data / COPY_BLOCK * COPY_BLOCK;
            if (at >= size)
                break;
        }
        size_t part = size - at < COPY_BLOCK ? (size_t)(size - at) : COPY_BLOCK;
        if (!move_block(from, buffer, part, at, false))
            goto out;
        if (is_zero(buffer, part))
            continue;
        *crc = crc32c(*crc, &at, sizeof at);
        *crc = crc32c(*crc, buffer, part);
        if (to >= 0 && !move_block(to, buffer, part, at, true))
            goto out;
    }
    result = 0;
out:
    free(buffer);
    return result;
}

void saved_disk_path(const char *file, unsigned index, char *path, size_t size)
{
    snprintf(path, size, "%s.disk%u", file, index + 1);
}
