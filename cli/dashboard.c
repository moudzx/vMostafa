/*
 * vmostafa dashboard: a web page that shows all hosts, why one of them is sick, and
 * what is being done about it.
 *
 * It listens on this computer only. Whoever wants to look has to know the
 * token in the address that it prints. From another computer, use SSH:
 *
 *   ssh -L 7780:127.0.0.1:7780 THIS_COMPUTER
 *
 * Without a cluster, it shows and manages the VMs of this computer. With one,
 * it shows all hosts, but manages only the VMs that are here. If a lab is
 * running, it manages the VMs of the simulated hosts too.
 *
 * This program never waits for anybody. Whatever takes time runs in another
 * process, see jobs.c, and the page gets its answer when that is done.
 */
#define _GNU_SOURCE
#include "cli.h"
#include "cluster.h"
#include "jobs.h"
#include "json.h"
#include "lab.h"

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
#define ROUND_MS     1500        /* how long the page waits for slow hosts  */
#define MOST_ROUND   8000        /* ... and for the controller              */
#define ORDER_MS     1000        /* then the page has to ask again          */
#define CONSOLE_MS   10000
#define OLD_MS       15000       /* after that, an answer means nothing     */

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

enum waiting { FOR_REQUEST, FOR_STATE, FOR_JOB, FOR_CONSOLE };
struct client {
    int       fd;
    enum waiting waiting;
    unsigned  id;                            /* of the job or the console */
    unsigned long long from;
    long long since_ms;
    size_t    used;
    char      text[MOST_REQUEST + 1];
};

static void on_signal(int number)
{
    (void)number;
    stopping = 1;
}

/* What we ask again and again */
static struct question_job here, cluster, lab_state, lab_vms[LAB_MOST];
static long long round_ms;                   /* 0: no round is going on */
static enum { ALONE, CLUSTER, LAB } kind;

/* ---- Answers ------------------------------------------------------------- */

static void answer_with(int fd, const char *status, const char *type,
                        const char *more, const char *body, size_t size)
{
    char head[1024];
    /* The page may load nothing from elsewhere, and nobody may frame it. */
    int n = snprintf(head, sizeof head,
        "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n%s"
        "Connection: close\r\nCache-Control: no-store\r\n"
        "X-Content-Type-Options: nosniff\r\nReferrer-Policy: no-referrer\r\n"
        "Content-Security-Policy: default-src 'none'; style-src "
        "'unsafe-inline'; script-src 'unsafe-inline'; connect-src 'self'; "
        "img-src data:; base-uri 'none'; form-action 'none'; "
        "frame-ancestors 'none'\r\n\r\n", status, type, size, more);
    if (cluster_send(fd, head, (size_t)n))
        cluster_send(fd, body, size);
}

static void answer(int fd, const char *status, const char *type,
                   const char *body, size_t size)
{
    answer_with(fd, status, type, "", body, size);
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

/* ---- The state ----------------------------------------------------------- */

/* The controller's answer is JSON already. */
static bool add(const struct cluster *c, const char *name,
                const struct cluster_request *q, bool first)
{
    if (cluster_ask(c, q, reply, sizeof reply) != 1)
        return false;
    printf("%s\"%s\": %s", first ? "" : ", ", name, reply);
    return true;
}

/*
 * vmostafa dashboard --state: all that the controller knows. This runs in a
 * process of its own. In the lab, it runs next to the controller, where no
 * fault reaches it. That place is no host, so it uses the key of lab1.
 */
static int print_state(void)
{
    static char hosts[32][CLUSTER_NAME + 1];
    static struct cluster c;
    char path[PATH_MAX];
    unsigned count = 0;
    store_file(".", CLUSTER_FILE, path);
    if (!cluster_load(path, &c)) {
        store_file("../lab1", CLUSTER_FILE, path);
        if (!cluster_load(path, &c))
            return EXIT_NOT_FOUND;
    }
    putchar('{');
    if (!add(&c, "list", &(struct cluster_request){ .op = "list" }, true))
        return EXIT_FAILED;
    while (count < 32) {
        char name[32];
        snprintf(name, sizeof name, "host%u", count + 1);
        if (!json_get_text(reply, name, hosts[count], sizeof hosts[count]))
            break;
        count++;
    }
    if (!add(&c, "mode", &(struct cluster_request){ .op = "mode" }, false) ||
        !add(&c, "events", &(struct cluster_request)
             { .op = "events", .number = -40 }, false))
        return EXIT_FAILED;
    printf(", \"why\": {");
    bool first = true;
    for (unsigned i = 0; i < count; i++)
        if (add(&c, hosts[i], &(struct cluster_request)
                { .op = "why", .name = hosts[i] }, first))
            first = false;
    printf("}}\n");
    return fflush(stdout) == 0 ? EXIT_OK : EXIT_FAILED;
}

static void lab_name(unsigned i, char name[16])
{
    snprintf(name, 16, "lab%u", i + 1);
}

/* Ask everybody. Whoever has not answered yet is not asked again. */
static void start_round(void)
{
    static const char *const list[] = { "list", "--json", NULL };
    static const char *const state[] = { "dashboard", "--state", NULL };
    static const char *const in_lab[] = { "--host", "switch", "dashboard",
                                          "--state", NULL };
    static const char *const status[] = { "lab", "status", NULL };
    int before = (int)kind;
    kind = cluster_own() ? CLUSTER : lab_is_running() ? LAB : ALONE;
    if ((int)kind != before)
        cluster.answered_ms = lab_state.answered_ms = 0;
    round_ms = jobs_now_ms();
    jobs_ask(&here, list);
    if (kind != ALONE)
        jobs_ask(&cluster, kind == LAB ? in_lab : state);
    if (kind != LAB)
        return;
    jobs_ask(&lab_state, status);
    for (unsigned i = 0; i < LAB_MOST; i++) {
        char name[16];
        const char *words[] = { "--host", name, "list", "--json", NULL };
        lab_name(i, name);
        if (jobs_host_exists(name))
            jobs_ask(&lab_vms[i], words);
    }
}

static bool round_is_done(void)
{
    long long time = jobs_now_ms() - round_ms;
    bool late = here.pid || lab_state.pid;
    for (unsigned i = 0; i < LAB_MOST; i++)
        late = late || lab_vms[i].pid;
    return time > MOST_ROUND || (!cluster.pid && (!late || time > ROUND_MS));
}

static bool is_fresh(const struct question_job *q)
{
    return q->answered_ms && jobs_now_ms() - q->answered_ms < OLD_MS;
}

static void answer_state(int fd)
{
    static const char *const kinds[] = { "alone", "cluster", "lab" };
    const struct cluster *own = kind == CLUSTER ? cluster_own() : NULL;
    char *text = NULL;
    size_t size;
    bool first = true;
    FILE *f = open_memstream(&text, &size);
    if (!f)
        return;
    fputc('{', f);
    json_text(f, &first, "kind", kinds[kind]);
    json_text(f, &first, "name", own ? own->name : "");
    json_number(f, &first, "network", network_is_up(1));
    if (kind != ALONE && (cluster.pid || cluster.failed))
        json_text(f, &first, "problem", "the controller does not answer");
    else if (kind != ALONE && is_fresh(&cluster))
        fprintf(f, ", \"cluster\": %s", cluster.text);
    if (is_fresh(&here))
        fprintf(f, ", \"here\": %s", here.text);
    if (kind == LAB) {
        bool any = false;
        if (is_fresh(&lab_state))
            json_text(f, &first, "lab", lab_state.text);
        fputs(", \"places\": {", f);
        for (unsigned i = 0; i < LAB_MOST; i++) {
            char name[16];
            lab_name(i, name);
            if (!is_fresh(&lab_vms[i]) || !jobs_host_exists(name))
                continue;
            fprintf(f, "%s\"%s\": %s", any ? ", " : "", name,
                    lab_vms[i].text);
            any = true;
        }
        fputc('}', f);
    }
    struct lab_computer computer;
    lab_look(&computer);
    json_number(f, &first, "cpus", computer.cpus);
    json_number(f, &first, "memory_mb", computer.memory_mb);
    fputs(", ", f);
    jobs_print_files(f);
    fputs(", \"jobs\": ", f);
    jobs_print(f);
    fputs("}\n", f);
    if (fclose(f) == 0)
        answer(fd, "200 OK", "application/json", text, size);
    free(text);
}

/* ---- Orders and consoles ------------------------------------------------- */

/* Many orders are done at once. For the others, the page gets a number, and
 * finds out more in the state. */
static bool answer_job(int fd, unsigned id, bool late)
{
    int code = 0;
    char *result = NULL, *text = NULL;
    size_t size;
    bool first = true, done = jobs_result(id, &code, &result);
    if (!done && !late)
        return false;
    FILE *f = open_memstream(&text, &size);
    if (f) {
        fputc('{', f);
        json_number(f, &first, "job", id);
        json_number(f, &first, "running", !done);
        json_text(f, &first, done && code ? "error" : "text",
                  result ? result : "");
        fputs("}\n", f);
        if (fclose(f) == 0)
            answer(fd, !done ? "202 Accepted" : code ? "409 Conflict"
                   : "200 OK", "application/json", text, size);
    }
    free(text);
    free(result);
    return true;
}

static bool answer_console(int fd, unsigned id, unsigned long long from,
                           bool late)
{
    size_t size;
    unsigned long long next;
    bool ended;
    char more[96];
    const char *data = console_read(id, from, &size, &next, &ended);
    if (!data) {
        answer_error(fd, "404 Not Found", "this console is closed");
        return true;
    }
    if (size == 0 && !ended && !late)
        return false;
    snprintf(more, sizeof more, "X-Next: %llu\r\nX-Ended: %d\r\n", next,
             ended);
    answer_with(fd, "200 OK", "application/octet-stream", more, data, size);
    return true;
}

static void answer_setup(int fd, const char *body)
{
    char *text = NULL;
    size_t size;
    FILE *f = open_memstream(&text, &size);
    if (!f)
        return;
    jobs_print_setup(f, body);
    if (fclose(f) == 0)
        answer(fd, "200 OK", "application/json", text, size);
    free(text);
}

static void answer_number(int fd, const char *name, unsigned number)
{
    char text[64];
    int n = snprintf(text, sizeof text, "{\"%s\": %u}\n", name, number);
    answer(fd, "200 OK", "application/json", text, (size_t)n);
}

/* /api/console starts one. /api/console/ID/FROM reads from it, and with POST,
 * /api/console/ID writes to it, and /api/console/ID/end closes it. */
static bool serve_console(struct client *c, const char *path, bool post,
                          const char *body, size_t size)
{
    unsigned id = 0;
    int end = 0;
    const char *why;
    if (post && !*path) {
        id = console_start(body, &why);
        if (id)
            answer_number(c->fd, "console", id);
        else
            answer_error(c->fd, "400 Bad Request", why);
        return true;
    }
    if (post && sscanf(path, "/%9u%n", &id, &end) == 1 &&
        (!path[end] || strcmp(path + end, "/end") == 0)) {
        if (path[end] ? console_end(id) : console_send(id, body, size))
            answer_number(c->fd, "ok", 1);
        else
            answer_error(c->fd, "409 Conflict", "the console takes no input");
        return true;
    }
    if (!post && sscanf(path, "/%9u/%18llu%n", &id, &c->from, &end) == 2 &&
        !path[end]) {
        c->id = id;
        c->waiting = FOR_CONSOLE;
        return answer_console(c->fd, id, c->from, false);
    }
    answer_error(c->fd, "404 Not Found", "there is nothing here");
    return true;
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

/* Returns true when the request has been answered. If not, it is not complete,
 * or "waiting" says what for. */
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
        c->waiting = FOR_STATE;
        if (!round_ms)
            start_round();
        return false;
    } else if (post && strcmp(path, "/api/do") == 0) {
        const char *why;
        c->text[(size_t)(body - c->text) + size] = '\0';
        c->waiting = FOR_JOB;
        c->id = jobs_order(body, &why);
        if (c->id)
            return false;
        answer_error(c->fd, "400 Bad Request", why);
    } else if (post && strcmp(path, "/api/lab") == 0) {
        c->text[(size_t)(body - c->text) + size] = '\0';
        answer_setup(c->fd, body);
    } else if ((get || post) && strncmp(path, "/api/console", 12) == 0) {
        c->text[(size_t)(body - c->text) + size] = '\0';
        return serve_console(c, path + 12, post, body, size);
    } else {
        answer_error(c->fd, "404 Not Found", "there is nothing here");
    }
    return true;
}

/* Returns true when the client has got what it waited for. */
static bool serve_waiting(struct client *c, bool round_done)
{
    long long time = jobs_now_ms() - c->since_ms;
    if (c->waiting == FOR_STATE && round_done)
        answer_state(c->fd);
    return (c->waiting == FOR_STATE && round_done) ||
           (c->waiting == FOR_JOB &&
            answer_job(c->fd, c->id, time > ORDER_MS)) ||
           (c->waiting == FOR_CONSOLE &&
            answer_console(c->fd, c->id, c->from, time > CONSOLE_MS));
}

static void look_after_questions(void)
{
    jobs_check(&here);
    jobs_check(&cluster);
    jobs_check(&lab_state);
    for (unsigned i = 0; i < LAB_MOST; i++)
        jobs_check(&lab_vms[i]);
}

static void close_client(struct client *c)
{
    shutdown(c->fd, SHUT_WR);
    close(c->fd);
    c->fd = -1;
}

static int serve(int listen_fd)
{
    static struct client clients[MOST_CLIENTS];
    for (unsigned i = 0; i < MOST_CLIENTS; i++)
        clients[i].fd = -1;
    while (!stopping) {
        struct pollfd fds[MOST_CLIENTS + 1 + JOB_FDS];
        struct client *space = NULL;
        jobs_work();
        look_after_questions();
        bool round_done = round_ms && round_is_done();
        for (unsigned i = 0; i < MOST_CLIENTS; i++) {
            struct client *c = &clients[i];
            if (c->fd >= 0 && c->waiting != FOR_REQUEST) {
                if (serve_waiting(c, round_done))
                    close_client(c);
            } else if (c->fd >= 0 && jobs_now_ms() - c->since_ms > SLOW_MS) {
                close(c->fd);
                c->fd = -1;
            }
            space = c->fd < 0 ? c : space;
            /* While it waits, only its end is interesting. */
            fds[i] = (struct pollfd){ .fd = c->fd, .events =
                c->waiting == FOR_REQUEST ? POLLIN : POLLRDHUP };
        }
        if (round_done)
            round_ms = 0;
        fds[MOST_CLIENTS] = (struct pollfd){ .fd = space ? listen_fd : -1,
                                             .events = POLLIN };
        unsigned more = jobs_poll(fds + MOST_CLIENTS + 1);
        /* Answers to our questions take some milliseconds, so look often. */
        if (poll(fds, MOST_CLIENTS + 1 + more, round_ms ? 10 : 500) <= 0)
            continue;
        for (unsigned i = 0; i < MOST_CLIENTS; i++) {
            struct client *c = &clients[i];
            if (c->fd < 0 || !fds[i].revents)
                continue;
            if (c->waiting != FOR_REQUEST) {
                close(c->fd);
                c->fd = -1;
                continue;
            }
            ssize_t n = recv(c->fd, c->text + c->used, MOST_REQUEST - c->used,
                             MSG_DONTWAIT);
            if (n < 0 && (errno == EAGAIN || errno == EINTR))
                continue;
            if (n > 0) {
                c->used += (size_t)n;
                c->text[c->used] = '\0';
                if (!serve_request(c)) {
                    c->since_ms = c->waiting != FOR_REQUEST ? jobs_now_ms()
                                                            : c->since_ms;
                    continue;
                }
            }
            close_client(c);
        }
        int fd = fds[MOST_CLIENTS].revents
                     ? accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC) : -1;
        if (fd >= 0) {
            struct timeval limit = { .tv_sec = 2 };
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
            *space = (struct client){ .fd = fd, .since_ms = jobs_now_ms() };
        }
    }
    jobs_end();
    return EXIT_OK;
}

/* ---- The command --------------------------------------------------------- */

static int listen_here(void)
{
    struct sockaddr_in at = { .sin_family = AF_INET,
                              .sin_port = htons((uint16_t)port),
                              .sin_addr = { htonl(INADDR_LOOPBACK) } };
    int one = 1, fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    socklen_t length = sizeof at;
    if (fd >= 0 &&
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) == 0 &&
        bind(fd, (struct sockaddr *)&at, sizeof at) == 0 &&
        listen(fd, 16) == 0 &&
        getsockname(fd, (struct sockaddr *)&at, &length) == 0) {
        port = ntohs(at.sin_port);           /* 0 means: any free one */
        return fd;
    }
    fail(EXIT_FAILED, "cannot use port %u: %s. Try: vmostafa dashboard --port %u",
         port, strerror(errno), port + 1);
    if (fd >= 0)
        close(fd);
    return -1;
}

int command_dashboard(int argc, char **argv)
{
    unsigned char random[TOKEN / 2];
    bool state = argc == 2 && strcmp(argv[1], "--state") == 0;
    port = DEFAULT_PORT;
    if (argc == 3 && strcmp(argv[1], "--port") == 0) {
        char *end;
        unsigned long value = strtoul(argv[2], &end, 10);
        if (!argv[2][0] || *end || value > 65535)
            return EXIT_USAGE;
        port = (unsigned)value;
    } else if (argc != 1 && !state) {
        return EXIT_USAGE;
    }
    int result = store_open(), fd;
    if (result || state)
        return result ? result : print_state();
    if ((fd = listen_here()) < 0)
        return EXIT_FAILED;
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
