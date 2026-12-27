/*
 * Disks for the lab. One image file becomes one loop device, and on top of it
 * each host has a layer of its own (Linux calls that the device mapper). All
 * hosts see the same data, but each layer can be made slow separately.
 */
#ifndef LAB_DM_H
#define LAB_DM_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

/* Give a file a device. Returns the open device, or -1. When nobody uses it
 * any more, it disappears by itself. */
int  loop_create(int file, const char *name, char *path, size_t size,
                 uint64_t *sectors);

/* All of these return false and set errno if they fail. */
bool dm_create(const char *name, dev_t *device);
/* What the layer does from the next dm_resume on. "ms" is added to every
 * request. */
bool dm_load(const char *name, const char *loop, uint64_t sectors, unsigned ms);
bool dm_resume(const char *name);
bool dm_suspend(const char *name);           /* requests have to wait */
bool dm_remove(const char *name);
bool dm_is_open(const char *name);
/* Call "found" for each layer whose name starts like this. Returns how many. */
unsigned dm_each(const char *prefix, void (*found)(const char *name));

#endif
