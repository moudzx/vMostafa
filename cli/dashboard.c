/*
 * vmm dashboard: a web page that shows all hosts, why one of them is sick, and
 * what is being done about it.
 *
 * It listens on this computer only. Whoever wants to look has to know the
 * token in the address that it prints. From another computer, use SSH:
 *
 *   ssh -L 7780:127.0.0.1:7780 THIS_COMPUTER
 *
 * The page asks for everything once per second, and this program asks the
 * controller. It can change the mode and clear a mark, and nothing else.
 */
#define _GNU_SOURCE
#include "cli.h"
#include "cluster.h"
#include "json.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_PORT 7780
#define MOST_CLIENTS 16
#define MOST_REQUEST 8192
#define TOKEN        32                      /* characters */
#define SLOW_MS      3000

/* The page is a part of this program, so there is no file to lose. */
__asm__(".section .rodata\n"
        "dashboard_page:\n"
        ".incbin \"cli/dashboard.html\"\n"
        "dashboard_page_end:\n"
        ".byte 0\n"
        ".previous\n");
extern const char dashboard_page[], dashboard_page_end[];

static char     token[TOKEN + 1];
static unsigned port;
static char     reply[CLUSTER_REPLY];
static volatile sig_atomic_t stopping;

struct client {
    int       fd;
    long long since_ms;
    size_t    used;
    char      text[MOST_REQUEST + 1];
};

static void on_signal(int number)
{
    (void)number;
    stopping = 1;
}

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* ---- Answers ------------------------------------------------------------- */

static void answer(int fd, const char *status, const char *type,
                   const char *body, size_t size)
{
    char head[1024];
    /* The page may load nothing from elsewhere, and nobody may frame it. */
    int n = snprintf(head, sizeof head,
        "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
        "Connection: close\r\nCache-Control: no-store\r\n"
        "X-Content-Type-Options: nosniff\r\nReferrer-Policy: no-referrer\r\n"
        "Content-Security-Policy: default-src 'none'; style-src "
        "'unsafe-inline'; script-src 'unsafe-inline'; connect-src 'self'; "
        "img-src data:; base-uri 'none'; form-action 'none'; "
        "frame-ancestors 'none'\r\n\r\n", status, type, size);
    if (cluster_send(fd, head, (size_t)n))
        cluster_send(fd, body, size);
}

static void answer_error(int fd, const char *status, const char *why)
{
    char *text = NULL;
    size_t size;
    bool first = true;
    FILE *f = open_memstream(&text, &size);
    if (!f)
        return;
    fputc('{', f);
    json_text(f, &first, "error", why);
    fputs("}\n", f);
    if (fclose(f) == 0)
        answer(fd, status, "application/json", text, size);
    free(text);
}

/* The controller's answer is JSON already. */
static bool add(FILE *f, const char *name, const struct cluster_request *q,
                bool first)
{
    const struct cluster *c = cluster_own();
    if (!c || cluster_ask(c, q, reply, sizeof reply) != 1)
        return false;
    fprintf(f, "%s\"%s\": %s", first ? "" : ", ", name, reply);
    return true;
}

static void answer_state(int fd)
{
    static char hosts[32][CLUSTER_NAME + 1];
    char *text = NULL;
    size_t size;
    unsigned count = 0;
    FILE *f = open_memstream(&text, &size);
    if (!f)
        return;
    fputc('{', f);
    bool ok = add(f, "list", &(struct cluster_request){ .op = "list" }, true);
    while (ok && count < 32) {
        char name[32];
        snprintf(name, sizeof name, "host%u", count + 1);
        if (!json_get_text(reply, name, hosts[count], sizeof hosts[count]))
            break;
        count++;
    }
    ok = ok && add(f, "mode", &(struct cluster_request){ .op = "mode" }, false);
    ok = ok && add(f, "events", &(struct cluster_request)
                   { .op = "events", .number = -40 }, false);
    fputs(", \"why\": {", f);
    bool first = true;
    for (unsigned i = 0; ok && i < count; i++)
        if (add(f, hosts[i], &(struct cluster_request)
                { .op = "why", .name = hosts[i] }, first))
            first = false;
    fputs("}}\n", f);
    bool complete = fclose(f) == 0;
    if (ok && complete)
        answer(fd, "200 OK", "application/json", text, size);
    else
        answer_error(fd, "503 Service Unavailable",
                     "the controller does not answer");
    free(text);
}

static void answer_order(int fd, const char *body)
{
    char op[16], name[CLUSTER_NAME + 1], error[256];
    const struct cluster *c = cluster_own();
    if (!json_is_valid(body) || !json_get_text(body, "op", op, sizeof op) ||
        !json_get_text(body, "name", name, sizeof name) ||
        !store_name_is_valid(name) ||
        (strcmp(op, "mode") != 0 && strcmp(op, "clear") != 0)) {
        answer_error(fd, "400 Bad Request", "this order is not possible");
        return;
    }
    struct cluster_request q = { .op = op, .name = name };
    int result = c ? cluster_ask(c, &q, reply, sizeof reply) : -1;
    if (result == 1)
        answer(fd, "200 OK", "application/json", reply, strlen(reply));
    else if (result == 0 && json_get_text(reply, "error", error, sizeof error))
        answer_error(fd, "409 Conflict", error);
    else
        answer_error(fd, "503 Service Unavailable",
                     "the controller does not answer");
}

/* ---- Requests ------------------------------------------------------------ */

/* Finds a line of the head, such as "Host". */
static bool header(const char *text, const char *name, char *value,
                   size_t size)
{
    size_t length = strlen(name);
    for (const char *p = strstr(text, "\r\n"); p && p[2] != '\r';
         p = strstr(p + 2, "\r\n")) {
        if (strncasecmp(p + 2, name, length) != 0 || p[2 + length] != ':')
            continue;
        const char *from = p + 3 + length;
        from += strspn(from, " ");
        size_t n = strcspn(from, "\r");
        if (n >= size)
            return false;
        memcpy(value, from, n);
        value[n] = '\0';
        return true;
    }
    return false;
}

/* Another web page must not reach us through a name that it has made up. */
static bool host_is_ours(const char *text)
{
    char host[64], a[64], b[64];
    snprintf(a, sizeof a, "127.0.0.1:%u", port);
    snprintf(b, sizeof b, "localhost:%u", port);
    return header(text, "Host", host, sizeof host) &&
           (strcmp(host, a) == 0 || strcasecmp(host, b) == 0);
}

static bool knows_token(const char *text)
{
    char value[128];
    return header(text, "Authorization", value, sizeof value) &&
           strncmp(value, "Bearer ", 7) == 0 &&
           cluster_same_key(value + 7, token);
}

/* Returns true when the request is complete, and has been answered. */
static bool serve_request(struct client *c)
{
    char method[8], path[128], length[16] = "0";
    const char *end = strstr(c->text, "\r\n\r\n");
    if (strlen(c->text) != c->used) {
        answer_error(c->fd, "400 Bad Request", "this is not a request");
        return true;
    }
    if (!end) {
        if (c->used < MOST_REQUEST)
            return false;
        answer_error(c->fd, "431 Request Header Fields Too Large", "too long");
        return true;
    }
    const char *body = end + 4;
    if (sscanf(c->text, "%7s %127s HTTP/1.", method, path) != 2) {
        answer_error(c->fd, "400 Bad Request", "this is not a request");
        return true;
    }
    header(c->text, "Content-Length", length, sizeof length);
    size_t size = strlen(length) < 5 &&
                  strspn(length, "0123456789") == strlen(length)
                      ? (size_t)atoi(length) : MOST_REQUEST;
    if ((size_t)(body - c->text) + size > MOST_REQUEST) {
        answer_error(c->fd, "413 Content Too Large", "too long");
        return true;
    }
    if (strlen(body) < size)
        return false;
    bool get = strcmp(method, "GET") == 0, post = strcmp(method, "POST") == 0;
    if (!host_is_ours(c->text)) {
        answer_error(c->fd, "403 Forbidden", "this is not our address");
    } else if (get && strcmp(path, "/") == 0) {
        /* There is nothing secret in the page itself. */
        answer(c->fd, "200 OK", "text/html; charset=utf-8", dashboard_page,
               (size_t)(dashboard_page_end - dashboard_page));
    } else if (strncmp(path, "/api/", 5) != 0) {
        answer_error(c->fd, "404 Not Found", "there is nothing here");
    } else if (!knows_token(c->text)) {
        answer_error(c->fd, "401 Unauthorized", "the token is wrong");
    } else if (get && strcmp(path, "/api/state") == 0) {
        answer_state(c->fd);
    } else if (post && strcmp(path, "/api/do") == 0) {
        c->text[(size_t)(body - c->text) + size] = '\0';
        answer_order(c->fd, body);
    } else {
        answer_error(c->fd, "404 Not Found", "there is nothing here");
    }
    return true;
}

static int serve(int listen_fd)
{
    static struct client clients[MOST_CLIENTS];
    for (unsigned i = 0; i < MOST_CLIENTS; i++)
        clients[i].fd = -1;
    while (!stopping) {
        struct pollfd fds[MOST_CLIENTS + 1];
        struct client *space = NULL;
        for (unsigned i = 0; i < MOST_CLIENTS; i++) {
            struct client *c = &clients[i];
            if (c->fd >= 0 && now_ms() - c->since_ms > SLOW_MS) {
                close(c->fd);
                c->fd = -1;
            }
            space = c->fd < 0 ? c : space;
            fds[i] = (struct pollfd){ .fd = c->fd, .events = POLLIN };
        }
        fds[MOST_CLIENTS] = (struct pollfd){ .fd = space ? listen_fd : -1,
                                             .events = POLLIN };
        if (poll(fds, MOST_CLIENTS + 1, 500) <= 0)
            continue;
        for (unsigned i = 0; i < MOST_CLIENTS; i++) {
            struct client *c = &clients[i];
            if (c->fd < 0 || !fds[i].revents)
                continue;
            ssize_t n = recv(c->fd, c->text + c->used, MOST_REQUEST - c->used,
                             MSG_DONTWAIT);
            if (n < 0 && (errno == EAGAIN || errno == EINTR))
                continue;
            if (n > 0) {
                c->used += (size_t)n;
                c->text[c->used] = '\0';
                if (!serve_request(c))
                    continue;
                shutdown(c->fd, SHUT_WR);
            }
            close(c->fd);
            c->fd = -1;
        }
        int fd = fds[MOST_CLIENTS].revents
                     ? accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC) : -1;
        if (fd >= 0) {
            struct timeval limit = { .tv_sec = 2 };
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
            *space = (struct client){ .fd = fd, .since_ms = now_ms() };
        }
    }
    return EXIT_OK;
}

/* ---- The command --------------------------------------------------------- */

static int listen_here(void)
{
    struct sockaddr_in at = { .sin_family = AF_INET,
                              .sin_port = htons((uint16_t)port),
                              .sin_addr = { htonl(INADDR_LOOPBACK) } };
    int one = 1, fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd >= 0 &&
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) == 0 &&
        bind(fd, (struct sockaddr *)&at, sizeof at) == 0 && listen(fd, 16) == 0)
        return fd;
    fail(EXIT_FAILED, "cannot use port %u: %s. Try: vmm dashboard --port %u",
         port, strerror(errno), port + 1);
    if (fd >= 0)
        close(fd);
    return -1;
}

/* Is standard input the socket of the program that started us? */
static bool inherited(void)
{
    struct sockaddr_in at;
    socklen_t length = sizeof at, size = sizeof(int);
    int listening = 0;
    if (getsockopt(0, SOL_SOCKET, SO_ACCEPTCONN, &listening, &size) < 0 ||
        !listening || getsockname(0, (struct sockaddr *)&at, &length) < 0 ||
        at.sin_family != AF_INET ||
        at.sin_addr.s_addr != htonl(INADDR_LOOPBACK))
        return false;
    port = ntohs(at.sin_port);
    return true;
}

int command_dashboard(int argc, char **argv)
{
    unsigned char random[TOKEN / 2];
    port = DEFAULT_PORT;
    if (argc == 3 && strcmp(argv[1], "--port") == 0) {
        char *end;
        unsigned long value = strtoul(argv[2], &end, 10);
        if (*end || value < 1 || value > 65535)
            return EXIT_USAGE;
        port = (unsigned)value;
    } else if (argc != 1) {
        return EXIT_USAGE;
    }
    int result = store_open(), fd = 0;
    if (result)
        return result;
    if (!inherited() && (fd = listen_here()) < 0)
        return EXIT_FAILED;
    if (!cluster_own()) {
        /* A host of the lab has a network of its own, and no browser gets
         * there. But a socket stays where it was made. So make it here, and
         * give it to the program that runs inside. */
        if (!lab_is_running())
            return fail(EXIT_FAILED, "this host has no cluster. Run: vmm host "
                                     "start --name NAME");
        char *words[] = { "vmm", "dashboard" };
        if (fd == 0 || dup2(fd, 0) < 0)
            return EXIT_FAILED;
        close(fd);
        return lab_run("lab1", 2, words);
    }
    if (getrandom(random, sizeof random, 0) != (ssize_t)sizeof random)
        return fail(EXIT_FAILED, "there are no random numbers");
    for (size_t i = 0; i < sizeof random; i++)
        snprintf(token + 2 * i, 3, "%02x", random[i]);
    struct sigaction action = { .sa_handler = on_signal };
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGHUP, &action, NULL);
    signal(SIGPIPE, SIG_IGN);
    /* After the #, a browser does not send it to anybody. */
    printf("Open this address in your browser. It works until you press "
           "Ctrl-C:\n\n  http://127.0.0.1:%u/#%s\n\n", port, token);
    fflush(stdout);
    return serve(fd);
}
