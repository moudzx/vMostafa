/* Running a service in the background: the controller, and one for each host. */
#define _GNU_SOURCE
#include "cli.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>

/* The lock file contains the number of the process. As with VMs, the kernel
 * releases the lock whatever happens to the process. */
int daemon_lock(const char *path)
{
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0)
        return fail(EXIT_FAILED, "cannot open %s: %s", path, strerror(errno));
    /* Somebody who only looks holds it for a moment. */
    for (unsigned i = 0; flock(fd, LOCK_EX | LOCK_NB) < 0; i++) {
        if (i == 20)
            return fail(EXIT_REFUSED, "it is already running");
        nanosleep(&(struct timespec){ .tv_nsec = 10000000 }, NULL);
    }
    char text[32];
    int n = snprintf(text, sizeof text, "%d\n", getpid());
    if (ftruncate(fd, 0) < 0 || pwrite(fd, text, (size_t)n, 0) != n)
        return fail(EXIT_FAILED, "cannot write %s", path);
    return 0;                                /* open until the process ends */
}

/* Returns the number of the process, or 0 if it does not run. */
int daemon_pid(const char *path)
{
    char text[32] = "";
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return 0;
    bool running = flock(fd, LOCK_SH | LOCK_NB) < 0 && errno == EWOULDBLOCK;
    if (pread(fd, text, sizeof text - 1, 0) < 0)
        text[0] = '\0';
    close(fd);
    return running ? atoi(text) : 0;
}

int daemon_stop(const char *path)
{
    int pid = daemon_pid(path);
    if (pid <= 1)
        return fail(EXIT_NOT_FOUND, "it is not running");
    kill(pid, SIGTERM);
    for (unsigned i = 0; i < 250; i++) {
        if (daemon_pid(path) == 0)
            return EXIT_OK;
        nanosleep(&(struct timespec){ .tv_nsec = 20000000 }, NULL);
    }
    return fail(EXIT_FAILED, "it does not stop");
}

/*
 * Continue in the background. Returns in the new process only. The old one
 * waits for daemon_ready, or for the end of the new one, and exits.
 */
static int ready_fd = -1, log_fd = -1;
const char *daemon_greeting;                 /* printed when it is ready */

int daemon_start(const char *log)
{
    int ready[2];
    if (pipe2(ready, O_CLOEXEC) < 0)
        return fail(EXIT_FAILED, "pipe: %s", strerror(errno));
    fflush(NULL);
    pid_t child = fork();
    if (child < 0)
        return fail(EXIT_FAILED, "fork: %s", strerror(errno));
    if (child > 0) {
        char byte;
        ssize_t n;
        close(ready[1]);
        do
            n = read(ready[0], &byte, 1);
        while (n < 0 && errno == EINTR);
        if (n == 1 && byte == EXIT_OK && daemon_greeting) {
            fputs(daemon_greeting, stdout);
            fflush(stdout);
        }
        _exit(n == 1 ? byte : EXIT_FAILED);
    }
    setsid();
    close(ready[0]);
    ready_fd = ready[1];
    int null = open("/dev/null", O_RDWR | O_CLOEXEC);
    int file = open(log, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (null < 0 || file < 0)
        return fail(EXIT_FAILED, "cannot write %s: %s", log, strerror(errno));
    dup2(null, 0);
    dup2(file, 1);
    log_fd = file;           /* errors go to the terminal until it is ready */
    return chdir("/") < 0 ? EXIT_FAILED : 0;
}

void daemon_ready(void)
{
    if (log_fd >= 0)
        dup2(log_fd, 2);
    char ok = EXIT_OK;
    if (ready_fd >= 0 && write(ready_fd, &ok, 1) != 1)
        fail(EXIT_FAILED, "nobody waits for this service");
    if (ready_fd >= 0)
        close(ready_fd);
    ready_fd = -1;
}

void daemon_forget(void)
{
    if (log_fd >= 0)
        dup2(log_fd, 2);
    if (ready_fd >= 0)
        close(ready_fd);
    ready_fd = -1;
}

/* One line for the log of a service. */
void service_say(const char *format, ...)
{
    char when[32];
    time_t now = time(NULL);
    struct tm t;
    strftime(when, sizeof when, "%F %T", localtime_r(&now, &t));
    printf("%s  ", when);
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    putchar('\n');
    fflush(stdout);
}
