/*
 * Gives recorded reports to the real rules, as if they came in just now. So
 * different models and limits can be compared on exactly the same data, within
 * seconds.
 *
 *   replay REPORTS.log [--model FILE] [--signals] [NAME=VALUE ...]
 *
 * NAME=VALUE changes a limit, as in limits.json. For each second and host, it
 * prints the verdict. "threshold" and "peers" are what two simpler methods
 * would say: fixed limits, and only a comparison with the other hosts.
 *
 *   V TIME HOST VERDICT RESOURCE THRESHOLD PEERS
 *   S TIME HOST VM ESTIMATE SLOW [SIGNALS...]     (SLOW: what the rules say)
 */
#include "detect.h"

#include <stdlib.h>
#include <string.h>

static const char *const resource_names[RESOURCES] = {
    "disk", "stall", "network", "loss", "memory", "cpu",
};
static struct detect_host hosts[DETECT_HOSTS];
static struct limits limits;
static bool show_signals;
static unsigned over[DETECT_HOSTS];          /* a fixed limit, one bit each */

static bool often(unsigned bits)
{
    return __builtin_popcount(bits & 31) >= 3;
}

static bool above_limit(const struct host_measure *m)
{
    long long run = 0, wait = 0;
    for (unsigned i = 0; i < m->vm_count; i++) {
        run += m->vm[i].run_pm;
        wait += m->vm[i].wait_pm;
    }
    return m->disk_us >= limits.disk_us || m->disk_worst_us >= limits.stall_us ||
           m->net_us >= limits.net_us || m->lost_pm >= limits.lost_pm ||
           m->memory_pressure_pm >= limits.memory_pm ||
           (wait >= 150 && wait * 1000 >= limits.wait_pm * (run + wait));
}

static void step(long long now)
{
    double x[SIGNALS];
    const struct model *model = limits.model;
    rules_step(hosts, DETECT_HOSTS, &limits, now);
    for (unsigned i = 0; i < DETECT_HOSTS; i++) {
        const struct detect_host *h = &hosts[i];
        if (!h->name[0])
            continue;
        bool peers = h->abnormal[STALL] & 1;
        for (unsigned r = 0; r < RESOURCES; r++)
            peers = peers || often(h->abnormal[r]);
        over[i] = over[i] << 1 | above_limit(&h->now);
        printf("V %lld %s %d %s %d %d\n", now, h->name, (int)h->verdict.kind,
               resource_names[h->verdict.resource], often(over[i]), peers);
        if (!model && show_signals)
            model_remember(&hosts[i], (unsigned)(now / 1000));
        for (unsigned v = 0; v < h->now.vm_count; v++) {
            if (!show_signals && !model)
                break;
            printf("S %lld %s %s %.4f %d", now, h->name, h->now.vm[v].name,
                   h->vm[v].slowdown, rules_vm_is_slow(h, h->now.vm[v].id));
            if (show_signals) {
                model_signals(hosts, DETECT_HOSTS, i, v, x);
                for (unsigned s = 0; s < SIGNALS; s++)
                    printf(" %.17g", x[s]);
            }
            putchar('\n');
        }
    }
}

int main(int argc, char **argv)
{
    static char line[4096], report[65536];
    size_t size = 0;
    char name[64] = "", next[64];
    long long time = 0, now = 0, second = 0;
    limits = normal_limits;
    FILE *f = argc > 1 ? fopen(argv[1], "re") : NULL;
    for (int i = 2; f && i < argc; i++) {
        char *value = strchr(argv[i], '=');
        if (strcmp(argv[i], "--signals") == 0) {
            show_signals = true;
        } else if (strcmp(argv[i], "--names") == 0) {
            for (unsigned s = 0; s < SIGNALS; s++)
                puts(signal_names[s]);
            return 0;
        } else if (strcmp(argv[i], "--model") == 0 && i + 1 < argc) {
            limits.model = model_read(argv[++i]);
            if (!limits.model) {
                fprintf(stderr, "replay: %s is not a model\n", argv[i]);
                return 1;
            }
        } else if (value) {
            *value = '\0';
            if (!limits_set(&limits, argv[i], atoll(value + 1))) {
                fprintf(stderr, "replay: no such limit: %s\n", argv[i]);
                return 1;
            }
        }
    }
    if (!f) {
        fprintf(stderr, "usage: replay REPORTS.log [--model FILE] "
                        "[--signals] [NAME=VALUE ...]\n");
        return 2;
    }
    for (bool more = true; more;) {
        more = fgets(line, sizeof line, f) != NULL;
        bool head = more && sscanf(line, "R %lld %63s", &time, next) == 2;
        if (!more || head) {                 /* the last report is complete */
            struct host_measure m;
            unsigned i = 0;
            while (i < DETECT_HOSTS && hosts[i].name[0] &&
                   strcmp(hosts[i].name, name) != 0)
                i++;
            if (name[0] && i < DETECT_HOSTS && measure_parse(report, &m)) {
                snprintf(hosts[i].name, sizeof hosts[i].name, "%.32s", name);
                hosts[i].now = m;
                hosts[i].online = true;
                hosts[i].measured_ms = now;
            }
            size = 0;
            report[0] = '\0';
            snprintf(name, sizeof name, "%s", next);
            now = time;
            if (more && now / 1000 != second) {
                second = now / 1000;
                step(now);
            }
        } else if (size + strlen(line) < sizeof report) {
            strcpy(report + size, line);
            size += strlen(line);
        }
    }
    return 0;
}
