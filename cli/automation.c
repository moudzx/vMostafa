/*
 * Verdicts and automatic moves, inside the controller. The rules and the
 * policy are in detect/. This file gives them the reports of the hosts, keeps
 * what must survive a restart, and writes down everything that happens.
 *
 * Lines in the controller's journal:
 *
 *   P MODE            off, advise or auto
 *   K HOST            it is marked as sick
 *   k HOST            somebody says that it is healthy again
 *   W VM TIME         the VM was moved automatically (ms since 1970)
 */
#define _GNU_SOURCE
#include "cli.h"
#include "cluster.h"
#include "counters.h"
#include "detect.h"
#include "json.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MOST_EVENTS 1000                     /* in memory. The file has all */
#define PER_ANSWER  40

static struct detect_host hosts[DETECT_HOSTS];
static struct policy      policy;
static struct limits      limits;
static void             (*journal)(const char *format, ...);
static struct { long long vm, when; } stays[MOST_VMS * 2];

static struct event {
    long long number, time_ms;
    char type[16], host[CLUSTER_NAME + 1], vm[CLUSTER_NAME + 1], text[900];
} events[MOST_EVENTS];
static long long last_event;
static int       event_fd = -1;
static FILE     *record;                     /* all reports, to learn from */

static long long clock_ms(clockid_t clock)
{
    struct timespec t;
    clock_gettime(clock, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static long long now_ms(void)
{
    return clock_ms(CLOCK_MONOTONIC);
}

/* ---- Events -------------------------------------------------------------- */

static void write_event(FILE *f, bool *first, const struct event *e)
{
    json_number(f, first, "n", e->number);
    json_number(f, first, "time_ms", e->time_ms);
    json_text(f, first, "type", e->type);
    json_text(f, first, "host", e->host);
    json_text(f, first, "vm", e->vm);
    json_text(f, first, "text", e->text);
}

static void add_event(const char *type, const char *host, const char *vm,
                      const char *text)
{
    struct event *e = &events[++last_event % MOST_EVENTS];
    memset(e, 0, sizeof *e);
    e->number = last_event;
    e->time_ms = clock_ms(CLOCK_REALTIME);
    snprintf(e->type, sizeof e->type, "%s", type);
    snprintf(e->host, sizeof e->host, "%s", host);
    snprintf(e->vm, sizeof e->vm, "%s", vm);
    snprintf(e->text, sizeof e->text, "%s", text);
    char *line = NULL;
    size_t size;
    bool first = true;
    FILE *f = open_memstream(&line, &size);
    if (f) {
        fputc('{', f);
        write_event(f, &first, e);
        fputs("}\n", f);
        /* Nothing depends on this file. So if the disk is full, go on. */
        if (fclose(f) != 0 || write(event_fd, line, size) != (ssize_t)size ||
            fdatasync(event_fd) < 0)
            service_say("cannot write the list of events: %s",
                        strerror(errno));
        free(line);
    }
    service_say("%s %s %s: %s", e->type, e->host, e->vm, e->text);
}

void automation_event(const char *type, const char *host, const char *vm,
                      const char *format, ...)
{
    char text[900];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    add_event(type, host, vm, text);
}

static void read_events(const char *path)
{
    static char line[4096];
    FILE *f = fopen(path, "re");
    while (f && fgets(line, sizeof line, f)) {
        struct event e;
        memset(&e, 0, sizeof e);
        /* After a crash, the last line may be incomplete. */
        if (!json_get_number(line, "n", &e.number) || e.number <= last_event ||
            !json_get_number(line, "time_ms", &e.time_ms) ||
            !json_get_text(line, "type", e.type, sizeof e.type) ||
            !json_get_text(line, "host", e.host, sizeof e.host) ||
            !json_get_text(line, "vm", e.vm, sizeof e.vm) ||
            !json_get_text(line, "text", e.text, sizeof e.text))
            continue;
        last_event = e.number;
        events[last_event % MOST_EVENTS] = e;
    }
    if (f)
        fclose(f);
}

void automation_events(FILE *f, long long after)
{
    bool first = true;
    unsigned count = 0;
    if (after < 0)                           /* the last ones */
        after = last_event + after;
    if (after < last_event - MOST_EVENTS)
        after = last_event - MOST_EVENTS;
    json_number(f, &first, "ok", 1);
    json_number(f, &first, "last", last_event);
    for (long long n = after < 0 ? 1 : after + 1;
         n <= last_event && count < PER_ANSWER; n++) {
        const struct event *e = &events[n % MOST_EVENTS];
        char name[32], *line = NULL;
        size_t size;
        bool one = true;
        if (e->number != n)
            continue;
        FILE *g = open_memstream(&line, &size);
        if (!g)
            return;
        fputc('{', g);
        write_event(g, &one, e);
        fputc('}', g);
        if (fclose(g) == 0) {
            snprintf(name, sizeof name, "event%u", ++count);
            json_text(f, &first, name, line);
        }
        free(line);
    }
}

/* ---- What must survive a restart ----------------------------------------- */

static void on_event(void *context, const char *type, const char *host,
                     const char *vm, const char *text)
{
    (void)context;
    add_event(type, host, vm, text);
}
static void on_marked(void *context, const char *host, bool sick)
{
    (void)context;
    journal("%c %s", sick ? 'K' : 'k', host);
}
static void on_moved(void *context, long long vm, long long when)
{
    (void)context;
    journal("W %lld %lld", vm,
            clock_ms(CLOCK_REALTIME) - (now_ms() - when));
}

bool automation_apply(const char *line)
{
    char word[CLUSTER_NAME + 1], kind;
    long long vm, when;
    int end = 0;
    if (sscanf(line, "P %32s%n", word, &end) == 1 && !line[end]) {
        for (unsigned i = 0; i < MODES; i++)
            if (strcmp(mode_names[i], word) == 0) {
                policy_set_mode(&policy, (enum mode)i);
                return true;
            }
        return false;
    }
    if (sscanf(line, "%c %32s%n", &kind, word, &end) == 2 && !line[end] &&
        (kind == 'K' || kind == 'k')) {
        policy_mark(&policy, word, kind == 'K');
        return true;
    }
    if (sscanf(line, "W %lld %lld%n", &vm, &when, &end) == 2 && !line[end]) {
        unsigned oldest = 0;
        for (unsigned i = 0; i < MOST_VMS * 2; i++) {
            if (stays[i].vm == vm) {
                oldest = i;
                break;
            }
            if (stays[i].when < stays[oldest].when)
                oldest = i;
        }
        stays[oldest].vm = vm;
        stays[oldest].when = when;
        long long age = clock_ms(CLOCK_REALTIME) - when;
        policy_remember_move(&policy, vm, now_ms() - (age > 0 ? age : 0));
        return true;
    }
    return false;
}

bool automation_rewrite(bool (*write_one)(int fd, const char *line), int fd)
{
    char line[128];
    snprintf(line, sizeof line, "P %s", mode_names[policy.mode]);
    bool ok = write_one(fd, line);
    for (unsigned i = 0; ok && i < DETECT_HOSTS; i++) {
        snprintf(line, sizeof line, "K %s", policy.mark[i].host);
        ok = !policy.mark[i].host[0] || write_one(fd, line);
    }
    for (unsigned i = 0; ok && i < MOST_VMS * 2; i++) {
        snprintf(line, sizeof line, "W %lld %lld", stays[i].vm, stays[i].when);
        ok = !stays[i].vm || write_one(fd, line);
    }
    return ok;
}

/* The limits can be changed in a file, such as {"stay_s": 60} */
static int read_limits(const char *path)
{
    char text[4096];
    limits = normal_limits;
    FILE *f = fopen(path, "re");
    if (!f)
        return 0;
    size_t n = fread(text, 1, sizeof text - 1, f);
    fclose(f);
    text[n] = '\0';
    if (!json_is_valid(text))
        return fail(EXIT_FAILED, "%s is not correct", path);
    for (unsigned i = 0; limits_name(i); i++) {
        long long value;
        if (json_get_number(text, limits_name(i), &value) &&
            !limits_set(&limits, limits_name(i), value))
            return fail(EXIT_FAILED, "%s: the value of %s is not possible",
                        path, limits_name(i));
    }
    return 0;
}

/* A model of one's own is in the folder of the controller. Without any, or if
 * the file is damaged, the rules go on alone. */
static void read_model(const char *folder)
{
    char path[PATH_MAX];
    if (!limits.use_model) {
        service_say("no model, because use_model is 0");
        return;
    }
    snprintf(path, sizeof path, "%.4000s/forest.model", folder);
    if (access(path, F_OK) < 0 && !find_supplied("forest.model", path)) {
        service_say("there is no model, so nobody estimates how slow VMs are");
        return;
    }
    limits.model = model_read(path);
    if (limits.model)
        service_say("using the model %s", path);
    else
        add_event("model", "", "", "the model is damaged or made for another "
                  "version of vmostafa. The rules go on without it");
}

int automation_open(const char *folder, void (*decide)(const char *, ...))
{
    char path[PATH_MAX];
    journal = decide;
    policy.event = on_event;
    policy.marked = on_marked;
    policy.moved = on_moved;
    policy_set_mode(&policy, MODE_ADVISE);
    /* A host may still remember the orders of an earlier controller. */
    policy.last_order = clock_ms(CLOCK_REALTIME) * 100;
    snprintf(path, sizeof path, "%.4000s/limits.json", folder);
    int result = read_limits(path);
    if (result)
        return result;
    snprintf(path, sizeof path, "%.4000s/events.log", folder);
    read_events(path);
    event_fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (event_fd < 0)
        return fail(EXIT_FAILED, "cannot open %s: %s", path, strerror(errno));
    snprintf(path, sizeof path, "%.4000s/reports.log", folder);
    if (limits.record && !(record = fopen(path, "ae")))
        return fail(EXIT_FAILED, "cannot open %s: %s", path, strerror(errno));
    /* If the last line is incomplete, start a new one. */
    if (lseek(event_fd, 0, SEEK_END) > 0 && write(event_fd, "\n", 1) != 1)
        return fail(EXIT_FAILED, "cannot write %s", path);
    read_model(folder);
    return 0;
}

/* ---- Hosts --------------------------------------------------------------- */

static struct detect_host *find_host(const char *name, bool create)
{
    struct detect_host *place = NULL;
    for (unsigned i = 0; i < DETECT_HOSTS; i++) {
        if (hosts[i].name[0] && strcmp(hosts[i].name, name) == 0)
            return &hosts[i];
        if (!hosts[i].name[0] || (!place && !hosts[i].online))
            place = place && !place->name[0] ? place : &hosts[i];
    }
    if (!create || !place)
        return NULL;
    memset(place, 0, sizeof *place);
    memset(&policy.told[place - hosts], 0, sizeof policy.told[0]);
    snprintf(place->name, sizeof place->name, "%s", name);
    return place;
}

void automation_host(const char *name, bool online)
{
    struct detect_host *h = find_host(name, online);
    if (h)
        h->online = online;
}

void automation_tick(void)
{
    rules_step(hosts, DETECT_HOSTS, &limits, now_ms());
    policy_step(&policy, hosts, DETECT_HOSTS, &limits, now_ms());
}

void automation_report(FILE *f, bool *first, const char *name,
                       const char *report)
{
    static struct host_measure m;
    struct detect_host *h = find_host(name, true);
    if (!h || !measure_parse(report, &m)) {
        service_say("%s sends measurements that make no sense", name);
        return;
    }
    if (record) {                            /* the same text, with a head */
        fprintf(record, "R %lld %s\n%s", clock_ms(CLOCK_REALTIME), name,
                report);
        fflush(record);
    }
    h->now = m;
    h->online = true;
    h->measured_ms = now_ms();
    const struct order *o = policy_order(&policy, h);
    if (!o)
        return;
    json_number(f, first, "order", o->id);
    json_text(f, first, "name", o->name);
    json_text(f, first, "to", o->what == MOVE_VM ? o->to : "");
    json_number(f, first, "percent", o->percent);
}

bool automation_refuses(const char *host)
{
    return policy_is_marked(&policy, host);
}

const char *automation_health(const char *name)
{
    const struct detect_host *h = find_host(name, false);
    if (!h)
        return "-";
    if (policy_is_marked(&policy, name) && h->verdict.kind != SICK)
        return "was sick";
    return verdict_names[h->verdict.kind];
}

/* ---- Answers for a person ------------------------------------------------ */

const char *automation_mode(FILE *f, const char *mode)
{
    bool first = true;
    if (mode[0]) {
        bool found = false;
        for (unsigned i = 0; i < MODES; i++)
            found = found || strcmp(mode_names[i], mode) == 0;
        if (!found)
            return "the mode is off, advise or auto";
        journal("P %s", mode);
        add_event("mode", "", "", mode);
    }
    json_number(f, &first, "ok", 1);
    json_text(f, &first, "mode", mode_names[policy.mode]);
    json_number(f, &first, "halted", policy.halted);
    json_number(f, &first, "model", limits.model ? limits.use_model : 0);
    return NULL;
}

const char *automation_clear(FILE *f, const char *host)
{
    bool first = true;
    if (!policy_is_marked(&policy, host))
        return "this host is not marked as sick";
    journal("k %s", host);
    struct detect_host *h = find_host(host, false);
    if (h)
        rules_forget(h, now_ms());
    add_event("cleared", host, "", "it may get VMs again");
    json_number(f, &first, "ok", 1);
    return NULL;
}

struct lines { FILE *f; bool first; unsigned count; };

__attribute__((format(printf, 2, 3)))
static void line(struct lines *l, const char *format, ...)
{
    char text[400], name[32];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    snprintf(name, sizeof name, "line%u", ++l->count);
    json_text(l->f, &l->first, name, text);
}

static const char *ms(char *text, size_t size, int us)
{
    if (us < 0)
        return "unknown";
    snprintf(text, size, us < 10000 ? "%.2f ms" : "%.0f ms", us / 1000.0);
    return text;
}

const char *automation_why(FILE *f, const char *name)
{
    struct lines l = { f, true, 0 };
    char when[32], a[32], b[32], c[32];
    const struct detect_host *h = find_host(name, false);
    if (!h)
        return "there is no host with this name";
    const struct host_measure *m = &h->now;
    time_t since = (time_t)((clock_ms(CLOCK_REALTIME) -
                             (now_ms() - h->since_ms)) / 1000);
    struct tm t;
    strftime(when, sizeof when, "%F %T", localtime_r(&since, &t));
    json_number(f, &l.first, "ok", 1);
    line(&l, "%s: %s, since %s", h->name, verdict_names[h->verdict.kind], when);
    for (unsigned i = 0; i < h->verdict.lines; i++)
        line(&l, "  - %s", h->verdict.evidence[i]);
    if (policy_is_marked(&policy, name))
        line(&l, "It is marked as sick, so it gets no VMs. If it is healthy "
                 "again: vmostafa clear %s", name);
    if (h->verdict.kind == NO_DATA || m->cpus == 0)
        return NULL;
    char *raw = NULL;
    size_t size;
    FILE *g = open_memstream(&raw, &size);
    if (g) {
        measure_print(g, m);
        if (fclose(g) == 0)
            json_text(f, &l.first, "raw", raw);
        free(raw);
    }
    line(&l, "%s", "");
    line(&l, "Disk        a small read takes %s, the slowest %s",
         ms(a, sizeof a, m->disk_us), ms(b, sizeof b, m->disk_worst_us));
    line(&l, "Network     an answer takes %s, %d.%d%% get lost",
         ms(c, sizeof c, m->net_us), m->lost_pm / 10, m->lost_pm % 10);
    line(&l, "Processors  %d, %d%% in use, somebody waits for one in %d%% of "
             "the time", m->cpus, m->used_pm / 10, m->cpu_pressure_pm / 10);
    line(&l, "Memory      %d of %d MB free, somebody waits for it in %d%% of "
             "the time", m->free_mb, m->memory_mb, m->memory_pressure_pm / 10);
    if (m->vm_count == 0)
        return NULL;
    line(&l, "%s", "");
    line(&l, "%-16s %6s %6s %9s %10s %9s %8s  %s", "VM", "CPU", "WAITS",
         "DISK/S", "REQUEST", "PACKETS/S", "SLOWDOWN", "STATE");
    for (unsigned i = 0; i < m->vm_count; i++) {
        const struct vm_measure *v = &m->vm[i];
        char slowdown[32] = "-";             /* what the model estimates */
        if (h->vm[i].id == v->id && h->vm[i].slowdown > 0)
            snprintf(slowdown, sizeof slowdown, "%.1fx", h->vm[i].slowdown);
        line(&l, "%-16s %5d%% %5d%% %9d %10s %9d %8s  %s", v->name, v->run_pm / 10,
             v->wait_pm / 10, v->requests,
             v->requests ? ms(a, sizeof a, v->disk_us) : "-", v->packets,
             slowdown,
             v->busy & COUNTERS_MOVING ? "moving"
             : v->busy & COUNTERS_PAUSED ? "paused"
             : rules_vm_is_slow(h, v->id) ? "slow" : "fine");
    }
    return NULL;
}
