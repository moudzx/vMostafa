/* A virtual disk. See disk.c. */
#ifndef DISK_H
#define DISK_H

#include "saved.h"
#include "vm.h"

struct disk;
struct virtio_device;

struct disk *disk_create(struct vm *vm, const char *path, bool read_only,
                         uint64_t address, unsigned irq);
void disk_destroy(struct disk *disk);
struct virtio_device *disk_device(struct disk *disk);
bool disk_is_idle(struct disk *disk);
bool disk_is_read_only(const struct disk *disk);
uint64_t disk_size(const struct disk *disk);
int  disk_file(const struct disk *disk);     /* the open image file */
/* Save everything, then tell size and time of the last change. */
int  disk_describe(struct disk *disk, struct saved_disk *info);
/* Only one VM may use a disk. During a migration, the right to use it moves
 * from one process to the other. */
int  disk_lock(struct disk *disk);
void disk_unlock(struct disk *disk);
void disk_forget_cache(struct disk *disk);
void disk_count_bytes(struct disk *disk, uint64_t *read_bytes,
                      uint64_t *written_bytes);

#endif
