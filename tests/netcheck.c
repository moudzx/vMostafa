/*
 * Checks a network connection between two computers.
 *
 *   netcheck server PORT             answer TCP and UDP clients, forever
 *   netcheck tcp HOST PORT MB        send and receive this much, all compared
 *   netcheck udp HOST PORT COUNT     send packets of many sizes, and compare
 *                                    what comes back
 *
 * Exit code: 0 everything was correct, 1 something was not
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define BLOCK 65536u

static void die(const char *what)
{
    fprintf(stderr, "netcheck: %s: %s\n", what, strerror(errno));
    exit(1);
}

/* The bytes that belong at one position of a stream. */
static void fill(uint64_t *data, size_t words, uint64_t seed, uint64_t from)
{
    for (size_t i = 0; i < words; i++) {
        uint64_t x = seed * 0x9E3779B97F4A7C15ull ^ (from + i);
        x ^= x >> 31;
        data[i] = x * 0x94D049BB133111EBull;
    }
}

static bool move(int fd, void *data, size_t size, bool sending)
{
    uint8_t *p = data;
    while (size > 0) {
        ssize_t n = sending ? send(fd, p, size, MSG_NOSIGNAL)
                            : recv(fd, p, size, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        p += n;
        size -= (size_t)n;
    }
    return true;
}

/* ---- TCP ----------------------------------------------------------------- */

struct stream { int fd; uint64_t seed, blocks; bool ok; };

static void *send_stream(void *argument)
{
    struct stream *s = argument;
    static __thread uint64_t data[BLOCK / 8];
    s->ok = true;
    for (uint64_t b = 0; b < s->blocks && s->ok; b++) {
        fill(data, BLOCK / 8, s->seed, b * (BLOCK / 8));
        s->ok = move(s->fd, data, BLOCK, true);
    }
    return NULL;
}

static bool receive_stream(int fd, uint64_t seed, uint64_t blocks)
{
    static __thread uint64_t data[BLOCK / 8], wanted[BLOCK / 8];
    for (uint64_t b = 0; b < blocks; b++) {
        if (!move(fd, data, BLOCK, false)) {
            fprintf(stderr, "netcheck: the connection ended early\n");
            return false;
        }
        fill(wanted, BLOCK / 8, seed, b * (BLOCK / 8));
        if (memcmp(data, wanted, BLOCK) != 0) {
            fprintf(stderr, "netcheck: WRONG DATA in block %llu\n",
                    (unsigned long long)b);
            return false;
        }
    }
    return true;
}

/* Send and receive at the same time, then tell each other the result. */
static bool exchange(int fd, uint64_t out_seed, uint64_t in_seed,
                     uint64_t blocks)
{
    struct stream out = { fd, out_seed, blocks, false };
    pthread_t thread;
    if (pthread_create(&thread, NULL, send_stream, &out))
        die("pthread_create");
    bool in = receive_stream(fd, in_seed, blocks);
    if (!in)
        shutdown(fd, SHUT_RDWR);
    pthread_join(thread, NULL);
    uint8_t mine = in && out.ok, other = 0;
    return move(fd, &mine, 1, true) && move(fd, &other, 1, false) && mine &&
           other;
}

static void *serve_tcp(void *argument)
{
    int fd = (int)(intptr_t)argument;
    uint64_t hello[2];
    if (move(fd, hello, sizeof hello, false))
        printf("netcheck: %s\n", exchange(fd, hello[0] + 1, hello[0], hello[1])
                                     ? "correct" : "FAILED");
    fflush(stdout);
    close(fd);
    return NULL;
}

/* ---- UDP ----------------------------------------------------------------- */

static void *serve_udp(void *argument)
{
    int fd = (int)(intptr_t)argument;
    static uint8_t data[65536];
    for (;;) {
        struct sockaddr_in from;
        socklen_t size = sizeof from;
        ssize_t n = recvfrom(fd, data, sizeof data, 0,
                             (struct sockaddr *)&from, &size);
        if (n > 0)
            sendto(fd, data, (size_t)n, 0, (struct sockaddr *)&from, size);
    }
    return NULL;
}

static int check_udp(int fd, unsigned long count)
{
    static uint64_t data[1024], answer[1024];
    unsigned long lost = 0, wrong = 0, in_a_row = 0;
    struct timeval limit = { .tv_usec = 500000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    /* After 20 lost packets in a row, nobody is there. */
    for (unsigned long i = 1; i <= count && in_a_row < 20; i++) {
        /* Some are larger than one Ethernet packet, so IP splits them. */
        size_t size = 8 + i * 61 % (i % 16 == 0 ? 8000 : 1464);
        fill(data, 1024, 7, i * 1024);
        data[0] = i;
        if (send(fd, data, size, 0) < 0) {
            lost++;
            in_a_row++;
            usleep(10000);
            continue;
        }
        for (;;) {
            ssize_t n = recv(fd, answer, sizeof answer, 0);
            if (n < 0) {
                lost++;
                in_a_row++;
                break;
            }
            if (n >= 8 && answer[0] < i)
                continue;                /* late answer to an older one */
            in_a_row = 0;
            if ((size_t)n != size || memcmp(data, answer, size) != 0)
                wrong++;
            break;
        }
    }
    printf("netcheck: %lu packets, %lu lost, %lu wrong\n", count, lost, wrong);
    /* UDP may lose a few packets, but never change one. */
    return wrong == 0 && lost <= count / 100 && in_a_row < 20 ? 0 : 1;
}

/* ---- Start --------------------------------------------------------------- */

static int open_socket(int type, const char *host, const char *port)
{
    struct sockaddr_in address = { .sin_family = AF_INET,
                                   .sin_port = htons((uint16_t)atoi(port)) };
    int fd = socket(AF_INET, type | SOCK_CLOEXEC, 0), one = 1;
    if (fd < 0)
        die("socket");
    if (!host) {
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (bind(fd, (struct sockaddr *)&address, sizeof address) < 0)
            die("bind");
        return fd;
    }
    if (inet_pton(AF_INET, host, &address.sin_addr) != 1)
        die("the address is not valid");
    struct timeval limit = { .tv_sec = 5 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
    if (connect(fd, (struct sockaddr *)&address, sizeof address) < 0)
        die("connect");
    limit.tv_sec = 60;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    return fd;
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    if (argc == 3 && strcmp(argv[1], "server") == 0) {
        pthread_t thread;
        int udp = open_socket(SOCK_DGRAM, NULL, argv[2]);
        int tcp = open_socket(SOCK_STREAM, NULL, argv[2]);
        if (listen(tcp, 16) < 0 ||
            pthread_create(&thread, NULL, serve_udp, (void *)(intptr_t)udp))
            die("cannot start");
        puts("netcheck: ready");
        fflush(stdout);
        for (;;) {
            struct sockaddr_in from;
            socklen_t size = sizeof from;
            char text[32];
            int fd = accept(tcp, (struct sockaddr *)&from, &size);
            if (fd < 0)
                continue;
            printf("netcheck: connection from %s\n",
                   inet_ntop(AF_INET, &from.sin_addr, text, sizeof text));
            fflush(stdout);
            if (pthread_create(&thread, NULL, serve_tcp,
                               (void *)(intptr_t)fd) == 0)
                pthread_detach(thread);
            else
                close(fd);
        }
    }
    if (argc == 5 && strcmp(argv[1], "tcp") == 0) {
        int fd = open_socket(SOCK_STREAM, argv[2], argv[3]);
        struct timespec start, end;
        uint64_t hello[2] = { (uint64_t)getpid() * 1000,
                              strtoull(argv[4], NULL, 10) * 16 };
        clock_gettime(CLOCK_MONOTONIC, &start);
        bool ok = move(fd, hello, sizeof hello, true) &&
                  exchange(fd, hello[0], hello[0] + 1, hello[1]);
        clock_gettime(CLOCK_MONOTONIC, &end);
        double seconds = (double)(end.tv_sec - start.tv_sec) +
                         (double)(end.tv_nsec - start.tv_nsec) / 1e9;
        printf("netcheck: %s, %s MB in each direction, %.0f MB per second\n",
               ok ? "correct" : "FAILED", argv[4],
               2 * atof(argv[4]) / seconds);
        return !ok;
    }
    if (argc == 5 && strcmp(argv[1], "udp") == 0)
        return check_udp(open_socket(SOCK_DGRAM, argv[2], argv[3]),
                         strtoul(argv[4], NULL, 10));
    fprintf(stderr, "usage: netcheck server PORT\n"
                    "       netcheck tcp|udp HOST PORT AMOUNT\n");
    return 2;
}
