/*
 * Damages a saved VM, to test that such files are refused.
 *
 *   damage FROM TO SEED            as a broken disk or a lost part would:
 *                                  the checksums are wrong afterwards
 *   damage FROM TO SEED hostile    as an attacker would: wrong content, but
 *                                  every checksum is correct
 *
 * It prints what it did. The same seed always does the same.
 */
#define _GNU_SOURCE
#include "saved.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MOST_SECTIONS 65536u

static uint8_t *file;
static size_t size;
static size_t start[MOST_SECTIONS];          /* where each section begins */
static unsigned count;
static uint64_t state;

static void die(const char *what)
{
    fprintf(stderr, "damage: %s\n", what);
    exit(1);
}

static uint64_t draw(uint64_t below)
{
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return (state * 0x2545F4914F6CDD1Dull >> 16) % below;
}

static struct saved_section get(unsigned i)
{
    struct saved_section s;
    memcpy(&s, file + start[i], sizeof s);
    return s;
}

static size_t length_of(unsigned i)
{
    return sizeof(struct saved_section) + (size_t)get(i).length;
}

static void load(const char *name)
{
    FILE *f = fopen(name, "rb");
    if (!f || fseek(f, 0, SEEK_END) < 0)
        die("cannot open the file");
    size = (size_t)ftell(f);
    rewind(f);
    file = malloc(size * 2 + 1024);          /* some changes add content */
    if (!file || fread(file, 1, size, f) != size)
        die("cannot read the file");
    fclose(f);
    size_t at = sizeof(struct saved_header);
    while (at + sizeof(struct saved_section) <= size &&
           count < MOST_SECTIONS) {
        start[count] = at;
        at += length_of(count++);
    }
    if (at != size || count < 5)
        die("this is not a saved VM");
}

/* Make all checksums correct again. */
static void repair(void)
{
    struct saved_header *h = (struct saved_header *)file;
    h->crc = 0;
    h->crc = crc32c(0, h, sizeof *h);
    uint32_t headers = 0;
    for (unsigned i = 0; i < count; i++) {
        struct saved_section s = get(i);
        uint8_t *content = file + start[i] + sizeof s;
        if (i == count - 1 && s.length == sizeof(struct saved_end)) {
            struct saved_end end = { .sections = i, .headers_crc = headers };
            memcpy(content, &end, sizeof end);
        }
        s.crc = crc32c(0, content, (size_t)s.length);
        s.header_crc = 0;
        s.header_crc = crc32c(0, &s, sizeof s);
        memcpy(file + start[i], &s, sizeof s);
        headers = crc32c(headers, &s, sizeof s);
    }
}

static void break_it(void)
{
    unsigned i = (unsigned)draw(count - 1);
    size_t at, n;
    switch (draw(8)) {
    case 0:
        size = draw(size);
        printf("cut off after %zu bytes\n", size);
        break;
    case 1:
    case 2:
        at = draw(size);
        file[at] ^= (uint8_t)(1u << draw(8));
        printf("one wrong bit at %zu\n", at);
        break;
    case 3:
        at = draw(size - 512);
        for (n = 0; n < 512; n++)
            file[at + n] ^= (uint8_t)(draw(255) + 1);
        printf("512 wrong bytes at %zu\n", at);
        break;
    case 4:
        n = draw(1000) + 1;
        memmove(file + size, file, n);
        size += n;
        printf("%zu more bytes at the end\n", n);
        break;
    case 5:
        n = length_of(i);
        memmove(file + start[i], file + start[i] + n, size - start[i] - n);
        size -= n;
        printf("section %u is missing\n", i);
        break;
    case 6:
        n = length_of(i);
        memmove(file + start[i] + n, file + start[i], size - start[i]);
        size += n;
        printf("section %u is there twice\n", i);
        break;
    default: {
        struct saved_header *h = (struct saved_header *)file;
        h->version = (uint32_t)draw(1000) + SAVED_VERSION + 1;
        h->crc = 0;
        h->crc = crc32c(0, h, sizeof *h);
        printf("version %u\n", h->version);
    }
    }
}

static void attack(void)
{
    static const uint64_t special[] = {
        0, 1, 0xFF, 0xFFFF, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 1ull << 47,
        1ull << 63, ~0ull, ~0ull - 4095, 0xFFF, 0x1000, 0xC0000000,
    };
    /* Mostly the small sections. In the memory, any byte is allowed. */
    unsigned small[64], found = 0;
    for (unsigned i = 0; i < count && found < 64; i++)
        if (get(i).type != SAVED_MEMORY)
            small[found++] = i;
    unsigned i = draw(8) ? small[draw(found)] : (unsigned)draw(count);
    struct saved_section s = get(i);
    uint8_t *content = file + start[i] + sizeof s;
    size_t length = (size_t)s.length;
    unsigned kind = (unsigned)draw(8);

    printf("section %u of type %u: ", i, s.type);
    if (kind == 0) {
        s.type = (uint32_t)draw(12);
        printf("now type %u\n", s.type);
    } else if (kind == 1 && length > 0) {
        size_t less = draw(length) + 1, rest = start[i] + sizeof s + length;
        memmove(file + rest - less, file + rest, size - rest);
        size -= less;
        s.length -= less;
        for (unsigned k = i + 1; k < count; k++)
            start[k] -= less;
        printf("%zu bytes shorter\n", less);
    } else {
        /* The start of a section has the counts, sizes and addresses. */
        size_t area = draw(2) && length > 128 ? 128 : length;
        for (uint64_t k = draw(4) + 1; k > 0 && length >= 8; k--) {
            size_t at = draw(area);
            if (kind < 5) {
                uint64_t value = special[draw(sizeof special / 8)];
                at = at / 4 * 4;
                at = at > length - 8 ? length - 8 : at;
                memcpy(content + at, &value, draw(2) ? 8 : 4);
            } else {
                content[at] = (uint8_t)draw(256);
            }
            printf("%zu ", at);
        }
        printf("changed\n");
    }
    memcpy(file + start[i], &s, sizeof s);
    repair();
}

int main(int argc, char **argv)
{
    bool hostile = argc == 5 && strcmp(argv[4], "hostile") == 0;
    if (argc != 4 && !hostile)
        die("usage: damage FROM TO SEED [hostile]");
    load(argv[1]);
    state = strtoull(argv[3], NULL, 10) * 0x9E3779B97F4A7C15ull | 1;
    for (unsigned i = 0; i < 5; i++)
        draw(2);
    if (hostile)
        attack();
    else
        break_it();
    FILE *f = fopen(argv[2], "wb");
    if (!f || fwrite(file, 1, size, f) != size || fclose(f) != 0)
        die("cannot write the file");
    free(file);
    return 0;
}
