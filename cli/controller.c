/*
 * The controller remembers which host each VM belongs to. It decides every
 * migration exactly once: the VM has moved, or the migration is cancelled.
 *
 * It writes each decision to a journal and waits until the disk has saved it.
 * Only then does it answer. After a crash, it reads the journal again and
 * knows the same as before. Asking for something twice has the same result as
 * asking once, so a host that got no answer can simply ask again.
 *
 * A VM does not need the controller to run. Only starting, moving and
 * deleting a VM need it.
 */
#define _GNU_SOURCE
#include "cli.h"
#include "cluster.h"
#include "json.h"
#include "saved.h"
#include "secure.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_ADDRESS "127.0.0.1:7700"
#define MOST_HOSTS      32
#define MOST_MOVES      1024                 /* finished ones we remember */
#define MOST_CLIENTS    64
#define MOST_QUESTION   16384
#define OFFLINE_MS      6000                 /* a host says hello every 2 s */

/* ---- What it knows ------------------------------------------------------- */

struct vm {
    long long id;                            /* 0: this place is free */
    unsigned  number;                        /* decides the address, unique */
    long long epoch;                         /* counts the moves */
    char      owner[CLUSTER_NAME + 1], name[CLUSTER_NAME + 1];
};
enum fate { OPEN, MOVED, CANCELLED };
struct move {
    long long  id, vm;
    char       from[CLUSTER_NAME + 1], to[CLUSTER_NAME + 1];
    enum fate  fate;
};
struct host {
    char      name[CLUSTER_NAME + 1], address[CLUSTER_ADDRESS];
    long long last_ms, most_mb;
};

static struct vm   vms[MOST_VMS];
static struct move moves[MOST_MOVES];        /* a ring, by number */
static struct host hosts[MOST_HOSTS];
static long long   last_vm, last_move;
static long long   started_ms;
static int         journal = -1;
static char        key[CLUSTER_KEY + 1];

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static struct vm *find_vm(long long id)
{
    for (unsigned i = 0; i < MOST_VMS; i++)
        if (id > 0 && vms[i].id == id)
            return &vms[i];
    return NULL;
}

static struct vm *find_name(const char *name)
{
    for (unsigned i = 0; i < MOST_VMS; i++)
        if (vms[i].id && strcmp(vms[i].name, name) == 0)
            return &vms[i];
    return NULL;
}

static struct move *find_move(long long id)
{
    if (id <= 0)
        return NULL;
    struct move *m = &moves[id % MOST_MOVES];
    return m->id == id ? m : NULL;
}

static struct host *find_host(const char *name)
{
    for (unsigned i = 0; i < MOST_HOSTS; i++)
        if (hosts[i].name[0] && strcmp(hosts[i].name, name) == 0)
            return &hosts[i];
    return NULL;
}

static bool is_online(const struct host *h)
{
    return now_ms() - h->last_ms < OFFLINE_MS;
}

/* ---- The journal --------------------------------------------------------- */

/*
 * Each line is one change, with a checksum in front:
 *
 *   V ID NUMBER EPOCH OWNER NAME     a VM is known, or has changed
 *   D ID                             it was deleted
 *   M ID VM FROM TO                  a migration has begun
 *   T ID                             the VM has moved: its owner and epoch
 *   C ID                             the migration was cancelled
 *   S or X instead of M              an old one that has moved or not
 *   N VM MIGRATION                   the last numbers that were given out
 *
 * and some about automatic moves, see cli/automation.c.
 */
static bool apply(const char *line)
{
    long long id, vm, epoch;
    unsigned number;
    char a[CLUSTER_NAME + 1], b[CLUSTER_NAME + 1], kind;
    int end = 0;
    if (sscanf(line, "V %lld %u %lld %32s %32s%n", &id, &number, &epoch, a, b,
               &end) == 5 && !line[end]) {
        struct vm *v = find_vm(id);
        for (unsigned i = 0; !v && i < MOST_VMS; i++)
            if (!vms[i].id)
                v = &vms[i];
        if (!v || id <= 0)
            return false;
        *v = (struct vm){ .id = id, .number = number, .epoch = epoch };
        strcpy(v->owner, a);
        strcpy(v->name, b);
        last_vm = id > last_vm ? id : last_vm;
        return true;
    }
    if (sscanf(line, "D %lld%n", &id, &end) == 1 && !line[end]) {
        struct vm *v = find_vm(id);
        if (v)
            memset(v, 0, sizeof *v);
        return v != NULL;
    }
    if (sscanf(line, "%c %lld %lld %32s %32s%n", &kind, &id, &vm, a, b,
               &end) == 5 && strchr("MSX", kind) && !line[end] && id > 0) {
        struct move *m = &moves[id % MOST_MOVES];
        *m = (struct move){ .id = id, .vm = vm,
                            .fate = kind == 'M' ? OPEN
                                    : kind == 'S' ? MOVED : CANCELLED };
        strcpy(m->from, a);
        strcpy(m->to, b);
        last_move = id > last_move ? id : last_move;
        return true;
    }
    if (sscanf(line, "T %lld%n", &id, &end) == 1 && !line[end]) {
        struct move *m = find_move(id);
        struct vm *v = m ? find_vm(m->vm) : NULL;
        if (!v || m->fate != OPEN)
            return false;
        m->fate = MOVED;
        strcpy(v->owner, m->to);
        v->epoch++;
        return true;
    }
    if (sscanf(line, "C %lld%n", &id, &end) == 1 && !line[end]) {
        struct move *m = find_move(id);
        if (!m || m->fate != OPEN)
            return false;
        m->fate = CANCELLED;
        return true;
    }
    if (sscanf(line, "N %lld %lld%n", &id, &vm, &end) == 2 && !line[end]) {
        last_vm = id;
        last_move = vm;
        return true;
    }
    return automation_apply(line);
}

static bool write_line(int fd, const char *line)
{
    char text[256];
    int n = snprintf(text, sizeof text, "%08x %s\n",
                     crc32c(0, line, strlen(line)), line);
    return write(fd, text, (size_t)n) == n;
}

/* First to the disk, then to memory, then to whoever asked. */
static void decide(const char *format, ...)
{
    char line[200];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    if (!write_line(journal, line) || fdatasync(journal) < 0) {
        /* Is it on the disk or not? Only reading it again can tell. */
        service_say("cannot write the journal: %s. Stopping", strerror(errno));
        exit(EXIT_FAILED);
    }
    if (!apply(line)) {
        service_say("a decision makes no sense: %s. Stopping", line);
        exit(EXIT_FAILED);
    }
    service_say("%s", line);
}

/* Read the journal. The last line may be incomplete after a crash: then
 * nobody has got an answer for it. Damage anywhere else is an error. */
static int read_journal(const char *path)
{
    FILE *f = fopen(path, "re");
    if (!f)
        return errno == ENOENT ? 0 : fail(EXIT_FAILED, "cannot open %s: %s",
                                          path, strerror(errno));
    char text[256];
    unsigned number = 0;
    bool bad = false;
    while (fgets(text, sizeof text, f)) {
        unsigned crc;
        size_t length = strlen(text);
        number++;
        if (bad) {
            fclose(f);
            return fail(EXIT_FAILED, "the journal %s is damaged in line %u",
                        path, number - 1);
        }
        bad = length < 10 || text[length - 1] != '\n' || text[8] != ' ' ||
              sscanf(text, "%8x", &crc) != 1;
        if (bad)
            continue;
        text[length - 1] = '\0';
        bad = crc != crc32c(0, text + 9, length - 10) || !apply(text + 9);
    }
    fclose(f);
    return 0;
}

/* Start a new journal that contains only what still matters. */
static int open_journal(const char *path)
{
    char temporary[PATH_MAX], folder[PATH_MAX], line[200];
    int result = read_journal(path);
    if (result)
        return result;
    snprintf(temporary, sizeof temporary, "%.4000s.new", path);
    int fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    bool ok = fd >= 0;
    for (unsigned i = 0; ok && i < MOST_VMS; i++) {
        const struct vm *v = &vms[i];
        snprintf(line, sizeof line, "V %lld %u %lld %s %s", v->id, v->number,
                 v->epoch, v->owner, v->name);
        ok = !v->id || write_line(fd, line);
    }
    /* A host may still ask what happened to an old migration. */
    for (long long id = last_move - MOST_MOVES + 1; ok && id <= last_move;
         id++) {
        const struct move *m = find_move(id);
        if (!m)
            continue;
        snprintf(line, sizeof line, "%c %lld %lld %s %s",
                 "MSX"[m->fate], id, m->vm, m->from, m->to);
        ok = write_line(fd, line);
    }
    snprintf(line, sizeof line, "N %lld %lld", last_vm, last_move);
    ok = ok && automation_rewrite(write_line, fd) && write_line(fd, line) && fsync(fd) == 0 && close(fd) == 0 &&
         rename(temporary, path) == 0;
    snprintf(folder, sizeof folder, "%s", path);
    *strrchr(folder, '/') = '\0';
    int directory = open(folder, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    ok = ok && directory >= 0 && fsync(directory) == 0;
    if (directory >= 0)
        close(directory);
    journal = open(path, O_WRONLY | O_APPEND | O_CLOEXEC);
    if (!ok || journal < 0)
        return fail(EXIT_FAILED, "cannot write %s: %s", path,
                    strerror(errno));
    return 0;
}

/* ---- Questions ----------------------------------------------------------- */

struct question {
    char      op[16], host[CLUSTER_NAME + 1], name[CLUSTER_NAME + 1];
    char      to[CLUSTER_NAME + 1], address[CLUSTER_ADDRESS];
    long long vm, migration, number, avoid;
};

static void refuse(FILE *f, const char *reason)
{
    bool first = true;
    json_number(f, &first, "ok", 0);
    json_text(f, &first, "error", reason);
}

static void cancel_move(struct move *m)
{
    const struct vm *v = find_vm(m->vm);
    decide("C %lld", m->id);
    automation_event("cancelled", m->from, v ? v->name : "",
                     "it did not move to %s", m->to);
}

/* An open migration of this VM ends now. */
static void cancel_moves(long long vm)
{
    for (unsigned i = 0; i < MOST_MOVES; i++)
        if (moves[i].id && moves[i].vm == vm && moves[i].fate == OPEN)
            cancel_move(&moves[i]);
}

static void answer_vm(FILE *f, const struct vm *v)
{
    bool first = true;
    json_number(f, &first, "ok", 1);
    json_number(f, &first, "vm", v->id);
    json_number(f, &first, "number", v->number);
    json_number(f, &first, "epoch", v->epoch);
    json_text(f, &first, "owner", v->owner);
}

static void do_register(FILE *f, const struct question *q)
{
    struct vm *v = find_name(q->name);
    if (!v && automation_refuses(q->host)) {
        refuse(f, "this host is marked as sick, so it gets no VMs. If it is "
                  "healthy again, run: vmostafa clear HOST");
        return;
    }
    if (v) {
        refuse(f, "another VM in this cluster has this name");
        return;
    }
    bool taken[MOST_VMS + 1] = { false };
    unsigned count = 0;
    for (unsigned i = 0; i < MOST_VMS; i++)
        if (vms[i].id) {
            taken[vms[i].number] = true;
            count++;
        }
    long long number = q->number;
    for (unsigned i = 1; i <= MOST_VMS && number == 0; i++)
        if (!taken[i] && !(q->avoid >> i & 1))
            number = i;
    if (number < 1 || number > MOST_VMS || count == MOST_VMS) {
        refuse(f, "there is no address left for another VM");
        return;
    }
    if (taken[number]) {
        refuse(f, "another VM in this cluster has its address");
        return;
    }
    decide("V %lld %lld 1 %s %s", last_vm + 1, number, q->host, q->name);
    answer_vm(f, find_vm(last_vm));
}

static void do_begin(FILE *f, const struct question *q, struct vm *v)
{
    struct host *to = find_host(q->to);
    if (!to || !is_online(to)) {
        refuse(f, to ? "the other host is offline"
                     : "there is no host with this name");
        /* After our start, it takes a moment until all hosts said hello. */
        bool first = false;
        json_number(f, &first, "again", now_ms() - started_ms < 5000);
        return;
    }
    if (strcmp(q->to, q->host) == 0) {
        refuse(f, "the VM is on this host already");
        return;
    }
    if (automation_refuses(q->to)) {
        refuse(f, "the other host is marked as sick, so it gets no VMs. If it "
                  "is healthy again, run: vmostafa clear HOST");
        return;
    }
    cancel_moves(v->id);
    decide("M %lld %lld %s %s", last_move + 1, v->id, q->host, q->to);
    bool first = true;
    json_number(f, &first, "ok", 1);
    json_number(f, &first, "migration", last_move);
    json_text(f, &first, "address", to->address);
}

static void do_transfer(FILE *f, const struct question *q)
{
    struct move *m = find_move(q->migration);
    if (!m || strcmp(m->to, q->host) != 0) {
        refuse(f, "this migration is not known");
        return;
    }
    if (m->fate == OPEN && find_vm(m->vm)) {
        decide("T %lld", m->id);
        automation_event("moved", m->from, find_vm(m->vm)->name,
                         "it runs on %s now", m->to);
    }
    if (m->fate != MOVED) {
        refuse(f, "the migration was cancelled");
        return;
    }
    bool first = true;
    json_number(f, &first, "ok", 1);
    json_text(f, &first, "fate", "moved");
}

static void do_cancel(FILE *f, const struct question *q)
{
    struct move *m = find_move(q->migration);
    if (!m || strcmp(m->from, q->host) != 0) {
        refuse(f, "this migration is not known");
        return;
    }
    if (m->fate == OPEN)
        cancel_move(m);
    bool first = true;
    json_number(f, &first, "ok", 1);
    json_text(f, &first, "fate", m->fate == MOVED ? "moved" : "cancelled");
}

static void do_hello(FILE *f, const struct question *q)
{
    struct host *h = find_host(q->host);
    for (unsigned i = 0; !h && i < MOST_HOSTS; i++)
        if (!hosts[i].name[0] || !is_online(&hosts[i]))
            h = &hosts[i];
    bool first = true;
    if (!h) {
        refuse(f, "there are too many hosts");
        return;
    }
    if (strcmp(h->name, q->host) == 0 && is_online(h) &&
        strcmp(h->address, q->address) != 0 && q->number) {
        refuse(f, "another host with this name is online");
        return;
    }
    if (strcmp(h->name, q->host) != 0 || strcmp(h->address, q->address) != 0)
        service_say("host %s is at %s", q->host, q->address);
    strcpy(h->name, q->host);
    strcpy(h->address, q->address);
    h->last_ms = now_ms();
    json_number(f, &first, "ok", 1);
}

static void do_bye(FILE *f, const struct question *q)
{
    struct host *h = find_host(q->host);
    bool first = true;
    if (h)
        h->last_ms = now_ms() - OFFLINE_MS;
    json_number(f, &first, "ok", 1);
}

static void do_list(FILE *f)
{
    bool first = true;
    unsigned n = 0, m = 0;
    char name[32];
    json_number(f, &first, "ok", 1);
    for (unsigned i = 0; i < MOST_HOSTS; i++) {
        if (!hosts[i].name[0])
            continue;
        n++;
        snprintf(name, sizeof name, "host%u", n);
        json_text(f, &first, name, hosts[i].name);
        snprintf(name, sizeof name, "host%u_address", n);
        json_text(f, &first, name, hosts[i].address);
        snprintf(name, sizeof name, "host%u_online", n);
        json_number(f, &first, name, is_online(&hosts[i]));
        snprintf(name, sizeof name, "host%u_health", n);
        json_text(f, &first, name, automation_health(hosts[i].name));
    }
    for (unsigned i = 0; i < MOST_VMS; i++) {
        if (!vms[i].id)
            continue;
        m++;
        snprintf(name, sizeof name, "vm%u", m);
        json_text(f, &first, name, vms[i].name);
        snprintf(name, sizeof name, "vm%u_owner", m);
        json_text(f, &first, name, vms[i].owner);
        snprintf(name, sizeof name, "vm%u_epoch", m);
        json_number(f, &first, name, vms[i].epoch);
    }
}

/* What a host has measured. The answer tells it who the others are. */
static void do_report(FILE *f, const struct question *q, const char *line)
{
    static char report[MOST_QUESTION];
    char ip[CLUSTER_ADDRESS], own[CLUSTER_ADDRESS], list[2048] = "";
    size_t used = 0;
    unsigned port;
    const struct host *h = find_host(q->host);
    if (!h || strcmp(h->address, q->address) != 0 ||
        !cluster_split(h->address, own, sizeof own, &port) ||
        !json_get_text(line, "report", report, sizeof report)) {
        refuse(f, "this is not a report of a host that is online");
        return;
    }
    for (unsigned i = 0; i < MOST_HOSTS; i++)
        if (hosts[i].name[0] && &hosts[i] != h && is_online(&hosts[i]) &&
            cluster_split(hosts[i].address, ip, sizeof ip, &port) &&
            strcmp(ip, own) != 0)
            used += (size_t)snprintf(list + used, sizeof list - used, "%s ",
                                     ip);
    bool first = true;
    json_number(f, &first, "ok", 1);
    json_text(f, &first, "peers", list);
    automation_report(f, &first, q->host, report);
}

static bool read_question(const char *line, struct question *q)
{
    char theirs[CLUSTER_KEY + 1];
    memset(q, 0, sizeof *q);
    return json_get_text(line, "key", theirs, sizeof theirs) &&
           cluster_same_key(theirs, key) &&
           json_get_text(line, "op", q->op, sizeof q->op) &&
           json_get_text(line, "host", q->host, sizeof q->host) &&
           store_name_is_valid(q->host) &&
           json_get_text(line, "name", q->name, sizeof q->name) &&
           json_get_text(line, "to", q->to, sizeof q->to) &&
           json_get_text(line, "address", q->address, sizeof q->address) &&
           json_get_number(line, "vm", &q->vm) &&
           json_get_number(line, "migration", &q->migration) &&
           json_get_number(line, "number", &q->number) &&
           json_get_number(line, "avoid", &q->avoid);
}

static void answer(FILE *f, const char *line)
{
    struct question q;
    if (!read_question(line, &q)) {
        refuse(f, "the key is wrong, or this is not a question");
        return;
    }
    const char *op = q.op;
    bool first = true;
    char ip[CLUSTER_ADDRESS];
    unsigned port;
    if (strcmp(op, "ping") == 0) {
        json_number(f, &first, "ok", 1);
    } else if (strcmp(op, "hello") == 0) {
        if (cluster_split(q.address, ip, sizeof ip, &port))
            do_hello(f, &q);
        else
            refuse(f, "this is not an address");
    } else if (strcmp(op, "bye") == 0) {
        do_bye(f, &q);
    } else if (strcmp(op, "list") == 0) {
        do_list(f);
    } else if (strcmp(op, "report") == 0) {
        do_report(f, &q, line);
    } else if (strcmp(op, "events") == 0) {
        automation_events(f, q.number);
    } else if (strcmp(op, "mode") == 0 || strcmp(op, "why") == 0 ||
               strcmp(op, "clear") == 0) {
        const char *error = *op == 'm' ? automation_mode(f, q.name)
                            : *op == 'w' ? automation_why(f, q.name)
                                         : automation_clear(f, q.name);
        if (error)
            refuse(f, error);
    } else if (strcmp(op, "register") == 0) {
        if (store_name_is_valid(q.name))
            do_register(f, &q);
        else
            refuse(f, "this name is not valid");
    } else if (strcmp(op, "transfer") == 0) {
        do_transfer(f, &q);
    } else if (strcmp(op, "cancel") == 0) {
        do_cancel(f, &q);
    } else {
        /* All others are about one VM. */
        struct vm *v = find_vm(q.vm);
        if (!v) {
            refuse(f, "this VM is not known");
        } else if (strcmp(op, "owner") == 0) {
            answer_vm(f, v);
        } else if (strcmp(v->owner, q.host) != 0) {
            char reason[128];
            snprintf(reason, sizeof reason, "the VM belongs to host %s",
                     v->owner);
            refuse(f, reason);
        } else if (strcmp(op, "claim") == 0) {
            /* The owner wants to start it. So nobody else may get it. */
            cancel_moves(v->id);
            answer_vm(f, v);
        } else if (strcmp(op, "delete") == 0) {
            cancel_moves(v->id);
            decide("D %lld", v->id);
            json_number(f, &first, "ok", 1);
        } else if (strcmp(op, "begin") == 0) {
            do_begin(f, &q, v);
        } else {
            refuse(f, "unknown operation");
        }
    }
}

/* ---- The service --------------------------------------------------------- */

static volatile sig_atomic_t stopping;

static void on_signal(int number)
{
    (void)number;
    stopping = 1;
}

struct client {
    int       fd;
    struct secure *secure;
    bool      known;                         /* it has the key */
    long long since_ms;
    size_t    used;
    char      line[MOST_QUESTION];
};

static void close_client(struct client *c)
{
    secure_free(c->secure);
    close(c->fd);
    c->secure = NULL;
    c->fd = -1;
}

static void serve_line(struct client *c)
{
    char *text = NULL;
    size_t size;
    FILE *f = open_memstream(&text, &size);
    if (!f)
        return;
    fputc('{', f);
    answer(f, c->line);
    fputs("}\n", f);
    /* If the answer gets lost, the host asks again. */
    if (fclose(f) == 0) {
        /* The other side waits for it, so this takes no time. If it does not,
         * nobody else should have to wait. */
        fcntl(c->fd, F_SETFL, 0);
        struct timeval limit = { .tv_usec = 200000 };
        setsockopt(c->fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
        if (!secure_write(c->secure, text, size))
            service_say("an answer was lost");
    }
    free(text);
}

static int serve(int listen_fd)
{
    static struct client clients[MOST_CLIENTS];
    started_ms = now_ms();
    for (unsigned i = 0; i < MOST_CLIENTS; i++)
        clients[i].fd = -1;
    long long next_tick = started_ms + 1000;
    while (!stopping) {
        struct pollfd fds[MOST_CLIENTS + 1];
        bool space = false;
        if (now_ms() >= next_tick) {
            next_tick = now_ms() - next_tick > 1000 ? now_ms() + 1000
                                                    : next_tick + 1000;
            for (unsigned i = 0; i < MOST_HOSTS; i++)
                if (hosts[i].name[0])
                    automation_host(hosts[i].name, is_online(&hosts[i]));
            automation_tick();
        }
        for (unsigned i = 0; i < MOST_CLIENTS; i++) {
            struct client *c = &clients[i];
            if (c->fd >= 0 && now_ms() - c->since_ms > 5000) {
                close_client(c);             /* too slow */
            }
            space = space || c->fd < 0;
            fds[i] = (struct pollfd){ .fd = c->fd, .events = POLLIN };
        }
        fds[MOST_CLIENTS] = (struct pollfd){ .fd = space ? listen_fd : -1,
                                             .events = POLLIN };
        long long rest = next_tick - now_ms();
        if (poll(fds, MOST_CLIENTS + 1, rest > 0 ? (int)rest : 0) <= 0)
            continue;
        for (unsigned i = 0; i < MOST_CLIENTS; i++) {
            struct client *c = &clients[i];
            if (c->fd < 0 || !fds[i].revents)
                continue;
            if (!c->known) {
                int result = secure_handshake(c->secure);
                if (result < 0)
                    close_client(c);
                if (result <= 0)
                    continue;
                c->known = true;
            }
            ssize_t n = secure_read(c->secure, c->line + c->used,
                                    sizeof c->line - 1 - c->used);
            if (n == -2)
                continue;
            if (n > 0) {
                c->used += (size_t)n;
                c->line[c->used] = '\0';
                char *end = strchr(c->line, '\n');
                if (!end && c->used < sizeof c->line - 1)
                    continue;
                if (end) {
                    *end = '\0';
                    serve_line(c);
                }
            }
            close_client(c);
        }
        if (fds[MOST_CLIENTS].revents) {
            int fd = accept4(listen_fd, NULL, NULL,
                             SOCK_CLOEXEC | SOCK_NONBLOCK);
            struct secure *secure = fd >= 0 ? secure_new(fd, key, true) : NULL;
            if (fd >= 0 && !secure) {
                close(fd);
                fd = -1;
            }
            for (unsigned i = 0; fd >= 0 && i < MOST_CLIENTS; i++)
                if (clients[i].fd < 0) {
                    clients[i].fd = fd;
                    clients[i].secure = secure;
                    clients[i].known = false;
                    secure = NULL;
                    clients[i].used = 0;
                    clients[i].since_ms = now_ms();
                    fd = -1;
                }
            if (fd >= 0)
                close(fd);
        }
    }
    service_say("stopped");
    return EXIT_OK;
}

static int make_key(const char *path)
{
    FILE *f = fopen(path, "re");
    if (f) {
        bool ok = fscanf(f, "%64s", key) == 1 && strlen(key) == CLUSTER_KEY;
        fclose(f);
        return ok ? 0 : fail(EXIT_FAILED, "the key %s is damaged", path);
    }
    unsigned char random[CLUSTER_KEY / 2];
    if (getrandom(random, sizeof random, 0) != (ssize_t)sizeof random)
        return fail(EXIT_FAILED, "there are no random numbers");
    for (size_t i = 0; i < sizeof random; i++)
        snprintf(key + 2 * i, 3, "%02x", random[i]);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0 || dprintf(fd, "%s\n", key) < 0 || fsync(fd) < 0 ||
        close(fd) < 0)
        return fail(EXIT_FAILED, "cannot write %s: %s", path,
                    strerror(errno));
    return 0;
}

int service_listen(const char *address, char *actual, size_t size)
{
    char ip[CLUSTER_ADDRESS];
    unsigned port;
    struct sockaddr_in at = { .sin_family = AF_INET };
    socklen_t length = sizeof at;
    int one = 1;
    if (!cluster_split(address, ip, sizeof ip, &port)) {
        fail(EXIT_USAGE, "'%s' is not an address such as 127.0.0.1:7700",
             address);
        return -1;
    }
    inet_pton(AF_INET, ip, &at.sin_addr);
    at.sin_port = htons((uint16_t)port);
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) < 0 ||
        bind(fd, (struct sockaddr *)&at, sizeof at) < 0 ||
        listen(fd, 64) < 0 ||
        getsockname(fd, (struct sockaddr *)&at, &length) < 0) {
        fail(EXIT_FAILED, "cannot use the address %s: %s", address,
             strerror(errno));
        if (fd >= 0)
            close(fd);
        return -1;
    }
    snprintf(actual, size, "%.20s:%u", ip, ntohs(at.sin_port));
    return fd;
}

int controller_folder(char path[PATH_MAX])
{
    const char *own = getenv("VMM_CONTROLLER_HOME"), *user = getenv("HOME");
    if (own && *own == '/')
        snprintf(path, PATH_MAX, "%.3900s", own);
    else
        snprintf(path, PATH_MAX, "%.3900s/.local/share/vmm-controller",
                 user ? user : "");
    if (store_make_folders(path) < 0)
        return fail(EXIT_FAILED, "cannot create %s: %s", path,
                    strerror(errno));
    return 0;
}

int command_controller(int argc, char **argv)
{
    char folder[PATH_MAX], lock[PATH_MAX], file[PATH_MAX], actual[64];
    const char *address = DEFAULT_ADDRESS, *what = argc > 1 ? argv[1] : "";
    bool background = strcmp(what, "start") == 0;
    bool foreground = strcmp(what, "run") == 0;
    if (argc == 4 && (background || foreground) &&
        strcmp(argv[2], "--listen") == 0)
        address = argv[3];
    else if (argc != 2)
        return EXIT_USAGE;
    int result = controller_folder(folder);
    if (result)
        return result;
    snprintf(lock, sizeof lock, "%.4000s/lock", folder);

    if (strcmp(what, "status") == 0) {
        int pid = daemon_pid(lock);
        if (pid)
            printf("The controller runs as process %d\n", pid);
        else
            puts("The controller is not running");
        return pid ? EXIT_OK : EXIT_FAILED;
    }
    if (strcmp(what, "stop") == 0) {
        result = daemon_stop(lock);
        if (result == 0)
            puts("The controller is stopped. VMs go on, but cannot move");
        return result;
    }
    if (!background && !foreground)
        return EXIT_USAGE;
    if (daemon_pid(lock))
        return fail(EXIT_REFUSED, "the controller is already running");

    if (background) {
        printf("The controller listens at %s\n", address);
        snprintf(file, sizeof file, "%.4000s/log", folder);
        if ((result = daemon_start(file)))
            return result;
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);
    if ((result = daemon_lock(lock)))
        return result;
    snprintf(file, sizeof file, "%.4000s/key", folder);
    if ((result = make_key(file)))
        return result;
    if ((result = automation_open(folder, decide)))
        return result;
    snprintf(file, sizeof file, "%.4000s/journal", folder);
    if ((result = open_journal(file)))
        return result;
    int fd = service_listen(address, actual, sizeof actual);
    if (fd < 0)
        return EXIT_FAILED;
    daemon_ready();
    service_say("listening at %s", actual);
    return serve(fd);
}
