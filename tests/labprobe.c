/*
 * Measures what a host of the lab can do right now. It knows nothing about
 * faults, so it can check them.
 *
 *   labprobe disk FILE SECONDS       random reads of 4 KB, one after another
 *   labprobe cpu SECONDS THREADS     how much CPU time do busy threads get?
 *   labprobe net HOST PORT COUNT     small packets to "netcheck server"
 *   labprobe use MB                  use so much memory, until it is killed
 *
 * "disk" prints: median and longest time in ms, how often a read took longer
 * than 50 ms, and at which time of day (in ms) the first read began that was
 * longer than twice the median plus 2 ms.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static double seconds(clockid_t clock)
{
    struct timespec t;
    clock_gettime(clock, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static int compare(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static int die(const char *what)
{
    fprintf(stderr, "labprobe: %s: %s\n", what, strerror(errno));
    return 1;
}

static int probe_disk(const char *path, double time)
{
    enum { MOST = 2000000 };
    double *took = malloc(MOST * sizeof *took), *sorted = malloc(MOST * 8);
    double *when = malloc(MOST * sizeof *when);
    void *buffer;
    int fd = open(path, O_RDONLY | O_DIRECT);
    off_t size = fd >= 0 ? lseek(fd, 0, SEEK_END) : 0;
    if (fd < 0 || size < 8192 || !took || !sorted || !when ||
        posix_memalign(&buffer, 4096, 4096))
        return die(path);
    unsigned count = 0, slow = 0;
    double end = seconds(CLOCK_MONOTONIC) + time, longest = 0, first = 0;
    while (seconds(CLOCK_MONOTONIC) < end && count < MOST) {
        off_t at = (off_t)(drand48() * (double)(size / 4096)) * 4096;
        when[count] = seconds(CLOCK_REALTIME);
        double start = seconds(CLOCK_MONOTONIC);
        if (pread(fd, buffer, 4096, at) != 4096)
            return die("pread");
        took[count] = (seconds(CLOCK_MONOTONIC) - start) * 1000;
        if (took[count] > longest)
            longest = took[count];
        slow += took[count] > 50;
        count++;
    }
    memcpy(sorted, took, count * sizeof *took);
    qsort(sorted, count, sizeof *sorted, compare);
    /* When did it become slow? Compare with the first tenth of the time. */
    double usual = took[0];
    unsigned early = 0;
    while (early < count && when[early] < when[0] + time / 10)
        early++;
    double *start = malloc((early + 1) * sizeof *start);
    if (start && early) {
        memcpy(start, took, early * sizeof *start);
        qsort(start, early, sizeof *start, compare);
        usual = start[early / 2];
    }
    for (unsigned i = early; i + 2 < count && first == 0; i++)
        if (took[i] > 2 * usual + 2 && took[i + 1] > 2 * usual + 2)
            first = when[i];
    printf("%.3f %.1f %u %.0f\n", sorted[count / 2], longest, slow,
           first * 1000);
    return 0;
}

static double until;
static void *spin(void *result)
{
    double start = seconds(CLOCK_THREAD_CPUTIME_ID);
    while (seconds(CLOCK_MONOTONIC) < until)
        for (volatile int i = 0; i < 1000; i++)
            ;
    *(double *)result = seconds(CLOCK_THREAD_CPUTIME_ID) - start;
    return NULL;
}

static int probe_cpu(double time, int threads)
{
    pthread_t thread[64];
    double got[64], sum = 0;
    until = seconds(CLOCK_MONOTONIC) + time;
    for (int i = 0; i < threads; i++)
        if (pthread_create(&thread[i], NULL, spin, &got[i]))
            return die("pthread_create");
    for (int i = 0; i < threads; i++) {
        pthread_join(thread[i], NULL);
        sum += got[i];
    }
    printf("%.3f\n", sum / time);            /* processors */
    return 0;
}

static int probe_net(const char *host, int port, unsigned count)
{
    struct sockaddr_in to = { .sin_family = AF_INET,
                              .sin_port = htons((uint16_t)port) };
    double *sent = calloc(count + 1, sizeof *sent);
    double *took = calloc(count + 1, sizeof *took);
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    inet_pton(AF_INET, host, &to.sin_addr);
    if (fd < 0 || !sent || !took ||
        connect(fd, (struct sockaddr *)&to, sizeof to) < 0)
        return die("connect");
    unsigned answers = 0;
    double begin = seconds(CLOCK_MONOTONIC), quiet = 0;
    for (uint64_t next = 0; next < count || quiet < 0.5;) {
        double now = seconds(CLOCK_MONOTONIC);
        if (next < count && now >= begin + (double)next * 0.0005) {
            sent[next] = now;
            if (send(fd, &next, sizeof next, 0) < 0 && errno != ENOBUFS)
                return die("send");
            next++;
            quiet = 0;
        }
        uint64_t number;
        double wait = seconds(CLOCK_MONOTONIC);
        while (recv(fd, &number, sizeof number, MSG_DONTWAIT) == 8 &&
               number < count) {
            took[answers++] = (seconds(CLOCK_MONOTONIC) - sent[number]) * 1000;
            quiet = 0;
        }
        usleep(50);
        if (next == count)
            quiet += seconds(CLOCK_MONOTONIC) - wait;
    }
    qsort(took, answers, sizeof *took, compare);
    printf("%.3f %.3f\n", answers ? took[answers / 2] : -1,
           100.0 * (count - answers) / count);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 4 && strcmp(argv[1], "disk") == 0)
        return probe_disk(argv[2], atof(argv[3]));
    if (argc == 4 && strcmp(argv[1], "cpu") == 0 && atoi(argv[3]) <= 64)
        return probe_cpu(atof(argv[2]), atoi(argv[3]));
    if (argc == 5 && strcmp(argv[1], "net") == 0)
        return probe_net(argv[2], atoi(argv[3]),
                         (unsigned)strtoul(argv[4], NULL, 10));
    if (argc == 3 && strcmp(argv[1], "use") == 0) {
        size_t size = strtoul(argv[2], NULL, 10) << 20;
        char *memory = malloc(size);
        if (!memory)
            return die("malloc");
        for (size_t i = 0; i < size; i += 4096)
            memory[i] = (char)i;
        puts("ready");
        fflush(stdout);
        for (size_t i = 0; ; i = (i + 4096) % size)
            memory[i]++;                     /* all of it stays in use */
    }
    fprintf(stderr, "usage: see tests/labprobe.c\n");
    return 2;
}
