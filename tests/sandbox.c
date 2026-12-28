/* Milestone 11: what a VM process can still do, and what not any more. */
#define _GNU_SOURCE
#include "sandbox.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static unsigned failed;

void error_msg(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
}

static int run_program(void)
{
    execl("/bin/true", "true", (char *)NULL);
    return -1;
}
static int spawn(void)       { return fork(); }
static int new_process(void) { return (int)syscall(SYS_clone, SIGCHLD, 0); }
static int spy(void)     { return (int)ptrace(PTRACE_ATTACH, getppid(), 0, 0); }
static int do_mount(void)    { return mount("none", "/tmp", "tmpfs", 0, ""); }
static int type(void)        { return ioctl(0, TIOCSTI, "x"); }
static int other_root(void)  { return setuid(0); }
static int raw_packets(void) { return socket(AF_PACKET, SOCK_RAW, 0); }
static int netlink(void)     { return socket(AF_NETLINK, SOCK_RAW, 0); }
static int new_kill(void)    { return kill(getppid(), 0); }
static int new_folder(void)  { return (int)syscall(SYS_mkdirat, AT_FDCWD,
                                                   "/tmp/never", 0700); }

static void *thread_body(void *argument)
{
    return argument;
}
static int normal_work(void)
{
    pthread_t thread;
    int pair[2];
    FILE *f = tmpfile();
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    return f && fputs("x", f) >= 0 && fflush(f) == 0 &&
           fsync(fileno(f)) == 0 && fd >= 0 &&
           socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0 &&
           pthread_create(&thread, NULL, thread_body, NULL) == 0 &&
           pthread_join(thread, NULL) == 0 && usleep(1000) == 0 ? 0 : -1;
}

enum { DIES, REFUSED, WORKS };
static void try(const char *what, int (*action)(void), int expected)
{
    pid_t child = fork();
    if (child == 0) {
        if (sandbox_enter() < 0)
            _exit(9);
        _exit(action() < 0 ? 1 : 0);
    }
    int status = 0;
    waitpid(child, &status, 0);
    int got = WIFSIGNALED(status) && WTERMSIG(status) == SIGSYS ? DIES
              : WIFEXITED(status) && WEXITSTATUS(status) == 1 ? REFUSED
              : WIFEXITED(status) && WEXITSTATUS(status) == 0 ? WORKS : -1;
    failed += got != expected;
    if (got != expected)
        printf("FAIL  %s: status %x\n", what, (unsigned)status);
}

static int check_rights(void)
{
    /* As root, reading a file that nobody may read shows it. */
    char name[] = "/tmp/rights.XXXXXX";
    int fd = mkstemp(name);
    if (fd < 0 || fchmod(fd, 0) < 0)
        return -1;
    int before = open(name, O_RDONLY);
    sandbox_drop_root();
    int after = open(name, O_RDONLY);
    unlink(name);
    return after < 0 && (before >= 0 || geteuid() != 0) ? 0 : -1;
}

int main(void)
{
    try("start a program", run_program, DIES);
    try("fork", spawn, DIES);
    try("clone", new_process, DIES);
    try("read the memory of others", spy, DIES);
    try("mount", do_mount, DIES);
    try("type into the terminal", type, DIES);
    try("become root", other_root, DIES);
    try("raw packets", raw_packets, REFUSED);
    try("change the network", netlink, REFUSED);
    try("end other processes", new_kill, REFUSED);
    try("something unknown", new_folder, REFUSED);
    try("normal work", normal_work, WORKS);
    try("the rights of root", check_rights, WORKS);
    if (!failed)
        puts("PASS  a VM process cannot start programs, become root, or touch "
             "others, but can do its work");
    return failed != 0;
}
