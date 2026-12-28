/*
 * For the tests: encrypted connections, with the code of vmm.
 *
 *   securetest relay PORT ADDRESS KEYFILE   lets programs that know no TLS talk
 *                                           to the controller at ADDRESS
 *   securetest self                         tests common/secure.c alone
 */
#define _GNU_SOURCE
#include "cluster.h"
#include "secure.h"

#include <arpa/inet.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char key[] =
    "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff";
static const char other[] =
    "00112233445566778899aabbccddeeff00112233445566778899aabbccddeefe";
static unsigned failed;

static void check(bool ok, const char *text)
{
    printf("%s  %s\n", ok ? "PASS" : "FAIL", text);
    fflush(stdout);
    failed += !ok;
}

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* ---- Relay --------------------------------------------------------------- */

static const char *address;
static char relay_key[CLUSTER_KEY + 1];

static void *relay_one(void *argument)
{
    int from = (int)(long)argument, to = cluster_connect(address, 5000);
    char data[65536];
    struct secure *s = to >= 0 ? secure_new(to, relay_key, false) : NULL;
    size_t used = 0;
    ssize_t n;
    if (s && secure_handshake(s) == 1) {
        while (used < sizeof data &&
               (n = recv(from, data + used, sizeof data - used, 0)) > 0) {
            used += (size_t)n;
            if (data[used - 1] == '\n')
                break;
        }
        if (secure_write(s, data, used))
            while ((n = secure_read(s, data, sizeof data)) > 0)
                cluster_send(from, data, (size_t)n);
    }
    secure_free(s);
    if (to >= 0)
        close(to);
    close(from);
    return NULL;
}

static int listen_at(unsigned port, struct sockaddr_in *at)
{
    socklen_t size = sizeof *at;
    int one = 1, fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    *at = (struct sockaddr_in){ .sin_family = AF_INET,
                                .sin_port = htons((uint16_t)port),
                                .sin_addr = { htonl(INADDR_LOOPBACK) } };
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(fd, (struct sockaddr *)at, sizeof *at) < 0 ||
        listen(fd, 64) < 0 ||
        getsockname(fd, (struct sockaddr *)at, &size) < 0) {
        perror("listen");
        exit(1);
    }
    return fd;
}

static int relay(char **argv)
{
    struct sockaddr_in at;
    int fd = listen_at((unsigned)atoi(argv[2]), &at);
    FILE *f = fopen(argv[4], "re");
    if (!f || fscanf(f, "%64s", relay_key) != 1)
        return 1;
    fclose(f);
    address = argv[3];
    for (;;) {
        pthread_t thread;
        int client = accept4(fd, NULL, NULL, SOCK_CLOEXEC);
        if (client >= 0 &&
            pthread_create(&thread, NULL, relay_one, (void *)(long)client) == 0)
            pthread_detach(thread);
    }
}

/* ---- Tests --------------------------------------------------------------- */

static void limit(int fd, int ms)
{
    struct timeval t = { ms / 1000, ms % 1000 * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &t, sizeof t);
}

/* Two real connections, and between them a wire that we can look at */
struct wire { int a, b; char bad; size_t seen; bool found; };

static void *carry_wire(void *argument)
{
    struct wire *w = argument;
    char data[70000];
    ssize_t n;
    while ((n = recv(w->a, data, 65536, 0)) > 0) {
        w->found = w->found || memmem(data, (size_t)n, "secret", 6) ||
                   memmem(data, (size_t)n, key, 16);
        if (w->bad && w->seen < 2000 && w->seen + (size_t)n >= 2000)
            data[2000 - w->seen - 1] ^= 1;
        w->seen += (size_t)n;
        if (send(w->b, data, (size_t)n, MSG_NOSIGNAL) != n)
            break;
    }
    shutdown(w->b, SHUT_RDWR);
    shutdown(w->a, SHUT_RDWR);
    return NULL;
}

struct side { struct secure *s; int result; };
static void *shake(void *argument)
{
    struct side *s = argument;
    s->result = secure_handshake(s->s);
    return NULL;
}

/* Returns whether both sides trust each other. */
static bool meet(int a, int b, const char *key_a, const char *key_b,
                 struct side *client, struct side *server)
{
    pthread_t thread;
    limit(a, 2000);
    limit(b, 2000);
    *client = (struct side){ secure_new(a, key_a, false), 0 };
    *server = (struct side){ secure_new(b, key_b, true), 0 };
    if (!client->s || !server->s)
        return false;
    pthread_create(&thread, NULL, shake, client);
    shake(server);
    if (server->result != 1)
        shutdown(b, SHUT_RDWR);
    pthread_join(thread, NULL);
    return client->result == 1 && server->result == 1;
}

struct pump { int fd; size_t size; unsigned long long sum; };
static void *fill(void *argument)
{
    struct pump *p = argument;
    unsigned char data[50000];
    unsigned seed = 5;
    for (size_t left = p->size; left > 0;) {
        size_t n = left < sizeof data ? left
                                      : 1 + (size_t)rand_r(&seed) % sizeof data;
        for (size_t i = 0; i < n; i++)
            data[i] = (unsigned char)(i * 7 + left);
        for (size_t i = 0; i < n; i += 97)
            p->sum = p->sum * 31 + data[i];
        if (!cluster_send(p->fd, data, n))
            break;
        p->sum += n;
        left -= n;
    }
    return NULL;
}

static bool pump_all(int from, int to, size_t size, double *seconds)
{
    struct pump p = { from, size, 0 };
    pthread_t thread;
    static unsigned char data[65536];
    double start = now();
    size_t got = 0;
    unsigned seed = 5;
    unsigned long long sum = 0;
    pthread_create(&thread, NULL, fill, &p);
    for (size_t left = size; left > 0;) {    /* the same pieces again */
        size_t n = left < 50000 ? left : 1 + (size_t)rand_r(&seed) % 50000,
               have = 0;
        while (have < n) {
            ssize_t r = recv(to, data + have, n - have, 0);
            if (r <= 0)
                break;
            have += (size_t)r;
        }
        if (have < n)
            break;
        for (size_t i = 0; i < n; i += 97)
            sum = sum * 31 + data[i];
        sum += n;
        got += n;
        left -= n;
    }
    if (got < size)
        shutdown(from, SHUT_RDWR);
    pthread_join(thread, NULL);
    *seconds = now() - start;
    return got == size && sum == p.sum;
}

static void connect_pair(int *a, int *b)
{
    struct sockaddr_in at;
    int fd = listen_at(0, &at);
    *a = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (connect(*a, (struct sockaddr *)&at, sizeof at) < 0)
        exit(1);
    *b = accept4(fd, NULL, NULL, SOCK_CLOEXEC);
    close(fd);
}

static bool talk(bool damage, bool *found)
{
    int a, b, c, d;
    struct side client, server;
    struct wire there, back;
    pthread_t one, two;
    char line[100] = "";
    connect_pair(&a, &b);
    connect_pair(&c, &d);
    there = (struct wire){ .a = b, .b = c, .bad = damage };
    back = (struct wire){ .a = c, .b = b };
    pthread_create(&one, NULL, carry_wire, &there);
    pthread_create(&two, NULL, carry_wire, &back);
    char filler[4000];
    memset(filler, 'x', sizeof filler);
    bool ok = meet(a, d, key, key, &client, &server) &&
              secure_write(client.s, "a secret\n", 9) &&
              secure_read_line(server.s, line, sizeof line) &&
              strcmp(line, "a secret") == 0 &&
              secure_write(client.s, filler, sizeof filler);
    size_t got = 0;
    ssize_t n;
    while (ok && got < sizeof filler &&
           (n = secure_read(server.s, filler, sizeof filler - got)) > 0)
        got += (size_t)n;
    ok = ok && got == sizeof filler;
    secure_free(client.s);
    secure_free(server.s);
    shutdown(a, SHUT_RDWR);
    shutdown(d, SHUT_RDWR);
    pthread_join(one, NULL);
    pthread_join(two, NULL);
    *found = there.found || back.found;
    close(a);
    close(b);
    close(c);
    close(d);
    return ok;
}

static int self_test(void)
{
    int a, b;
    struct side client, server;
    bool found, ok;
    double seconds, start;
    signal(SIGPIPE, SIG_DFL);                /* it must work with this */
    ok = talk(false, &found);
    check(ok && !found, "two hosts with the same key talk, and nobody else can "
                        "read it");
    ok = !talk(true, &found);
    check(ok, "a changed bit on the way ends the connection");
    connect_pair(&a, &b);
    check(!meet(a, b, other, key, &client, &server) && client.result != 1 &&
          server.result != 1, "a wrong key gets no connection");
    check(!secure_new(a, "short", false) && !secure_new(a, "", true),
          "without a correct key, nothing starts");

    connect_pair(&a, &b);
    limit(b, 500);
    struct secure *s = secure_new(b, key, true);
    if (write(a, "{\"key\": \"x\", \"op\": \"list\"}\n", 28) != 28)
        return 1;
    ok = secure_handshake(s) == -1;
    secure_free(s);
    connect_pair(&a, &b);
    limit(b, 300);
    s = secure_new(b, key, true);
    ok = ok && secure_handshake(s) == 0;     /* it says nothing */
    check(ok, "without encryption, nobody is heard");
    secure_free(s);

    start = now();
    unsigned rounds = 200;
    ok = true;
    for (unsigned i = 0; i < rounds; i++) {
        connect_pair(&a, &b);
        ok = ok && meet(a, b, key, key, &client, &server);
        secure_free(client.s);
        secure_free(server.s);
        close(a);
        close(b);
    }
    char text[200];
    snprintf(text, sizeof text, "%u connections, %.2f ms for each", rounds,
             (now() - start) * 1000 / rounds);
    check(ok, text);

    connect_pair(&a, &b);
    ok = meet(a, b, key, key, &client, &server);
    if (!ok) {
        check(false, "a connection for much data");
        return 1;
    }
    int left = secure_socket(client.s, false), right =
        secure_socket(server.s, true);
    ok = ok && left >= 0 && right >= 0 &&
         pump_all(left, right, 1000000000, &seconds);
    double back = 0;
    ok = ok && pump_all(right, left, 200000000, &back);
    snprintf(text, sizeof text, "1.2 GB through it, all correct, %.0f MB/s",
             1200 / (seconds + back));
    check(ok, text);
    close(left);
    char byte;
    limit(right, 2000);
    ok = recv(right, &byte, 1, 0) == 0;
    close(right);
    int status;
    ok = ok && waitpid(-1, &status, 0) > 0;
    check(ok, "when one side closes it, the other one knows, and the process "
              "that carried it ends");
    return failed != 0;
}

int main(int argc, char **argv)
{
    if (argc == 5 && strcmp(argv[1], "relay") == 0)
        return relay(argv);
    if (argc == 2 && strcmp(argv[1], "self") == 0)
        return self_test();
    fprintf(stderr, "usage: securetest self | relay PORT ADDRESS KEYFILE\n");
    return 2;
}
