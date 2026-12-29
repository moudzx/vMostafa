/*
 * From verdicts to moves. It is careful on purpose: a wrong move costs more
 * than a late one.
 *
 *   - Few VMs move at the same time.
 *   - A VM that was moved automatically stays where it is for ten minutes.
 *   - The new host must be healthy, and have room.
 *   - A host that was sick once gets no VMs until a person has looked at it.
 *   - If two moves in a row did not help, the verdict is probably wrong. Then
 *     it stops, and asks a person.
 */
#include "detect.h"

#include <stdarg.h>
#include <string.h>

#define CPU_ROOM     800                     /* per mille after a move */
#define UNSEEN_MS    15000                   /* an order that nobody reports */
#define TELL_AGAIN   300000
#define NOISY_WAIT   20000                   /* a short peak is normal */
#define LIMIT_WAIT   30000                   /* did the limit help? */

const char *const mode_names[MODES] = { "off", "advise", "auto" };

__attribute__((format(printf, 5, 6)))
static void tell(struct policy *p, const char *type, const char *host,
                 const char *vm, const char *format, ...)
{
    char text[900];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    if (p->event)
        p->event(p->context, type, host, vm, text);
}

/* ---- What it remembers --------------------------------------------------- */

static struct mark *find_mark(struct policy *p, const char *host)
{
    for (unsigned i = 0; i < DETECT_HOSTS; i++)
        if (p->mark[i].host[0] && strcmp(p->mark[i].host, host) == 0)
            return &p->mark[i];
    return NULL;
}

bool policy_is_marked(const struct policy *p, const char *host)
{
    return find_mark((struct policy *)p, host) != NULL;
}

void policy_mark(struct policy *p, const char *host, bool sick)
{
    struct mark *m = find_mark(p, host);
    if (m && !sick)
        memset(m, 0, sizeof *m);
    for (unsigned i = 0; !m && sick && i < DETECT_HOSTS; i++)
        if (!p->mark[i].host[0]) {
            m = &p->mark[i];
            snprintf(m->host, sizeof m->host, "%s", host);
        }
}

void policy_set_mode(struct policy *p, enum mode mode)
{
    p->mode = mode;
    p->halted = false;
    p->useless = 0;
    for (unsigned i = 0; i < DETECT_HOSTS; i++)
        p->mark[i].leave = false;
    /* So that a problem that is there already is looked at again. */
    memset(p->told, 0, sizeof p->told);
}

static struct vm_past *find_past(struct policy *p, long long vm, bool create)
{
    struct vm_past *oldest = NULL;
    for (unsigned i = 0; i < DETECT_VMS * 2; i++) {
        struct vm_past *v = &p->past[i];
        if (v->vm == vm)
            return v;
        long long age = v->moved_ms > v->failed_ms ? v->moved_ms : v->failed_ms;
        if (!oldest || !v->vm ||
            (oldest->vm && age < (oldest->moved_ms > oldest->failed_ms
                                      ? oldest->moved_ms : oldest->failed_ms)))
            oldest = v;
    }
    if (!create)
        return NULL;
    memset(oldest, 0, sizeof *oldest);
    oldest->vm = vm;
    return oldest;
}

void policy_remember_move(struct policy *p, long long vm, long long when)
{
    find_past(p, vm, true)->moved_ms = when;
}

static bool may_move(struct policy *p, const struct limits *l, long long vm,
                     long long now)
{
    const struct vm_past *v = find_past(p, vm, false);
    if (!v)
        return true;
    if (v->moved_ms && now - v->moved_ms < l->stay_s * 1000ll)
        return false;
    /* After each failure, wait twice as long. */
    unsigned doubled = v->failures > 6 ? 6 : v->failures > 0 ? v->failures - 1
                                                             : 0;
    return !v->failures ||
           now - v->failed_ms >= l->retry_s * 1000ll << doubled;
}

/* ---- Orders -------------------------------------------------------------- */

static struct order *find_order(struct policy *p, long long vm)
{
    for (unsigned i = 0; i < DETECT_HOSTS; i++)
        if (p->order[i].id && p->order[i].vm == vm)
            return &p->order[i];
    return NULL;
}

const struct order *policy_order(const struct policy *p,
                                 const struct detect_host *h)
{
    /* Until the host reports it, it may not have heard of it. */
    for (unsigned i = 0; i < DETECT_HOSTS; i++)
        if (p->order[i].id && !p->order[i].seen &&
            strcmp(p->order[i].from, h->name) == 0)
            return &p->order[i];
    return NULL;
}

static struct order *new_order(struct policy *p, const struct detect_host *h,
                               const struct vm_measure *vm, long long now)
{
    for (unsigned i = 0; i < DETECT_HOSTS; i++) {
        struct order *o = &p->order[i];
        if (o->id)
            continue;
        memset(o, 0, sizeof *o);
        o->id = ++p->last_order;
        o->vm = vm->id;
        o->memory_mb = vm->memory_mb;
        o->run_pm = vm->run_pm;
        o->since_ms = now;
        snprintf(o->name, sizeof o->name, "%s", vm->name);
        snprintf(o->from, sizeof o->from, "%s", h->name);
        return o;
    }
    return NULL;
}

static void finish_order(struct policy *p, struct order *o, int state,
                         const char *text, const struct limits *l,
                         long long now)
{
    struct vm_past *v = find_past(p, o->vm, true);
    if (o->what == LIMIT_VM) {
        if (state == ORDER_DONE)
            tell(p, "limit", o->from, o->name, "it may use %d%% of a processor "
                 "now. To change that, on %s: vmostafa limit %s 100", o->percent,
                 o->from, o->name);
        else
            tell(p, "failed", o->from, o->name, "it could not be limited: %s",
                 text);
    } else if (state == ORDER_DONE) {
        v->moved_ms = now;
        v->failures = 0;
        v->check_ms = now + l->settle_s * 1000ll;
        v->why = o->why;
        snprintf(v->to, sizeof v->to, "%s", o->to);
        if (p->moved)
            p->moved(p->context, o->vm, now);
    } else {
        v->failed_ms = now;
        v->failures++;
        tell(p, "failed", o->from, o->name, "it did not move to %s: %s", o->to,
             text);
    }
    memset(o, 0, sizeof *o);
}

/* What do the hosts say about the orders they got? */
static void follow_orders(struct policy *p, const struct detect_host *hosts,
                          unsigned count, const struct limits *l,
                          long long now)
{
    for (unsigned i = 0; i < DETECT_HOSTS; i++) {
        struct order *o = &p->order[i];
        const struct detect_host *h = NULL;
        const struct order_report *report = NULL;
        if (!o->id)
            continue;
        for (unsigned j = 0; j < count; j++)
            if (strcmp(hosts[j].name, o->from) == 0)
                h = &hosts[j];
        for (unsigned j = 0; h && j < DETECT_ORDERS; j++)
            if (h->now.order[j].id == o->id)
                report = &h->now.order[j];
        if (report) {
            o->seen = true;
            o->since_ms = now;
            if (report->state != ORDER_RUNNING)
                finish_order(p, o, report->state, report->text, l, now);
        } else if (now - o->since_ms > UNSEEN_MS) {
            /* The host is gone, or was started again. If the VM has moved,
             * the controller knows it anyway. */
            finish_order(p, o, ORDER_FAILED, "the host does not say what "
                         "happened", l, now);
        }
    }
}

/* ---- Did it help? -------------------------------------------------------- */

static void check_moves(struct policy *p, const struct detect_host *hosts,
                        unsigned count, long long now)
{
    for (unsigned i = 0; i < DETECT_VMS * 2; i++) {
        struct vm_past *v = &p->past[i];
        if (!v->vm || !v->check_ms || now < v->check_ms)
            continue;
        v->check_ms = 0;
        for (unsigned j = 0; j < count; j++) {
            const struct detect_host *h = &hosts[j];
            const struct vm_measure *vm = NULL;
            for (unsigned k = 0; k < h->now.vm_count; k++)
                if (h->now.vm[k].id == v->vm)
                    vm = &h->now.vm[k];
            if (!vm || strcmp(h->name, v->to) != 0)
                continue;
            if (!rules_vm_lacks(h, v->vm, v->why)) {
                p->useless = 0;
                continue;
            }
            p->useless++;
            tell(p, "useless", h->name, vm->name, "it is still slow after its "
                 "move");
            if (p->useless >= 2 && !p->halted) {
                p->halted = true;
                tell(p, "stopped", "", "", "two moves in a row did not help, "
                     "so the verdict may be wrong. Nothing moves "
                     "automatically any more. To continue: vmostafa mode auto");
            }
        }
    }
}

/* ---- Where to? ----------------------------------------------------------- */

static const struct detect_host *choose_host(struct policy *p,
                                             const struct detect_host *hosts,
                                             unsigned count,
                                             const struct detect_host *from,
                                             const struct vm_measure *vm,
                                             const struct limits *l)
{
    const struct detect_host *best = NULL;
    long long best_free = -1;
    for (unsigned i = 0; i < count; i++) {
        const struct detect_host *h = &hosts[i];
        if (!h->name[0] || h == from || !h->online ||
            (h->verdict.kind != HEALTHY && h->verdict.kind != VM_PROBLEM) ||
            find_mark(p, h->name))
            continue;
        long long free = h->now.free_mb - vm->memory_mb;
        long long used = (long long)h->now.used_pm * h->now.cpus + vm->run_pm;
        for (unsigned j = 0; j < DETECT_HOSTS; j++) {
            const struct order *o = &p->order[j];
            if (!o->id || o->what != MOVE_VM || strcmp(o->to, h->name) != 0)
                continue;
            free -= o->memory_mb;            /* on its way */
            used += o->run_pm;
        }
        if (free * 1000 < (long long)h->now.memory_mb * l->free_pm ||
            used > (long long)CPU_ROOM * h->now.cpus)
            continue;
        long long share = free * 1000 / h->now.memory_mb;
        if (share > best_free) {
            best_free = share;
            best = h;
        }
    }
    return best;
}

/* How much does this VM suffer? Only good enough to choose an order. */
static long long suffering(const struct detect_host *h,
                           const struct vm_measure *v)
{
    long long disk = (long long)v->requests * v->disk_us / 1000;
    return (rules_vm_is_slow(h, v->id) ? 1000000 : 0) + v->wait_pm +
           (disk > 100000 ? 100000 : disk) + v->faults;
}

static const struct vm_measure *next_vm(struct policy *p,
                                        const struct detect_host *h,
                                        const struct limits *l, long long now)
{
    const struct vm_measure *best = NULL;
    bool network = h->verdict.kind == SICK &&
                   (h->verdict.resource == NETWORK ||
                    h->verdict.resource == LOSS);
    for (unsigned i = 0; i < h->now.vm_count; i++) {
        const struct vm_measure *v = &h->now.vm[i];
        if (v->busy || v->id == 0 || find_order(p, v->id) ||
            !may_move(p, l, v->id, now))
            continue;
        /* Over a bad network, the small ones have the best chance. */
        if (!best || (network ? v->memory_mb < best->memory_mb
                              : suffering(h, v) > suffering(h, best)))
            best = v;
    }
    return best;
}

/* ---- Moving -------------------------------------------------------------- */

static unsigned moving(const struct policy *p, const struct detect_host *hosts,
                       unsigned count, const char *host)
{
    unsigned n = 0;
    for (unsigned i = 0; i < DETECT_HOSTS; i++)
        n += p->order[i].id && p->order[i].what == MOVE_VM &&
             (!host || strcmp(p->order[i].from, host) == 0);
    /* Others move VMs too. */
    for (unsigned i = 0; i < count; i++)
        for (unsigned j = 0; hosts[i].online && j < hosts[i].now.vm_count; j++)
            if (hosts[i].now.vm[j].busy & 2 &&
                !find_order((struct policy *)p, hosts[i].now.vm[j].id) &&
                (!host || strcmp(hosts[i].name, host) == 0))
                n++;
    return n;
}

static bool start_move(struct policy *p, const struct detect_host *hosts,
                       unsigned count, const struct detect_host *h,
                       const struct vm_measure *vm, const char *why,
                       const struct limits *l, long long now)
{
    /* Moving is work, too. A host that has too little of everything does one
     * after the other. */
    bool weak = h->verdict.resource == CPU || h->verdict.resource == MEMORY;
    if (moving(p, hosts, count, h->name) >=
            (weak ? 1u : (unsigned)l->host_moves) ||
        moving(p, hosts, count, NULL) >= (unsigned)l->cluster_moves)
        return false;
    const struct detect_host *to = choose_host(p, hosts, count, h, vm, l);
    struct mark *m = find_mark(p, h->name);
    if (!to) {
        if (m && (m->told_ms == 0 || now - m->told_ms > TELL_AGAIN)) {
            m->told_ms = now;
            tell(p, "alert", h->name, vm->name, "it should move, but no "
                 "healthy host has enough room");
        }
        return false;
    }
    struct order *o = new_order(p, h, vm, now);
    if (!o)
        return false;
    o->what = MOVE_VM;
    struct mark *cause = find_mark(p, h->name);
    o->why = cause && cause->leave ? cause->why : h->verdict.resource;
    snprintf(o->to, sizeof o->to, "%s", to->name);
    tell(p, "move", h->name, vm->name, "to %s, because %s", to->name, why);
    return true;
}

static void leave_host(struct policy *p, const struct detect_host *hosts,
                       unsigned count, const struct detect_host *h,
                       const struct limits *l, long long now)
{
    const struct vm_measure *vm;
    while ((vm = next_vm(p, h, l, now)) &&
           start_move(p, hosts, count, h, vm, "its host is sick", l, now))
        ;
}

/* First make it smaller. Move it only if that was not enough. */
static void calm_down(struct policy *p, const struct detect_host *hosts,
                      unsigned count, const struct detect_host *h,
                      const struct limits *l, long long now)
{
    const struct vm_measure *vm = NULL;
    for (unsigned i = 0; i < h->now.vm_count; i++)
        if (h->now.vm[i].id == h->verdict.vm_id)
            vm = &h->now.vm[i];
    if (!vm || vm->busy || find_order(p, vm->id))
        return;
    struct vm_past *past = find_past(p, vm->id, true);
    if (!past->limited) {
        struct order *o = new_order(p, h, vm, now);
        if (!o)
            return;
        o->what = LIMIT_VM;
        o->percent = vm->run_pm / 20 < 10 ? 10 : vm->run_pm / 20;
        o->percent = o->percent > 100 ? 100 : o->percent;
        past->limited = true;
        past->limited_ms = now;
    } else if (now - past->limited_ms > LIMIT_WAIT &&
               may_move(p, l, vm->id, now)) {
        start_move(p, hosts, count, h, vm, "a limit was not enough", l, now);
    }
}

/* ---- Telling ------------------------------------------------------------- */

static void join(const struct verdict *v, char *text, size_t size)
{
    size_t n = 0;
    text[0] = '\0';
    for (unsigned i = 0; i < v->lines && n < size; i++)
        n += (size_t)snprintf(text + n, size - n, "%s%s", i ? "; " : "",
                              v->evidence[i]);
}

static void advise(struct policy *p, const struct detect_host *hosts,
                   unsigned count, const struct detect_host *h,
                   const struct limits *l)
{
    if (h->verdict.kind == NOISY) {
        tell(p, "advice", h->name, h->verdict.vm, "limit it. On %s: vmostafa "
             "limit %s 50", h->name, h->verdict.vm);
        return;
    }
    for (unsigned i = 0; i < h->now.vm_count; i++) {
        const struct vm_measure *vm = &h->now.vm[i];
        const struct detect_host *to = vm->id ? choose_host(p, hosts, count, h,
                                                            vm, l) : NULL;
        if (to)
            tell(p, "advice", h->name, vm->name, "move it. On %s: vmostafa "
                 "migrate %s --to %s", h->name, vm->name, to->name);
        else if (vm->id)
            tell(p, "alert", h->name, vm->name, "it should move, but no "
                 "healthy host has enough room");
    }
}

/* Write down each new verdict once. Returns true if it is new. */
static bool tell_verdict(struct policy *p, unsigned index,
                         const struct detect_host *h)
{
    enum verdict_kind kind = h->verdict.kind;
    char text[850];
    if (kind == p->told[index].kind &&
        strcmp(h->verdict.vm, p->told[index].vm) == 0)
        return false;
    bool first = p->told[index].kind == NO_DATA;
    p->told[index].kind = kind;
    snprintf(p->told[index].vm, sizeof p->told[index].vm, "%s", h->verdict.vm);
    if (first && kind == HEALTHY)
        return true;                         /* as it should be */
    join(&h->verdict, text, sizeof text);
    tell(p, kind == NO_DATA || kind == HEALTHY || kind == UNSURE
                ? "verdict" : "alert", h->name, h->verdict.vm, "%s%s%s",
         kind == NO_DATA ? h->online ? "it does not send measurements"
                                     : "it is offline"
                         : verdict_names[kind],
         text[0] ? ": " : "", text);
    return true;
}

void policy_step(struct policy *p, struct detect_host *hosts, unsigned count,
                 const struct limits *l, long long now)
{
    count = count > DETECT_HOSTS ? DETECT_HOSTS : count;
    follow_orders(p, hosts, count, l, now);
    check_moves(p, hosts, count, now);
    if (p->mode == MODE_OFF)
        return;
    /* First mark all sick hosts, so that no VM moves from one to another. */
    bool is_new[DETECT_HOSTS] = { false };
    for (unsigned i = 0; i < count; i++) {
        struct detect_host *h = &hosts[i];
        if (!h->name[0])
            continue;
        is_new[i] = tell_verdict(p, i, h);
        if (h->verdict.kind != SICK)
            continue;
        if (!find_mark(p, h->name)) {
            policy_mark(p, h->name, true);
            if (p->marked)
                p->marked(p->context, h->name, true);
            tell(p, "marked", h->name, "", "it gets no more VMs. If it is "
                 "healthy again: vmostafa clear %s", h->name);
        }
        struct mark *m = find_mark(p, h->name);
        if (m && p->mode == MODE_AUTO)
            m->leave = true;
        if (m)
            m->why = h->verdict.resource;
    }
    /* If it recovers, the VMs that are still there can stay. */
    for (unsigned i = 0; i < count; i++) {
        struct mark *m = find_mark(p, hosts[i].name);
        enum verdict_kind kind = hosts[i].verdict.kind;
        if (m && (kind == HEALTHY || kind == VM_PROBLEM || kind == NOISY ||
                  kind == FULL))
            m->leave = false;
    }
    for (unsigned i = 0; i < count; i++) {
        struct detect_host *h = &hosts[i];
        const struct mark *m = h->name[0] ? find_mark(p, h->name) : NULL;
        if (!h->name[0] || h->verdict.kind == NO_DATA)
            continue;
        if (p->mode == MODE_ADVISE || p->halted) {
            if (is_new[i] && (h->verdict.kind == SICK ||
                              h->verdict.kind == NOISY))
                advise(p, hosts, count, h, l);
        } else if (m && m->leave && h->verdict.kind != SHARED) {
            leave_host(p, hosts, count, h, l, now);
        } else if (h->verdict.kind == NOISY &&
                   now - h->since_ms >= NOISY_WAIT) {
            calm_down(p, hosts, count, h, l, now);
        }
    }
}
