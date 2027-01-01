/*
 * Copies a disk image into the folder of the lab. The original may have taken
 * somebody an hour to make, so it is only read.
 *
 * The copy has no name until it is complete. So whatever ends this program,
 * Linux removes what is there, and nobody can use half an image.
 */
#define _GNU_SOURCE
#include "cli.h"
#include "lab.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <unistd.h>

#define STEP (32 << 20)                      /* then look if it should stop */

static volatile sig_atomic_t stopped;
static void stop_copy(int number)
{
    (void)number;
    stopped = 1;
}

/* Holes need no space, and stay holes. */
static unsigned long long used_bytes(const struct stat *st)
{
    return (unsigned long long)st->st_blocks * 512;
}

int lab_open_image(const char *path, const char **why)
{
    char real[PATH_MAX];
    struct stat st;
    /* A link must not lead to another kind of file. */
    size_t n = realpath(path, real) ? strlen(real) : 0;
    int fd = n > 4 && strcmp(real + n - 4, ".img") == 0
                 ? open(real, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW)
                 : -1;
    *why = NULL;
    if (fd < 0 || fstat(fd, &st) < 0 || !S_ISREG(st.st_mode))
        *why = "this disk image cannot be read";
    else if (st.st_size == 0 || st.st_size % 512)
        *why = "this file is not a disk image";
    /* A VM that may write has this lock alone, and the lab has it for its
     * disks. While we have it, no such VM can start. */
    else if (flock(fd, LOCK_SH | LOCK_NB) < 0)
        *why = "a VM or the lab is using this image. Stop the VM first";
    else
        *why = lab_space_error("the copy needs", used_bytes(&st));
    if (!*why)
        return fd;
    if (fd >= 0)
        close(fd);
    return -1;
}

/* One part without holes. Returns false after an error, or a stop. */
static bool copy_part(int in, int out, off_t from, off_t end,
                      unsigned long long *done, unsigned long long all)
{
    if (lseek(out, from, SEEK_SET) < 0)
        return false;
    while (from < end) {
        size_t size = end - from < STEP ? (size_t)(end - from) : STEP;
        ssize_t n = sendfile(out, in, &from, size);
        if (n == 0)
            errno = EIO;                     /* somebody has cut the image */
        if (n <= 0 && !(n < 0 && errno == EINTR))
            return false;
        unsigned long long steps = *done / STEP;
        *done += n > 0 ? (unsigned long long)n : 0;
        if (*done / STEP == steps)
            continue;                        /* many parts are very small */
        /* Otherwise Linux only collects it, and the end takes very long. */
        if (fdatasync(out) < 0)
            return false;
        printf("Copying the image: %llu of %llu MB%s\r", *done >> 20,
               all >> 20, isatty(1) ? "\033[K" : "");
        fflush(stdout);
        if (stopped)
            return false;
    }
    return true;
}

static bool copy_all(int in, int out)
{
    struct stat st;
    unsigned long long done = 0;
    if (fstat(in, &st) < 0)
        return false;
    /* Some file systems can share the content until somebody changes it. */
    if (ioctl(out, FICLONE, in) == 0)
        return true;
    if (ftruncate(out, st.st_size) < 0)
        return false;
    for (off_t at = 0; at < st.st_size;) {
        off_t from = lseek(in, at, SEEK_DATA);
        if (from < 0 && errno == ENXIO)
            break;                           /* only a hole is left */
        if (from < 0)
            return false;
        off_t end = lseek(in, from, SEEK_HOLE);
        if (end < 0 || !copy_part(in, out, from, end, &done, used_bytes(&st)))
            return false;
        at = end;
    }
    return fdatasync(out) == 0;
}

int lab_copy_image(const char *from, const char *to)
{
    char folder[PATH_MAX], unnamed[64];
    const char *why;
    struct stat st;
    snprintf(folder, sizeof folder, "%.*s", (int)(strrchr(to, '/') - to), to);
    if (lstat(to, &st) == 0)
        return fail(EXIT_REFUSED, "there is a file %s already", to);
    int in = lab_open_image(from, &why);
    if (in < 0)
        return fail(EXIT_REFUSED, "%s", why);
    int out = open(folder, O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
    if (out < 0) {
        int error = errno;
        close(in);
        return fail(EXIT_FAILED, "cannot write into %s: %s", folder,
                    strerror(error));
    }
    signal(SIGTERM, stop_copy);              /* programs that we start later
                                              * do not get this one */
    bool ok = copy_all(in, out) && !stopped;
    snprintf(unnamed, sizeof unnamed, "/proc/self/fd/%d", out);
    ok = ok && linkat(AT_FDCWD, unnamed, AT_FDCWD, to, AT_SYMLINK_FOLLOW) == 0;
    int error = errno;
    close(out);
    close(in);
    if (stopped && !ok)
        return fail(EXIT_FAILED, "the copy was stopped, and nothing of it is "
                                 "left");
    return ok ? EXIT_OK : fail(EXIT_FAILED, "cannot copy the image: %s",
                               strerror(error));
}
