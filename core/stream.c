/* See stream.h. */
#define _GNU_SOURCE
#include "stream.h"
#include "fault.h"
#include "saved.h"

#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>


int64_t stream_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

void stream_be_patient(struct stream *s, int seconds)
{
    struct timeval limit = { .tv_sec = seconds };
    setsockopt(s->fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    setsockopt(s->fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
}

void stream_tune(int fd)
{
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    /* On a bad network, Linux waits 200 ms before it sends a lost packet again,
     * although an answer takes much less than 1 ms. Newer versions of Linux
     * allow less. Others refuse this, and it is just slower. */
    int shortest_us = 5000;
    setsockopt(fd, IPPROTO_TCP, 45 /* TCP_RTO_MIN_US */, &shortest_us,
               sizeof shortest_us);
}

int stream_open(struct stream *s, int fd)
{
    memset(s, 0, sizeof *s);
    s->fd = fd;
    stream_be_patient(s, STREAM_SILENCE_LONG);
    s->data = malloc(STREAM_MOST);
    if (!s->data) {
        snprintf(s->error, sizeof s->error, "not enough memory");
        return -1;
    }
    return 0;
}

void stream_close(struct stream *s)
{
    if (s->fd >= 0)
        close(s->fd);
    s->fd = -1;
    free(s->data);
    s->data = NULL;
}

/* Do not send faster than the user allows. */
static void wait_for_turn(struct stream *s, size_t size)
{
    if (s->speed == 0)
        return;
    int64_t now = stream_now();
    if (s->next_ns > now) {
        struct timespec until = { s->next_ns / 1000000000,
                                  s->next_ns % 1000000000 };
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until,
                               NULL) == EINTR)
            ;
    } else if (s->next_ns < now - 20000000) {
        s->next_ns = now;                    /* unused time is not saved up */
    }
    s->next_ns += (int64_t)(size * 1000000000ull / s->speed);
}

static int gone(struct stream *s, ssize_t n)
{
    snprintf(s->error, sizeof s->error, "the connection to the other host %s",
             n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)
                 ? "is silent" : "was lost");
    return -1;
}

int stream_send2(struct stream *s, enum stream_type type, const void *a,
                 size_t a_size, const void *b, size_t b_size)
{
    struct stream_header h = {
        .magic = STREAM_MAGIC, .version = STREAM_VERSION,
        .type = (uint16_t)type, .sequence = s->sent++,
        .length = a_size + b_size,
    };
    if (fault_lie("version"))
        h.version++;
    uint32_t crc = crc32c(0, &h, sizeof h);
    crc = crc32c(crc, a, a_size);
    h.crc = crc32c(crc, b, b_size);
    wait_for_turn(s, sizeof h + a_size + b_size);

    struct iovec pieces[] = { { &h, sizeof h },
                              { (void *)(uintptr_t)a, a_size },
                              { (void *)(uintptr_t)b, b_size } };
    struct msghdr message = { .msg_iov = pieces, .msg_iovlen = 3 };
    size_t left = sizeof h + a_size + b_size;
    s->bytes += left;
    while (left > 0) {
        ssize_t n = sendmsg(s->fd, &message, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return gone(s, n);
        left -= (size_t)n;
        while (n > 0) {
            struct iovec *piece = message.msg_iov;
            size_t part = (size_t)n < piece->iov_len ? (size_t)n
                                                     : piece->iov_len;
            piece->iov_base = (uint8_t *)piece->iov_base + part;
            piece->iov_len -= part;
            n -= (ssize_t)part;
            if (piece->iov_len == 0 && message.msg_iovlen > 1) {
                message.msg_iov++;
                message.msg_iovlen--;
            }
        }
    }
    return 0;
}

int stream_send(struct stream *s, enum stream_type type, const void *data,
                size_t size)
{
    return stream_send2(s, type, data, size, NULL, 0);
}

static int receive_all(struct stream *s, void *data, size_t size)
{
    uint8_t *p = data;
    while (size > 0) {
        ssize_t n = recv(s->fd, p, size, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return gone(s, n);
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

int stream_receive(struct stream *s)
{
    struct stream_header h;
    if (receive_all(s, &h, sizeof h) < 0)
        return -1;
    if (h.magic != STREAM_MAGIC || h.version != STREAM_VERSION) {
        snprintf(s->error, sizeof s->error,
                 "the other host has another version of vmostafa");
        return -1;
    }
    if (h.length > STREAM_MOST || h.sequence != s->received) {
        snprintf(s->error, sizeof s->error, "a message is damaged or missing");
        return -1;
    }
    if (receive_all(s, s->data, (size_t)h.length) < 0)
        return -1;
    uint32_t crc = h.crc;
    h.crc = 0;
    if (crc != crc32c(crc32c(0, &h, sizeof h), s->data, (size_t)h.length)) {
        snprintf(s->error, sizeof s->error, "a message is damaged");
        return -1;
    }
    s->received++;
    s->type = h.type;
    s->size = (size_t)h.length;
    if (h.type == STREAM_ABORT) {
        /* Only normal characters, because this is shown to the user. */
        size_t n = s->size < sizeof s->error - 1 ? s->size
                                                 : sizeof s->error - 1;
        for (size_t i = 0; i < n; i++)
            s->error[i] = s->data[i] >= 32 && s->data[i] < 127 &&
                          s->data[i] != '"' && s->data[i] != '\\'
                              ? (char)s->data[i] : '?';
        s->error[n] = '\0';
        return -1;
    }
    return 0;
}

int stream_expect(struct stream *s, enum stream_type type, size_t size)
{
    if (stream_receive(s) < 0)
        return -1;
    if (s->type != type || s->size != size) {
        snprintf(s->error, sizeof s->error, "an unexpected message arrived");
        return -1;
    }
    return 0;
}

void stream_abort(struct stream *s, const char *reason)
{
    char keep[sizeof s->error];
    memcpy(keep, s->error, sizeof keep);
    stream_send(s, STREAM_ABORT, reason, strlen(reason));
    memcpy(s->error, keep, sizeof keep);
}
