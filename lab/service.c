/*
 * The service behind the lab. It runs as root, because only root can create
 * networks, disks and limits. Everything else runs as the normal user.
 *
 *                 switch (10.77.0.1): the controller, and all clients. The
 *                 /          |          \        controller can also run on a host
 *             lab1         lab2         lab3        (10.77.0.2, .3, .4)
 *
 * A host is made of parts that Linux has anyway:
 *
 *   network     a network namespace with its own bridge, and a virtual cable
 *               of 1 Gbit/s to the switch
 *   processors  a control group that is tied to its own cores
 *   memory      a limit in the same control group
 *   disks       a layer of its own on top of each shared disk
 *   files       a mount namespace, so that the same path leads to that layer
 *
 * Two processes make sure that no fault stays behind. This service does all
 * the work. Its parent only waits for its end, whatever the reason is, and
 * then removes everything.
 */
#define _GNU_SOURCE
#include "lab.h"
#include "cli.h"
#include "dm.h"
#include "json.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <math.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define GROUP        "/sys/fs/cgroup/vmm-lab"
#define PREFIX       "vmm-lab"               /* of all disk layers */
#define PORT         "7700"
#define MOST_DISKS_LAB 32
#define STALL_EVERY  5000                    /* milliseconds */
#define CPU_PERIOD   20000                   /* microseconds */

const struct lab_fault_type lab_faults[LAB_FAULTS] = {
    [DISK_DELAY]   = { "disk-delay", "ms", "every disk request takes longer",
                       { 5, 20, 80 }, 1, 10000 },
    [DISK_STALL]   = { "disk-stall", "ms",
                       "every 5 seconds, the disks stand still",
                       { 100, 500, 2000 }, 10, 4500 },
    [PACKET_LOSS]  = { "packet-loss", "%", "packets get lost, in each direction",
                       { 0.5, 2, 8 }, 0.01, 100 },
    [NET_DELAY]    = { "net-delay", "ms", "every answer takes longer",
                       { 2, 10, 50 }, 0.1, 10000 },
    [CPU_LIMIT]    = { "cpu", "% left", "less time on the processors",
                       { 80, 50, 25 }, 1, 100 },
    [MEMORY_LIMIT] = { "memory", "% taken", "less memory than is in use",
                       { 5, 15, 30 }, 1, 90 },
};
static const char *const levels[] = { "mild", "medium", "severe" };

struct active {
    unsigned  id;                            /* 0: there is no such fault */
    double    strength;
    long long until_ms;                      /* 0: until somebody clears it */
    long long next_ms;                       /* disk stall: the next change */
    bool      standing;                      /* ... and is it standing now? */
};
struct plan {                                /* a fault that comes later */
    long long at_ms;                         /* 0: there is no plan */
    double    strength, seconds;
};
struct host {
    char      name[16];
    int       net_fd, mount_fd;              /* its namespaces */
    pid_t     holder;                        /* keeps them alive */
    pid_t     service;                       /* vmostafa host */
    long long restart_ms;
    char      cpus[256];                     /* "" : no cores of its own */
    struct active faults[LAB_FAULTS];
    struct plan   plans[LAB_FAULTS];
};
struct disk {
    char      name[33];
    char      loop[32];
    int       loop_fd, lock_fd;
    uint64_t  sectors;
    dev_t     device[LAB_MOST];
};

static struct lab_options lab;
static struct host        hosts[LAB_MOST + 1];   /* [0] is the switch */
static struct disk        disks[MOST_DISKS_LAB];
static unsigned           last_id;
static int                log_fd = -1;
static volatile sig_atomic_t stopping;

/* ---- Helpers ------------------------------------------------------------- */

static long long clock_ms(clockid_t clock)
{
    struct timespec t;
    clock_gettime(clock, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static long long now_ms(void)
{
    return clock_ms(CLOCK_MONOTONIC);
}

static void sleep_ms(long ms)
{
    nanosleep(&(struct timespec){ ms / 1000, (ms % 1000) * 1000000 }, NULL);
}

static bool write_text(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    ssize_t n = write(fd, text, strlen(text));
    int error = errno;
    close(fd);
    errno = error;
    return n == (ssize_t)strlen(text);
}

static bool read_text(const char *path, char *text, size_t size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    ssize_t n = read(fd, text, size - 1);
    close(fd);
    text[n > 0 ? n : 0] = '\0';
    return n >= 0;
}

static bool write_group(const struct host *h, const char *file,
                        const char *format, ...)
{
    char path[PATH_MAX], text[512];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    snprintf(path, sizeof path, GROUP "/%s/%s", h->name, file);
    return write_text(path, text);
}

/* A child that may not outlive this service. */
static pid_t start_child(void)
{
    pid_t parent = getpid();
    fflush(NULL);
    pid_t child = fork();
    if (child != 0)
        return child;
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (getppid() != parent)
        _exit(1);
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    signal(SIGPIPE, SIG_DFL);
    return 0;
}

/* Run "ip" or "tc" in the network of a host. "input" may be NULL. */
static bool run_in(const struct host *h, const char *input,
                   const char *const *argv)
{
    int in[2], status = 1;
    if (pipe2(in, O_CLOEXEC) < 0)
        return false;
    pid_t child = start_child();
    if (child == 0) {
        dup2(in[0], 0);
        if (setns(h->net_fd, CLONE_NEWNET) < 0)
            _exit(126);
        setenv("PATH", "/usr/sbin:/usr/bin:/sbin:/bin", 1);
        execvp(argv[0], (char *const *)argv);
        fail(EXIT_FAILED, "cannot run '%s': %s", argv[0], strerror(errno));
        _exit(127);
    }
    close(in[0]);
    if (child > 0 && input) {
        size_t size = strlen(input);
        if (write(in[1], input, size) != (ssize_t)size)
            kill(child, SIGKILL);
    }
    close(in[1]);
    while (child > 0 && waitpid(child, &status, 0) < 0 && errno == EINTR)
        ;
    return child > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/* ---- Becoming the normal user -------------------------------------------- */

/* Enter a host, give up root, and never get it back. Only in a new process. */
static void become_user(const struct host *h, const char *folder,
                        const char *terminal)
{
    char path[PATH_MAX], text[PATH_MAX];
    snprintf(path, sizeof path, GROUP "/%s/cgroup.procs", h->name);
    if (!write_text(path, "0") || setns(h->net_fd, CLONE_NEWNET) < 0 ||
        setns(h->mount_fd, CLONE_NEWNS) < 0 ||
        initgroups(lab.user, lab.gid) < 0 ||
        setresgid(lab.gid, lab.gid, lab.gid) < 0 ||
        setresuid(lab.uid, lab.uid, lab.uid) < 0 ||
        prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0) {
        fail(EXIT_FAILED, "cannot enter %s: %s", h->name, strerror(errno));
        _exit(EXIT_FAILED);
    }
    clearenv();
    setenv("PATH", "/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin", 1);
    setenv("HOME", lab.home, 1);
    setenv("USER", lab.user, 1);
    setenv("TERM", terminal && *terminal ? terminal : "dumb", 1);
    snprintf(text, sizeof text, "%.3900s/%s", lab.folder, h->name);
    setenv("VMM_HOME", text, 1);
    snprintf(text, sizeof text, "%.3900s/controller", lab.folder);
    setenv("VMM_CONTROLLER_HOME", text, 1);
    /* How large this host is, which nobody can see from inside. Its faults
     * are not told: they have to be found. */
    if (h != &hosts[0]) {
        snprintf(text, sizeof text, "/vmm-lab/%s", h->name);
        setenv("VMM_LAB_GROUP", text, 1);
        snprintf(text, sizeof text, "%u", lab.cpus);
        setenv("VMM_LAB_CPUS", text, 1);
        snprintf(text, sizeof text, "%u", lab.memory_mb);
        setenv("VMM_LAB_MEMORY", text, 1);
    }
    if (chdir(folder) < 0 && chdir("/") < 0)
        _exit(EXIT_FAILED);
}

/* ---- Leaving nothing behind ---------------------------------------------- */

static void resume_layer(const char *name)
{
    dm_resume(name);
}
static void remove_layer(const char *name)
{
    if (!dm_remove(name))
        fail(EXIT_FAILED, "cannot remove the disk layer %s: %s", name,
             strerror(errno));
}

static void kill_group(void)
{
    char text[256], path[PATH_MAX];
    write_text(GROUP "/cgroup.kill", "1");
    for (unsigned i = 0; i < 250; i++) {
        if (!read_text(GROUP "/cgroup.events", text, sizeof text) ||
            strstr(text, "populated 0"))
            break;
        sleep_ms(20);
    }
    for (unsigned i = 0; i <= LAB_MOST; i++) {
        snprintf(path, sizeof path, i ? GROUP "/lab%u" : GROUP "/switch", i);
        rmdir(path);
    }
    rmdir(GROUP);
}

bool lab_clean(void)
{
    /* A process that waits for a disk cannot be killed. So first let all
     * disks go on. */
    dm_each(PREFIX, resume_layer);
    kill_group();
    dm_each(PREFIX, remove_layer);
    unlink(LAB_SOCKET);                      /* last: "vmostafa lab down" waits */
    return dm_each(PREFIX, NULL) == 0 && access(GROUP, F_OK) != 0;
}

/* ---- Creating the hosts -------------------------------------------------- */

static bool prepare_mounts(void)
{
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%.4000s/disks", lab.folder);
    /* No setuid programs matter here, because users of the lab cannot gain
     * rights any more. */
    return mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) == 0 &&
           mount("vmm-lab", path, "tmpfs", MS_NOSUID | MS_NOEXEC,
                 "size=1m,mode=755") == 0;
}

/* A process that only keeps the namespaces of a host alive. When this
 * service ends, they disappear, and with them all networks and faults in
 * them. */
static bool create_host(struct host *h)
{
    int ready[2];
    char path[64], byte;
    if (pipe2(ready, O_CLOEXEC) < 0)
        return false;
    h->holder = start_child();
    if (h->holder == 0) {
        if (unshare(CLONE_NEWNET | CLONE_NEWNS) < 0 || !prepare_mounts() ||
            write(ready[1], "1", 1) != 1) {
            fail(EXIT_FAILED, "cannot create a simulated host: %s",
                 strerror(errno));
            _exit(1);
        }
        /* Programs in the lab have no special rights, and a new network does
         * not let normal users send a ping. */
        if (!write_text("/proc/sys/net/ipv4/ping_group_range",
                        "0 2147483647"))
            fail(EXIT_FAILED, "ping will not work in the lab");
        close(ready[1]);
        for (;;)
            pause();
    }
    close(ready[1]);
    bool ok = h->holder > 0 && read(ready[0], &byte, 1) == 1;
    close(ready[0]);
    if (!ok)
        return false;
    snprintf(path, sizeof path, "/proc/%d/ns/net", h->holder);
    h->net_fd = open(path, O_RDONLY | O_CLOEXEC);
    snprintf(path, sizeof path, "/proc/%d/ns/mnt", h->holder);
    h->mount_fd = open(path, O_RDONLY | O_CLOEXEC);
    return h->net_fd >= 0 && h->mount_fd >= 0;
}

static bool create_groups(void)
{
    char path[PATH_MAX];
    if (access("/sys/fs/cgroup/cgroup.controllers", F_OK) < 0)
        return fail(false, "this system does not have control groups v2");
    /* cpuset is not always there. Then the hosts share all cores. */
    write_text("/sys/fs/cgroup/cgroup.subtree_control", "+cpu +memory");
    write_text("/sys/fs/cgroup/cgroup.subtree_control", "+cpuset");
    if (mkdir(GROUP, 0755) < 0)
        return fail(false, "cannot create %s: %s", GROUP, strerror(errno));
    write_text(GROUP "/cgroup.subtree_control", "+cpuset");
    if (!write_text(GROUP "/cgroup.subtree_control", "+cpu +memory"))
        return fail(false, "cannot limit processors and memory: %s",
                    strerror(errno));
    for (unsigned i = 0; i <= lab.hosts; i++) {
        struct host *h = &hosts[i];
        snprintf(path, sizeof path, GROUP "/%s", h->name);
        if (mkdir(path, 0755) < 0)
            return fail(false, "cannot create %s: %s", path, strerror(errno));
        if (i == 0)
            continue;
        if (h->cpus[0] && !write_group(h, "cpuset.cpus", "%s", h->cpus))
            h->cpus[0] = '\0';
        if (!write_group(h, "cpu.max", "%u %u", lab.cpus * CPU_PERIOD,
                         CPU_PERIOD) ||
            !write_group(h, "memory.max", "%lluM",
                         (unsigned long long)lab.memory_mb))
            return fail(false, "cannot limit %s: %s", h->name,
                        strerror(errno));
    }
    return true;
}

/*
 * Give each host whole cores of its own, all of the same kind. Many laptops
 * have fast and slow cores, and hosts with different ones would not be
 * comparable. The rest is for the clients and the desktop.
 */
static void choose_cores(void)
{
    struct { long speed; unsigned count; char list[64]; } core[256];
    unsigned cores = 0;
    char path[128], text[256];
    for (unsigned cpu = 0; cpu < 1024 && cores < 256; cpu++) {
        unsigned first;
        snprintf(path, sizeof path,
                 "/sys/devices/system/cpu/cpu%u/topology/thread_siblings_list",
                 cpu);
        if (!read_text(path, text, sizeof text)) {
            if (cpu == 0)
                return;
            continue;
        }
        text[strcspn(text, "\n")] = '\0';
        if (sscanf(text, "%u", &first) != 1 || first != cpu)
            continue;                        /* this core is known already */
        snprintf(core[cores].list, sizeof core[cores].list, "%.60s", text);
        core[cores].count = strpbrk(text, "-,") ? 2 : 1;
        snprintf(path, sizeof path,
                 "/sys/devices/system/cpu/cpu%u/cpufreq/cpuinfo_max_freq", cpu);
        core[cores].speed = read_text(path, text, sizeof text) ? atol(text)
                                                               : 0;
        cores++;
    }
    /* Turbo differs a little between equal cores. So compare the kind by the
     * number of threads first, and then roughly by the speed. */
    unsigned best = 0;
    for (unsigned i = 0; i < cores; i++)
        if (core[i].count > core[best].count ||
            (core[i].count == core[best].count &&
             core[i].speed > core[best].speed))
            best = i;
    unsigned needed = (lab.cpus + core[best].count - 1) / core[best].count;
    unsigned next = 0, usable = 0;
    for (unsigned i = 0; i < cores; i++)
        usable += core[i].count == core[best].count &&
                  core[i].speed >= core[best].speed / 10 * 8;
    /* Leave at least one core for everything else. */
    if (needed * lab.hosts + 1 > cores || needed * lab.hosts > usable)
        return;
    for (unsigned h = 1; h <= lab.hosts; h++) {
        size_t used = 0;
        for (unsigned n = 0; n < needed; next++) {
            if (core[next].count != core[best].count ||
                core[next].speed < core[best].speed / 10 * 8)
                continue;
            used += (size_t)snprintf(hosts[h].cpus + used,
                                     sizeof hosts[h].cpus - used, "%s%s",
                                     n ? "," : "", core[next].list);
            n++;
        }
    }
}

/* Would each host get cores of its own? This is for somebody who only plans a
 * lab: the service itself never asks. */
bool lab_has_cores(unsigned count, unsigned cpus)
{
    lab.hosts = count;
    lab.cpus = cpus;
    memset(hosts, 0, sizeof hosts);
    choose_cores();
    return hosts[1].cpus[0] != '\0';
}

static bool create_network(void)
{
    static const char *const batch[] = { "ip", "-batch", "-", NULL };
    char text[1024], address[32], ports[16384];
    if (!run_in(&hosts[0], "link set lo up\n"
                           "link add switch type bridge\n"
                           "addr add " NET_PREFIX "1/24 dev switch\n"
                           "link set switch up\n", batch))
        return false;
    for (unsigned i = 1; i <= lab.hosts; i++) {
        struct host *h = &hosts[i];
        snprintf(address, sizeof address, NET_PREFIX "%u", i + 1);
        network_batch(ports, sizeof ports, address, lab.uid);
        /* Large packets are split before the cable, as real ones are. If not,
         * one lost "packet" would be 64 KB. */
        snprintf(text, sizeof text,
                 "link add %s type veth peer name cable netns %d\n"
                 "link set %s gso_max_segs 1\n"
                 "link set %s master switch up\n",
                 h->name, h->holder, h->name, h->name);
        if (!run_in(&hosts[0], text, batch) || !run_in(h, ports, batch) ||
            !run_in(h, "link set lo up\n"
                       "link set cable gso_max_segs 1\n"
                       "link set cable master " NET_BRIDGE " up\n", batch))
            return false;
    }
    return true;
}

/* ---- Faults -------------------------------------------------------------- */

static bool set_cable(struct host *h)
{
    double delay = h->faults[NET_DELAY].strength;
    double loss = h->faults[PACKET_LOSS].strength;
    char delay_text[32], loss_text[32];
    snprintf(delay_text, sizeof delay_text, "%.0fus", delay * 1000);
    snprintf(loss_text, sizeof loss_text, "%g%%", loss);
    /* The delay is on one side only, so that an answer takes that much
     * longer. Packets can get lost on both. */
    for (unsigned side = 0; side < 2; side++) {
        const char *argv[24] = { "tc", "qdisc", "replace", "dev",
                                 side ? h->name : "cable", "root", "netem",
                                 "limit", "20000", "rate", "1gbit" };
        unsigned n = 11;
        if (side == 0 && delay > 0) {
            argv[n++] = "delay";
            argv[n++] = delay_text;
        }
        if (loss > 0) {
            argv[n++] = "loss";
            argv[n++] = loss_text;
        }
        argv[n] = NULL;
        if (!run_in(side ? &hosts[0] : h, NULL, argv))
            return false;
    }
    return true;
}

static void layer_name(const struct host *h, const struct disk *d, char *name,
                       size_t size)
{
    snprintf(name, size, PREFIX "-%.15s-%.32s", h->name, d->name);
}

static bool set_disks(struct host *h)
{
    unsigned ms = (unsigned)lround(h->faults[DISK_DELAY].strength);
    bool ok = true;
    for (unsigned i = 0; i < MOST_DISKS_LAB; i++) {
        char name[64];
        if (!disks[i].name[0])
            continue;
        layer_name(h, &disks[i], name, sizeof name);
        ok = dm_load(name, disks[i].loop, disks[i].sectors, ms) && ok;
        /* If it stands still right now, the next change does the rest. */
        if (!h->faults[DISK_STALL].standing)
            ok = dm_resume(name) && ok;
    }
    return ok;
}

static bool set_standing(struct host *h, bool standing)
{
    bool ok = true;
    h->faults[DISK_STALL].standing = standing;
    for (unsigned i = 0; i < MOST_DISKS_LAB; i++) {
        char name[64];
        if (!disks[i].name[0])
            continue;
        layer_name(h, &disks[i], name, sizeof name);
        ok = (standing ? dm_suspend(name) : dm_resume(name)) && ok;
    }
    return ok;
}

static bool set_cpu(struct host *h)
{
    double left = h->faults[CPU_LIMIT].id ? h->faults[CPU_LIMIT].strength : 100;
    long quota = lround(lab.cpus * CPU_PERIOD * left / 100);
    return write_group(h, "cpu.max", "%ld %u", quota < 1000 ? 1000 : quota,
                       CPU_PERIOD);
}

static bool set_memory(struct host *h)
{
    if (!h->faults[MEMORY_LIMIT].id)
        return write_group(h, "memory.high", "max");
    char path[PATH_MAX], text[64];
    snprintf(path, sizeof path, GROUP "/%s/memory.current", h->name);
    if (!read_text(path, text, sizeof text))
        return false;
    unsigned long long bytes = (unsigned long long)
        (strtod(text, NULL) * (100 - h->faults[MEMORY_LIMIT].strength) / 100);
    /* Linux makes room before it returns, which can take long. */
    pid_t child = start_child();
    if (child == 0)
        _exit(!write_group(h, "memory.high", "%llu", bytes));
    return child > 0;
}

static bool apply(struct host *h, enum lab_fault type)
{
    switch (type) {
    case DISK_DELAY:   return set_disks(h);
    case DISK_STALL:   return set_standing(h, h->faults[type].id != 0);
    case PACKET_LOSS:
    case NET_DELAY:    return set_cable(h);
    case CPU_LIMIT:    return set_cpu(h);
    case MEMORY_LIMIT: return set_memory(h);
    default:           return false;
    }
}

/* What really happened, for whoever wants to compare it with a verdict. The
 * time is taken just after the change. */
static void record(const char *event, const struct host *h,
                   enum lab_fault type, unsigned id, double strength)
{
    char line[512];
    int n = snprintf(line, sizeof line,
                     "{\"time_ms\": %lld, \"event\": \"%s\", \"id\": %u, "
                     "\"host\": \"%s\", \"fault\": \"%s\", "
                     "\"strength\": %g}\n",
                     clock_ms(CLOCK_REALTIME), event, id, h->name,
                     lab_faults[type].name, strength);
    if (write(log_fd, line, (size_t)n) != n)
        service_say("cannot write the list of faults: %s", strerror(errno));
}

static bool clear_fault(struct host *h, enum lab_fault type)
{
    struct active old = h->faults[type];
    if (!old.id)
        return true;
    memset(&h->faults[type], 0, sizeof h->faults[type]);
    bool ok = apply(h, type);
    record("end", h, type, old.id, old.strength);
    service_say("%s: %s is over%s", h->name, lab_faults[type].name,
                ok ? "" : ", but it could not be removed completely");
    return ok;
}

static bool inject(struct host *h, enum lab_fault type, double strength,
                   double seconds)
{
    struct active *a = &h->faults[type];
    if (a->id)
        record("end", h, type, a->id, a->strength);
    bool standing = a->standing;
    *a = (struct active){ .id = ++last_id, .strength = strength,
                          .standing = standing };
    if (!apply(h, type)) {
        int error = errno;
        memset(a, 0, sizeof *a);
        apply(h, type);
        errno = error;
        return false;
    }
    long long now = now_ms();
    a->until_ms = seconds > 0 ? now + (long long)(seconds * 1000) : 0;
    a->next_ms = type == DISK_STALL ? now + (long long)strength : 0;
    record("start", h, type, a->id, strength);
    service_say("%s: %s %g %s", h->name, lab_faults[type].name, strength,
                lab_faults[type].unit);
    return true;
}

/* Do what is due now. Returns how long nothing else will be. */
static int work_on_faults(void)
{
    long long now = now_ms(), next = now + 1000;
    for (unsigned i = 1; i <= lab.hosts; i++) {
        struct host *h = &hosts[i];
        for (unsigned t = 0; t < LAB_FAULTS; t++) {
            struct active *a = &h->faults[t];
            struct plan plan = h->plans[t];
            if (plan.at_ms && now >= plan.at_ms) {
                memset(&h->plans[t], 0, sizeof plan);
                if (!inject(h, (enum lab_fault)t, plan.strength, plan.seconds))
                    service_say("%s: Linux refused %s: %s", h->name,
                                lab_faults[t].name, strerror(errno));
            } else if (plan.at_ms && plan.at_ms < next) {
                next = plan.at_ms;
            }
            if (a->id && a->until_ms && now >= a->until_ms)
                clear_fault(h, (enum lab_fault)t);
            if (a->id && a->next_ms && now >= a->next_ms) {
                bool stand = !a->standing;
                set_standing(h, stand);
                record(stand ? "stand" : "go", h, DISK_STALL, a->id,
                       a->strength);
                a->next_ms += stand ? (long long)a->strength
                                    : STALL_EVERY - (long long)a->strength;
            }
            if (a->id && a->until_ms && a->until_ms < next)
                next = a->until_ms;
            if (a->id && a->next_ms && a->next_ms < next)
                next = a->next_ms;
        }
    }
    now = now_ms();
    return next > now ? (int)(next - now) : 0;
}

/* ---- Disks --------------------------------------------------------------- */

static struct disk *find_disk(const char *name)
{
    for (unsigned i = 0; i < MOST_DISKS_LAB; i++)
        if (strcmp(disks[i].name, name) == 0)
            return &disks[i];
    return NULL;
}

/* Make or remove the file for a disk inside one host. */
static bool set_node(const struct host *h, const struct disk *d, dev_t device,
                     bool create)
{
    int status = 1;
    pid_t child = start_child();
    if (child == 0) {
        char path[PATH_MAX];
        umask(0);
        snprintf(path, sizeof path, "%.3900s/disks/%s", lab.folder, d->name);
        if (setns(h->mount_fd, CLONE_NEWNS) < 0)
            _exit(1);
        unlink(path);
        _exit(create && (mknod(path, S_IFBLK | 0600, device) < 0 ||
                         chown(path, lab.uid, lab.gid) < 0));
    }
    while (child > 0 && waitpid(child, &status, 0) < 0 && errno == EINTR)
        ;
    return child > 0 && status == 0;
}

static void drop_disk(struct disk *d)
{
    for (unsigned i = 1; i <= lab.hosts; i++) {
        char name[64];
        layer_name(&hosts[i], d, name, sizeof name);
        set_node(&hosts[i], d, 0, false);
        dm_resume(name);
        dm_remove(name);
    }
    if (d->loop_fd >= 0)
        close(d->loop_fd);
    if (d->lock_fd >= 0)
        close(d->lock_fd);
    memset(d, 0, sizeof *d);
}

/* Returns NULL, or what went wrong. */
static const char *add_disk(const char *name, int file)
{
    struct disk *d = find_disk("");
    if (find_disk(name))
        return "there is a disk with this name already";
    if (!d)
        return "there are too many disks";
    d->loop_fd = -1;
    d->lock_fd = fcntl(file, F_DUPFD_CLOEXEC, 3);
    /* The same lock that a VM takes. So nobody uses the file directly. */
    if (d->lock_fd < 0 || flock(d->lock_fd, LOCK_EX | LOCK_NB) < 0) {
        if (d->lock_fd >= 0)
            close(d->lock_fd);
        return "a VM uses this file";
    }
    strcpy(d->name, name);
    d->loop_fd = loop_create(file, name, d->loop, sizeof d->loop, &d->sectors);
    if (d->loop_fd < 0) {
        drop_disk(d);
        return "Linux cannot make a disk of this file";
    }
    for (unsigned i = 1; i <= lab.hosts; i++) {
        char layer[64];
        struct host *h = &hosts[i];
        unsigned ms = (unsigned)lround(h->faults[DISK_DELAY].strength);
        layer_name(h, d, layer, sizeof layer);
        if (!dm_create(layer, &d->device[i - 1]) ||
            !dm_load(layer, d->loop, d->sectors, ms) || !dm_resume(layer) ||
            !set_node(h, d, d->device[i - 1], true)) {
            service_say("disk layer %s: %s", layer, strerror(errno));
            drop_disk(d);
            return "Linux cannot make a layer for each host";
        }
    }
    return NULL;
}

/* The names and files of all disks, so that they are there again after the
 * next start. This file belongs to the user, so open it with his rights. */
static FILE *open_list(const char *mode)
{
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%.4000s/disks.list", lab.folder);
    if (setegid(lab.gid) < 0 || seteuid(lab.uid) < 0)
        return NULL;
    FILE *f = fopen(path, mode);
    if (seteuid(0) < 0 || setegid(0) < 0)
        abort();
    return f;
}

static bool change_list(const char *name, const char *file)
{
    static char lines[MOST_DISKS_LAB][PATH_MAX + 64];
    unsigned count = 0;
    FILE *f = open_list("re");
    while (f && count < MOST_DISKS_LAB &&
           fgets(lines[count], sizeof lines[0], f)) {
        size_t n = strcspn(lines[count], "\t");
        if (strlen(name) != n || strncmp(lines[count], name, n) != 0)
            count++;
    }
    if (f)
        fclose(f);
    if (!(f = open_list("we")))
        return false;
    for (unsigned i = 0; i < count; i++)
        fputs(lines[i], f);
    if (file)
        fprintf(f, "%s\t%s\n", name, file);
    return fclose(f) == 0;
}

static void add_known_disks(void)
{
    char line[PATH_MAX + 64];
    FILE *f = open_list("re");
    while (f && fgets(line, sizeof line, f)) {
        char *file = strchr(line, '\t');
        if (!file)
            continue;
        *file++ = '\0';
        file[strcspn(file, "\n")] = '\0';
        int fd = -1;
        if (setegid(lab.gid) == 0 && seteuid(lab.uid) == 0)
            fd = open(file, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
        if (seteuid(0) < 0 || setegid(0) < 0)
            abort();
        const char *error = !store_name_is_valid(line) ? "bad name"
                            : fd < 0 ? strerror(errno) : add_disk(line, fd);
        if (error)
            fail(EXIT_FAILED, "the disk %s is missing: %s", line, error);
        if (fd >= 0)
            close(fd);
    }
    if (f)
        fclose(f);
}

/* ---- Requests ------------------------------------------------------------ */

struct request {
    int         fd;                          /* the connection */
    unsigned    count;
    const char *word[LAB_WORDS];
    int         file[3];
    unsigned    files;
    char        text[LAB_MESSAGE];
};

static struct host *find_host(const char *name)
{
    for (unsigned i = 0; i <= lab.hosts; i++)
        if (strcmp(hosts[i].name, name) == 0)
            return &hosts[i];
    return NULL;
}

static void answer(int fd, int code, const char *format, ...)
{
    char text[8192];
    va_list args;
    text[0] = (char)code;
    va_start(args, format);
    vsnprintf(text + 1, sizeof text - 1, format, args);
    va_end(args);
    if (send(fd, text, strlen(text + 1) + 2, MSG_NOSIGNAL) < 0)
        service_say("an answer was lost: %s", strerror(errno));
}

/* Run a program in a host, connected to the terminal of whoever asked. This
 * is a process of its own. It passes on signals, and the exit code. */
static void run_program(struct request *r)
{
    struct host *h = find_host(r->word[1]);
    if (!h || r->files != 3 || r->count < 5) {
        answer(r->fd, EXIT_NOT_FOUND, "there is no host named '%s'",
               r->word[1]);
        return;
    }
    pid_t child = start_child();
    if (child == 0) {
        prctl(PR_SET_PDEATHSIG, 0);
        setsid();
        for (int i = 0; i < 3; i++)
            dup2(r->file[i], i);
        /* Nothing of root's may stay open. */
        become_user(h, r->word[2], r->word[3]);
        close_range(3, ~0u, 0);
        const char *program = r->word[4];
        r->word[r->count] = NULL;
        execvp(strcmp(program, "vmostafa") == 0 ? lab.program : program,
               (char *const *)&r->word[4]);
        fprintf(stderr, "vmostafa: cannot run '%s': %s\n", program,
                strerror(errno));
        _exit(127);
    }
    for (int i = 0; i < 3; i++)
        close(r->file[i]);
    int status = 0;
    for (;;) {
        pid_t done = waitpid(child, &status, WNOHANG);
        if (done != 0)
            break;
        struct pollfd wait = { .fd = r->fd, .events = POLLIN };
        if (poll(&wait, 1, 10) <= 0)
            continue;
        char number;
        ssize_t n = recv(r->fd, &number, 1, 0);
        kill(-child, n == 1 ? number : SIGHUP);
        if (n != 1) {                        /* nobody is interested now */
            sleep_ms(200);
            kill(-child, SIGKILL);
            waitpid(child, &status, 0);
            break;
        }
    }
    answer(r->fd, WIFEXITED(status) ? WEXITSTATUS(status) : EXIT_FAILED, "");
}

static void do_inject(struct request *r)
{
    /* inject HOST FAULT STRENGTH SECONDS AFTER */
    unsigned type;
    for (type = 0; r->count == 6 && type < LAB_FAULTS; type++)
        if (strcmp(lab_faults[type].name, r->word[2]) == 0)
            break;
    if (r->count != 6 || type == LAB_FAULTS) {
        answer(r->fd, EXIT_USAGE, "there is no such fault. See: vmostafa fault");
        return;
    }
    const struct lab_fault_type *t = &lab_faults[type];
    char *end;
    double strength = strtod(r->word[3], &end), seconds, after;
    for (unsigned i = 0; i < 3; i++)
        if (strcmp(r->word[3], levels[i]) == 0) {
            strength = t->level[i];
            end = "";
        }
    if (*end || !r->word[3][0] || !(strength >= t->least) ||
        !(strength <= t->most)) {
        answer(r->fd, EXIT_USAGE, "the strength of %s is mild, medium, "
               "severe, or a number from %g to %g (%s)", t->name, t->least,
               t->most, t->unit);
        return;
    }
    seconds = strtod(r->word[4], &end);
    bool number = !*end && seconds >= 0 && seconds <= 1e7;
    after = strtod(r->word[5], &end);
    if (!number || *end || !(after >= 0) || !(after <= 1e7)) {
        answer(r->fd, EXIT_USAGE, "this is not a number of seconds");
        return;
    }
    bool all = strcmp(r->word[1], "all") == 0, found = false;
    for (unsigned i = 1; i <= lab.hosts; i++) {
        if (!all && strcmp(hosts[i].name, r->word[1]) != 0)
            continue;
        found = true;
        /* A new order replaces an old plan. */
        struct plan *plan = &hosts[i].plans[type];
        memset(plan, 0, sizeof *plan);
        if (after > 0) {
            *plan = (struct plan){ now_ms() + (long long)(after * 1000),
                                   strength, seconds };
            continue;
        }
        if (!inject(&hosts[i], (enum lab_fault)type, strength, seconds)) {
            answer(r->fd, EXIT_FAILED, "Linux refused: %s", strerror(errno));
            return;
        }
    }
    if (!found)
        answer(r->fd, EXIT_NOT_FOUND, "there is no host named '%s'",
               r->word[1]);
    else if (after > 0)
        answer(r->fd, EXIT_OK, "%s will have %s in %g seconds: %g %s",
               r->word[1], t->name, after, strength, t->unit);
    else if (seconds > 0)
        answer(r->fd, EXIT_OK, "%s has %s now: %g %s, for %g seconds",
               r->word[1], t->name, strength, t->unit, seconds);
    else
        answer(r->fd, EXIT_OK, "%s has %s now: %g %s", r->word[1], t->name,
               strength, t->unit);
}

static void do_clear(struct request *r)
{
    const char *name = r->count == 2 ? r->word[1] : "all";
    bool all = strcmp(name, "all") == 0, found = false, ok = true;
    for (unsigned i = 1; i <= lab.hosts; i++) {
        if (!all && strcmp(hosts[i].name, name) != 0)
            continue;
        found = true;
        memset(hosts[i].plans, 0, sizeof hosts[i].plans);
        for (unsigned t = 0; t < LAB_FAULTS; t++)
            ok = clear_fault(&hosts[i], (enum lab_fault)t) && ok;
    }
    if (!found)
        answer(r->fd, EXIT_NOT_FOUND, "there is no host named '%s'", name);
    else if (!ok)
        answer(r->fd, EXIT_FAILED, "a fault could not be removed: %s",
               strerror(errno));
    else
        answer(r->fd, EXIT_OK, all ? "all hosts are healthy"
                                   : "%s is healthy", name);
}

static void do_status(struct request *r)
{
    char text[8000];
    size_t n = (size_t)snprintf(text, sizeof text, "%-8s %-12s %-14s %-9s %s\n",
                                "HOST", "ADDRESS", "PROCESSORS", "MEMORY",
                                "FAULTS");
    for (unsigned i = 1; i <= lab.hosts; i++) {
        struct host *h = &hosts[i];
        char cpus[300], path[PATH_MAX], memory[64] = "0", used[32];
        snprintf(cpus, sizeof cpus, "%u%s%.200s", lab.cpus,
                 h->cpus[0] ? ": " : "", h->cpus);
        snprintf(path, sizeof path, GROUP "/%s/memory.current", h->name);
        read_text(path, memory, sizeof memory);
        snprintf(used, sizeof used, "%lldM", atoll(memory) >> 20);
        n += (size_t)snprintf(text + n, sizeof text - n,
                              "%-8s " NET_PREFIX "%-5u %-14s %-9s", h->name,
                              i + 1, cpus, used);
        unsigned count = 0;
        for (unsigned t = 0; t < LAB_FAULTS; t++)
            if (h->faults[t].id)
                n += (size_t)snprintf(text + n, sizeof text - n, "%s%s %g %s",
                                      count++ ? ", " : " ",
                                      lab_faults[t].name,
                                      h->faults[t].strength,
                                      lab_faults[t].unit);
        n += (size_t)snprintf(text + n, sizeof text - n, "%s",
                              count ? "" : " healthy");
        for (unsigned t = 0; t < LAB_FAULTS; t++)
            if (h->plans[t].at_ms)
                n += (size_t)snprintf(text + n, sizeof text - n,
                                      " (in %lld s: %s %g %s)",
                                      (h->plans[t].at_ms - now_ms()) / 1000 + 1,
                                      lab_faults[t].name, h->plans[t].strength,
                                      lab_faults[t].unit);
        n += (size_t)snprintf(text + n, sizeof text - n, "\n");
    }
    unsigned count = 0;
    n += (size_t)snprintf(text + n, sizeof text - n, "Controller: %s\nDisks:",
                          hosts[lab.controller].name);
    for (unsigned i = 0; i < MOST_DISKS_LAB && n < sizeof text - 64; i++)
        if (disks[i].name[0])
            n += (size_t)snprintf(text + n, sizeof text - n, "%s%s",
                                  count++ ? ", " : " ", disks[i].name);
    answer(r->fd, EXIT_OK, "%s%s", text, count ? "" : " none");
}

static void do_disk(struct request *r)
{
    /* disk NAME FILE, with the open file; or disk NAME */
    const char *name = r->count >= 2 ? r->word[1] : "";
    if (!store_name_is_valid(name)) {
        answer(r->fd, EXIT_USAGE, "'%s' is not a valid name", name);
        return;
    }
    if (r->count == 3 && r->files == 1 && !strpbrk(r->word[2], "\t\n")) {
        const char *error = add_disk(name, r->file[0]);
        if (error)
            answer(r->fd, EXIT_REFUSED, "%s", error);
        else if (!change_list(name, r->word[2]))
            answer(r->fd, EXIT_FAILED, "cannot save the list of disks");
        else
            answer(r->fd, EXIT_OK, "%.3900s/disks/%s", lab.folder, name);
        return;
    }
    struct disk *d = find_disk(name);
    if (!d) {
        answer(r->fd, EXIT_NOT_FOUND, "there is no disk named '%s'", name);
        return;
    }
    /* Is it in use? Then its layers cannot be removed. */
    for (unsigned i = 1; i <= lab.hosts; i++) {
        char layer[64];
        layer_name(&hosts[i], d, layer, sizeof layer);
        if (dm_is_open(layer)) {
            answer(r->fd, EXIT_REFUSED, "a VM on %s uses this disk",
                   hosts[i].name);
            return;
        }
    }
    drop_disk(d);
    change_list(name, NULL);
    answer(r->fd, EXIT_OK, "the disk '%s' is removed. Its file is still there",
           name);
}

static bool read_request(struct request *r)
{
    union { struct cmsghdr align; char bytes[CMSG_SPACE(3 * sizeof(int))]; } c;
    struct iovec piece = { r->text, sizeof r->text - 1 };
    struct msghdr message = { .msg_iov = &piece, .msg_iovlen = 1,
                              .msg_control = &c, .msg_controllen = sizeof c };
    ssize_t n = recvmsg(r->fd, &message, MSG_CMSG_CLOEXEC);
    for (struct cmsghdr *h = n > 0 ? CMSG_FIRSTHDR(&message) : NULL; h;
         h = CMSG_NXTHDR(&message, h))
        if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS) {
            r->files = (unsigned)((h->cmsg_len - CMSG_LEN(0)) / sizeof(int));
            memcpy(r->file, CMSG_DATA(h), r->files * sizeof(int));
        }
    if (n <= 0 || (message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) ||
        r->text[n - 1] != '\0')
        return false;
    for (char *p = r->text; p < r->text + n; p += strlen(p) + 1) {
        if (r->count == LAB_WORDS - 1)
            return false;
        r->word[r->count++] = p;
    }
    return r->count > 0;
}

static void handle(int fd)
{
    static struct request r;
    struct ucred peer;
    socklen_t size = sizeof peer;
    struct timeval limit = { .tv_sec = 1 };
    memset(&r, 0, offsetof(struct request, text));
    r.fd = fd;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    /* The kernel tells us who it is, so nobody can lie about it. */
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) < 0)
        return;
    if (peer.uid != 0 && peer.uid != lab.uid) {
        answer(fd, EXIT_REFUSED, "the lab belongs to somebody else");
        return;
    }
    if (read_request(&r)) {
        const char *what = r.word[0];
        if (strcmp(what, "run") == 0 && r.count >= 5) {
            pid_t child = start_child();
            if (child == 0) {
                run_program(&r);
                _exit(0);
            }
        } else if (strcmp(what, "inject") == 0) {
            do_inject(&r);
        } else if (strcmp(what, "clear") == 0) {
            do_clear(&r);
        } else if (strcmp(what, "status") == 0) {
            do_status(&r);
        } else if (strcmp(what, "disk") == 0) {
            do_disk(&r);
        } else if (strcmp(what, "down") == 0) {
            stopping = 1;
            answer(fd, EXIT_OK, "the lab stops");
        } else {
            answer(fd, EXIT_USAGE, "unknown request");
        }
    }
    for (unsigned i = 0; i < r.files; i++)
        close(r.file[i]);
}

/* ---- The services inside the lab ----------------------------------------- */

/* Start the controller (its place in the list is that of the switch) or the
 * service of a host. If they end, they are started again. */
static void start_service(struct host *h)
{
    h->service = start_child();
    if (h->service != 0)
        return;
    char path[PATH_MAX], address[32], memory[32], controller[32];
    become_user(h == &hosts[0] ? &hosts[lab.controller] : h, "/", NULL);
    prctl(PR_SET_PDEATHSIG, SIGKILL);        /* it was reset with the user */
    snprintf(path, sizeof path, "%.3900s/%s.log", lab.folder, h->name);
    int log = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    int null = open("/dev/null", O_RDWR | O_CLOEXEC);
    dup2(null, 0);
    dup2(log >= 0 ? log : null, 1);
    dup2(log >= 0 ? log : null, 2);
    snprintf(address, sizeof address, NET_PREFIX "%u",
             (unsigned)(h - hosts) + 1);
    snprintf(memory, sizeof memory, "%uM", lab.memory_mb);
    snprintf(controller, sizeof controller, NET_PREFIX "%u:" PORT,
             lab.controller + 1);
    if (h == &hosts[0])
        execl(lab.program, "vmostafa", "controller", "run", "--listen",
              controller, (char *)NULL);
    else
        execl(lab.program, "vmostafa", "host", "run", "--name", h->name,
              "--controller", controller, "--listen", address,
              "--mem", memory, (char *)NULL);
    _exit(127);
}

/* Is this one ready? It locks a file as soon as it is. */
static bool is_ready(const struct host *h)
{
    char path[PATH_MAX];
    snprintf(path, sizeof path, h == &hosts[0] ? "%.3900s/controller/lock"
                                               : "%.3900s/%s/host.lock",
             lab.folder, h->name);
    return daemon_pid(path) == h->service;
}

/* The last lines of the log of a service, for whoever has to find out why it
 * does not start. */
static void print_log(const struct host *h)
{
    char path[PATH_MAX], text[1025];
    snprintf(path, sizeof path, "%.3900s/%.15s.log", lab.folder, h->name);
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    off_t size = fd >= 0 ? lseek(fd, 0, SEEK_END) : 0;
    ssize_t n = fd >= 0 ? pread(fd, text, sizeof text - 1,
                                size > 1024 ? size - 1024 : 0) : 0;
    if (n > 0) {
        text[n] = '\0';
        fputs(text, stderr);
    }
    if (fd >= 0)
        close(fd);
}

static bool start_services(void)
{
    for (unsigned i = 0; i <= lab.hosts; i++) {
        struct host *h = &hosts[i];
        long long end = now_ms() + 15000;
        start_service(h);
        while (!is_ready(h)) {
            /* The controller may still be saving its key and its journal.
             * A host that comes too early gives up, so try again. */
            bool ended = waitpid(h->service, NULL, WNOHANG) != 0;
            if (now_ms() > end) {
                print_log(h);
                return fail(false, "%s does not start", h->name);
            }
            sleep_ms(ended ? 200 : 20);
            if (ended)
                start_service(h);
        }
    }
    return true;
}

static void watch_children(void)
{
    pid_t pid;
    while ((pid = waitpid(-1, NULL, WNOHANG)) > 0)
        for (unsigned i = 0; i <= lab.hosts; i++)
            if (hosts[i].service == pid) {
                service_say("%s ended. It is started again",
                            i ? hosts[i].name : "the controller");
                hosts[i].service = 0;
                hosts[i].restart_ms = now_ms() + 500;
            }
    for (unsigned i = 0; i <= lab.hosts; i++)
        if (!hosts[i].service && now_ms() >= hosts[i].restart_ms)
            start_service(&hosts[i]);
}

/* ---- Start and stop ------------------------------------------------------ */

static void on_signal(int number)
{
    (void)number;
    stopping = 1;
}

static int open_socket(void)
{
    struct sockaddr_un address = { .sun_family = AF_UNIX,
                                   .sun_path = LAB_SOCKET };
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    unlink(LAB_SOCKET);
    if (fd < 0 || bind(fd, (struct sockaddr *)&address, sizeof address) < 0 ||
        chmod(LAB_SOCKET, 0600) < 0 ||
        chown(LAB_SOCKET, lab.uid, (gid_t)-1) < 0 || listen(fd, 16) < 0) {
        fail(EXIT_FAILED, "cannot create %s: %s", LAB_SOCKET, strerror(errno));
        return -1;
    }
    return fd;
}

static int run_lab(void)
{
    prctl(PR_SET_PDEATHSIG, SIGTERM);        /* then clean up ourselves */
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);
    strcpy(hosts[0].name, "switch");
    for (unsigned i = 1; i <= lab.hosts; i++)
        snprintf(hosts[i].name, sizeof hosts[i].name, "lab%u", i);
    choose_cores();
    if (!create_groups())
        return EXIT_FAILED;
    for (unsigned i = 0; i <= lab.hosts; i++)
        if (!create_host(&hosts[i]))
            return fail(EXIT_FAILED, "cannot create %s: %s", hosts[i].name,
                        strerror(errno));
    if (!create_network())
        return fail(EXIT_FAILED, "cannot create the networks");
    for (unsigned i = 1; i <= lab.hosts; i++)
        if (!set_cable(&hosts[i]))
            return fail(EXIT_FAILED, "cannot limit the speed of a network. "
                                     "Is the kernel module sch_netem there?");
    add_known_disks();
    if (stopping || !start_services())
        return EXIT_FAILED;
    int fd = open_socket();
    if (fd < 0)
        return EXIT_FAILED;
    daemon_ready();
    service_say("%u hosts are ready", lab.hosts);
    while (!stopping) {
        int wait = work_on_faults();
        watch_children();
        struct pollfd fds = { .fd = fd, .events = POLLIN };
        if (poll(&fds, 1, wait) <= 0)
            continue;
        int client = accept4(fd, NULL, NULL, SOCK_CLOEXEC);
        if (client >= 0) {
            handle(client);
            close(client);
        }
    }
    for (unsigned i = 1; i <= lab.hosts; i++)
        for (unsigned t = 0; t < LAB_FAULTS; t++)
            clear_fault(&hosts[i], (enum lab_fault)t);
    service_say("the lab stops");
    return EXIT_OK;
}

int lab_service(const struct lab_options *options)
{
    char path[PATH_MAX];
    lab = *options;
    /* Written with the rights of the user, because it is in his folder. */
    snprintf(path, sizeof path, "%.4000s/faults.log", lab.folder);
    if (setegid(lab.gid) < 0 || seteuid(lab.uid) < 0)
        return fail(EXIT_FAILED, "cannot change the user");
    log_fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (seteuid(0) < 0 || setegid(0) < 0)
        abort();
    if (log_fd < 0)
        return fail(EXIT_FAILED, "cannot open %s: %s", path, strerror(errno));

    fflush(NULL);
    pid_t guardian = getpid(), child = fork();
    if (child < 0)
        return fail(EXIT_FAILED, "fork: %s", strerror(errno));
    if (child == 0) {
        int result = run_lab();
        /* If our parent was killed, nobody else does this. */
        if (getppid() != guardian)
            lab_clean();
        _exit(result);
    }
    daemon_forget();                         /* only the child reports */
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    int status = 0;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR)
        if (stopping)
            kill(child, SIGTERM);
    return lab_clean() && WIFEXITED(status) ? WEXITSTATUS(status)
                                            : EXIT_FAILED;
}
