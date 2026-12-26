/* Build tool, runs on Linux: writes the checksum into the image header. */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vmm_abi.h"

int main(int argc, char **argv)
{
    static uint8_t image[GUEST_KERNEL_LIMIT - GUEST_KERNEL_ADDR];
    if (argc != 2) {
        fprintf(stderr, "usage: %s IMAGE\n", argv[0]);
        return 2;
    }

    FILE *file = fopen(argv[1], "r+b");
    if (!file) {
        perror(argv[1]);
        return 1;
    }
    size_t size = fread(image, 1, sizeof image, file);
    struct vmm_image_header header;
    if (size < sizeof header || !feof(file)) {
        /* feof: we asked for more than the file has, so it all fitted */
        fprintf(stderr, "%s: impossible size\n", argv[1]);
        fclose(file);
        return 1;
    }
    memcpy(&header, image, sizeof header);
    if (memcmp(header.magic, VMM_IMAGE_MAGIC, sizeof header.magic) != 0 ||
        header.file_size != size) {
        fprintf(stderr, "%s: the header does not match the file\n", argv[1]);
        fclose(file);
        return 1;
    }

    memset(image + offsetof(struct vmm_image_header, crc32), 0, 4);
    uint32_t crc = vmm_crc32(0, image, size);
    if (fseek(file, offsetof(struct vmm_image_header, crc32), SEEK_SET) != 0 ||
        fwrite(&crc, sizeof crc, 1, file) != 1 || fclose(file) != 0) {
        perror(argv[1]);
        return 1;
    }
    printf("%s: %zu bytes, checksum %08x\n", argv[1], size, crc);
    return 0;
}
