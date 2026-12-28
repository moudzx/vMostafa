/*
 * Customers for the apps in the VMs. It measures what the model has to learn
 * to estimate: how long a real answer takes.
 *
 *   load OUTPUT
 *
 * Commands on its input, one per line:
 *   vm NAME APP IP         a new VM. APP is redis, nginx or postgres
 *   rate NAME NUMBER       so many requests per second, from now on
 *   heavy NAME 0|1         one of five requests is a very expensive one
 *   work NAME PERCENT      so many requests need a millisecond or more of the
 *                          processor, and the others almost nothing
 *   quit
 *
 * Each second, it writes a line for each VM:
 *   TIME_MS NAME ERRORS BUCKET:COUNT ...
 * Bucket b holds answers that took up to 1.1^b microseconds.
 *
 * Requests come at fixed times, whether the last one was answered or not. The
 * time counts from when a request should have been sent. Otherwise, an app
 * that stands still for a second would have only one slow answer.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum { MOST_VMS = 32, CONNECTIONS = 8, BUCKETS = 200 };
enum app { REDIS, NGINX, POSTGRES };
enum what { READ, WRITE, WORK, HEAVY };
static const char *const app_names[] = { "redis", "nginx", "postgres" };
static const uint16_t ports[] = { 6379, 80, 5432 };
#define LATE_NS 5000000000ll                 /* nobody waits longer */

static struct vm {
    char     name[64];
    enum app app;
    struct sockaddr_in address;
    unsigned rate, heavy, work;                    /* atomic */
    unsigned errors, count[BUCKETS];         /* atomic, of this second */
} vms[MOST_VMS];
static unsigned vm_count;
struct customer { struct vm *vm; unsigned number; };

static int64_t now_ns(clockid_t clock)
{
    struct timespec t;
    clock_gettime(clock, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static void sleep_until(int64_t when)
{
    struct timespec t = { when / 1000000000, when % 1000000000 };
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL);
}

static bool send_all(int fd, const void *data, size_t size)
{
    return send(fd, data, size, MSG_NOSIGNAL) == (ssize_t)size;
}

static ssize_t receive(int fd, char *data, size_t size)
{
    ssize_t n;
    while ((n = recv(fd, data, size, 0)) < 0 && errno == EINTR)
        ;
    return n;
}

/* ---- PostgreSQL: messages have a letter, a length and data --------------- */

/* Read answers until the server is ready for the next query. */
static bool postgres_ready(int fd)
{
    static __thread char data[65536];
    size_t have = 0;
    bool ok = true;
    for (;;) {
        ssize_t n = receive(fd, data + have, sizeof data - have);
        if (n <= 0)
            return false;
        have += (size_t)n;
        size_t at = 0;
        while (have - at >= 5) {
            uint32_t length;
            memcpy(&length, data + at + 1, 4);
            length = ntohl(length) + 1;
            if (length > sizeof data)
                return false;
            if (have - at < length)
                break;
            if (data[at] == 'E')
                ok = false;
            if (data[at] == 'Z')
                return ok;
            at += length;
        }
        memmove(data, data + at, have - at);
        have -= at;
    }
}

static bool postgres_login(int fd)
{
    static const char words[] = "\0\3\0\0user\0postgres\0database\0postgres\0";
    char data[4 + sizeof words];
    uint32_t length = htonl(sizeof data);
    memcpy(data, &length, 4);
    memcpy(data + 4, words, sizeof words);
    return send_all(fd, data, sizeof data) && postgres_ready(fd);
}

static bool ask_postgres(int fd, unsigned key, enum what what)
{
    char data[256];
    int n = what >= WORK
        ? snprintf(data + 5, sizeof data - 5,
                   "select sum(i) from generate_series(1, %d) i",
                   what == HEAVY ? 100000 : 30000)
        : snprintf(data + 5, sizeof data - 5, what == WRITE
                   ? "update kv set v = v + 1 where k = %u"
                   : "select v from kv where k = %u", key % 20000);
    uint32_t length = htonl((uint32_t)n + 5);
    data[0] = 'Q';
    memcpy(data + 1, &length, 4);
    return send_all(fd, data, (size_t)n + 6) && postgres_ready(fd);
}

/* ---- Redis --------------------------------------------------------------- */

static bool ask_redis(int fd, unsigned key, enum what what)
{
    char data[512];
    int n = what >= WORK
        ? snprintf(data, sizeof data, "EVAL \"local s = 0 for i = 1, %d "
                   "do s = s + i end return 1\" 0\r\n",
                   what == HEAVY ? 400000 : 100000)
        : snprintf(data, sizeof data, what == WRITE ? "SET k%u %0100u\r\n"
                                            : "GET k%u\r\n",
                   key % 20000, key);
    if (!send_all(fd, data, (size_t)n))
        return false;
    /* All our answers are shorter than one packet. */
    ssize_t got = receive(fd, data, sizeof data);
    return got > 0 && data[0] != '-';
}

/* ---- Nginx --------------------------------------------------------------- */

static bool ask_nginx(int fd, unsigned key, enum what what)
{
    static __thread char data[65536];
    int n = what == HEAVY
                ? snprintf(data, 200, "GET /big HTTP/1.1\r\nHost: a\r\n\r\n")
            : what == WORK
                ? snprintf(data, 200, "GET /text HTTP/1.1\r\nHost: a\r\n"
                           "Accept-Encoding: gzip\r\n\r\n")
                  : snprintf(data, 200, "GET /%u HTTP/1.1\r\nHost: a\r\n\r\n",
                             key % 1000);
    if (!send_all(fd, data, (size_t)n))
        return false;
    size_t have = 0;
    long long left = -1;
    bool chunks = false;                     /* the length is not known yet */
    char tail[5] = "";
    for (;;) {
        ssize_t got = receive(fd, data + have, sizeof data - 1 - have);
        if (got <= 0)
            return false;
        if (chunks || left < 0) {            /* the last five bytes */
            const char *end = data + have + got;
            size_t n5 = (size_t)got < 5 ? (size_t)got : 5;
            memmove(tail, tail + n5, 5 - n5);
            memcpy(tail + 5 - n5, end - n5, n5);
        }
        if (chunks) {
            if (memcmp(tail, "0\r\n\r\n", 5) == 0)
                return true;
            continue;
        }
        if (left < 0) {
            have += (size_t)got;
            data[have] = '\0';
            char *body = strstr(data, "\r\n\r\n");
            char *length = strcasestr(data, "content-length:");
            if (!body)
                continue;
            if (body && strcasestr(data, "transfer-encoding: chunked")) {
                chunks = true;
                have = 0;
                if (memcmp(tail, "0\r\n\r\n", 5) == 0)
                    return true;
                continue;
            }
            if (!length || strncmp(data, "HTTP/1.1 200", 12) != 0)
                return false;
            left = atoll(length + 15) - (long long)(have - (size_t)(body + 4 -
                                                                    data));
            have = 0;
        } else {
            left -= got;
        }
        if (left <= 0)
            return left == 0;
    }
}

/* ---- One customer -------------------------------------------------------- */

static int start(const struct vm *vm)
{
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), one = 1;
    /* A login may take longer. If all of them gave up too early and tried
     * again, a slow server would never have time for a single one. */
    struct timeval limit = { .tv_sec = 20 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    if (connect(fd, (const struct sockaddr *)&vm->address,
                sizeof vm->address) < 0 ||
        (vm->app == POSTGRES && !postgres_login(fd))) {
        close(fd);
        return -1;
    }
    limit.tv_sec = 5;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    return fd;
}

static void *customer(void *argument)
{
    struct customer *c = argument;
    struct vm *vm = c->vm;
    unsigned seed = (unsigned)(vm - vms) * 100 + c->number, rate = 0;
    int64_t next = 0, every = 0;
    int fd = -1;
    for (;;) {
        unsigned wanted = __atomic_load_n(&vm->rate, __ATOMIC_RELAXED);
        int64_t now = now_ns(CLOCK_MONOTONIC);
        if (wanted != rate) {
            rate = wanted;
            every = rate ? 1000000000ll * CONNECTIONS / rate : 0;
            next = now + (rate ? every * c->number / CONNECTIONS : 0);
        }
        if (rate == 0) {
            usleep(50000);
            continue;
        }
        /* A new rate should not have to wait for a very slow old one. */
        if (next - now > 100000000) {
            usleep(50000);
            continue;
        }
        sleep_until(next);
        unsigned key = (unsigned)rand_r(&seed);
        bool heavy = __atomic_load_n(&vm->heavy, __ATOMIC_RELAXED) &&
                     rand_r(&seed) % 5 == 0;
        unsigned work = __atomic_load_n(&vm->work, __ATOMIC_RELAXED);
        enum what what = heavy ? HEAVY
                         : (unsigned)rand_r(&seed) % 100 < work ? WORK
                         : rand_r(&seed) % 10 < 3 ? WRITE : READ;
        bool ok = fd >= 0;
        if (!ok)
            ok = (fd = start(vm)) >= 0;
        if (ok)
            ok = vm->app == REDIS ? ask_redis(fd, key, what)
                 : vm->app == NGINX ? ask_nginx(fd, key, what)
                 : ask_postgres(fd, key, what);
        int64_t end = now_ns(CLOCK_MONOTONIC), took = end - next;
        if (!ok) {
            __atomic_fetch_add(&vm->errors, 1, __ATOMIC_RELAXED);
            took = LATE_NS;
            if (fd >= 0)
                close(fd);
            fd = -1;
            if (end - next < 100000000)
                usleep(100000);              /* it refuses: do not hurry */
        }
        double us = (double)(took < LATE_NS ? took : LATE_NS) / 1000;
        int bucket = us <= 1 ? 0 : (int)ceil(log(us) / log(1.1));
        bucket = bucket < BUCKETS ? bucket : BUCKETS - 1;
        __atomic_fetch_add(&vm->count[bucket], 1, __ATOMIC_RELAXED);
        next += every;
        if (end - next > LATE_NS)
            next = end;                      /* they have all given up */
    }
    return NULL;
}

/* ---- Everything else ----------------------------------------------------- */

static struct vm *find(const char *name)
{
    for (unsigned i = 0; i < vm_count; i++)
        if (strcmp(vms[i].name, name) == 0)
            return &vms[i];
    return NULL;
}

static void *writer(void *argument)
{
    FILE *f = argument;
    for (int64_t when = now_ns(CLOCK_MONOTONIC);;) {
        sleep_until(when += 1000000000);
        int64_t time_ms = now_ns(CLOCK_REALTIME) / 1000000;
        unsigned n = __atomic_load_n(&vm_count, __ATOMIC_ACQUIRE);
        for (unsigned i = 0; i < n; i++) {
            fprintf(f, "%lld %s %u", (long long)time_ms, vms[i].name,
                    __atomic_exchange_n(&vms[i].errors, 0, __ATOMIC_RELAXED));
            for (unsigned b = 0; b < BUCKETS; b++) {
                unsigned count = __atomic_exchange_n(&vms[i].count[b], 0,
                                                     __ATOMIC_RELAXED);
                if (count)
                    fprintf(f, " %u:%u", b, count);
            }
            fputc('\n', f);
        }
        fflush(f);
    }
    return NULL;
}

static bool add_vm(const char *name, const char *app, const char *ip)
{
    struct vm *vm = &vms[vm_count];
    unsigned a = 0;
    while (a < 3 && strcmp(app_names[a], app) != 0)
        a++;
    if (vm_count == MOST_VMS || a == 3 || find(name))
        return false;
    snprintf(vm->name, sizeof vm->name, "%s", name);
    vm->app = (enum app)a;
    vm->address.sin_family = AF_INET;
    vm->address.sin_port = htons(ports[a]);
    if (inet_pton(AF_INET, ip, &vm->address.sin_addr) != 1)
        return false;
    __atomic_store_n(&vm_count, vm_count + 1, __ATOMIC_RELEASE);
    for (unsigned i = 0; i < CONNECTIONS; i++) {
        pthread_t thread;
        struct customer *c = malloc(sizeof *c);
        if (!c)
            return false;
        *c = (struct customer){ vm, i };
        if (pthread_create(&thread, NULL, customer, c))
            return false;
    }
    return true;
}

int main(int argc, char **argv)
{
    char line[256], a[64], b[64], c[64];
    pthread_t thread;
    FILE *f = argc == 2 ? fopen(argv[1], "ae") : NULL;
    if (!f || pthread_create(&thread, NULL, writer, f)) {
        fprintf(stderr, "usage: load OUTPUT\n");
        return 2;
    }
    while (fgets(line, sizeof line, stdin)) {
        unsigned value;
        bool ok = false;
        if (sscanf(line, "vm %63s %63s %63s", a, b, c) == 3) {
            ok = add_vm(a, b, c);
        } else if (sscanf(line, "rate %63s %u", a, &value) == 2) {
            if ((ok = find(a) != NULL))
                __atomic_store_n(&find(a)->rate, value, __ATOMIC_RELAXED);
        } else if (sscanf(line, "heavy %63s %u", a, &value) == 2) {
            if ((ok = find(a) != NULL))
                __atomic_store_n(&find(a)->heavy, value, __ATOMIC_RELAXED);
        } else if (sscanf(line, "work %63s %u", a, &value) == 2) {
            if ((ok = find(a) != NULL))
                __atomic_store_n(&find(a)->work, value, __ATOMIC_RELAXED);
        } else if (strncmp(line, "quit", 4) == 0) {
            return 0;
        }
        if (!ok)
            fprintf(stderr, "load: cannot do: %s", line);
    }
    return 0;
}
