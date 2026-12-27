/* See dm.h. It talks to the kernel directly, so no other program is needed. */
#define _GNU_SOURCE
#include "dm.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/dm-ioctl.h>
#include <linux/loop.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#define SECTOR 512u
#define BUFFER 65536u

/* The desktop shall not look into these disks or show them. The upper half of
 * the event number carries that wish to udev. */
#define NO_UDEV (0x000Fu << 16)

int loop_create(int file, const char *name, char *path, size_t size,
                uint64_t *sectors)
{
    struct loop_config config;
    off_t bytes = lseek(file, 0, SEEK_END);
    int control = open("/dev/loop-control", O_RDWR | O_CLOEXEC);
    if (control < 0 || bytes < SECTOR) {
        if (control >= 0)
            close(control);
        errno = control < 0 ? errno : EINVAL;
        return -1;
    }
    memset(&config, 0, sizeof config);
    config.fd = (uint32_t)file;
    config.block_size = SECTOR;
    config.info.lo_flags = LO_FLAGS_AUTOCLEAR | LO_FLAGS_DIRECT_IO;
    snprintf((char *)config.info.lo_file_name, LO_NAME_SIZE, "vmm-lab %s",
             name);
    int device = -1;
    /* Another program may take the free number before we do. */
    for (unsigned i = 0; i < 20 && device < 0; i++) {
        int number = ioctl(control, LOOP_CTL_GET_FREE);
        if (number < 0)
            break;
        snprintf(path, size, "/dev/loop%d", number);
        for (unsigned wait = 0; wait < 50; wait++) {     /* udev makes it */
            device = open(path, O_RDWR | O_CLOEXEC);
            if (device >= 0 || errno != ENOENT)
                break;
            nanosleep(&(struct timespec){ .tv_nsec = 10000000 }, NULL);
        }
        if (device < 0)
            break;
        if (ioctl(device, LOOP_CONFIGURE, &config) == 0)
            break;
        int error = errno;
        close(device);
        device = -1;
        errno = error;
        if (error == EINVAL && (config.info.lo_flags & LO_FLAGS_DIRECT_IO))
            config.info.lo_flags &= ~(uint32_t)LO_FLAGS_DIRECT_IO;
        else if (error != EBUSY)
            break;
    }
    int error = errno;
    close(control);
    errno = error;
    *sectors = (uint64_t)bytes / SECTOR;
    return device;
}

/* ---- The device mapper --------------------------------------------------- */

static bool call(unsigned long request, const char *name, uint32_t flags,
                 const char *target, uint64_t sectors, const char *parameters,
                 struct dm_ioctl *answer)
{
    static int control = -1;
    if (control < 0)
        control = open("/dev/mapper/control", O_RDWR | O_CLOEXEC);
    if (control < 0)
        return false;
    union {
        struct dm_ioctl io;
        uint8_t bytes[4096];
    } u;
    memset(&u, 0, sizeof u);
    u.io.version[0] = DM_VERSION_MAJOR;
    u.io.data_size = sizeof u;
    u.io.data_start = sizeof u.io;
    u.io.flags = flags;
    u.io.event_nr = NO_UDEV;
    snprintf(u.io.name, sizeof u.io.name, "%s", name);
    if (target) {
        struct dm_target_spec spec;
        memset(&spec, 0, sizeof spec);
        spec.length = sectors;
        snprintf(spec.target_type, sizeof spec.target_type, "%s", target);
        size_t length = strlen(parameters) + 1;
        spec.next = (uint32_t)((sizeof spec + length + 7) / 8 * 8);
        memcpy(u.bytes + sizeof u.io, &spec, sizeof spec);
        memcpy(u.bytes + sizeof u.io + sizeof spec, parameters, length);
        u.io.target_count = 1;
    }
    if (ioctl(control, request, &u) < 0)
        return false;
    if (answer)
        *answer = u.io;
    return true;
}

bool dm_create(const char *name, dev_t *device)
{
    struct dm_ioctl answer;
    if (!call(DM_DEV_CREATE, name, 0, NULL, 0, NULL, &answer))
        return false;
    *device = makedev((answer.dev >> 8) & 0xFFF,
                      (answer.dev & 0xFF) | ((answer.dev >> 12) & 0xFFF00));
    return true;
}

bool dm_load(const char *name, const char *loop, uint64_t sectors, unsigned ms)
{
    char parameters[128];
    snprintf(parameters, sizeof parameters, ms ? "%s 0 %u" : "%s 0", loop, ms);
    return call(DM_TABLE_LOAD, name, 0, ms ? "delay" : "linear", sectors,
                parameters, NULL);
}

bool dm_resume(const char *name)
{
    return call(DM_DEV_SUSPEND, name, 0, NULL, 0, NULL, NULL);
}

bool dm_suspend(const char *name)
{
    return call(DM_DEV_SUSPEND, name, DM_SUSPEND_FLAG | DM_SKIP_LOCKFS_FLAG,
                NULL, 0, NULL, NULL);
}

bool dm_remove(const char *name)
{
    /* Somebody may still be closing it. */
    for (unsigned i = 0; i < 100; i++) {
        if (call(DM_DEV_REMOVE, name, 0, NULL, 0, NULL, NULL))
            return true;
        if (errno != EBUSY)
            return errno == ENXIO;           /* it is gone already */
        nanosleep(&(struct timespec){ .tv_nsec = 20000000 }, NULL);
    }
    errno = EBUSY;
    return false;
}

bool dm_is_open(const char *name)
{
    struct dm_ioctl answer;
    return call(DM_DEV_STATUS, name, 0, NULL, 0, NULL, &answer) &&
           answer.open_count > 0;
}

unsigned dm_each(const char *prefix, void (*found)(const char *name))
{
    int control = open("/dev/mapper/control", O_RDWR | O_CLOEXEC);
    struct dm_ioctl *io = calloc(1, BUFFER);
    unsigned count = 0;
    if (control >= 0 && io) {
        io->version[0] = DM_VERSION_MAJOR;
        io->data_size = BUFFER;
        io->data_start = sizeof *io;
        if (ioctl(control, DM_LIST_DEVICES, io) == 0 &&
            !(io->flags & DM_BUFFER_FULL_FLAG)) {
            struct dm_name_list *list =
                (struct dm_name_list *)((char *)io + io->data_start);
            while (list->dev) {
                if (strncmp(list->name, prefix, strlen(prefix)) == 0) {
                    count++;
                    if (found)
                        found(list->name);
                }
                if (!list->next)
                    break;
                list = (struct dm_name_list *)((char *)list + list->next);
            }
        }
    }
    free(io);
    if (control >= 0)
        close(control);
    return count;
}
