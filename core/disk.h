/* A virtual disk. See disk.c. */
#ifndef DISK_H
#define DISK_H

#include "vm.h"

struct disk;
struct virtio_device;

struct disk *disk_create(struct vm *vm, const char *path, bool read_only,
                         uint64_t address, unsigned irq);
void disk_destroy(struct disk *disk);
struct virtio_device *disk_device(struct disk *disk);
bool disk_is_idle(struct disk *disk);
void disk_count_bytes(struct disk *disk, uint64_t *read_bytes,
                      uint64_t *written_bytes);

#endif
