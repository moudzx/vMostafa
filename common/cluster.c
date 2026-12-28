/* See cluster.h. */
#define _GNU_SOURCE
#include "cluster.h"
#include "json.h"
#include "secure.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define ANSWER_MS 2000

bool cluster_load(const char *path, struct cluster *c)
{
    char text[2048];
    memset(c, 0, sizeof *c);
    FILE *f = fopen(path, "re");
    if (!f)
        return false;
    size_t n = fread(text, 1, sizeof text - 1, f);
    fclose(f);
    text[n] = '\0';
    return json_get_text(text, "name", c->name, sizeof c->name) &&
           json_get_text(text, "controller", c->controller,
                         sizeof c->controller) &&
           json_get_text(text, "key", c->key, sizeof c->key) &&
           json_get_text(text, "listen", c->listen, sizeof c->listen) &&
           json_get_number(text, "most_mb", &c->most_mb);
}

bool cluster_save(const char *path, const struct cluster *c)
{
    char temporary[4096 + 8];
    snprintf(temporary, sizeof temporary, "%.4000s.new", path);
    int fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (!f) {
        if (fd >= 0)
            close(fd);
        return false;
    }
    bool first = true;
    fputc('{', f);
    json_text(f, &first, "name", c->name);
    json_text(f, &first, "controller", c->controller);
    json_text(f, &first, "key", c->key);
    json_text(f, &first, "listen", c->listen);
    json_number(f, &first, "most_mb", c->most_mb);
    fputs("}\n", f);
    bool ok = fflush(f) == 0 && fsync(fd) == 0;
    ok = fclose(f) == 0 && ok;
    return ok && rename(temporary, path) == 0;
}

bool cluster_same_key(const char *a, const char *b)
{
    size_t n = strlen(a);
    if (n == 0 || n != strlen(b))
        return false;
    unsigned char different = 0;
    for (size_t i = 0; i < n; i++)
        different |= (unsigned char)(a[i] ^ b[i]);
    return different == 0;
}

/* ---- Connections --------------------------------------------------------- */

bool cluster_split(const char *address, char *ip, size_t size, unsigned *port)
{
    const char *colon = strrchr(address, ':');
    char *end;
    if (!colon || (size_t)(colon - address) >= size || colon[1] < '0' ||
        colon[1] > '9')
        return false;
    unsigned long value = strtoul(colon + 1, &end, 10);
    if (*end || value > 65535)
        return false;
    memcpy(ip, address, (size_t)(colon - address));
    ip[colon - address] = '\0';
    *port = (unsigned)value;
    struct in_addr test;
    return inet_pton(AF_INET, ip, &test) == 1;
}

int cluster_connect(const char *address, int ms)
{
    char ip[CLUSTER_ADDRESS];
    unsigned port;
    struct sockaddr_in to = { .sin_family = AF_INET };
    if (!cluster_split(address, ip, sizeof ip, &port)) {
        errno = EINVAL;
        return -1;
    }
    inet_pton(AF_INET, ip, &to.sin_addr);
    to.sin_port = htons((uint16_t)port);
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    /* This limits connecting, sending and receiving. */
    struct timeval limit = { ms / 1000, (ms % 1000) * 1000 };
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    if (connect(fd, (struct sockaddr *)&to, sizeof to) < 0) {
        int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    return fd;
}

bool cluster_send(int fd, const void *data, size_t size)
{
    const char *p = data;
    while (size > 0) {
        ssize_t n = send(fd, p, size, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        p += n;
        size -= (size_t)n;
    }
    return true;
}

bool cluster_read_line(int fd, char *line, size_t size)
{
    size_t used = 0;
    while (used + 1 < size) {
        /* Look first, then take only what belongs to this line. */
        ssize_t n = recv(fd, line + used, size - used - 1, MSG_PEEK);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        char *end = memchr(line + used, '\n', (size_t)n);
        size_t take = end ? (size_t)(end - (line + used)) + 1 : (size_t)n;
        if (recv(fd, line + used, take, 0) != (ssize_t)take)
            return false;
        used += take;
        if (end) {
            *end = '\0';
            return true;
        }
    }
    return false;
}

/* ---- The controller ------------------------------------------------------ */

int cluster_ask(const struct cluster *c, const struct cluster_request *q,
                char *reply, size_t size)
{
    char *text = NULL;
    size_t length;
    FILE *f = open_memstream(&text, &length);
    if (!f)
        return -1;
    bool first = true;
    fputc('{', f);
    json_text(f, &first, "key", c->key);
    json_text(f, &first, "op", q->op);
    json_text(f, &first, "host", c->name);
    json_number(f, &first, "vm", q->vm);
    json_number(f, &first, "migration", q->migration);
    json_number(f, &first, "number", q->number);
    json_number(f, &first, "avoid", q->avoid);
    json_text(f, &first, "name", q->name ? q->name : "");
    json_text(f, &first, "to", q->to ? q->to : "");
    json_text(f, &first, "address", q->address ? q->address : "");
    if (q->report)
        json_text(f, &first, "report", q->report);
    fputs("}\n", f);
    if (fclose(f) != 0) {
        free(text);
        return -1;
    }
    int result = -1;
    long long ok;
    int fd = cluster_connect(c->controller, ANSWER_MS);
    struct secure *s = fd >= 0 ? secure_new(fd, c->key, false) : NULL;
    if (s && secure_handshake(s) == 1 && secure_write(s, text, length) &&
        secure_read_line(s, reply, size) &&
        json_get_number(reply, "ok", &ok))
        result = ok != 0;
    secure_free(s);
    if (fd >= 0)
        close(fd);
    free(text);
    return result;
}
