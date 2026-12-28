/*
 * From measurements to a verdict for each host. Every step can be followed by
 * hand. If there is a model, it estimates how slow each VM is. By default, that
 * is only shown, because it did not find sick hosts better than the rules. With
 * use_model = 2, it also helps to decide.
 *
 * A host is sick if three things come together: one of its signals is far
 * from what the other hosts have, most of its VMs that need this resource are
 * slow, and both has been so for some seconds. Only one of them has a
 * harmless explanation. For example, a busy VM makes its own disk slow.
 */
#include "detect.h"

#include <stdarg.h>
#include <string.h>

#define LATE_MS     5000                     /* older measurements are useless */
#define STALL_LONG  1000000                  /* us. Two of them are enough */
#define STALL_PAIR  15000                    /* stalls within this time ... */
#define STALL_OVER  12000                    /* ... and the last one not older */
#define OWN_TRAFFIC  5000                    /* until our own work is forgotten */
#define OWN_LOSS     13000                   /* lost packets count for longer */
#define HOST_FULL   850                      /* per mille of all processors */
#define HOST_IDLE   700
#define VM_BUSY     100                      /* per mille of one processor */
#define VM_AWAKE    20
#define VM_WAITS    150                      /* less is not worth a move */
#define DISK_FLOOD  50000                    /* KB per second */

const char *const verdict_names[VERDICTS] = {
    "no data", "healthy", "sick", "noisy neighbour", "full", "VM problem",
    "shared problem", "unsure",
};

const struct limits normal_limits = {
    .factor = 3, .disk_us = 3000, .stall_us = 75000, .net_us = 1000,
    .lost_pm = 7, .memory_pm = 100, .wait_pm = 250,
    .disk_most_us = 30000, .net_most_us = 20000,
    .host_moves = 2, .cluster_moves = 3, .stay_s = 600, .free_pm = 200,
    .settle_s = 15, .retry_s = 10, .slow_pm = 1500, .mild_pm = 1000,
    .use_model = 1,
};

static const struct { const char *name; size_t at; long long least, most; }
    fields[] = {
#define FIELD(name, least, most) { #name, offsetof(struct limits, name), \
                                   least, most }
    FIELD(factor, 2, 1000),
    FIELD(disk_us, 1, 60000000),      FIELD(stall_us, 1000, 60000000),
    FIELD(net_us, 1, 60000000),       FIELD(lost_pm, 1, 1000),
    FIELD(memory_pm, 1, 1000),        FIELD(wait_pm, 1, 1000),
    FIELD(disk_most_us, 1, 60000000), FIELD(net_most_us, 1, 60000000),
    FIELD(host_moves, 1, 3),         FIELD(cluster_moves, 1, 32),
    FIELD(stay_s, 0, 1000000),        FIELD(free_pm, 0, 1000),
    FIELD(settle_s, 1, 3600),         FIELD(retry_s, 1, 3600),
    FIELD(record, 0, 1),              FIELD(slow_pm, 1000, 100000),
    FIELD(mild_pm, 100, 1000),        FIELD(use_model, 0, 2),
#undef FIELD
};
#define FIELDS (sizeof fields / sizeof fields[0])

bool limits_set(struct limits *l, const char *name, long long value)
{
    for (unsigned i = 0; i < FIELDS; i++)
        if (strcmp(fields[i].name, name) == 0) {
            if (value < fields[i].least || value > fields[i].most)
                return false;
            int *field = (int *)(void *)((char *)l + fields[i].at);
            *field = (int)value;
            return true;
        }
    return false;
}
const char *limits_name(unsigned index)
{
    return index < FIELDS ? fields[index].name : NULL;
}
long long limits_get(const struct limits *l, unsigned index)
{
    return *(const int *)(const void *)((const char *)l + fields[index].at);
}

/* ---- Small helpers ------------------------------------------------------- */

static bool often(unsigned bits)             /* in 3 of the last 5 seconds */
{
    return __builtin_popcount(bits & 31) >= 3;
}

static bool is_fresh(const struct detect_host *h, long long now)
{
    return h->name[0] && h->online && h->measured_ms > 0 &&
           now - h->measured_ms < LATE_MS;
}

__attribute__((format(printf, 2, 3)))
static void say(struct verdict *v, const char *format, ...)
{
    if (v->lines == sizeof v->evidence / sizeof v->evidence[0])
        return;
    va_list args;
    va_start(args, format);
    vsnprintf(v->evidence[v->lines], sizeof v->evidence[0], format, args);
    va_end(args);
    v->lines++;
}

/* A median of up to DETECT_HOSTS numbers. UNKNOWN ones do not count. */
static int median(const int *values, unsigned count)
{
    int sorted[DETECT_HOSTS];
    unsigned n = 0;
    for (unsigned i = 0; i < count; i++) {
        if (values[i] < 0)
            continue;
        unsigned at = n++;
        for (; at > 0 && sorted[at - 1] > values[i]; at--)
            sorted[at] = sorted[at - 1];
        sorted[at] = values[i];
    }
    if (n == 0)
        return UNKNOWN;
    return n % 2 ? sorted[n / 2]
                 : (int)(((long long)sorted[n / 2 - 1] + sorted[n / 2]) / 2);
}

/* ---- The signals of a host ----------------------------------------------- */

/* Which part of the time that its VMs wanted to run did they have to wait? */
static int waiting(const struct host_measure *m)
{
    long long run = 0, wait = 0;
    for (unsigned i = 0; i < m->vm_count; i++) {
        run += m->vm[i].run_pm;
        wait += m->vm[i].wait_pm;
    }
    return wait < VM_WAITS ? 0 : (int)(wait * 1000 / (run + wait));
}

static int signal_of(const struct detect_host *h, enum resource r)
{
    const struct host_measure *m = &h->now;
    switch (r) {
    case DISK:    return m->disk_us;
    case STALL:   return m->disk_worst_us;
    case NETWORK: return m->net_us;
    /* A single lost packet says nothing. */
    case LOSS:    return m->net_count < 20 ? UNKNOWN
                         : (long long)m->lost_pm * m->net_count < 2500 ? 0
                         : m->lost_pm;
    case MEMORY:  return m->memory_pressure_pm;
    /* A host whose processors are busy is full, but not sick. */
    case CPU:     return m->used_pm >= HOST_IDLE ? 0 : waiting(m);
    default:      return UNKNOWN;
    }
}

static int limit_of(const struct limits *l, enum resource r, int normal)
{
    const int more[RESOURCES] = {
        [DISK] = l->disk_us, [STALL] = l->stall_us, [NETWORK] = l->net_us,
        [LOSS] = l->lost_pm, [MEMORY] = l->memory_pm, [CPU] = l->wait_pm,
    };
    long long factor = r == DISK || r == STALL || r == NETWORK ? l->factor : 1;
    long long limit = normal * factor + more[r];
    /* A share of something cannot become more than all of it. */
    long long most = factor == 1 ? 800 : 2000000000;
    return (int)(limit < most ? limit : most);
}

/* A VM that moves or is saved fills the network or the disk. That is our own
 * doing, and must not look like a sick host. A problem that was there before
 * is still one: that may be the reason for the move. */
static bool may_be_our_own(const struct detect_host *h, enum resource r,
                           long long somewhere, long long now)
{
    long long since;
    switch (r) {
    case DISK:
    case STALL:   since = h->moving_ms; break;
    /* The other end of the move has the same traffic. */
    case NETWORK:
    case LOSS:    since = somewhere; break;
    default:      return false;
    }
    bool before = r == STALL ? h->abnormal[r] & 1 : often(h->abnormal[r]);
    return since > 0 && !before &&
           now - since < (r == LOSS ? OWN_LOSS : OWN_TRAFFIC);
}

/* Compared with what this host usually has. */
static bool is_unusual(struct detect_host *h, enum resource r, int value,
                       const struct limits *l)
{
    int most = r == DISK ? l->disk_most_us : r == NETWORK ? l->net_most_us
               : limit_of(l, r, 0);
    int *normal = &h->normal[r];             /* 0: not known yet */
    if (value < 0)
        return false;
    bool unusual = value >= (*normal > 0 ? limit_of(l, r, *normal) : most);
    if (!unusual && value > 0)
        *normal = *normal > 0 ? *normal + (value - *normal) / 64 : value;
    return unusual;
}

/* Disks that stand still for a moment, again and again. In between, all is
 * well, so averages do not show it. */
static bool is_stalling(struct detect_host *h, const struct limits *l,
                        long long now)
{
    int worst = h->now.disk_worst_us;
    bool stands = worst >= limit_of(l, STALL, h->normal[STALL]);
    if (stands && !h->standing) {
        h->stall_ms[2] = h->stall_ms[1];
        h->stall_ms[1] = h->stall_ms[0];
        h->stall_ms[0] = now;
        h->stall_us = worst;
    }
    if (stands && worst > h->stall_us)
        h->stall_us = worst;
    if (!stands && worst > 0)
        h->normal[STALL] = h->normal[STALL] > 0
            ? h->normal[STALL] + (worst - h->normal[STALL]) / 64 : worst;
    h->standing = stands;
    /* Every disk needs a moment for itself now and then, even two in a row. */
    return h->stall_ms[1] > 0 && now - h->stall_ms[0] < STALL_OVER &&
           h->stall_ms[0] - h->stall_ms[1] < STALL_PAIR &&
           (h->stall_us >= STALL_LONG ||
            (h->stall_ms[2] > 0 &&
             h->stall_ms[1] - h->stall_ms[2] < STALL_PAIR));
}

/* ---- The VMs ------------------------------------------------------------- */

static bool uses(const struct vm_measure *v, enum resource r,
                 const struct limits *l)
{
    if (v->busy)
        return false;
    switch (r) {
    case DISK:
    case STALL:   return v->requests >= 1 || v->disk_worst_us >= l->stall_us;
    case NETWORK:
    case LOSS:    return v->packets >= 2;
    case MEMORY:  return v->faults >= 5 || v->run_pm + v->wait_pm >= VM_AWAKE;
    case CPU:     return v->run_pm + v->wait_pm >= VM_BUSY;
    default:      return false;
    }
}

static bool is_slow(const struct vm_measure *v, enum resource r,
                    bool host_abnormal, int normal_disk,
                    const struct limits *l)
{
    if (!uses(v, r, l))
        return false;
    switch (r) {
    case DISK: {
        /* Many requests at once take longer, and nothing is wrong. So look
         * at how often one is finished, unless the host is slow anyway. */
        long long at_once = (long long)v->requests * v->disk_us / 1000000;
        long long us = host_abnormal || at_once < 2 ? v->disk_us
                                                    : v->disk_us / at_once;
        return us >= limit_of(l, DISK, normal_disk);
    }
    case STALL:   return v->disk_worst_us >= l->stall_us;
    /* From outside, nobody sees how long a VM waits for an answer. */
    case NETWORK:
    case LOSS:    return host_abnormal;
    /* KVM brings swapped memory back in the background, and Linux does not
     * count that for the VM. So also look at how much is missing. */
    case MEMORY:  return host_abnormal && (v->faults >= 5 ||
                                           v->swapped_mb * 20ll >= v->memory_mb);
    /* 1.5 times slower than without waiting */
    case CPU:     return v->wait_pm >= VM_WAITS &&
                         v->wait_pm * 2 >= v->run_pm &&
                         v->wait_pm * 1000ll >= (long long)l->wait_pm *
                                                (v->run_pm + v->wait_pm);
    default:      return false;
    }
}

static bool state_is_slow(const struct vm_state *s, enum resource r)
{
    return r == STALL ? (s->slow[STALL] & 0x3FF) != 0 : often(s->slow[r]);
}

bool rules_vm_is_slow(const struct detect_host *h, long long vm)
{
    for (unsigned i = 0; i < DETECT_VMS; i++)
        for (unsigned r = 0; h->vm[i].id == vm && r < RESOURCES; r++)
            if (state_is_slow(&h->vm[i], (enum resource)r))
                return true;
    return false;
}

bool rules_vm_lacks(const struct detect_host *h, long long vm, enum resource r)
{
    for (unsigned i = 0; i < DETECT_VMS; i++)
        if (h->vm[i].id == vm && state_is_slow(&h->vm[i], r))
            return true;
    return false;
}

static void update_vms(struct detect_host *h, const bool *bad, int normal_disk,
                       const struct limits *l)
{
    struct vm_state old[DETECT_VMS];
    memcpy(old, h->vm, sizeof old);
    memset(h->vm, 0, sizeof h->vm);
    for (unsigned i = 0; i < h->now.vm_count; i++) {
        const struct vm_measure *v = &h->now.vm[i];
        struct vm_state *s = &h->vm[i];
        for (unsigned j = 0; j < DETECT_VMS; j++)
            if (old[j].id == v->id)
                *s = old[j];
        s->id = v->id;
        for (unsigned r = 0; r < RESOURCES; r++)
            s->slow[r] = s->slow[r] << 1 |
                         is_slow(v, (enum resource)r, bad[r], normal_disk, l);
        s->held = s->held << 1 | (!v->busy && v->held_pm >= 300);
        s->full = s->full << 1 | (!v->busy && v->full);
    }
}

/* What the model adds. It knows how slow a VM is, but not why. So it can only
 * confirm a signal of the host that is not normal either. */
static void ask_model(struct detect_host *hosts, unsigned count, unsigned self,
                      bool *bad, const bool *mild, const struct limits *l,
                      long long now)
{
    struct detect_host *h = &hosts[self];
    double signals[SIGNALS];
    bool confirmed[RESOURCES] = { false };
    model_remember(h, (unsigned)(now / 1000));
    for (unsigned i = 0; i < h->now.vm_count; i++) {
        struct vm_state *s = &h->vm[i];
        model_signals(hosts, count, self, i, signals);
        s->slowdown = h->now.vm[i].busy ? 0 : model_estimate(l->model, signals);
        s->slower = s->slower << 1 | (s->slowdown * 1000 >= l->slow_pm);
    }
    if (l->use_model < 2)
        return;                              /* only for people to see */
    for (unsigned r = 0; r < RESOURCES; r++) {
        unsigned users = 0, slower = 0;
        for (unsigned i = 0; i < h->now.vm_count; i++) {
            bool user = uses(&h->now.vm[i], (enum resource)r, l);
            users += user;
            slower += user && often(h->vm[i].slower);
        }
        confirmed[r] = !bad[r] && mild[r] && slower > 0 && slower * 2 >= users;
        bad[r] = bad[r] || confirmed[r];
    }
    for (unsigned i = 0; i < h->now.vm_count; i++)
        for (unsigned r = 0; r < RESOURCES; r++)
            if (bad[r] && often(h->vm[i].slower) &&
                uses(&h->now.vm[i], (enum resource)r, l))
                h->vm[i].slow[r] |= 1;
}

/* ---- The verdict --------------------------------------------------------- */

static void say_ms(char *text, size_t size, int us)
{
    if (us < 100000)
        snprintf(text, size, "%d.%d ms", us / 1000, us / 100 % 10);
    else
        snprintf(text, size, "%d ms", us / 1000);
}

static void explain(struct verdict *v, const struct detect_host *h,
                    enum resource r, int others)
{
    char a[32], b[32], compare[64] = "";
    int value = r == STALL ? h->stall_us : signal_of(h, r);
    say_ms(a, sizeof a, value);
    say_ms(b, sizeof b, others);
    if (others >= 0 && (r == DISK || r == NETWORK))
        snprintf(compare, sizeof compare, ". Normal is %s", b);
    else if (others >= 0 && r == LOSS)
        snprintf(compare, sizeof compare, ". Normal is %d.%d%%", others / 10,
                 others % 10);
    switch (r) {
    case DISK:
        say(v, "a small read from its disk takes %s%s", a, compare);
        break;
    case STALL:
        say(v, "its disks stand still again and again, for up to %s", a);
        break;
    case NETWORK:
        say(v, "an answer from the nearest host takes %s%s", a, compare);
        break;
    case LOSS:
        say(v, "%d.%d%% of all answers from other hosts get lost%s",
            value / 10, value % 10, compare);
        break;
    case MEMORY:
        say(v, "programs wait for memory in %d%% of the time", value / 10);
        break;
    case CPU:
        say(v, "VMs wait for a processor in %d%% of the time that they could "
               "run, but only %d%% of the processors are in use", value / 10,
            h->now.used_pm / 10);
        break;
    default:
        break;
    }
}

static const char *const needs[RESOURCES] = {
    [DISK] = "use the disk", [STALL] = "use the disk",
    [NETWORK] = "use the network", [LOSS] = "use the network",
    [MEMORY] = "are active", [CPU] = "are busy",
};

/* Does one VM take most of the disk for itself? */
static const struct vm_measure *disk_hog(const struct detect_host *h)
{
    const struct vm_measure *top = NULL;
    long long sum = 0;
    for (unsigned i = 0; i < h->now.vm_count; i++) {
        const struct vm_measure *v = &h->now.vm[i];
        sum += v->disk_kb;
        top = !top || v->disk_kb > top->disk_kb ? v : top;
    }
    return top && h->now.vm_count > 1 && top->disk_kb >= DISK_FLOOD &&
           top->disk_kb * 10ll >= sum * 7 ? top : NULL;
}

/* Does one VM want much more of the processors than all others? */
static const struct vm_measure *cpu_hog(const struct detect_host *h)
{
    const struct vm_measure *top = NULL;
    int second = 0;
    for (unsigned i = 0; i < h->now.vm_count; i++) {
        const struct vm_measure *v = &h->now.vm[i];
        int wants = v->run_pm + v->wait_pm;
        if (!top || wants > top->run_pm + top->wait_pm) {
            second = top ? top->run_pm + top->wait_pm : 0;
            top = v;
        } else if (wants > second) {
            second = wants;
        }
    }
    return top && (top->run_pm + top->wait_pm) * 2 >= second * 3 &&
           top->run_pm >= 300 ? top : NULL;
}

static void name_vm(struct verdict *v, const struct vm_measure *vm)
{
    v->vm_id = vm->id;
    snprintf(v->vm, sizeof v->vm, "%s", vm->name);
}

static struct verdict judge(struct detect_host *h, const int *others,
                            const struct limits *l)
{
    struct verdict v;
    memset(&v, 0, sizeof v);
    v.kind = HEALTHY;
    for (unsigned r = 0; r < RESOURCES; r++) {
        bool now = r == STALL ? h->shared[r] & 1 : often(h->shared[r]);
        if (!now)
            continue;
        v.kind = SHARED;
        v.resource = (enum resource)r;
        explain(&v, h, v.resource, h->normal[r] ? h->normal[r] : UNKNOWN);
        say(&v, "most other hosts have the same problem, so moving would not "
                "help");
        return v;
    }
    /* Several signals can be abnormal. The first one that slows VMs down
     * decides, and the others are evidence too. */
    for (unsigned r = 0; r < RESOURCES; r++) {
        /* A new verdict also needs that it is so right now. If not, the last
         * traces of a busy VM would look like a sick host. */
        bool known = h->verdict.kind == SICK;
        bool now = r == STALL ? h->abnormal[r] & 1
                   : often(h->abnormal[r]) && (known || h->abnormal[r] & 1);
        unsigned users = 0, slow = 0;
        if (!now)
            continue;
        for (unsigned i = 0; i < h->now.vm_count; i++) {
            const struct vm_state *s = &h->vm[i];
            bool is = state_is_slow(s, (enum resource)r);
            slow += is;
            users += is || uses(&h->now.vm[i], (enum resource)r, l);
        }
        /* While its VMs are leaving, nobody may be there to suffer. */
        bool leaving = known && h->verdict.resource == r && users == 0;
        bool most = leaving || (slow > 0 && slow * 2 >= users);
        const struct vm_measure *hog =
            r == DISK || r == STALL ? disk_hog(h) : NULL;
        if (v.kind == SICK && !most)
            continue;
        if (v.kind != SICK) {
            v.lines = 0;
            v.kind = !most ? UNSURE : hog ? NOISY : SICK;
            v.resource = (enum resource)r;
        }
        explain(&v, h, (enum resource)r, others[r]);
        if (v.kind == NOISY) {
            name_vm(&v, hog);
            say(&v, "'%s' alone reads and writes %d MB per second", hog->name,
                hog->disk_kb / 1024);
            return v;
        }
        if (leaving)
            say(&v, "no VM needs it at the moment");
        else if (most)
            say(&v, "%u of its %u VMs that %s %s slow", slow, users, needs[r],
                slow == 1 ? "is" : "are");
        else
            say(&v, "but its VMs do not suffer from it");
    }
    if (v.kind != HEALTHY)
        return v;

    /* The host is fine. What about its VMs? */
    unsigned waiting_vms = 0, slow_disks = 0;
    for (unsigned i = 0; i < h->now.vm_count; i++) {
        waiting_vms += state_is_slow(&h->vm[i], CPU);
        slow_disks += state_is_slow(&h->vm[i], DISK);
    }
    if (often(h->full) && waiting_vms > 0) {
        const struct vm_measure *hog = cpu_hog(h);
        v.kind = hog ? NOISY : FULL;
        v.resource = CPU;
        say(&v, "%d%% of its processors are in use, and %u of its %u VMs have "
                "to wait", h->now.used_pm / 10, waiting_vms, h->now.vm_count);
        if (hog) {
            name_vm(&v, hog);
            say(&v, "'%s' takes the most, %d%% of a processor", hog->name,
                hog->run_pm / 10);
        }
        return v;
    }
    for (unsigned i = 0; i < h->now.vm_count; i++) {
        const struct vm_measure *vm = &h->now.vm[i];
        const struct vm_state *s = &h->vm[i];
        bool full = (s->full & 0x3FF) == 0x3FF;
        bool held = vm->limit > 0 &&
                    __builtin_popcount(s->held & 0x3FF) >= 8;
        bool slow = slow_disks == 1 && state_is_slow(s, DISK);
        if (!full && !held && !slow)
            continue;
        v.kind = VM_PROBLEM;
        v.resource = slow ? DISK : full ? NETWORK : CPU;
        name_vm(&v, vm);
        char ms[32];
        say_ms(ms, sizeof ms, vm->disk_us);
        if (full)
            say(&v, "'%s' has stopped taking packets from the network",
                vm->name);
        else if (slow)
            say(&v, "the disk of '%s' needs %s for a request", vm->name, ms);
        else
            say(&v, "'%s' needs more than the %d%% of a processor that it may "
                    "use", vm->name, vm->limit);
        say(&v, "the host and its other VMs are fine");
        return v;
    }
    if (slow_disks > 1) {
        v.kind = UNSURE;
        v.resource = DISK;
        say(&v, "%u VMs have slow disks, but the host can read quickly",
            slow_disks);
    }
    return v;
}

void rules_forget(struct detect_host *h, long long now)
{
    memset(&h->verdict, 0, sizeof h->verdict);
    h->verdict.kind = h->now.cpus > 0 ? HEALTHY : NO_DATA;
    h->next = h->verdict;
    h->since_ms = now;
    memset(h->abnormal, 0, sizeof h->abnormal);
    memset(h->shared, 0, sizeof h->shared);
    memset(h->stall_ms, 0, sizeof h->stall_ms);
    memset(h->vm, 0, sizeof h->vm);
    h->full = 0;
}

void rules_step(struct detect_host *hosts, unsigned count,
                const struct limits *l, long long now)
{
    static const struct verdict nothing;
    bool unusual[DETECT_HOSTS][RESOURCES], fresh[DETECT_HOSTS];
    unsigned known = 0, sharing[RESOURCES] = { 0 };
    long long somewhere = 0;                 /* the last move of all */
    memset(unusual, 0, sizeof unusual);
    count = count > DETECT_HOSTS ? DETECT_HOSTS : count;
    for (unsigned i = 0; i < count; i++) {
        struct detect_host *h = &hosts[i];
        for (unsigned j = 0; is_fresh(h, now) && j < h->now.vm_count; j++)
            if (h->now.vm[j].busy & 2)       /* COUNTERS_MOVING */
                h->moving_ms = now;
        if (h->name[0] && h->moving_ms > somewhere)
            somewhere = h->moving_ms;
    }
    for (unsigned i = 0; i < count; i++) {
        struct detect_host *h = &hosts[i];
        fresh[i] = is_fresh(h, now);
        known += fresh[i];
        for (unsigned r = 0; fresh[i] && r < RESOURCES; r++) {
            if (may_be_our_own(h, (enum resource)r, somewhere, now))
                continue;
            unusual[i][r] = r == STALL
                ? is_stalling(h, l, now)
                : is_unusual(h, (enum resource)r,
                             signal_of(h, (enum resource)r), l);
            sharing[r] += unusual[i][r];
        }
    }
    for (unsigned i = 0; i < count; i++) {
        struct detect_host *h = &hosts[i];
        if (!h->name[0])
            continue;
        struct verdict v = nothing;
        if (fresh[i]) {
            int others[RESOURCES];
            bool bad[RESOURCES], mild[RESOURCES] = { false };
            bool same[RESOURCES];            /* as on most other hosts */
            for (unsigned r = 0; r < RESOURCES; r++) {
                int values[DETECT_HOSTS];
                unsigned n = 0;
                int value = signal_of(h, (enum resource)r);
                for (unsigned j = 0; j < count; j++)
                    if (j != i && fresh[j])
                        values[n++] = signal_of(&hosts[j], (enum resource)r);
                bool shared = sharing[r] >= 2 && sharing[r] * 2 > known;
                others[r] = n >= 2 ? median(values, n) : UNKNOWN;
                /* With one other host, nobody knows which of them is right. */
                bad[r] = r == STALL || others[r] < 0
                    ? unusual[i][r]
                    : value >= limit_of(l, (enum resource)r, others[r]);
                if (r != STALL && others[r] >= 0)
                    mild[r] = value >= others[r] +
                              (long long)(limit_of(l, (enum resource)r,
                                                   others[r]) - others[r]) *
                              l->mild_pm / 1000;
                if (may_be_our_own(h, (enum resource)r, somewhere, now))
                    bad[r] = mild[r] = false;
                same[r] = shared;
                h->shared[r] = h->shared[r] << 1 | (shared && unusual[i][r]);
                if (others[r] < 0 && h->normal[r] > 0)
                    others[r] = h->normal[r];
            }
            h->full = h->full << 1 | (h->now.used_pm >= HOST_FULL);
            update_vms(h, bad, others[DISK] > 0 ? others[DISK] : 0, l);
            if (l->model)
                ask_model(hosts, count, i, bad, mild, l, now);
            for (unsigned r = 0; r < RESOURCES; r++)
                h->abnormal[r] = h->abnormal[r] << 1 | (bad[r] && !same[r]);
            v = judge(h, others, l);
        }
        /* Something that lasts for only a moment is not worth a word. */
        bool again = v.kind == h->next.kind && v.vm_id == h->next.vm_id;
        if (h->since_ms == 0 || (again && (v.kind != h->verdict.kind ||
                                           v.vm_id != h->verdict.vm_id)))
            h->since_ms = now;
        if (h->since_ms == now || (v.kind == h->verdict.kind &&
                                   v.vm_id == h->verdict.vm_id))
            h->verdict = v;
        h->next = v;
    }
}
