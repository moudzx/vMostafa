/*
 * Measures this host and its VMs ten times per second, and tells the
 * controller once per second what it saw. All of it comes from outside: from
 * Linux, from the VM processes, and from small tests of our own. Nothing looks
 * into a VM.
 *
 *   main thread    takes the samples, and measures how late it wakes up
 *   disk thread    reads 4 KB from a disk, five times per second. It may hang
 *                  as long as the disk does.
 *   report thread  talks to the controller, and does what it asks for
 *
 * A host of the lab is only a part of this computer. The lab tells us which
 * control group it is, how many processors it has and how much memory. We
 * never look at the limits of that group, because they are the faults.
 */
#define _GNU_SOURCE
#include "cli.h"
#include "cluster.h"
#include "counters.h"
#include "detect.h"
#include "json.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/ip_icmp.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define EVERY_NS   100000000ll               /* one sample */
#define WINDOW     20                        /* samples: two seconds */
#define PING_KEEP  100                       /* of each peer: ten seconds */
#define PING_LOST  1000000000ll
#define PROBE_NS   200000000ll
#define MOST_PEERS 31
#define SECOND     1000000000ll

static const struct cluster *self;
static const char *own_address;
static char group[256];                      /* "" : the whole computer */
static int  cpus;
static long long total_mb;

static long long now_ns(clockid_t clock)
{
    struct timespec t;
    clock_gettime(clock, &t);
    return (long long)t.tv_sec * SECOND + t.tv_nsec;
}

static void sleep_until(long long when)
{
    struct timespec t = { when / SECOND, when % SECOND };
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL);
}

static bool read_file(const char *path, char *text, size_t size)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n = fd >= 0 ? read(fd, text, size - 1) : -1;
    if (fd >= 0)
        close(fd);
    text[n > 0 ? n : 0] = '\0';
    return n > 0;
}

/* The number after a word, such as "usage_usec 1234" or "some ... total=5" */
static long long number_after(const char *text, const char *word)
{
    const char *at = strstr(text, word);
    return at ? atoll(at + strlen(word)) : 0;
}

static int limited(long long value)
{
    return value < 0 ? 0 : value > 2000000000 ? 2000000000 : (int)value;
}

/* ---- VMs ----------------------------------------------------------------- */

struct vm_sample {
    long long at, run, wait, held, exits, requests, kb, disk_ns, standing;
    long long flushes, flush_ns;
    long long packets, net_bytes, dropped, faults;
    uint64_t  times[COUNTERS_TIMES];
};
static struct watched {
    char      name[NAME_MAX_LENGTH + 1];     /* "" : free */
    long long id;
    int       pid, cpu_thread, memory_mb;
    long long swapped_kb;
    const struct vm_counters *shared;
    unsigned  count;                         /* samples so far */
    struct vm_sample sample[WINDOW + 1];     /* a ring */
    char      disk[PATH_MAX];                /* one of them, or "" */
} watched[MOST_VMS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static void take_sample(struct watched *w, long long at)
{
    const struct vm_counters *c = w->shared;
    struct vm_sample *s = &w->sample[w->count++ % (WINDOW + 1)];
    char path[96], text[1024], status[4096];
    memset(s, 0, sizeof *s);
    s->at = at;
    snprintf(path, sizeof path, "/proc/%d/task/%d/schedstat", w->pid,
             w->cpu_thread);
    if (read_file(path, text, sizeof text))
        sscanf(text, "%lld %lld", &s->run, &s->wait);
    snprintf(path, sizeof path, "/proc/%d/stat", w->pid);
    if (read_file(path, text, sizeof text)) {
        const char *p = strrchr(text, ')');
        if (!p || sscanf(p, ") %*c %*d %*d %*d %*d %*d %*u %*u %*u %lld",
                         &s->faults) != 1)
            s->faults = 0;
    }
    /* This one is a little slow to read, and changes slowly. */
    if (w->count % 5 == 1) {
        snprintf(path, sizeof path, "/proc/%d/status", w->pid);
        if (read_file(path, status, sizeof status))
            w->swapped_kb = number_after(status, "VmSwap:");
    }
    s->held = (long long)count_get(&c->held_ns);
    s->exits = (long long)count_get(&c->exits);
    s->packets = (long long)(count_get(&c->sent) + count_get(&c->received));
    s->net_bytes = (long long)(count_get(&c->sent_bytes) +
                               count_get(&c->received_bytes));
    s->dropped = (long long)count_get(&c->dropped);
    for (unsigned i = 0; i < COUNTERS_DISKS; i++) {
        const struct disk_counters *d = &c->disks[i];
        s->requests += (long long)count_get(&d->requests);
        s->kb += (long long)count_get(&d->bytes) / 1024;
        s->disk_ns += (long long)count_get(&d->time_ns);
        s->flushes += (long long)count_get(&d->flushes);
        s->flush_ns += (long long)count_get(&d->flush_ns);
        for (unsigned t = 0; t < COUNTERS_TIMES; t++)
            s->times[t] += count_get(&d->times[t]);
        long long since = (long long)count_get(&d->since_ns);
        if (count_get(&d->running) && at - since > s->standing)
            s->standing = at - since;
    }
}

static void summarize(const struct watched *w, struct vm_measure *v)
{
    unsigned have = w->count > WINDOW ? WINDOW + 1 : w->count;
    const struct vm_sample *b = &w->sample[(w->count - 1) % (WINDOW + 1)];
    const struct vm_sample *a = &w->sample[(w->count - have) % (WINDOW + 1)];
    long long time = b->at - a->at;
    memset(v, 0, sizeof *v);
    strcpy(v->name, w->name);
    v->id = w->id;
    v->memory_mb = w->memory_mb;
    v->busy = (int)__atomic_load_n(&w->shared->busy, __ATOMIC_RELAXED);
    v->limit = (int)w->shared->cpu_percent;
    if (have < 5 || time <= 0)
        return;                              /* too early to say anything */
#define RATE(field) limited((b->field - a->field) * SECOND / time)
#define SHARE(field) limited((b->field - a->field) * 1000 / time)
    v->run_pm = SHARE(run);
    v->wait_pm = SHARE(wait);
    v->held_pm = SHARE(held);
    v->exits = RATE(exits);
    v->requests = RATE(requests);
    if (b->requests > a->requests) {
        v->requests = v->requests ? v->requests : 1;
        v->disk_us = limited((b->disk_ns - a->disk_ns) /
                             (b->requests - a->requests) / 1000);
    }
    v->flushes = RATE(flushes);
    if (b->flushes > a->flushes) {
        v->flushes = v->flushes ? v->flushes : 1;
        v->flush_us = limited((b->flush_ns - a->flush_ns) /
                              (b->flushes - a->flushes) / 1000);
    }
    v->disk_kb = RATE(kb);
    v->packets = RATE(packets);
    v->net_kb = limited((b->net_bytes - a->net_bytes) / 1024 * SECOND / time);
    v->dropped = RATE(dropped);
    v->faults = RATE(faults);
    v->swapped_mb = limited(w->swapped_kb / 1024);
#undef RATE
#undef SHARE
    v->full = count_get(&w->shared->full) != 0;
    for (unsigned t = 0; t < COUNTERS_TIMES; t++)
        if (b->times[t] > a->times[t])
            v->disk_worst_us = 1 << t;
    for (unsigned i = 0; i < have; i++) {
        int us = limited(w->sample[i].standing / 1000);
        v->disk_worst_us = us > v->disk_worst_us ? us : v->disk_worst_us;
    }
    if (v->disk_us == 0 && b->standing > 0)
        v->disk_us = limited(b->standing / 1000);
}

static void forget_vm(struct watched *w)
{
    if (w->shared)
        munmap((void *)w->shared, sizeof *w->shared);
    memset(w, 0, sizeof *w);
}

static int megabytes(const char *text)
{
    char *end;
    long long value = strtoll(text, &end, 10);
    return limited(*end == 'G' ? value * 1024 : value);
}

/* Which VMs run here now? */
static void look_for_vms(void)
{
    static char names[MOST_VMS][NAME_MAX_LENGTH + 1];
    static struct vm_config c;
    bool there[MOST_VMS] = { false };
    unsigned count = store_list(names, MOST_VMS);
    for (unsigned i = 0; i < count; i++) {
        char path[PATH_MAX];
        struct watched *w = NULL, *free_one = NULL;
        store_file(names[i], STORE_ARRIVING, path);
        if (!store_is_running(names[i]) || access(path, F_OK) == 0)
            continue;
        for (unsigned j = 0; j < MOST_VMS; j++) {
            if (strcmp(watched[j].name, names[i]) == 0)
                w = &watched[j];
            else if (!watched[j].name[0])
                free_one = &watched[j];
        }
        store_file(names[i], COUNTERS_FILE, path);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        struct stat info;
        void *page = MAP_FAILED;
        if (fd >= 0 && fstat(fd, &info) == 0 &&
            info.st_size == sizeof(struct vm_counters))
            page = mmap(NULL, sizeof(struct vm_counters), PROT_READ,
                        MAP_SHARED, fd, 0);
        if (fd >= 0)
            close(fd);
        if (page == MAP_FAILED)
            continue;                        /* from an older version */
        const struct vm_counters *shared = page;
        if (shared->magic != COUNTERS_MAGIC || shared->cpu_thread == 0 ||
            (w && w->pid == shared->pid) || !(w || free_one) ||
            store_load(names[i], &c)) {
            if (w && w->pid == shared->pid)
                there[w - watched] = true;
            munmap(page, sizeof *shared);
            continue;
        }
        w = w ? w : free_one;
        forget_vm(w);
        strcpy(w->name, names[i]);
        w->id = c.vm_id;
        w->memory_mb = megabytes(c.memory);
        w->shared = shared;
        w->pid = shared->pid;
        w->cpu_thread = shared->cpu_thread;
        if (c.disk_count > 0)
            snprintf(w->disk, sizeof w->disk, "%s", c.disk[0]);
        there[w - watched] = true;
    }
    for (unsigned j = 0; j < MOST_VMS; j++)
        if (watched[j].name[0] && !there[j])
            forget_vm(&watched[j]);
}

/* ---- The disk of the host ------------------------------------------------ */

static struct {
    long long started;                       /* 0: no read is going on */
    unsigned  count;
    struct { long long at, took; } done[WINDOW];
} probe;

/* Without a VM that has a disk, read a small file next to the VMs. */
static void own_file(char *path, size_t size)
{
    char file[PATH_MAX];
    store_file(".", "probe", file);
    snprintf(path, size, "%s", file);
    if (access(path, F_OK) == 0)
        return;
    int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    static char block[65536];
    memset(block, 1, sizeof block);
    if (fd < 0 || write(fd, block, sizeof block) != sizeof block ||
        fdatasync(fd) < 0)
        service_say("cannot write %s", path);
    if (fd >= 0)
        close(fd);
}

static void *disk_thread(void *unused)
{
    (void)unused;
    char own[PATH_MAX], path[PATH_MAX];
    void *buffer;
    unsigned next = 0, seed = (unsigned)getpid();
    own_file(own, sizeof own);
    if (posix_memalign(&buffer, 4096, 4096))
        return NULL;
    for (long long when = now_ns(CLOCK_MONOTONIC);; when += PROBE_NS) {
        long long now = now_ns(CLOCK_MONOTONIC);
        if (when < now - PROBE_NS)
            when = now;                      /* the last one took long */
        sleep_until(when);
        snprintf(path, sizeof path, "%s", own);
        pthread_mutex_lock(&lock);
        for (unsigned i = 0; i < MOST_VMS; i++) {
            const struct watched *w = &watched[(next + i) % MOST_VMS];
            if (w->name[0] && w->disk[0]) {
                snprintf(path, sizeof path, "%s", w->disk);
                next = (next + i + 1) % MOST_VMS;
                break;
            }
        }
        pthread_mutex_unlock(&lock);
        /* Open it only for a moment, so that nobody finds it in use. */
        int fd = open(path, O_RDONLY | O_DIRECT | O_CLOEXEC);
        off_t size = fd >= 0 ? lseek(fd, 0, SEEK_END) : 0;
        if (size >= 4096) {
            off_t at = (off_t)((unsigned)rand_r(&seed) %
                               (unsigned long long)(size / 4096)) * 4096;
            long long start = now_ns(CLOCK_MONOTONIC);
            __atomic_store_n(&probe.started, start, __ATOMIC_SEQ_CST);
            ssize_t n = pread(fd, buffer, 4096, at);
            long long end = now_ns(CLOCK_MONOTONIC);
            pthread_mutex_lock(&lock);
            __atomic_store_n(&probe.started, 0, __ATOMIC_SEQ_CST);
            if (n == 4096) {
                probe.done[probe.count % WINDOW].at = end;
                probe.done[probe.count++ % WINDOW].took = end - start;
            }
            pthread_mutex_unlock(&lock);
        }
        if (fd >= 0)
            close(fd);
    }
}

static int compare(const void *a, const void *b)
{
    long long x = *(const long long *)a, y = *(const long long *)b;
    return (x > y) - (x < y);
}

static void measure_disk(struct host_measure *m, long long now)
{
    long long took[WINDOW + 1], start;
    unsigned n = 0;
    for (unsigned i = 0; i < WINDOW; i++)
        if (probe.done[i].at && now - probe.done[i].at < 2 * SECOND)
            took[n++] = probe.done[i].took;
    start = __atomic_load_n(&probe.started, __ATOMIC_SEQ_CST);
    /* One that hangs counts as soon as it is slower than the others. */
    if (start && (n == 0 || now - start > took[0]))
        took[n++] = now - start;
    m->disk_us = m->disk_worst_us = UNKNOWN;
    if (n == 0)
        return;
    qsort(took, n, sizeof took[0], compare);
    m->disk_us = limited(took[n / 2] / 1000);
    m->disk_worst_us = limited(took[n - 1] / 1000);
}

/* ---- The network ---------------------------------------------------------
 *
 * The kernel answers a ping itself, and writes down when a packet came. So
 * neither busy processors here nor there change the result.
 */
static struct peer {
    struct in_addr ip;
    unsigned  count;
    struct { long long sent, took; } ping[PING_KEEP];    /* took 0: waiting */
} peers[MOST_PEERS];
static unsigned peer_count;
static int      ping_fd = -1;

static void open_ping(void)
{
    int one = 1;
    ping_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
                     IPPROTO_ICMP);
    if (ping_fd < 0)
        service_say("no pings are allowed here (%s), so a sick network will "
                    "not be noticed", strerror(errno));
    else
        setsockopt(ping_fd, SOL_SOCKET, SO_TIMESTAMPNS, &one, sizeof one);
}

static void receive_pings(void)
{
    union { struct cmsghdr align; char bytes[128]; } control;
    struct { struct icmphdr header; uint32_t number; } packet;
    struct sockaddr_in from;
    for (;;) {
        struct iovec piece = { &packet, sizeof packet };
        struct msghdr message = { .msg_name = &from, .msg_namelen = sizeof from,
                                  .msg_iov = &piece, .msg_iovlen = 1,
                                  .msg_control = &control,
                                  .msg_controllen = sizeof control };
        ssize_t n = recvmsg(ping_fd, &message, MSG_DONTWAIT);
        if (n < 0)
            return;
        if (n < (ssize_t)sizeof packet ||
            packet.header.type != ICMP_ECHOREPLY)
            continue;
        long long at = now_ns(CLOCK_REALTIME);
        for (struct cmsghdr *h = CMSG_FIRSTHDR(&message); h;
             h = CMSG_NXTHDR(&message, h))
            if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_TIMESTAMPNS) {
                struct timespec t;
                memcpy(&t, CMSG_DATA(h), sizeof t);
                at = (long long)t.tv_sec * SECOND + t.tv_nsec;
            }
        for (unsigned i = 0; i < peer_count; i++) {
            struct peer *p = &peers[i];
            unsigned number = packet.number;
            if (p->ip.s_addr != from.sin_addr.s_addr || number >= p->count ||
                p->count - number > PING_KEEP ||
                p->ping[number % PING_KEEP].took)
                continue;
            long long took = at - p->ping[number % PING_KEEP].sent;
            p->ping[number % PING_KEEP].took = took > 1000 ? took : 1000;
        }
    }
}

static void send_pings(void)
{
    if (ping_fd < 0)
        return;
    receive_pings();
    for (unsigned i = 0; i < peer_count; i++) {
        struct peer *p = &peers[i];
        struct sockaddr_in to = { .sin_family = AF_INET, .sin_addr = p->ip };
        struct { struct icmphdr header; uint32_t number; } packet;
        memset(&packet, 0, sizeof packet);
        packet.header.type = ICMP_ECHO;
        packet.header.un.echo.sequence = htons((uint16_t)p->count);
        packet.number = p->count;
        long long now = now_ns(CLOCK_REALTIME);
        if (sendto(ping_fd, &packet, sizeof packet, MSG_DONTWAIT,
                   (struct sockaddr *)&to, sizeof to) != sizeof packet)
            continue;                        /* not lost, but never sent */
        p->ping[p->count % PING_KEEP].took = 0;
        p->ping[p->count++ % PING_KEEP].sent = now;
    }
}

/* The best way out counts. If only one other host is hard to reach, then that
 * one has the problem. */
static void measure_network(struct host_measure *m)
{
    long long now = now_ns(CLOCK_REALTIME);
    m->net_us = UNKNOWN;
    for (unsigned i = 0; i < peer_count; i++) {
        const struct peer *p = &peers[i];
        long long took[WINDOW];
        unsigned have = p->count > PING_KEEP ? PING_KEEP : p->count;
        unsigned known = 0, lost = 0, recent = 0;
        for (unsigned k = 1; k <= have; k++) {
            long long sent = p->ping[(p->count - k) % PING_KEEP].sent;
            long long t = p->ping[(p->count - k) % PING_KEEP].took;
            if (t == 0 && now - sent < PING_LOST)
                continue;
            known++;
            lost += t == 0;
            if (t && now - sent < 3 * SECOND && recent < WINDOW)
                took[recent++] = t;
        }
        if (recent == 0)
            continue;                        /* it may be switched off */
        qsort(took, recent, sizeof took[0], compare);
        int us = limited(took[recent / 2] / 1000);
        int pm = (int)(lost * 1000 / known);
        if (m->net_us < 0 || us < m->net_us)
            m->net_us = us;
        if (m->net_count == 0 || pm < m->lost_pm) {
            m->lost_pm = pm;
            m->net_count = (int)known;
        }
    }
}

static void set_peers(const char *text)
{
    char list[2048], *next = list, *word;
    struct peer *old = malloc(sizeof peers);
    unsigned old_count = peer_count, n = 0;
    if (!old)
        return;
    snprintf(list, sizeof list, "%s", text);
    memcpy(old, peers, sizeof peers);
    while ((word = strsep(&next, " ")) && n < MOST_PEERS) {
        struct in_addr ip;
        if (inet_pton(AF_INET, word, &ip) != 1)
            continue;
        struct peer *p = NULL;
        for (unsigned i = 0; i < old_count; i++)
            if (old[i].ip.s_addr == ip.s_addr)
                p = &old[i];
        if (p)
            peers[n] = *p;
        else
            memset(&peers[n], 0, sizeof peers[n]);
        peers[n++].ip = ip;
    }
    peer_count = n;
    free(old);
}

/* ---- Processors and memory ----------------------------------------------- */

struct host_sample { long long at, used, cpu, memory, late; };
static struct host_sample host_sample[WINDOW + 1];
static unsigned host_count;
static unsigned long long ticks, missed;

static void group_file(char *path, size_t size, const char *in_group,
                       const char *whole)
{
    if (group[0])
        snprintf(path, size, "/sys/fs/cgroup%s/%s", group, in_group);
    else
        snprintf(path, size, "%s", whole);
}

/* How long did at least one program have to wait, in ns */
static long long pressure(const char *in_group, const char *whole)
{
    char path[512], text[512];
    group_file(path, sizeof path, in_group, whole);
    return read_file(path, text, sizeof text)
               ? number_after(text, "total=") * 1000 : 0;
}

static void sample_host(long long at, long long late)
{
    struct host_sample *s = &host_sample[host_count++ % (WINDOW + 1)];
    char path[512], text[4096];
    s->at = at;
    s->late = late;
    group_file(path, sizeof path, "cpu.stat", "/proc/stat");
    s->used = 0;
    if (read_file(path, text, sizeof text)) {
        long long user = 0, nice = 0, sys = 0, idle, io, irq = 0, soft = 0;
        if (group[0])
            s->used = number_after(text, "usage_usec ") * 1000;
        else if (sscanf(text, "cpu %lld %lld %lld %lld %lld %lld %lld", &user,
                        &nice, &sys, &idle, &io, &irq, &soft) == 7)
            s->used = (user + nice + sys + irq + soft) *
                      (SECOND / sysconf(_SC_CLK_TCK));
    }
    s->cpu = pressure("cpu.pressure", "/proc/pressure/cpu");
    s->memory = pressure("memory.pressure", "/proc/pressure/memory");
}

static void measure_memory(struct host_measure *m)
{
    char path[512], text[8192];
    long long available = 0, promised = 0;
    if (group[0]) {
        group_file(path, sizeof path, "memory.current", "");
        read_file(path, text, sizeof text);
        available = total_mb - (atoll(text) >> 20);
        group_file(path, sizeof path, "memory.stat", "");
        if (read_file(path, text, sizeof text))  /* Linux can take it back */
            available += number_after(text, "\nfile ") >> 20;
    } else if (read_file("/proc/meminfo", text, sizeof text)) {
        total_mb = number_after(text, "MemTotal:") / 1024;
        available = number_after(text, "MemAvailable:") / 1024;
        if (self->most_mb && self->most_mb < total_mb)
            total_mb = self->most_mb;
    }
    /* A VM may use its memory later. */
    for (unsigned i = 0; i < m->vm_count; i++)
        promised += m->vm[i].memory_mb;
    if (available > total_mb - promised)
        available = total_mb - promised;
    m->memory_mb = limited(total_mb > 0 ? total_mb : 1);
    m->free_mb = limited(available);
}

static void measure_host(struct host_measure *m, long long now)
{
    unsigned have = host_count > WINDOW ? WINDOW + 1 : host_count;
    const struct host_sample *b = &host_sample[(host_count - 1) % (WINDOW + 1)];
    const struct host_sample *a = &host_sample[(host_count - have) %
                                               (WINDOW + 1)];
    long long time = b->at - a->at, late = 0;
    memset(m, 0, sizeof *m);
    m->cpus = cpus;
    if (time > 0) {
        m->used_pm = limited((b->used - a->used) * 1000 / time / cpus);
        m->cpu_pressure_pm = limited((b->cpu - a->cpu) * 1000 / time);
        m->memory_pressure_pm = limited((b->memory - a->memory) * 1000 / time);
    }
    for (unsigned i = 0; i < have; i++)
        late += host_sample[i].late;
    m->late_us = limited(late / have / 1000);
    m->missed_pm = limited((long long)(missed * 1000 / (ticks ? ticks : 1)));
    for (unsigned i = 0; i < MOST_VMS; i++)
        if (watched[i].name[0] && watched[i].count > 0)
            summarize(&watched[i], &m->vm[m->vm_count++]);
    measure_memory(m);
    measure_disk(m, now);
    measure_network(m);
}

/* ---- What the controller wants ------------------------------------------- */

static struct task {
    long long id;
    pid_t     pid;
    int       out, state;
    size_t    used;
    char      text[512];
} tasks[DETECT_ORDERS];

static void watch_tasks(struct host_measure *m)
{
    for (unsigned i = 0; i < DETECT_ORDERS; i++) {
        struct task *t = &tasks[i];
        int status;
        if (t->state == ORDER_RUNNING) {
            ssize_t n;
            while ((n = read(t->out, t->text + t->used,
                             sizeof t->text - 1 - t->used)) > 0)
                t->used += (size_t)n;
            t->text[t->used] = '\0';
            if (waitpid(t->pid, &status, WNOHANG) == t->pid) {
                t->state = WIFEXITED(status) && WEXITSTATUS(status) == 0
                               ? ORDER_DONE : ORDER_FAILED;
                close(t->out);
                for (char *p = t->text; *p; p++)
                    if ((unsigned char)*p < 0x20)
                        *p = p[1] ? ' ' : '\0';
                service_say("order %lld: %s", t->id, t->text);
            }
        }
        const char *text = strncmp(t->text, "vmostafa: ", 5) == 0 ? t->text + 5
                                                             : t->text;
        m->order[i].id = t->id;
        m->order[i].state = t->state;
        snprintf(m->order[i].text, sizeof m->order[i].text, "%.150s",
                 t->state == ORDER_RUNNING ? "" : text);
    }
}

static void do_order(const char *answer)
{
    char name[NAME_MAX_LENGTH + 1], to[CLUSTER_NAME + 1], percent_text[16];
    long long id = 0, percent = 0;
    struct task *t = NULL;
    int out[2];
    if (!json_get_number(answer, "order", &id) || id <= 0 ||
        !json_get_text(answer, "name", name, sizeof name) ||
        !json_get_text(answer, "to", to, sizeof to) ||
        !json_get_number(answer, "percent", &percent) ||
        !store_name_is_valid(name) || (to[0] && !store_name_is_valid(to)))
        return;
    for (unsigned i = 0; i < DETECT_ORDERS; i++) {
        if (tasks[i].id == id)
            return;                          /* we know that already */
        if (tasks[i].state != ORDER_RUNNING && (!t || tasks[i].id < t->id))
            t = &tasks[i];
    }
    if (!t || pipe2(out, O_CLOEXEC) < 0)
        return;
    snprintf(percent_text, sizeof percent_text, "%lld", percent);
    /* It suffers here. So a longer pause is better than to stay. */
    char *move[] = { "vmostafa", "migrate", name, "--to", to, "--at-most", "2000",
                     NULL };
    char *limit[] = { "vmostafa", "limit", name, percent_text, NULL };
    pid_t child = fork();
    if (child == 0) {
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        dup2(out[1], 1);
        dup2(out[1], 2);
        execv("/proc/self/exe", to[0] ? move : limit);
        _exit(127);
    }
    close(out[1]);
    fcntl(out[0], F_SETFL, O_NONBLOCK);
    if (child < 0) {
        close(out[0]);
        return;
    }
    *t = (struct task){ .id = id, .pid = child, .out = out[0],
                        .state = ORDER_RUNNING };
    service_say("order %lld: %s %s", id, to[0] ? "move" : "limit", name);
}

static void *report_thread(void *unused)
{
    (void)unused;
    static struct host_measure m;
    static char answer[CLUSTER_REPLY], list[2048];
    for (long long when = now_ns(CLOCK_MONOTONIC);; when += SECOND) {
        long long now = now_ns(CLOCK_MONOTONIC);
        if (when < now - SECOND)
            when = now;
        sleep_until(when);
        char *text = NULL;
        size_t size;
        FILE *f = open_memstream(&text, &size);
        if (!f)
            continue;
        pthread_mutex_lock(&lock);
        if (host_count > 0)
            measure_host(&m, now_ns(CLOCK_MONOTONIC));
        pthread_mutex_unlock(&lock);
        watch_tasks(&m);
        measure_print(f, &m);
        if (fclose(f) != 0 || m.cpus == 0) {
            free(text);
            continue;
        }
        struct cluster_request q = { .op = "report", .address = own_address,
                                     .report = text };
        if (cluster_ask(self, &q, answer, sizeof answer) == 1) {
            do_order(answer);
            if (json_get_text(answer, "peers", list, sizeof list)) {
                pthread_mutex_lock(&lock);
                set_peers(list);
                pthread_mutex_unlock(&lock);
            }
        }
        free(text);
    }
    return NULL;
}

/* ---- The process --------------------------------------------------------- */

static void find_size(void)
{
    const char *g = getenv("VMM_LAB_GROUP"), *c = getenv("VMM_LAB_CPUS");
    const char *m = getenv("VMM_LAB_MEMORY");
    cpu_set_t set;
    if (g && c && m && g[0] == '/' && atoi(c) > 0) {
        snprintf(group, sizeof group, "%s", g);
        cpus = atoi(c);
        total_mb = atoll(m);
        return;
    }
    cpus = sched_getaffinity(0, sizeof set, &set) == 0 ? CPU_COUNT(&set) : 1;
}

static void measure_run(void)
{
    pthread_t thread;
    find_size();
    open_ping();
    if (pthread_create(&thread, NULL, disk_thread, NULL) ||
        pthread_create(&thread, NULL, report_thread, NULL)) {
        service_say("cannot start the measurements");
        _exit(1);
    }
    for (long long when = now_ns(CLOCK_MONOTONIC);; when += EVERY_NS) {
        sleep_until(when);
        long long now = now_ns(CLOCK_MONOTONIC), late = now - when;
        pthread_mutex_lock(&lock);
        /* How long after its time did this one come? A sample that comes more
         * than one period late replaces those that were missed. */
        unsigned long long lost = (unsigned long long)(late / EVERY_NS);
        ticks += 1 + lost;
        missed += lost;
        when += (long long)lost * EVERY_NS;
        if (host_count % 5 == 0)
            look_for_vms();
        send_pings();
        sample_host(now, late);
        for (unsigned i = 0; i < MOST_VMS; i++)
            if (watched[i].name[0])
                take_sample(&watched[i], now);
        pthread_mutex_unlock(&lock);
    }
}

int measure_start(const struct cluster *cluster, const char *address)
{
    pid_t parent = getpid();
    self = cluster;
    own_address = address;
    fflush(NULL);
    pid_t child = fork();
    if (child != 0)
        return child;
    prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (getppid() != parent)
        _exit(0);
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    measure_run();
    return -1;                               /* never */
}
