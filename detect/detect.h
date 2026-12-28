/*
 * Which host is sick, and what to do about it.
 *
 *   measure.c   what a host has measured, as text for the controller
 *   model.c     how much slower is a VM? An estimate, learned from examples
 *   rules.c     from measurements to a verdict for each host
 *   policy.c    from verdicts to moves, within strict limits
 *
 * None of them looks at a clock, a file or a network. Everything they know is
 * given to them. So tests can try thousands of situations within seconds.
 */
#ifndef DETECT_H
#define DETECT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define DETECT_NAME  32
#define DETECT_VMS   32
#define DETECT_HOSTS 32
#define DETECT_ORDERS 4                      /* at once, for one host */
#define UNKNOWN      (-1)
#define RECENT       6                       /* seconds */

/* ---- Measurements -------------------------------------------------------- */

/* The averages of the last two seconds. "pm" is per mille: 1000 is all. */
struct vm_measure {
    long long id;
    char name[DETECT_NAME + 1];
    int  busy;                               /* COUNTERS_PAUSED and so on */
    int  memory_mb;
    int  limit;                              /* percent of a CPU, or 0 */
    int  run_pm;                             /* how much of the time it ran */
    int  wait_pm;                            /* ... wanted to, but had to wait */
    int  held_pm;                            /* ... was held by its limit */
    int  exits;                              /* per second, as all below */
    int  requests, disk_kb;
    int  disk_us;                            /* one request, on average */
    int  disk_worst_us;                      /* maybe still going on */
    int  packets, net_kb, dropped;
    int  full;                               /* it takes no packets */
    int  faults;                             /* memory that came back from the
                                              * swap space */
    int  swapped_mb;                         /* memory that is still there */
    int  flushes, flush_us;                  /* "save everything" to the disk */
};
enum order_state { ORDER_NONE, ORDER_RUNNING, ORDER_DONE, ORDER_FAILED };
struct order_report {
    long long id;
    int  state;
    char text[160];                          /* why it failed */
};
struct host_measure {
    int  cpus;
    int  used_pm;                            /* of all its processors */
    int  late_us;                            /* how long a program that has
                                              * something to do must wait */
    int  cpu_pressure_pm, memory_pressure_pm;
    int  memory_mb, free_mb;
    int  disk_us, disk_worst_us;             /* a small read. Or UNKNOWN */
    int  net_us;                             /* to the nearest host */
    int  lost_pm;                            /* on the best way out */
    int  net_count;                          /* how many packets say so */
    int  missed_pm;                          /* samples that came too late */
    unsigned vm_count;
    struct vm_measure vm[DETECT_VMS];
    struct order_report order[DETECT_ORDERS];
};
void measure_print(FILE *f, const struct host_measure *m);
/* False if anything is wrong with it. */
bool measure_parse(const char *text, struct host_measure *m);

/* ---- Verdicts ------------------------------------------------------------ */

enum resource { DISK, STALL, NETWORK, LOSS, MEMORY, CPU, RESOURCES };
enum verdict_kind {
    NO_DATA,                                 /* it does not report */
    HEALTHY,
    SICK,                                    /* the host. Its VMs should go */
    NOISY,                                   /* one VM takes too much */
    FULL,                                    /* more work than processors */
    VM_PROBLEM,                              /* only one VM is slow */
    SHARED,                                  /* most hosts have it */
    UNSURE,                                  /* the signals disagree */
    VERDICTS
};
extern const char *const verdict_names[VERDICTS];

/* What counts as abnormal. All of it can be changed, see limits_set. */
struct limits {
    int factor;                              /* times as much as normal */
    int disk_us, stall_us, net_us, lost_pm, memory_pm, wait_pm;  /* and this
                                              * much more than normal */
    int disk_most_us, net_most_us;           /* without anything to compare */
    int host_moves, cluster_moves;
    int stay_s;                              /* after an automatic move */
    int free_pm;                             /* of the memory at its new host */
    int settle_s;                            /* until we ask: did it help? */
    int retry_s;                             /* after a move that failed */
    int record;                              /* 1: keep all reports in a file */
    int slow_pm;                             /* so slow is slow: 1500 is 1.5 x */
    int mild_pm;                             /* a signal counts from this part
                                              * of its limit, if the model says
                                              * that the VMs are slow */
    int use_model;                           /* 0: no, 1: only show what it says,
                                              * 2: it helps to decide */
    const struct model *model;               /* NULL: only the rules */
};
extern const struct limits normal_limits;
/* Returns false if there is no such limit, or if it makes no sense. */
bool limits_set(struct limits *l, const char *name, long long value);
const char *limits_name(unsigned index);     /* NULL after the last one */
long long limits_get(const struct limits *l, unsigned index);

struct verdict {
    enum verdict_kind kind;
    enum resource resource;
    char vm[DETECT_NAME + 1];                /* the noisy or the slow one */
    long long vm_id;
    unsigned lines;
    char evidence[4][200];                   /* in plain words */
};
struct vm_state {
    long long id;
    unsigned  slow[RESOURCES];               /* one bit per second */
    unsigned  held, full;
    int       worst[RECENT];                 /* for the model */
    double    usual[3];
    unsigned  seen;
    double    slowdown;                      /* 0: not known */
    unsigned  slower;                        /* one bit per second */
};
struct detect_host {
    char      name[DETECT_NAME + 1];         /* "" : nobody */
    bool      online;                        /* it says hello */
    long long measured_ms;                   /* when "now" arrived */
    struct host_measure now;

    struct verdict verdict;
    long long since_ms;
    /* Only rules.c uses the rest. */
    struct verdict next;                     /* must be seen twice */
    unsigned  abnormal[RESOURCES], shared[RESOURCES], full;
    int       normal[RESOURCES];             /* what it usually has */
    bool      standing;
    long long moving_ms;                     /* a VM left, or was saved */
    long long stall_ms[3];                   /* the last three */
    int       stall_us;
    int       worst[RECENT];                 /* for the model */
    struct vm_state vm[DETECT_VMS];
};
/* Call this once per second. */
void rules_step(struct detect_host *hosts, unsigned count,
                const struct limits *limits, long long now_ms);
/* Somebody has repaired this host: look at it with fresh eyes. */
void rules_forget(struct detect_host *h, long long now_ms);
bool rules_vm_is_slow(const struct detect_host *h, long long vm);
bool rules_vm_lacks(const struct detect_host *h, long long vm, enum resource r);

/* ---- The model ----------------------------------------------------------- */

/* What it sees of a VM. "more" is compared with the other hosts, and "change"
 * with the last half minute. There are no names of VMs, apps or hosts. */
#define ALL_SIGNALS                                                          \
    SIGNAL(vm_run) SIGNAL(vm_wait) SIGNAL(vm_wait_part) SIGNAL(vm_held)      \
    SIGNAL(vm_exits) SIGNAL(vm_requests) SIGNAL(vm_disk_kb)                  \
    SIGNAL(vm_disk_us) SIGNAL(vm_disk_worst) SIGNAL(vm_disk_recent)          \
    SIGNAL(vm_flushes) SIGNAL(vm_flush_us) SIGNAL(vm_packets)                \
    SIGNAL(vm_net_kb) SIGNAL(vm_faults) SIGNAL(vm_swapped)                   \
    SIGNAL(vm_packets_change) SIGNAL(vm_run_change)                          \
    SIGNAL(vm_requests_change) SIGNAL(others_wait) SIGNAL(others_run)        \
    SIGNAL(others_disk_kb) SIGNAL(host_used) SIGNAL(host_late)               \
    SIGNAL(host_cpu_pressure) SIGNAL(host_memory_pressure)                   \
    SIGNAL(host_disk_us) SIGNAL(host_disk_recent) SIGNAL(host_net_us)        \
    SIGNAL(host_lost) SIGNAL(more_disk_us) SIGNAL(more_net_us)               \
    SIGNAL(more_late) SIGNAL(more_lost) SIGNAL(more_memory_pressure)
enum signal_index {
#define SIGNAL(name) name,
    ALL_SIGNALS
#undef SIGNAL
    SIGNALS
};
extern const char *const signal_names[SIGNALS];
struct model;
/* NULL if the file is missing, or damaged, or made for another version. */
struct model *model_read(const char *path);
void model_free(struct model *m);
void model_signals(const struct detect_host *hosts, unsigned count,
                   unsigned host, unsigned vm, double *signals);
/* Once per second, after model_signals */
void model_remember(struct detect_host *h, unsigned second);
/* How many times slower it is. 0 if it has never seen anything like that. */
double model_estimate(const struct model *m, const double *signals);

/* ---- What to do ---------------------------------------------------------- */

enum mode { MODE_OFF, MODE_ADVISE, MODE_AUTO, MODES };
extern const char *const mode_names[MODES];

struct order {
    long long id;                            /* 0: this place is free */
    enum { MOVE_VM, LIMIT_VM } what;
    long long vm;
    char      name[DETECT_NAME + 1], from[DETECT_NAME + 1],
              to[DETECT_NAME + 1];
    int       percent, memory_mb, run_pm;
    enum resource why;
    long long since_ms;
    bool      seen;                          /* the host has reported it */
};
struct vm_past {                             /* about VMs, not about hosts */
    long long vm;
    long long moved_ms;                      /* automatically, 0: never */
    long long failed_ms;
    unsigned  failures;                      /* in a row */
    long long check_ms;                      /* did it help? 0: known */
    enum resource why;
    bool      limited;
    long long limited_ms;
    char      to[DETECT_NAME + 1];
};
struct mark {
    char      host[DETECT_NAME + 1];         /* "" : free */
    bool      leave;                         /* its VMs are being moved */
    enum resource why;
    long long told_ms;                       /* that there is no room */
};
struct policy {
    enum mode mode;
    bool      halted;                        /* two moves did not help */
    unsigned  useless;                       /* moves in a row */
    long long last_order;
    struct order   order[DETECT_HOSTS];
    struct vm_past past[DETECT_VMS * 2];
    struct mark    mark[DETECT_HOSTS];
    struct { enum verdict_kind kind; char vm[DETECT_NAME + 1]; }
                   told[DETECT_HOSTS];       /* the last verdict we wrote */

    /* What happened. "vm" and "text" may be "". */
    void (*event)(void *context, const char *type, const char *host,
                  const char *vm, const char *text);
    void (*marked)(void *context, const char *host, bool sick);
    void (*moved)(void *context, long long vm, long long now_ms);
    void *context;
};
void policy_step(struct policy *p, struct detect_host *hosts, unsigned count,
                 const struct limits *limits, long long now_ms);
/* The next thing that this host has to do, or NULL. */
const struct order *policy_order(const struct policy *p,
                                 const struct detect_host *h);
bool policy_is_marked(const struct policy *p, const char *host);
void policy_mark(struct policy *p, const char *host, bool sick);
void policy_set_mode(struct policy *p, enum mode mode);
void policy_remember_move(struct policy *p, long long vm, long long when_ms);

#endif
