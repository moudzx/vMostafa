/*
 * For tests only. The folder VMM_FAULT contains:
 *
 *   plan          "POINT ACTION": what shall happen, once
 *   source, destination, controller       numbers of the processes
 *   lie           "cpu" or "version": pretend that something does not fit
 *   witness       everything that any copy of the VM ever printed
 *
 * ACTION is one of these three processes, which is then killed, or "cut",
 * which cuts the connection between the hosts.
 */
#ifdef VMM_FAULTS
#define _GNU_SOURCE
#include "fault.h"

#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static FILE *open_file(const char *name, const char *mode)
{
    char path[4096];
    const char *folder = getenv("VMM_FAULT");
    if (!folder)
        return NULL;
    snprintf(path, sizeof path, "%s/%s", folder, name);
    return fopen(path, mode);
}

void fault_role(const char *role)
{
    FILE *f = open_file(role, "we");
    if (f) {
        fprintf(f, "%d\n", getpid());
        fclose(f);
    }
}

void fault_point(const char *point, int fd)
{
    char where[32] = "", action[32] = "", path[4096];
    FILE *f = open_file("plan", "re");
    if (!f)
        return;
    int n = fscanf(f, "%31s %31s", where, action);
    fclose(f);
    if (n != 2 || strcmp(where, point) != 0)
        return;
    snprintf(path, sizeof path, "%s/plan", getenv("VMM_FAULT"));
    unlink(path);
    fprintf(stderr, "vmm-run: TEST: %s at %s\n", action, point);
    if (strcmp(action, "cut") == 0) {
        shutdown(fd, SHUT_RDWR);
        return;
    }
    int pid = 0;
    /* The other host may need a moment to start its process. */
    for (int i = 0; i < 100 && !(f = open_file(action, "re")); i++)
        usleep(50000);
    if (f) {
        if (fscanf(f, "%d", &pid) == 1 && pid > 1)
            kill(pid, SIGKILL);
        fclose(f);
    }
    if (pid == getpid())
        pause();
}

bool fault_lie(const char *about)
{
    char word[32] = "";
    FILE *f = open_file("lie", "re");
    if (!f)
        return false;
    if (fscanf(f, "%31s", word) != 1)
        word[0] = '\0';
    fclose(f);
    return strcmp(word, about) == 0;
}

/* Two running copies would print the same number twice. */
void fault_witness(const void *data, size_t size)
{
    char path[4096];
    const char *folder = getenv("VMM_FAULT");
    if (!folder)
        return;
    snprintf(path, sizeof path, "%s/witness", folder);
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0)
        return;
    if (write(fd, data, size) < 0)
        perror("witness");
    close(fd);
}
#else
typedef int fault_not_used;
#endif
