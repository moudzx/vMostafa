/*
 * How many times slower is this VM than it should be? A forest of decision
 * trees estimates it, from what can be seen from outside. ml/train.py has
 * trained it with real response times. This file only walks its trees.
 *
 * The model is a text file:
 *
 *   vmm-model 1 KIND SIGNALS TREES
 *   signal NAME LOWEST HIGHEST       as seen in training, one per signal
 *   tree NODES                       (KIND is "forest")
 *   SIGNAL LIMIT LEFT RIGHT          go left if signal <= limit
 *   -1 VALUE 0 0                     the end: the logarithm of the slowdown
 *   weight VALUE MIDDLE              (KIND is "linear"), one per signal
 *   base VALUE
 *   checksum NUMBER                  of all bytes before this line
 */
#include "detect.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define MOST_NODES 2047                      /* of one tree */
#define MOST_TREES 500
#define MARGIN     1.0                       /* so far outside is still fine */

struct node { int signal, left, right; double value; };
struct model {
    double low[SIGNALS], high[SIGNALS], weight[SIGNALS], middle[SIGNALS], base;
    bool linear;
    unsigned trees, start[MOST_TREES];
    struct node *nodes;
};

const char *const signal_names[SIGNALS] = {
#define SIGNAL(name) #name,
    ALL_SIGNALS
#undef SIGNAL
};

/* ---- From measurements to signals ---------------------------------------- */

static double lg(double value)               /* small and large ones alike */
{
    return log2(1 + (value > 0 ? value : 0));
}

static double ratio(double value, double normal, double least)
{
    return log2((value + least) / (normal + least));
}

static int compare_ints(const void *a, const void *b)
{
    const int *x = a, *y = b;
    return (*x > *y) - (*x < *y);
}

/* What the other hosts have. If there are none: the same. */
static double middle_of_others(const struct detect_host *hosts, unsigned count,
                               unsigned self, size_t field)
{
    int values[DETECT_HOSTS];
    unsigned n = 0;
    for (unsigned i = 0; i < count && i < DETECT_HOSTS; i++) {
        if (i == self || !hosts[i].name[0] || !hosts[i].online ||
            hosts[i].now.cpus == 0)
            continue;
        int value = *(const int *)(const void *)((const char *)&hosts[i].now +
                                                 field);
        if (value >= 0)
            values[n++] = value;
    }
    if (n == 0)
        return *(const int *)(const void *)((const char *)&hosts[self].now +
                                            field);
    qsort(values, n, sizeof values[0], compare_ints);
    return n % 2 ? values[n / 2] : (values[n / 2 - 1] + values[n / 2]) / 2.0;
}

static int most_of(const int *values)
{
    int most = 0;
    for (unsigned i = 0; i < RECENT; i++)
        most = values[i] > most ? values[i] : most;
    return most;
}

void model_signals(const struct detect_host *hosts, unsigned count,
                   unsigned host, unsigned vm, double *x)
{
    const struct detect_host *h = &hosts[host];
    const struct host_measure *m = &h->now;
    const struct vm_measure *v = &m->vm[vm];
    const struct vm_state *s = &h->vm[vm];
    double other_wait = 0, other_disk = 0, other_run = 0;
    for (unsigned i = 0; i < m->vm_count; i++) {
        if (i == vm)
            continue;
        other_wait += m->vm[i].wait_pm;
        other_run += m->vm[i].run_pm;
        other_disk += m->vm[i].disk_kb;
    }
#define OTHERS(field) middle_of_others(hosts, count, host, \
                                       offsetof(struct host_measure, field))
    x[vm_run] = v->run_pm;
    x[vm_wait] = v->wait_pm;
    x[vm_wait_part] = 1000.0 * v->wait_pm / (v->run_pm + v->wait_pm + 20);
    x[vm_held] = v->held_pm;
    x[vm_exits] = lg(v->exits);
    x[vm_requests] = lg(v->requests);
    x[vm_disk_kb] = lg(v->disk_kb);
    x[vm_disk_us] = lg(v->disk_us);
    x[vm_disk_worst] = lg(v->disk_worst_us);
    x[vm_disk_recent] = lg(most_of(s->worst));
    x[vm_flushes] = lg(v->flushes);
    x[vm_flush_us] = lg(v->flush_us);
    x[vm_packets] = lg(v->packets);
    x[vm_net_kb] = lg(v->net_kb);
    x[vm_faults] = lg(v->faults);
    x[vm_swapped] = v->memory_mb > 0 ? 1000.0 * v->swapped_mb / v->memory_mb
                                     : 0;
    x[vm_packets_change] = ratio(v->packets, s->usual[0], 5);
    x[vm_run_change] = ratio(v->run_pm, s->usual[1], 10);
    x[vm_requests_change] = ratio(v->requests, s->usual[2], 5);
    x[others_wait] = other_wait;
    x[others_run] = other_run;
    x[others_disk_kb] = lg(other_disk);
    x[host_used] = m->used_pm;
    x[host_late] = lg(m->late_us);
    x[host_cpu_pressure] = m->cpu_pressure_pm;
    x[host_memory_pressure] = m->memory_pressure_pm;
    x[host_disk_us] = lg(m->disk_us);
    x[host_disk_recent] = lg(most_of(h->worst));
    x[host_net_us] = lg(m->net_us);
    x[host_lost] = m->lost_pm;
    x[more_disk_us] = ratio(m->disk_us, OTHERS(disk_us), 50);
    x[more_net_us] = ratio(m->net_us, OTHERS(net_us), 20);
    x[more_late] = ratio(m->late_us, OTHERS(late_us), 50);
    x[more_lost] = m->lost_pm - OTHERS(lost_pm);
    x[more_memory_pressure] = m->memory_pressure_pm -
                              OTHERS(memory_pressure_pm);
#undef OTHERS
}

void model_remember(struct detect_host *h, unsigned second)
{
    h->worst[second % RECENT] = h->now.disk_worst_us;
    for (unsigned i = 0; i < h->now.vm_count; i++) {
        const struct vm_measure *v = &h->now.vm[i];
        struct vm_state *s = &h->vm[i];
        const double now[3] = { v->packets, v->run_pm, v->requests };
        s->worst[second % RECENT] = v->disk_worst_us;
        /* About the last half minute. At first, the average of all. */
        s->seen += s->seen < 30;
        for (unsigned j = 0; j < 3 && !v->busy; j++)
            s->usual[j] += (now[j] - s->usual[j]) / s->seen;
    }
}

/* ---- The estimate -------------------------------------------------------- */

double model_estimate(const struct model *m, const double *x)
{
    double sum = 0;
    for (unsigned i = 0; i < SIGNALS; i++)
        if (!(x[i] >= m->low[i] - MARGIN * (fabs(m->low[i]) > 25 ? 25 : 1) &&
              x[i] <= m->high[i] + MARGIN * (fabs(m->high[i]) > 25 ? 25 : 1)))
            return 0;                        /* never seen: do not guess */
    if (m->linear) {
        sum = m->base;
        for (unsigned i = 0; i < SIGNALS; i++)
            sum += m->weight[i] * (x[i] - m->middle[i]);
        return exp2(sum > 20 ? 20 : sum < -20 ? -20 : sum);
    }
    for (unsigned t = 0; t < m->trees; t++) {
        const struct node *n = &m->nodes[m->start[t]];
        while (n->signal >= 0)
            n = &m->nodes[m->start[t] +
                          (unsigned)((float)x[n->signal] <= n->value
                                         ? n->left : n->right)];
        sum += n->value;
    }
    return exp2(sum / m->trees);
}

/* ---- Reading it. The file may be damaged in any way. --------------------- */

static bool next_line(char **text, char **line)
{
    char *end = strchr(*text, '\n');
    if (!end)
        return false;
    *line = *text;
    *end = '\0';
    *text = end + 1;
    return true;
}

static bool sane(double value)
{
    return isfinite(value) && fabs(value) < 1e12;
}

static bool read_tree(struct model *m, char **text, unsigned *used)
{
    char *line;
    unsigned nodes;
    int end = 0;
    if (!next_line(text, &line) ||
        sscanf(line, "tree %u%n", &nodes, &end) != 1 || line[end] ||
        nodes < 1 || nodes > MOST_NODES)
        return false;
    struct node *more = realloc(m->nodes, (*used + nodes) * sizeof *more);
    if (!more)
        return false;
    m->nodes = more;
    m->start[m->trees++] = *used;
    for (unsigned i = 0; i < nodes; i++) {
        struct node *n = &m->nodes[*used + i];
        if (!next_line(text, &line) ||
            sscanf(line, "%d %lf %d %d%n", &n->signal, &n->value, &n->left,
                   &n->right, &end) != 4 || line[end] || !sane(n->value) ||
            n->signal < -1 || n->signal >= SIGNALS)
            return false;
        /* Always forwards, so that no walk can go in a circle. */
        if (n->signal >= 0 &&
            (n->left <= (int)i || n->left >= (int)nodes ||
             n->right <= (int)i || n->right >= (int)nodes))
            return false;
    }
    *used += nodes;
    return true;
}

static bool read_model(struct model *m, char *text, size_t size)
{
    char *line, name[64], kind[16];
    unsigned signals, trees, used = 0;
    unsigned long long said, sum = 14695981039346656037ull;
    int end = 0;
    char *last = NULL;
    for (char *p = text; (p = strstr(p, "\nchecksum ")); p++)
        last = p + 1;
    if (strlen(text) != size || !last ||
        sscanf(last, "checksum %llu%n", &said, &end) != 1 ||
        strcmp(last + end, "\n") != 0)
        return false;
    for (const char *p = text; p < last; p++)
        sum = (sum ^ (unsigned char)*p) * 1099511628211ull;
    if (sum != said)
        return false;
    *last = '\0';
    if (!next_line(&text, &line) ||
        sscanf(line, "vmm-model 1 %15s %u %u%n", kind, &signals, &trees,
               &end) != 3 || line[end] || signals != SIGNALS ||
        trees > MOST_TREES)
        return false;
    m->linear = strcmp(kind, "linear") == 0;
    if (!m->linear && (strcmp(kind, "forest") != 0 || trees == 0))
        return false;
    for (unsigned i = 0; i < SIGNALS; i++)
        if (!next_line(&text, &line) ||
            sscanf(line, "signal %63s %lf %lf%n", name, &m->low[i],
                   &m->high[i], &end) != 3 || line[end] ||
            strcmp(name, signal_names[i]) != 0 || !sane(m->low[i]) ||
            !sane(m->high[i]))
            return false;
    if (m->linear) {
        for (unsigned i = 0; i < SIGNALS; i++)
            if (!next_line(&text, &line) ||
                sscanf(line, "weight %lf %lf%n", &m->weight[i], &m->middle[i],
                       &end) != 2 || line[end] || !sane(m->weight[i]) ||
                !sane(m->middle[i]))
                return false;
        return next_line(&text, &line) &&
               sscanf(line, "base %lf%n", &m->base, &end) == 1 &&
               !line[end] && sane(m->base) && !*text;
    }
    while (trees-- > 0)
        if (!read_tree(m, &text, &used))
            return false;
    return !*text;
}

struct model *model_read(const char *path)
{
    struct model *m = calloc(1, sizeof *m);
    FILE *f = fopen(path, "re");
    char *text = NULL;
    size_t size = 0;
    bool ok = false;
    if (m && f && fseek(f, 0, SEEK_END) == 0) {
        long end = ftell(f);
        if (end > 0 && end < 64l * 1024 * 1024) {
            size = (size_t)end;
            rewind(f);
            text = malloc(size + 1);
            if (text && fread(text, 1, size, f) == size) {
                text[size] = '\0';
                ok = read_model(m, text, size);
            }
        }
    }
    free(text);
    if (f)
        fclose(f);
    if (!ok) {
        model_free(m);
        return NULL;
    }
    return m;
}

void model_free(struct model *m)
{
    if (m)
        free(m->nodes);
    free(m);
}
