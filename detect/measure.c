/* See detect.h. One line for the host, one for each VM and each order. */
#include "detect.h"

#include <string.h>

void measure_print(FILE *f, const struct host_measure *m)
{
    fprintf(f, "H %d %d %d %d %d %d %d %d %d %d %d %d %d\n", m->cpus,
            m->used_pm, m->late_us, m->cpu_pressure_pm, m->memory_pressure_pm,
            m->memory_mb, m->free_mb, m->disk_us, m->disk_worst_us, m->net_us,
            m->lost_pm, m->net_count, m->missed_pm);
    for (unsigned i = 0; i < m->vm_count; i++) {
        const struct vm_measure *v = &m->vm[i];
        fprintf(f, "V %lld %s %d %d %d %d %d %d %d %d %d %d %d %d %d %d %d "
                   "%d %d %d %d\n", v->id, v->name, v->busy, v->memory_mb, v->limit,
                v->run_pm, v->wait_pm, v->held_pm, v->exits, v->requests,
                v->disk_kb, v->disk_us, v->disk_worst_us, v->packets,
                v->net_kb, v->dropped, v->full, v->faults, v->swapped_mb,
                v->flushes, v->flush_us);
    }
    for (unsigned i = 0; i < DETECT_ORDERS; i++)
        if (m->order[i].id)
            fprintf(f, "O %lld %d %.159s\n", m->order[i].id,
                    m->order[i].state, m->order[i].text);
}

static bool in_range(int value, int least)
{
    return value >= least && value <= 2000000000;
}

static bool parse_host(const char *line, struct host_measure *m)
{
    int end = 0;
    return sscanf(line, "H %d %d %d %d %d %d %d %d %d %d %d %d %d%n", &m->cpus,
                  &m->used_pm, &m->late_us, &m->cpu_pressure_pm,
                  &m->memory_pressure_pm, &m->memory_mb, &m->free_mb,
                  &m->disk_us, &m->disk_worst_us, &m->net_us, &m->lost_pm,
                  &m->net_count, &m->missed_pm, &end) == 13 && !line[end] &&
           in_range(m->cpus, 1) && m->cpus <= 100000 &&
           in_range(m->used_pm, 0) && in_range(m->late_us, 0) &&
           in_range(m->cpu_pressure_pm, 0) &&
           in_range(m->memory_pressure_pm, 0) && in_range(m->memory_mb, 1) &&
           in_range(m->free_mb, 0) && in_range(m->disk_us, UNKNOWN) &&
           in_range(m->disk_worst_us, UNKNOWN) &&
           in_range(m->net_us, UNKNOWN) && in_range(m->lost_pm, 0) &&
           in_range(m->net_count, 0) && in_range(m->missed_pm, 0);
}

static bool parse_vm(const char *line, struct vm_measure *v)
{
    int end = 0;
    if (sscanf(line, "V %lld %32s %d %d %d %d %d %d %d %d %d %d %d %d %d %d "
                     "%d %d %d %d %d%n", &v->id, v->name, &v->busy, &v->memory_mb,
               &v->limit, &v->run_pm, &v->wait_pm, &v->held_pm, &v->exits,
               &v->requests, &v->disk_kb, &v->disk_us, &v->disk_worst_us,
               &v->packets, &v->net_kb, &v->dropped, &v->full,
               &v->faults, &v->swapped_mb, &v->flushes, &v->flush_us, &end) != 21 || line[end] || v->id < 0)
        return false;
    const int all[] = { v->busy, v->memory_mb, v->limit, v->run_pm,
                        v->wait_pm, v->held_pm, v->exits, v->requests,
                        v->disk_kb, v->disk_us, v->disk_worst_us, v->packets,
                        v->net_kb, v->dropped, v->full, v->faults,
                        v->swapped_mb, v->flushes, v->flush_us };
    for (unsigned i = 0; i < sizeof all / sizeof all[0]; i++)
        if (!in_range(all[i], 0))
            return false;
    for (const char *p = v->name; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
              (*p >= '0' && *p <= '9') || *p == '-' || *p == '_'))
            return false;
    return true;
}

bool measure_parse(const char *text, struct host_measure *m)
{
    unsigned orders = 0;
    bool host = false;
    memset(m, 0, sizeof *m);
    while (*text) {
        char line[512];
        size_t n = strcspn(text, "\n");
        if (text[n] != '\n' || n >= sizeof line)
            return false;
        memcpy(line, text, n);
        line[n] = '\0';
        text += n + 1;
        if (line[0] == 'H' && !host) {
            if (!parse_host(line, m))
                return false;
            host = true;
        } else if (line[0] == 'V' && m->vm_count < DETECT_VMS) {
            if (!parse_vm(line, &m->vm[m->vm_count++]))
                return false;
        } else if (line[0] == 'O' && orders < DETECT_ORDERS) {
            struct order_report *o = &m->order[orders++];
            int start = 0;
            if (sscanf(line, "O %lld %d%n", &o->id, &o->state, &start) != 2 ||
                o->id <= 0 || o->state < ORDER_RUNNING ||
                o->state > ORDER_FAILED || line[start] != ' ')
                return false;
            for (const char *p = line + start; *p; p++)
                if ((unsigned char)*p < 0x20)
                    return false;
            snprintf(o->text, sizeof o->text, "%s", line + start + 1);
        } else {
            return false;
        }
    }
    return host;
}
