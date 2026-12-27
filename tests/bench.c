/*
 * Measures the disk and the network from inside a VM. The same program, on
 * the same kernel, runs in our VMs and in those of QEMU.
 *
 *   bench guest DISK SECONDS       in the VM: measure the disk, then wait
 *                                  for the network client
 *   bench client HOST SECONDS      on the host: measure the network
 *
 * The disk is used without the guest's cache, with 16 requests at a time.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define THREADS 16
#define PORT    5001
#define CHUNK   (128 * 1024)

static void die(const char *what)
{
    fprintf(stderr, "bench: %s: %s\n", what, strerror(errno));
    exit(1);
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* ---- Disk ---------------------------------------------------------------- */

static struct {
    int      fd;
    bool     write, random;
    size_t   block;
    uint64_t blocks;
    double   end;
    atomic_ullong next, done;
} work;

static void *disk_worker(void *argument)
{
    uint64_t state = 88172645463325252ull * (2 * (uint64_t)(intptr_t)argument + 1);
    void *buffer;
    if (posix_memalign(&buffer, 4096, work.block))
        die("posix_memalign");
    memset(buffer, 0x5A, work.block);
    while (now() < work.end) {
        uint64_t n;
        if (work.random) {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            n = state % work.blocks;
        } else {
            n = atomic_fetch_add(&work.next, 1) % work.blocks;
        }
        off_t offset = (off_t)(n * work.block);
        ssize_t size = work.write ? pwrite(work.fd, buffer, work.block, offset)
                                  : pread(work.fd, buffer, work.block, offset);
        if (size != (ssize_t)work.block)
            die("the disk");
        atomic_fetch_add(&work.done, 1);
    }
    free(buffer);
    return NULL;
}

static void measure_disk(const char *name, bool write, bool random,
                         size_t block, double seconds, bool in_mb)
{
    uint64_t size;
    pthread_t threads[THREADS];
    if (ioctl(work.fd, BLKGETSIZE64, &size) < 0)
        die("BLKGETSIZE64");
    work.write = write;
    work.random = random;
    work.block = block;
    work.blocks = size / block;
    atomic_store(&work.next, 0);
    atomic_store(&work.done, 0);
    double start = now();
    work.end = start + seconds;
    for (intptr_t i = 0; i < THREADS; i++)
        if (pthread_create(&threads[i], NULL, disk_worker, (void *)i))
            die("pthread_create");
    for (int i = 0; i < THREADS; i++)
        pthread_join(threads[i], NULL);
    double rate = (double)atomic_load(&work.done) / (now() - start);
    printf("bench: %s %.0f\n", name,
           in_mb ? rate * (double)block / 1e6 : rate);
    fflush(stdout);
}

/* ---- Network ------------------------------------------------------------- */

/* Move data in one direction until the time is over. Returns bytes. */
static uint64_t stream(int fd, bool sending, double seconds)
{
    static uint8_t data[CHUNK];
    double end = now() + seconds;
    uint64_t sum = 0;
    while (now() < end) {
        ssize_t n = sending ? send(fd, data, sizeof data, MSG_NOSIGNAL)
                            : recv(fd, data, sizeof data, 0);
        if (n <= 0)
            break;
        sum += (uint64_t)n;
    }
    return sum;
}

static void serve(void)
{
    struct sockaddr_in address = { .sin_family = AF_INET,
                                   .sin_port = htons(PORT) };
    int one = 1, listener = socket(AF_INET, SOCK_STREAM, 0);
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(listener, (struct sockaddr *)&address, sizeof address) < 0 ||
        listen(listener, 4) < 0)
        die("cannot listen");
    puts("bench: ready");
    fflush(stdout);
    for (;;) {
        char order;
        int fd = accept(listener, NULL, NULL);
        if (fd < 0)
            continue;
        if (recv(fd, &order, 1, 0) != 1)
            order = 0;
        if (order == 'q')
            return;
        if (order == 's' || order == 'r')
            stream(fd, order == 's', 1e9);
        close(fd);
    }
}

static int connect_to(const char *host)
{
    struct sockaddr_in address = { .sin_family = AF_INET,
                                   .sin_port = htons(PORT) };
    if (inet_pton(AF_INET, host, &address.sin_addr) != 1)
        die("the address is not valid");
    for (double end = now() + 60; now() < end; usleep(50000)) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0)
            die("socket");
        if (connect(fd, (struct sockaddr *)&address, sizeof address) == 0)
            return fd;
        close(fd);
    }
    die("cannot connect");
    return -1;
}

static void measure_network(const char *host, const char *name, bool receive,
                            double seconds)
{
    int fd = connect_to(host);
    char order = receive ? 's' : 'r';
    if (send(fd, &order, 1, 0) != 1)
        die("send");
    stream(fd, !receive, 0.3);               /* let TCP get up to speed */
    double start = now();
    uint64_t bytes = stream(fd, !receive, seconds);
    printf("bench: %s %.0f\n", name, (double)bytes / (now() - start) / 1e6);
    close(fd);
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    if (argc == 4 && strcmp(argv[1], "guest") == 0) {
        double seconds = atof(argv[3]);
        work.fd = open(argv[2], O_RDWR | O_DIRECT);
        if (work.fd < 0)
            die(argv[2]);
        measure_disk("random_read", false, true, 4096, seconds, false);
        measure_disk("random_write", true, true, 4096, seconds, false);
        measure_disk("read", false, false, 1 << 20, seconds, true);
        measure_disk("write", true, false, 1 << 20, seconds, true);
        serve();
        return 0;
    }
    if (argc == 4 && strcmp(argv[1], "client") == 0) {
        double seconds = atof(argv[3]);
        measure_network(argv[2], "to_host", true, seconds);
        measure_network(argv[2], "to_guest", false, seconds);
        char quit = 'q';
        return send(connect_to(argv[2]), &quit, 1, 0) != 1;
    }
    fprintf(stderr, "usage: bench guest DISK SECONDS\n"
                    "       bench client HOST SECONDS\n");
    return 2;
}
