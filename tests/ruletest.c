/*
 * Tests the rules and the policy with invented hosts, in invented time. So a
 * whole day passes within a second, and thousands of situations can be tried.
 *
 * This shows that the logic does what it should. It does not show that real
 * hosts behave like the invented ones: for that, there is tests/m9.sh.
 *
 *   ruletest [SEED [EPISODES]]
 */
#include "detect.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

enum { HOSTS = 4 };
enum kind {
    K_HEALTHY, K_DISK, K_STALL, K_LOSS, K_NET, K_CPU, K_MEMORY,
    K_NOISY, K_VM, K_SHARED, KINDS
};
static const char *const kind_names[KINDS] = {
    "healthy", "slow disk", "disk that stands still", "lost packets",
    "slow network", "few processors", "too little memory",
    "noisy neighbour", "VM problem", "shared problem",
};
static const enum verdict_kind wanted[KINDS] = {
    HEALTHY, SICK, SICK, SICK, SICK, SICK, SICK, NOISY, VM_PROBLEM, SHARED,
};

/* ---- Invented hosts ------------------------------------------------------ */

struct sim_vm {
    long long id;                            /* 0: none */
    int    host, memory;
    double cpu, disk, net;                   /* what it wants */
    int    moving_to;                        /* -1: no */
    long long move_end, order;
    long long moved_ms;
    bool   cursed;                           /* slow wherever it is */
};
struct sim {
    struct sim_vm vm[24];
    enum kind fault;
    int    sick, level;                      /* host, 0 to 2 */
    int    culprit;                          /* index of a VM */
    double disk_ms[HOSTS], net_ms[HOSTS];
    long long since;
    int    fail_moves;                       /* percent */
    struct { long long id; int state; } done[HOSTS][DETECT_ORDERS];
};
static struct detect_host hosts[HOSTS];
static struct policy policy;
static struct limits limits;
static struct model *model;                  /* with MODEL=FILE */
static unsigned long long events_of[16];
static char last_text[1000];
static unsigned failed;

static double uniform(void)
{
    return (double)random() / ((double)RAND_MAX + 1);
}
static double between(double a, double b)
{
    return a + (b - a) * uniform();
}
static double noise(double spread)           /* around 1, never negative */
{
    double u = uniform() + 1e-12, v = uniform();
    return exp(spread * sqrt(-2 * log(u)) * cos(2 * M_PI * v));
}

static const char *const types[] = { "verdict", "alert", "advice", "marked",
                                     "move", "limit", "failed", "useless",
                                     "stopped", NULL };
static unsigned type_of(const char *type)
{
    unsigned i = 0;
    while (types[i] && strcmp(types[i], type) != 0)
        i++;
    return i;
}
static void on_event(void *context, const char *type, const char *host,
                     const char *vm, const char *text)
{
    (void)context;
    events_of[type_of(type)]++;
    snprintf(last_text, sizeof last_text, "%s", text);
    if (getenv("SHOW"))
        printf("      %-8s %s/%s %s\n", type, host, vm, text);
}

static void start(struct sim *s, enum mode mode)
{
    memset(s, 0, sizeof *s);
    memset(hosts, 0, sizeof hosts);
    memset(&policy, 0, sizeof policy);
    memset(events_of, 0, sizeof events_of);
    limits = normal_limits;
    limits.model = model;
    limits.use_model = 2;
    policy.event = on_event;
    policy_set_mode(&policy, mode);
    long long id = 0;
    for (int h = 0; h < HOSTS; h++) {
        snprintf(hosts[h].name, sizeof hosts[h].name, "h%d", h);
        s->disk_ms[h] = between(0.08, 0.3);
        s->net_ms[h] = between(0.05, 0.2);
        int count = 1 + (int)(uniform() * 4);
        for (int i = 0; i < count; i++) {
            struct sim_vm *v = &s->vm[id];
            *v = (struct sim_vm){ .id = ++id, .host = h, .memory = 256,
                                  .cpu = between(0.02, 0.5),
                                  .disk = between(0, 60),
                                  .net = between(0, 300), .moving_to = -1 };
        }
    }
    s->fault = K_HEALTHY;
}

static bool on(const struct sim *s, int h, enum kind k)
{
    return s->fault == k && s->sick == h;
}

/* One second: what would each host measure? */
static void simulate(struct sim *s, long long now)
{
    static const double delay[] = { 5, 20, 80 }, stall[] = { 100, 500, 2000 };
    static const double loss[] = { 1, 4, 15.4 }, slow[] = { 2, 10, 50 };
    static const double left[] = { 0.8, 0.5, 0.25 };
    for (int h = 0; h < HOSTS; h++) {
        struct host_measure *m = &hosts[h].now;
        memset(m, 0, sizeof *m);
        m->cpus = 2;
        m->memory_mb = m->free_mb = 4096;
        double disk = s->disk_ms[h] * noise(0.3), worst = disk * noise(0.6);
        double net = s->net_ms[h] * noise(0.3);
        /* Now and then, a healthy disk needs a moment too. */
        if (uniform() < 0.001)
            worst += between(20, 400);
        if (on(s, h, K_DISK) || s->fault == K_SHARED) {
            disk += delay[s->level] * noise(0.05);
            worst += delay[s->level] * noise(0.1);
        }
        bool stands = on(s, h, K_STALL) && (now - s->since) % 5000 < 2000;
        if (stands)
            worst += stall[s->level] * between(0.7, 1);
        if (on(s, h, K_NET))
            net += slow[s->level] * noise(0.02);
        m->disk_us = (int)(disk * 1000);
        m->disk_worst_us = (int)(fmax(worst, disk) * 1000);
        m->net_us = (int)(net * 1000);
        m->net_count = 100;
        double lost = on(s, h, K_LOSS) ? loss[s->level] : 0.005;
        for (int i = 0; i < 100; i++)
            m->lost_pm += uniform() * 100 < lost ? 10 : 0;

        /* A VM on its way fills the network, and its host's queue. */
        for (int i = 0; i < 24; i++) {
            const struct sim_vm *v = &s->vm[i];
            if (!v->id || v->moving_to < 0)
                continue;
            if (v->host == h || v->moving_to == h)
                m->net_us += (int)(between(5, 40) * 1000);
            if (v->host == h)
                m->lost_pm += (int)between(0, 40);
        }

        double capacity = m->cpus * (on(s, h, K_CPU) ? left[s->level] : 1);
        double wish = 0;
        for (int i = 0; i < 24; i++)
            if (s->vm[i].id && s->vm[i].host == h)
                wish += s->vm[i].cpu;
        double get = wish > capacity ? capacity / wish : 1;
        for (int i = 0; i < 24; i++) {
            struct sim_vm *v = &s->vm[i];
            if (!v->id || v->host != h)
                continue;
            struct vm_measure *o = &m->vm[m->vm_count++];
            o->id = v->id;
            snprintf(o->name, sizeof o->name, "vm%lld", v->id);
            o->memory_mb = v->memory;
            m->free_mb -= v->memory;
            o->busy = v->moving_to >= 0 ? 2 : 0;
            o->run_pm = (int)(1000 * v->cpu * get);
            o->wait_pm = (int)(1000 * v->cpu * (1 - get)) +
                         (int)(between(0, 0.03) * o->run_pm);
            double each = disk;
            double rate = v->disk * noise(0.5);
            if (v->cursed || (s->fault == K_VM && s->culprit == i))
                each += 90;
            o->requests = (int)rate;
            o->disk_us = o->requests ? (int)(each * noise(0.2) * 1000) : 0;
            o->disk_worst_us = o->requests ? (int)(1000 * fmax(worst, each))
                                           : 0;
            o->disk_kb = (int)(rate * 16);
            if (s->fault == K_NOISY && s->culprit == i && s->level == 0) {
                o->disk_kb = 900000;         /* a flood */
                o->requests = 4000;
                m->disk_us = m->disk_worst_us = 9000;
            } else if (s->fault == K_NOISY && s->level == 0 &&
                       s->vm[s->culprit].host == h && o->requests) {
                o->disk_us = 9000;
            }
            o->packets = (int)(v->net * noise(0.5));
            if (on(s, h, K_MEMORY)) {
                o->faults = 200;
                m->memory_pressure_pm = 400;
            }
            m->used_pm += o->run_pm / m->cpus;
        }
        /* The orders */
        const struct order *order = policy_order(&policy, &hosts[h]);
        for (int k = 0; order && k < DETECT_ORDERS; k++)
            if (s->done[h][k].id == order->id)
                order = NULL;
        for (int k = 0; order && k < DETECT_ORDERS; k++) {
            if (s->done[h][k].state == ORDER_RUNNING)
                continue;
            s->done[h][k].id = order->id;
            s->done[h][k].state = ORDER_RUNNING;
            struct sim_vm *v = &s->vm[order->vm - 1];
            if (order->what == LIMIT_VM) {
                v->cpu = fmin(v->cpu, order->percent / 100.0);
                v->disk /= 4;
                s->done[h][k].state = ORDER_DONE;
                if (s->fault == K_NOISY)
                    s->fault = K_HEALTHY;
            } else {
                v->moving_to = order->to[1] - '0';
                v->move_end = now + 3000;
                v->order = order->id;
            }
            break;
        }
        for (int i = 0; i < 24; i++) {
            struct sim_vm *v = &s->vm[i];
            if (!v->id || v->moving_to < 0 || v->host != h ||
                now < v->move_end)
                continue;
            bool ok = uniform() * 100 >= s->fail_moves;
            for (int k = 0; k < DETECT_ORDERS; k++)
                if (s->done[h][k].id == v->order)
                    s->done[h][k].state = ok ? ORDER_DONE : ORDER_FAILED;
            if (ok) {
                v->host = v->moving_to;
                v->moved_ms = v->order ? now : v->moved_ms;
            }
            v->moving_to = -1;
        }
        for (int k = 0; k < DETECT_ORDERS; k++) {
            m->order[k].id = s->done[h][k].id;
            m->order[k].state = s->done[h][k].state;
            strcpy(m->order[k].text, "x");
        }
        hosts[h].online = true;
        hosts[h].measured_ms = now;
    }
}

static void check(bool ok, const char *what)
{
    if (ok)
        return;
    failed++;
    if (failed < 20)
        printf("      wrong: %s (last: %s)\n", what, last_text);
}

/* What may never happen, whatever the situation is */
static void check_limits(const struct sim *s, long long now)
{
    unsigned all = 0, from[HOSTS] = { 0 };
    for (unsigned i = 0; i < DETECT_HOSTS; i++) {
        const struct order *o = &policy.order[i];
        if (!o->id || o->what != MOVE_VM)
            continue;
        all++;
        from[o->from[1] - '0']++;
        check(strcmp(o->from, o->to) != 0, "a move to the same host");
        const struct sim_vm *v = &s->vm[o->vm - 1];
        check(o->since_ms != now || v->moved_ms == 0 ||
              now - v->moved_ms >= limits.stay_s * 1000ll,
              "a VM moved again too soon");
        check(o->since_ms != now || o->seen ||
              !policy_is_marked(&policy, o->to),
              "a move to a host that is marked");
    }
    check(all <= (unsigned)limits.cluster_moves, "too many moves at once");
    for (int h = 0; h < HOSTS; h++) {
        check(from[h] <= (unsigned)limits.host_moves,
              "too many moves from one host");
        check(hosts[h].now.free_mb * 1000ll >=
              hosts[h].now.memory_mb * (long long)limits.free_pm ||
              !hosts[h].now.vm_count, "a host is too full");
    }
}

static void step(struct sim *s, long long *now)
{
    *now += 1000;
    simulate(s, *now);
    rules_step(hosts, HOSTS, &limits, *now);
    policy_step(&policy, hosts, HOSTS, &limits, *now);
    check_limits(s, *now);
}

/* ---- Verdicts ------------------------------------------------------------ */

static int compare(const void *a, const void *b)
{
    return *(const int *)a - *(const int *)b;
}

static void prepare_fault(struct sim *s, enum kind k, int level, long long now)
{
    s->fault = k;
    s->level = level;
    s->since = now;
    int first, second;
    do {
        s->sick = (int)(uniform() * HOSTS);
        first = second = -1;
        for (int i = 0; i < 24; i++)
            if (s->vm[i].id && s->vm[i].host == s->sick) {
                second = first >= 0 && second < 0 ? i : second;
                first = first < 0 ? i : first;
            }
    } while (first < 0);
    s->culprit = first;
    struct sim_vm *v = &s->vm[first];
    /* A fault that nobody can feel is not a fault: someone has to use what
     * is broken. */
    v->cpu = fmax(v->cpu, 0.7);
    v->disk = fmax(v->disk, 20);
    v->net = fmax(v->net, 50);
    if (k == K_CPU || k == K_NOISY || k == K_VM) {
        if (second < 0) {                    /* it needs a neighbour */
            for (second = 0; s->vm[second].id; second++)
                ;
            s->vm[second] = (struct sim_vm){ .id = second + 1,
                .host = s->sick, .memory = 256, .cpu = 0.3, .disk = 20,
                .net = 10, .moving_to = -1 };
        }
        s->vm[second].cpu = k == K_CPU ? 0.8 : s->vm[second].cpu;
        s->vm[second].disk = fmax(s->vm[second].disk, 10);
    }
}

static void test_verdicts(unsigned episodes)
{
    int *delay = malloc(episodes * sizeof *delay);
    for (int k = K_DISK; k < KINDS; k++)
        for (int level = 2; level >= 0; level -= 1) {
            if ((k == K_NOISY || k == K_VM) && level > 0)
                continue;
            if (k == K_MEMORY && level < 2)
                continue;
            unsigned right = 0, wrong_moves = 0, other_sick = 0;
            for (unsigned e = 0; e < episodes; e++) {
                struct sim s;
                long long now = 1000000;
                start(&s, MODE_AUTO);
                for (int i = 0; i < 60; i++)
                    step(&s, &now);
                prepare_fault(&s, (enum kind)k, level, now);
                int seen = -1;
                for (int i = 1; i <= 60 && seen < 0; i++) {
                    step(&s, &now);
                    if (hosts[s.sick].verdict.kind == wanted[k])
                        seen = i;
                }
                if (seen > 0)
                    delay[right++] = seen;
                for (int h = 0; h < HOSTS; h++)
                    other_sick += h != s.sick && hosts[h].verdict.kind == SICK;
                if (wanted[k] == SHARED || wanted[k] == VM_PROBLEM) {
                    for (int i = 0; i < 60; i++)
                        step(&s, &now);
                    wrong_moves += events_of[type_of("move")] > 0;
                }
            }
            qsort(delay, right, sizeof *delay, compare);
            static const char *const names[] = { "mild", "medium", "severe" };
            bool one = k == K_NOISY || k == K_VM || k == K_MEMORY;
            printf("      %-24s %-7s %5.1f%% recognised, after %d s "
                   "(half of them)", kind_names[k], one ? "" : names[level],
                   100.0 * right / episodes, right ? delay[right / 2] : 0);
            if (wanted[k] != SICK && wanted[k] != NOISY)
                printf(", moved in %.1f%%", 100.0 * wrong_moves / episodes);
            puts("");
            check(other_sick * 100 <= episodes, "a healthy host was blamed");
            if (level == 2 || one) {
                check(right * 100 >= episodes * 95u, kind_names[k]);
                check(right && delay[right / 2] <= 10, "it took too long");
                check(wrong_moves * 100 <= episodes * 5u, "it moved for "
                                                          "nothing");
            }
        }
    free(delay);
}

static unsigned on_host(const struct sim *s, int h)
{
    unsigned n = 0;
    for (int i = 0; i < 24; i++)
        n += s->vm[i].id && s->vm[i].host == h;
    return n;
}

/* ---- Healthy hosts ------------------------------------------------------- */

static void test_healthy(unsigned days)
{
    unsigned long long moves = 0, alerts = 0;
    for (unsigned d = 0; d < days; d++) {
        struct sim s;
        long long now = 1000000;
        start(&s, MODE_AUTO);
        for (int i = 0; i < 86400; i++) {
            /* The load of each VM changes all the time. Some have bursts. */
            if (i % 30 == 0)
                for (int j = 0; j < 24; j++) {
                    struct sim_vm *v = &s.vm[j];
                    if (!v->id)
                        continue;
                    v->cpu = uniform() < 0.1 ? 1 : between(0.01, 0.5);
                    v->disk = uniform() < 0.1 ? between(100, 3000)
                                              : between(0, 60);
                    v->net = between(0, 500);
                }
            /* Every hour, somebody moves a VM by hand. A large one takes up to
             * two minutes. */
            int j = (int)(uniform() * 24), to = (int)(uniform() * HOSTS);
            if (i % 3600 == 1800 && s.vm[j].id && s.vm[j].host != to &&
                s.vm[j].moving_to < 0 && on_host(&s, to) < 7) {
                s.vm[j].moving_to = to;
                s.vm[j].move_end = now + (long long)(between(3, 120) * 1000);
                s.vm[j].order = 0;
            }
            step(&s, &now);
        }
        moves += events_of[type_of("move")];
        alerts += events_of[type_of("alert")];
    }
    printf("      %u healthy days: %llu moves, %llu alerts\n", days, moves,
           alerts);
    check(moves <= days + 1, "too many moves of healthy VMs");
}

/* ---- The policy ---------------------------------------------------------- */

static void run(struct sim *s, long long *now, int seconds)
{
    for (int i = 0; i < seconds; i++)
        step(s, now);
}

/* So that there is room on the other hosts. */
static void make_light(struct sim *s)
{
    for (int i = 0; i < 24; i++)
        s->vm[i].cpu = s->vm[i].id ? between(0.02, 0.15) : 0;
}

static void test_policy(unsigned episodes)
{
    for (unsigned e = 0; e < episodes; e++) {
        struct sim s;
        long long now = 1000000;
        /* All VMs leave a sick host, and none comes back. */
        start(&s, MODE_AUTO);
        make_light(&s);
        s.fail_moves = e % 3 * 12;
        run(&s, &now, 30);
        prepare_fault(&s, K_DISK, 2, now);
        for (int i = 0; i < 24; i++)
            s.vm[i].disk = s.vm[i].id ? 20 : 0;
        run(&s, &now, 3000);             /* after failures, it waits longer */
        check(on_host(&s, s.sick) == 0, "VMs stay on a sick host");
        check(policy_is_marked(&policy, hosts[s.sick].name), "no mark");
        s.fault = K_HEALTHY;
        run(&s, &now, 1000);
        check(on_host(&s, s.sick) == 0, "a VM came back to a marked host");
        policy_mark(&policy, hosts[s.sick].name, false);
        check(!policy_is_marked(&policy, hosts[s.sick].name), "still marked");

        /* Only advice */
        now = 1000000;
        start(&s, MODE_ADVISE);
        make_light(&s);
        run(&s, &now, 30);
        prepare_fault(&s, K_NET, 2, now);
        run(&s, &now, 60);
        check(events_of[type_of("move")] == 0, "a move without permission");
        check(events_of[type_of("advice")] > 0, "no advice");
        check(events_of[type_of("advice")] <= 8, "the same advice again");

        /* Nothing at all */
        now = 1000000;
        start(&s, MODE_OFF);
        run(&s, &now, 30);
        prepare_fault(&s, K_DISK, 2, now);
        run(&s, &now, 60);
        check(events_of[type_of("move")] + events_of[type_of("alert")] +
              events_of[type_of("marked")] == 0, "something happened in mode "
                                                 "off");

        /* No room anywhere */
        now = 1000000;
        start(&s, MODE_AUTO);
        make_light(&s);
        for (int i = 0; i < 24; i++)
            s.vm[i].memory = s.vm[i].id ? 3400 / (int)on_host(&s, s.vm[i].host)
                                        : 0;
        limits.free_pm = 160;
        run(&s, &now, 30);
        prepare_fault(&s, K_DISK, 2, now);
        run(&s, &now, 60);
        check(events_of[type_of("move")] == 0, "a move to a full host");
        check(events_of[type_of("alert")] >= 2, "nobody was told about it");

        /* The noisy one is limited first, and moves only if that is not
         * enough. */
        now = 1000000;
        start(&s, MODE_AUTO);
        make_light(&s);
        run(&s, &now, 30);
        prepare_fault(&s, K_NOISY, 0, now);
        for (int i = 0; i < 90 && !events_of[type_of("limit")]; i++)
            step(&s, &now);
        check(events_of[type_of("limit")] == 1, "no limit");
        check(events_of[type_of("move")] == 0, "it moved at once");

        /* Moves that do not help */
        now = 1000000;
        start(&s, MODE_AUTO);
        make_light(&s);
        run(&s, &now, 30);
        prepare_fault(&s, K_DISK, 2, now);
        for (int i = 0; i < 24; i++)
            s.vm[i].disk = s.vm[i].id ? 20 : 0;
        run(&s, &now, 12);
        bool began = events_of[type_of("move")] > 0;
        for (int i = 0; i < 24; i++)
            s.vm[i].cursed = began && events_of[type_of("move")] >= 2;
        run(&s, &now, 60);
        if (s.vm[0].cursed)
            check(policy.halted && events_of[type_of("stopped")] == 1,
                  "it did not stop");
        unsigned long long before = events_of[type_of("move")];
        if (policy.halted) {
            run(&s, &now, 700);
            check(events_of[type_of("move")] == before, "it went on");
        }
    }
}

/* ---- Text that a host may send ------------------------------------------- */

static void test_format(unsigned count)
{
    struct sim s;
    long long now = 1000000;
    start(&s, MODE_AUTO);
    run(&s, &now, 5);
    char text[8192], again[8192];
    static struct host_measure back;
    for (int h = 0; h < HOSTS; h++) {
        FILE *f = fmemopen(text, sizeof text, "w");
        measure_print(f, &hosts[h].now);
        fclose(f);
        check(measure_parse(text, &back), "its own text is refused");
        f = fmemopen(again, sizeof again, "w");
        measure_print(f, &back);
        fclose(f);
        check(strcmp(text, again) == 0, "a report changed on its way");
    }
    /* Damage must not lead to a crash, or to numbers that make no sense. */
    unsigned refused = 0;
    size_t size = strlen(text);
    for (unsigned i = 0; i < count; i++) {
        memcpy(again, text, size + 1);
        for (unsigned j = 0; j < 1 + i % 3; j++)
            again[(size_t)(uniform() * (double)size)] =
                (char)(uniform() < 0.5 ? '0' + random() % 10
                                       : 1 + random() % 255);
        if (!measure_parse(again, &back)) {
            refused++;
            continue;
        }
        check(back.cpus >= 1 && back.memory_mb >= 1 &&
              back.vm_count <= DETECT_VMS, "damaged text was taken");
        hosts[0].now = back;
        now += 1000;
        for (int h = 0; h < HOSTS; h++)
            hosts[h].measured_ms = now;
        rules_step(hosts, HOSTS, &limits, now);
        policy_step(&policy, hosts, HOSTS, &limits, now);
    }
    printf("      %u damaged reports: %u refused, none did any harm\n", count,
           refused);
}

int main(int argc, char **argv)
{
    unsigned seed = argc > 1 ? (unsigned)atoi(argv[1]) : 1;
    unsigned episodes = argc > 2 ? (unsigned)atoi(argv[2]) : 200;
    srandom(seed);
    const char *only = getenv("ONLY");
    if (getenv("MODEL") && !(model = model_read(getenv("MODEL")))) {
        printf("%s is not a model\n", getenv("MODEL"));
        return 1;
    }
    if (only) {
        if (*only == 'h') test_healthy(1); else test_policy(3);
        return 0;
    }
    test_format(100 * episodes);
    test_verdicts(episodes);
    test_policy(episodes);
    test_healthy(1 + episodes / 40);
    if (failed)
        printf("      %u checks failed\n", failed);
    return failed != 0;
}
