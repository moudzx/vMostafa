/*
 * "vmostafa lab setup": a complete lab with one command, or with one form in the
 * window. It starts the hosts, creates VMs that have something to do, and
 * plans who will be sick.
 *
 * All limits are checked here, once, for the terminal and for the page: first
 * each value alone, then whether they fit together and into this computer.
 *
 * Only "vmostafa lab up" needs root rights. So this program runs without them, and
 * asks for them through "sudo" at a terminal, or through the password window
 * of the desktop. It never sees the password.
 */
#define _GNU_SOURCE
#include "cli.h"
#include "cluster.h"
#include "jobs.h"
#include "lab.h"

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LEAST_MB     256                     /* memory of a host */
#define SPARE_MB     128                     /* of a host, for everything else */
#define FREE_MB      512                     /* of this computer */
#define FREE_DISK_MB 1024                    /* where the lab is */
#define ROOM         20                      /* % of a host, after a move */
#define MOST_EACH    16                      /* VMs on one host */
#define MOST_WAIT    3600                    /* seconds */
#define MOST_LENGTH  86400
#define DEMO         "demo-"
#define WORK_DISK_NAME DEMO "work"
#define DEMO_VMS     "demo.list"
#define DEMO_DISKS   "demo.disks"            /* copies of an image */
#define APP_MB       512                     /* memory of a VM with an app */
#define APP_DISK_MB  512                     /* what it may write */
#define APP_CPU      10                      /* % */
#define APPS_WAIT    240                     /* seconds, until all answer */
#define APPS_IMAGE   "debian.img"
#define APPS_READY   "vmm apps: ready"
#define APPS_SIZE    65536                   /* of their script, as a disk */
#define MASK         " systemd.mask="
#define NO_WEB       MASK "nginx.service"
#define NO_DATABASE  MASK "postgresql.service"
#define NO_CACHE     MASK "redis-server.service"

/* The VMs all start the normal guest. Their work is in one small disk that
 * they share, read-only. They pause again and again, so that this computer
 * stays usable. A CPU limit would do that, too, but a VM that always wants more
 * than its limit is a "VM problem", on hosts that should look healthy. */
struct work {
    const char *name, *script, *text;
    unsigned    memory_mb, cpu;              /* cpu: about what it uses, in % */
    bool        network;
    const char *without;                     /* only for real apps: what must
                                              * not start */
};
static const struct work works[LAB_WORKS] = {
    /* It reads from its disk, and talks over the network, a few times each
     * second. Everything that is slow is felt here. */
    [WORK_DISK] = { "disk", "disk.sh",
        "ping " NET_PREFIX "1 >/dev/null &\n"
        "(while :; do ping -c 1 -W 1 " NET_PREFIX "1 >/dev/null; sleep 0.2; "
        "done) &\n"
        "i=0\n"
        "while :; do\n"
        "    i=$(((i * 5 + 1) % 4096))\n"
        "    dd if=/dev/vda of=/dev/null bs=4k count=1 skip=$i iflag=direct "
        "2>/dev/null\n"
        "    sleep 0.1\n"
        "done\n", 128, 100, true },
    /* Busy for 90 of 200 ms. The 1 in front is needed in the first second: the
     * shell takes 097 for an octal number, and stops. */
    [WORK_CPU] = { "cpu", "cpu.sh",
        "now() { read n x </proc/uptime; n=1${n%.*}${n#*.}; }\n"
        "while :; do\n"
        "    now\n"
        "    end=$((n + 9))\n"
        "    while [ $n -lt $end ]; do now; done\n"
        "    sleep 0.11\n"
        "done\n", 128, 50, false },
    /* Memory that is used all the time, so Linux cannot take it quietly. */
    [WORK_MEMORY] = { "memory", "memory.sh",
        "mkdir -p /data\n"
        "mount -t tmpfs -o size=400m data /data\n"
        "while :; do\n"
        "    dd if=/dev/zero of=/data/x bs=1M count=360 conv=notrunc "
        "2>/dev/null\n"
        "    sleep 0.2\n"
        "done\n", 512, 50, false },
    [WORK_NOTHING] = { "nothing", NULL, NULL, 128, 100, true },
    [WORK_MIXED] = { "mixed", NULL, NULL, 128, 100, true },
    [WORK_WEB] = { "web", NULL, NULL, APP_MB, APP_CPU, true,
                   NO_DATABASE NO_CACHE },
    [WORK_DATABASE] = { "database", NULL, NULL, APP_MB, APP_CPU, true,
                        NO_WEB NO_CACHE },
    [WORK_CACHE] = { "cache", NULL, NULL, APP_MB, APP_CPU, true,
                     NO_WEB NO_DATABASE },
    [WORK_WEB_DATABASE] = { "web-database", NULL, NULL, APP_MB, APP_CPU, true,
                            NO_CACHE },
    [WORK_APPS] = { "apps", NULL, NULL, APP_MB, APP_CPU, true, "" },
};

/*
 * The work of the VMs with real apps. Debian starts it with "vmm.run=". It
 * reads the name of the app from the command line of the kernel, and ends only
 * with the VM. Apps and load are in the same VM, so they move together.
 *
 * Each app is asked a few times per second, which needs less than a tenth of a
 * processor. All of them need the disk again and again, or a slow disk would
 * hurt nobody: PostgreSQL writes each change, Redis saves every second, and
 * Nginx reads the page from the disk, if it is larger than its buffer.
 */
static const char apps_script[] =
    "app=$(sed -n 's/.*vmm\\.app=\\([a-z-]*\\).*/\\1/p' /proc/cmdline)\n"
    "page=/var/www/html/demo.html\n"
    "url=http://127.0.0.1/demo.html\n"
    "sql() { su postgres -c \"psql -d demo -qAtc '$1'\" 2>/dev/null; }\n"
    "case $app in *web*)\n"
    "    [ -s $page ] || head -c 48000 /dev/urandom | base64 >$page\n"
    "    echo 'directio 512; access_log off;' >/etc/nginx/conf.d/demo.conf\n"
    "    systemctl reload nginx\n"
    "    until curl -fs $url >/dev/null; do sleep 1; done\n"
    "esac\n"
    "case $app in *database*)\n"
    "    until su postgres -c 'pg_isready -q'; do sleep 1; done\n"
    "    if [ \"$(sql 'select count(*) from pgbench_accounts')\" != 500000 ]\n"
    "    then\n"
    "        su postgres -c 'dropdb --if-exists demo; createdb demo; '\\\n"
    "'pgbench -q -i -s 5 demo' >/dev/null 2>&1\n"
    "    fi\n"
    "    until sql 'select 1 from pgbench_branches' | grep -q 1\n"
    "    do sleep 1; done\n"
    "esac\n"
    "case $app in *cache*)\n"
    "    until redis-cli ping 2>/dev/null | grep -q PONG; do sleep 1; done\n"
    "    redis-cli config set appendonly yes >/dev/null\n"
    "esac\n"
    "echo '" APPS_READY "'\n"
    "ping -q -i 0.2 " NET_PREFIX "1 >/dev/null 2>&1 &\n"
    "again() { while :; do \"$@\" >/dev/null 2>&1; sleep 0.4; done; }\n"
    "case $app in *web*) again ab -q -n 10 -c 2 $url & esac\n"
    /* -L: what is too late is left out, and not done later all at once */
    "case $app in *database*) again su postgres -c "
    "'pgbench -n -c 2 -R 20 -L 2000 -T 1000000 demo' & esac\n"
    "case $app in *cache*) again redis-benchmark -q -n 200 -c 4 -r 10000 "
    "-t set,get & esac\n"
    "wait\n"
    "exit\n";

static const char *const modes[] = { "off", "advise", "auto" };
static const char *const levels[] = { "mild", "medium", "severe" };
const char *const lab_setup_options[] = {
    "hosts", "cpus", "mem", "controller", "vms", "work", "sick", "after",
    "for", "mode", NULL
};

static unsigned vms_of(const struct lab_setup *s, unsigned host)
{
    return s->vms[s->vm_counts == 1 ? 0 : host];
}

/* What the VM with this number on its host does */
static const struct work *work_of(const struct lab_setup *s, unsigned host,
                                  unsigned number)
{
    if (s->work == WORK_MIXED)
        return &works[number % 2 ? WORK_CPU : WORK_DISK];
    if (s->work != WORK_APPS)
        return &works[s->work];
    for (unsigned h = 0; h < host; h++)
        number += vms_of(s, h);
    return &works[WORK_WEB + number % (WORK_APPS - WORK_WEB)];
}

static bool has_apps(const struct lab_setup *s)
{
    return works[s->work].without != NULL;
}

/* ---- One value alone ----------------------------------------------------- */

static bool wrong(struct lab_advice *a, const char *field, const char *format,
                  ...)
{
    va_list args;
    snprintf(a->field, sizeof a->field, "%s", field);
    va_start(args, format);
    vsnprintf(a->error, sizeof a->error, format, args);
    va_end(args);
    return false;
}

static void note(struct lab_advice *a, const char *format, ...)
{
    va_list args;
    if (a->notes == sizeof a->note / sizeof a->note[0])
        return;
    va_start(args, format);
    vsnprintf(a->note[a->notes++], sizeof a->note[0], format, args);
    va_end(args);
}

void lab_look(struct lab_computer *c)
{
    char line[128];
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    memset(c, 0, sizeof *c);
    c->cpus = cpus > 0 ? (unsigned)cpus : 1;
    FILE *f = fopen("/proc/meminfo", "re");
    while (f && fgets(line, sizeof line, f)) {
        unsigned long long kb;
        if (sscanf(line, "MemTotal: %llu", &kb) == 1)
            c->memory_mb = (unsigned)(kb >> 10);
        else if (sscanf(line, "MemAvailable: %llu", &kb) == 1)
            c->free_mb = (unsigned)(kb >> 10);
        else if (sscanf(line, "SwapFree: %llu", &kb) == 1)
            c->swap_mb = (unsigned)(kb >> 10);
    }
    if (f)
        fclose(f);
}

/* Such as 2 GB, or 1.5 GB */
static const char *size(unsigned mb)
{
    static char text[8][24];
    static unsigned next;
    char *to = text[next++ % 8];
    if (mb < 1024)
        snprintf(to, sizeof text[0], "%u MB", mb);
    else
        snprintf(to, sizeof text[0], "%.3g GB", mb / 1024.0);
    return to;
}

/* Only digits, and not so many that they lose their meaning */
static bool whole(const char *text, unsigned least, unsigned most,
                  unsigned *value)
{
    size_t n = strspn(text, "0123456789");
    if (n == 0 || n > 9 || text[n])
        return false;
    *value = (unsigned)strtoul(text, NULL, 10);
    return *value >= least && *value <= most;
}

static bool host_number(const char *text, unsigned *number)
{
    return strncmp(text, "lab", 3) == 0 &&
           whole(text + 3, 1, LAB_MOST, number) && text[3] != '0';
}

static bool set_vms(struct lab_setup *s, const char *value,
                    struct lab_advice *a)
{
    char text[128], *rest = text, *word;
    if (strlen(value) >= sizeof text)
        return wrong(a, "vms", "there are too many numbers of VMs");
    strcpy(text, value);
    s->vm_counts = 0;
    while ((word = strsep(&rest, ","))) {
        if (s->vm_counts == LAB_MOST)
            return wrong(a, "vms", "there are too many numbers of VMs");
        if (!*word)
            return wrong(a, "vms", "the number of VMs of a host is missing");
        if (!whole(word, 0, MOST_EACH, &s->vms[s->vm_counts]))
            return wrong(a, "vms", "a host can have 0 to %d VMs here, but "
                         "not '%.20s'", MOST_EACH, word);
        s->vm_counts++;
    }
    return true;
}

static bool set_sick(struct lab_setup *s, const char *value,
                     struct lab_advice *a)
{
    char text[1024], *rest = text, *item;
    memset(s->sick, 0, sizeof s->sick);
    if (!*value)
        return true;
    if (strlen(value) >= sizeof text)
        return wrong(a, "sick", "there are too many faults");
    strcpy(text, value);
    while ((item = strsep(&rest, ","))) {
        const char *host = strsep(&item, ":"), *fault = strsep(&item, ":");
        unsigned number, type = 0;
        if (!host_number(host, &number))
            return wrong(a, "sick", "there is no host named '%.20s'", host);
        while (fault && type < LAB_FAULTS &&
               strcmp(lab_faults[type].name, fault) != 0)
            type++;
        if (!fault || type == LAB_FAULTS)
            return wrong(a, "sick", "there is no fault named '%.20s'. See: "
                         "vmostafa fault", fault ? fault : "");
        const struct lab_fault_type *t = &lab_faults[type];
        double strength = 0;
        char *end = item;
        for (unsigned i = 0; item && i < 3; i++)
            if (strcmp(item, levels[i]) == 0)
                strength = t->level[i];
        if (item && strength == 0) {
            strength = strtod(item, &end);
            if (end == item || *end)
                strength = 0;
        }
        if (!(strength >= t->least) || !(strength <= t->most))
            return wrong(a, "sick", "the strength of %s is mild, medium, "
                         "severe, or a number from %g to %g", t->name,
                         t->least, t->most);
        s->sick[number - 1][type] = strength;
    }
    return true;
}

bool lab_setup_set(struct lab_setup *s, const char *option, const char *value,
                   struct lab_advice *a)
{
    struct lab_computer c;
    lab_look(&c);
    a->error[0] = '\0';
    if (!*value && strcmp(option, "sick") != 0)
        return wrong(a, option, "a value is missing");
    if (strcmp(option, "hosts") == 0)
        return whole(value, 1, LAB_MOST, &s->hosts) ||
               wrong(a, option, "a lab has 1 to %d hosts, but not '%.20s'",
                     LAB_MOST, value);
    if (strcmp(option, "cpus") == 0)
        return whole(value, 1, c.cpus, &s->cpus) ||
               wrong(a, option, "a host can have 1 to %u processors, because "
                     "this computer has %u, but not '%.20s'", c.cpus, c.cpus,
                     value);
    if (strcmp(option, "mem") == 0) {
        char digits[16] = "";
        size_t n = strspn(value, "0123456789");
        if (n < sizeof digits)
            memcpy(digits, value, n);
        bool big = strcmp(value + n, "G") == 0;
        if (whole(digits, 1, 9999999, &s->memory_mb) &&
            (big || strcmp(value + n, "M") == 0)) {
            unsigned long long mb =
                (unsigned long long)s->memory_mb * (big ? 1024 : 1);
            s->memory_mb = (unsigned)mb;
            if (mb >= LEAST_MB && mb <= c.memory_mb)
                return true;
        }
        return wrong(a, option, "the memory of a host is %s to %s, because "
                     "this computer has no more", size(LEAST_MB),
                     size(c.memory_mb));
    }
    if (strcmp(option, "controller") == 0) {
        s->controller = 0;
        return strcmp(value, "outside") == 0 ||
               host_number(value, &s->controller) ||
               wrong(a, option, "the controller runs 'outside', or on a host "
                     "such as lab1, but not on '%.20s'", value);
    }
    if (strcmp(option, "vms") == 0)
        return set_vms(s, value, a);
    if (strcmp(option, "sick") == 0)
        return set_sick(s, value, a);
    if (strcmp(option, "work") == 0) {
        for (unsigned i = 0; i < LAB_WORKS; i++)
            if (strcmp(value, works[i].name) == 0) {
                s->work = (enum lab_work)i;
                return true;
            }
        return wrong(a, option, "the work of the VMs is mixed, disk, cpu, "
                     "memory, nothing, web, database, cache, web-database or "
                     "apps");
    }
    if (strcmp(option, "after") == 0)
        return whole(value, 0, MOST_WAIT, &s->after) ||
               wrong(a, option, "a host gets sick after 0 to %d seconds, but "
                     "not after '%.20s'", MOST_WAIT, value);
    if (strcmp(option, "for") == 0)
        return (whole(value, 0, MOST_LENGTH, &s->seconds) &&
                (s->seconds == 0 || s->seconds >= 5)) ||
               wrong(a, option, "a host is sick for 5 to %d seconds, or 0: "
                     "until you heal it, but not for '%.20s'", MOST_LENGTH,
                     value);
    if (strcmp(option, "mode") == 0) {
        for (unsigned i = 0; i < 3; i++)
            if (strcmp(value, modes[i]) == 0) {
                s->mode = i;
                return true;
            }
        return wrong(a, option, "the mode is off, advise or auto");
    }
    return wrong(a, option, "there is no option '%.20s'", option);
}

void lab_setup_start(struct lab_setup *s)
{
    struct lab_computer c;
    lab_look(&c);
    memset(s, 0, sizeof *s);
    s->hosts = 3;
    s->cpus = c.cpus < 2 ? 1 : 2;
    s->memory_mb = 2048;
    s->vm_counts = 1;
    s->vms[0] = 2;
    s->work = WORK_MIXED;
    s->after = 30;
    s->mode = 2;
}

/* ---- All of them together ------------------------------------------------ */

/* Is there work on this host that this fault makes slow? */
static bool is_felt(const struct lab_setup *s, unsigned host, unsigned fault)
{
    for (unsigned i = 0; i < vms_of(s, host); i++) {
        const struct work *w = work_of(s, host, i);
        if (w->without ? fault != CPU_LIMIT && fault != MEMORY_LIMIT
            : fault == CPU_LIMIT ? w == &works[WORK_CPU] ||
                                 w == &works[WORK_MEMORY]
            : fault == MEMORY_LIMIT ? w == &works[WORK_MEMORY]
                                    : w == &works[WORK_DISK])
            return true;
    }
    return false;
}

static bool is_sick(const struct lab_setup *s, unsigned host)
{
    for (unsigned f = 0; f < LAB_FAULTS; f++)
        if (s->sick[host][f] > 0)
            return true;
    return false;
}

/* Would the controller find a host for the VMs of this one? It has the same
 * limits, see choose_host() in detect/policy.c. */
static bool has_room(const struct lab_setup *s, unsigned from,
                     const unsigned *used, const unsigned *busy)
{
    unsigned more = work_of(s, from, 0)->memory_mb;
    for (unsigned h = 0; h < s->hosts; h++)
        if (h != from && !is_sick(s, h) &&
            (used[h] + more) * 100 <= s->memory_mb * (100 - ROOM) &&
            busy[h] <= s->cpus * (100 - ROOM))
            return true;
    return false;
}

/* Is there an image for the apps, and space for a copy for each VM? */
static bool check_apps(unsigned total, struct lab_advice *a,
                       unsigned *disk_mb)
{
    char image[PATH_MAX], what[64];
    const char *why;
    struct stat st;
    if (!find_supplied(APPS_IMAGE, image))
        return wrong(a, "work", "real apps need an image of Debian, and it is "
                     "missing. First run: make debian");
    if (total >= MOST_VMS)
        return wrong(a, "vms", "%u VMs with apps are too many: a lab has "
                     "disks for %d", total, MOST_VMS - 1);
    int fd = lab_open_image(image, &why);
    if (fd < 0 || fstat(fd, &st) < 0) {
        if (fd >= 0)
            close(fd);
        return wrong(a, "work", "%s: %s", image, fd < 0 ? why
                     : strerror(errno));
    }
    close(fd);
    *disk_mb = total * ((unsigned)(st.st_blocks >> 11) + 1 + APP_DISK_MB);
    snprintf(what, sizeof what, "the disks of %u VM%s need", total,
             total == 1 ? "" : "s");
    why = lab_space_error(what, (unsigned long long)*disk_mb << 20);
    return !why || wrong(a, "vms", "%s", why);
}

bool lab_setup_check(const struct lab_setup *s, struct lab_advice *a)
{
    struct lab_computer c;
    unsigned total = 0, memory = 0, sick = 0, used[LAB_MOST] = { 0 };
    unsigned busy[LAB_MOST] = { 0 }, busiest = 0, disk = 0;
    lab_look(&c);
    memset(a, 0, sizeof *a);
    if (s->controller > s->hosts)
        return wrong(a, "controller", "the controller cannot run on lab%u, "
                     "because there are only %u hosts", s->controller,
                     s->hosts);
    if (s->vm_counts != 1 && s->vm_counts != s->hosts)
        return wrong(a, "vms", "there are %u hosts, but numbers of VMs for %u",
                     s->hosts, s->vm_counts);
    if ((unsigned long long)s->hosts * s->memory_mb > c.memory_mb)
        return wrong(a, "mem", "%u hosts with %s each are more than the %s "
                     "of this computer", s->hosts, size(s->memory_mb),
                     size(c.memory_mb));
    for (unsigned h = 0; h < LAB_MOST; h++)
        for (unsigned f = 0; f < LAB_FAULTS; f++)
            if (s->sick[h][f] > 0 && h >= s->hosts)
                return wrong(a, "sick", "lab%u cannot be sick, because there "
                             "are only %u hosts", h + 1, s->hosts);
    for (unsigned h = 0; h < s->hosts; h++) {
        for (unsigned i = 0; i < vms_of(s, h); i++) {
            const struct work *w = work_of(s, h, i);
            used[h] += w->memory_mb;
            busy[h] += w->without || (w->script && w != &works[WORK_DISK])
                           ? w->cpu : 0;
        }
        total += vms_of(s, h);
        memory += used[h];
        busiest = busy[h] > busiest ? busy[h] : busiest;
        if (vms_of(s, h) && used[h] + SPARE_MB > s->memory_mb)
            return wrong(a, "vms", "%u VMs on lab%u need %s, and %s must stay "
                         "free. But a host has only %s", vms_of(s, h), h + 1,
                         size(used[h]), size(SPARE_MB), size(s->memory_mb));
    }
    if (total > MOST_VMS)
        return wrong(a, "vms", "%u VMs are too many: there are addresses for "
                     "%d", total, MOST_VMS);
    if (total && memory + FREE_MB > c.free_mb)
        return wrong(a, "vms", "%u VMs need %s, but only %s of this computer "
                     "are free now, and %s of them should stay free", total,
                     size(memory), size(c.free_mb), size(FREE_MB));
    if (total && has_apps(s) && !check_apps(total, a, &disk))
        return false;

    /* From here on, everything is possible, but not always useful. */
    snprintf(a->summary, sizeof a->summary, "%u host%s with %u processor%s "
             "and %s each, and %u VM%s that use%s up to %s of the %s that are "
             "free now", s->hosts, s->hosts == 1 ? "" : "s", s->cpus,
             s->cpus == 1 ? "" : "s", size(s->memory_mb), total,
             total == 1 ? "" : "s", total == 1 ? "s" : "", size(memory),
             size(c.free_mb));
    if (disk)
        note(a, "Each VM gets its own copy of Debian. All of them need up to "
                "%s on the disk until the lab stops.", size(disk));
    if (s->hosts == 1)
        note(a, "With one host, no VM can move, and there is nothing to "
                "compare it with. Three hosts are better.");
    else if (s->hosts == 2)
        note(a, "The controller finds a sick host by comparing it with the "
                "others. That works better with three hosts or more.");
    if (!lab_has_cores(s->hosts, s->cpus))
        note(a, "This computer has not enough equal cores for %u host%s with "
                "%u processor%s. They share all cores, so one can slow down "
                "another.", s->hosts, s->hosts == 1 ? "" : "s", s->cpus,
             s->cpus == 1 ? "" : "s");
    if (busiest > s->cpus * 100)
        note(a, "Some VMs need more time on the processors than their host "
                "has, so they are slow even when it is healthy.");
    for (unsigned h = 0; h < s->hosts; h++) {
        bool any = false;
        for (unsigned f = 0; f < LAB_FAULTS; f++) {
            if (!(s->sick[h][f] > 0))
                continue;
            any = true;
            if (!vms_of(s, h))
                note(a, "lab%u will be sick, but it has no VM that could "
                        "leave.", h + 1);
            else if (!is_felt(s, h, f))
                note(a, "No VM on lab%u needs what '%s' takes away, so "
                        "probably nothing will move.", h + 1,
                     lab_faults[f].name);
            if (f == MEMORY_LIMIT && c.swap_mb < 512)
                note(a, "The memory fault needs swap space, and this computer "
                        "has too little of it.");
        }
        sick += any;
        if (any && vms_of(s, h) && s->hosts > 1 && !has_room(s, h, used, busy))
            note(a, "No VM can leave lab%u, because no healthy host has room "
                    "for it. After a move, a host must have %d%% of its memory "
                    "and of its processors free.", h + 1, ROOM);
    }
    if (s->hosts > 1 && sick * 2 >= s->hosts)
        note(a, "Half of the hosts or more will be sick. Then the controller "
                "cannot be sure who the sick ones are.");
    if (sick && s->mode != 2)
        note(a, "The VMs stay on a sick host, because the lab only %s.",
             s->mode ? "gives advice" : "watches");
    for (unsigned f = 0; s->controller && f < LAB_FAULTS; f++)
        if (s->sick[s->controller - 1][f] > 0) {
            note(a, "The controller runs on a host that will be sick, so it "
                    "will be slow to notice and to act.");
            break;
        }
    if (sick && s->after < 15)
        note(a, "The controller needs about 15 seconds to learn what is "
                "normal.");
    return true;
}

/* ---- Doing it ------------------------------------------------------------ */

/* Shown until something else is said. */
static void progress(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    fputs(isatty(1) ? "\033[K\r" : "\r", stdout);
    fflush(stdout);
}

static bool path_in(char path[PATH_MAX], const char *format, ...)
{
    static struct lab_options lab;
    va_list args;
    if (lab_owner(&lab))
        return false;
    size_t n = (size_t)snprintf(path, PATH_MAX, "%.3500s/", lab.folder);
    va_start(args, format);
    vsnprintf(path + n, PATH_MAX - n, format, args);
    va_end(args);
    return true;
}

static bool exists(const char *host, const char *name)
{
    char path[PATH_MAX];
    return path_in(path, "%s/%s/config.json", host, name) &&
           access(path, F_OK) == 0;
}

bool lab_has_vm(const char *host, const char *name)
{
    return exists(host, name);
}

const char *lab_space_error(const char *what, unsigned long long bytes)
{
    static char why[250];
    char folder[PATH_MAX];
    struct statvfs s;
    if (!path_in(folder, "%s", ""))
        return "cannot find the folder of the lab";
    /* Before the first lab, some of these folders do not exist. */
    char *end = folder + strlen(folder);
    while (statvfs(folder, &s) < 0 && errno == ENOENT && end > folder + 1) {
        end = strrchr(folder, '/');
        end = end == folder ? end + 1 : end;
        *end = '\0';
    }
    if (statvfs(folder, &s) < 0)
        return "cannot find out how much space the disk has";
    unsigned need = (unsigned)(bytes >> 20) + 1;
    unsigned left = (unsigned)((unsigned long long)s.f_bavail * s.f_frsize >>
                               20);
    if (need + FREE_DISK_MB <= left)
        return NULL;
    snprintf(why, sizeof why, "%s %s, but only %s of the disk are free, and "
             "%s of them should stay free", what, size(need), size(left),
             size(FREE_DISK_MB));
    return why;
}

/* The names of all VMs, or of all copies of an image, that a setup has made.
 * Nothing else is ever deleted. */
static unsigned read_list(const char *list, char names[][NAME_MAX_LENGTH + 1],
                          unsigned most)
{
    char path[PATH_MAX], line[80];
    unsigned count = 0;
    FILE *f = path_in(path, "%s", list) ? fopen(path, "re") : NULL;
    while (f && count < most && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = '\0';
        if (store_name_is_valid(line) &&
            strncmp(line, DEMO, strlen(DEMO)) == 0)
            strcpy(names[count++], line);
    }
    if (f)
        fclose(f);
    return count;
}

static bool add_to_list(const char *list, const char *name)
{
    char path[PATH_MAX];
    FILE *f = path_in(path, "%s", list) ? fopen(path, "ae") : NULL;
    return f && (fprintf(f, "%s\n", name) > 0) + (fclose(f) == 0) == 2;
}

static bool host_is_up(unsigned i)
{
    char name[16];
    snprintf(name, sizeof name, "lab%u", i);
    return jobs_host_exists(name);
}

/* Removes a disk from the lab, and its file. */
static int remove_disk(const char *name)
{
    const char *gone[] = { "lab", "disk", name, "--remove", NULL };
    char path[PATH_MAX];
    int result = jobs_run_silent(gone);
    if (result != EXIT_OK && result != EXIT_NOT_FOUND)
        return fail(EXIT_FAILED, "the disk '%s' is still in use", name);
    if (path_in(path, "%s.img", name))
        unlink(path);
    return EXIT_OK;
}

static int remove_disks(void)
{
    static char names[MOST_VMS * 4][NAME_MAX_LENGTH + 1];
    unsigned count = read_list(DEMO_DISKS, names, MOST_VMS * 4);
    char path[PATH_MAX];
    int result = count ? remove_disk(WORK_DISK_NAME) : EXIT_OK, one;
    for (unsigned i = 0; i < count; i++)
        if ((one = remove_disk(names[i])))
            result = one;
    if (!result && path_in(path, DEMO_DISKS))
        unlink(path);
    return result;
}

/* The lab must run. VMs of hosts that are not there are forgotten. */
static int remove_demo(void)
{
    static char names[MOST_VMS * 4][NAME_MAX_LENGTH + 1];
    static const char *const off[] = { "--host", "lab1", "mode", "off", NULL };
    static const char *const advise[] = { "--host", "lab1", "mode", "advise",
                                          NULL };
    static const char *const clear[] = { "fault", "clear", NULL };
    char path[PATH_MAX];
    unsigned count = read_list(DEMO_VMS, names, MOST_VMS * 4), left = 0;
    if (!count)
        return remove_disks();
    progress("Deleting %u demo VM%s", count, count == 1 ? "" : "s");
    jobs_run(clear, true);
    jobs_run(off, true);
    /* One of them may be moving right now, so look again. */
    for (unsigned round = 0; round < 6 && (left || !round); round++) {
        left = 0;
        if (round)
            sleep(1);
        for (unsigned i = 0; i < count; i++)
            for (unsigned h = 1; h <= LAB_MOST; h++) {
                char host[16];
                snprintf(host, sizeof host, "lab%u", h);
                if (!exists(host, names[i]))
                    continue;
                const char *stop[] = { "--host", host, "stop", names[i],
                                       "--force", NULL };
                const char *gone[] = { "--host", host, "delete", names[i],
                                       "--yes", NULL };
                const char *forget[] = { "lab", "forget", host, names[i],
                                         NULL };
                if (host_is_up(h))
                    jobs_run_silent(stop);
                if (jobs_run_silent(host_is_up(h) ? gone : forget) != EXIT_OK)
                    left++;
            }
    }
    jobs_run(advise, true);                  /* as in a new lab */
    if (left)
        return fail(EXIT_FAILED, "%u demo VMs could not be deleted", left);
    if (path_in(path, DEMO_VMS))
        unlink(path);
    int result = remove_disks(), work = remove_disk(WORK_DISK_NAME);
    return result ? result : work;
}

/* Only one of these at a time. */
static int take_turn(void)
{
    char path[PATH_MAX], folder[PATH_MAX];
    if (!path_in(path, "setup.lock") || !path_in(folder, "%s", ""))
        return EXIT_FAILED;
    if (store_make_folders(folder) < 0)
        return fail(EXIT_FAILED, "cannot create %s: %s", folder,
                    strerror(errno));
    if (daemon_pid(path))
        return fail(EXIT_REFUSED, "the lab is being set up or stopped already");
    return daemon_lock(path);
}

int lab_remove_demo(void)
{
    int result = take_turn();
    return result || !lab_is_running() ? result : remove_demo();
}

/*
 * vmostafa lab forget HOST NAME, for a VM of a host that does not run in this lab.
 * It must happen inside the lab, where the controller can be reached.
 */
int lab_forget(const char *host, const char *name)
{
    static struct cluster c, one;
    static struct vm_config config;
    static char reply[CLUSTER_REPLY];
    const char *inside = getenv("VMM_CONTROLLER_HOME");
    char path[PATH_MAX], folder[64];
    unsigned number;
    if (!host_number(host, &number) || !store_name_is_valid(name) ||
        strncmp(name, DEMO, strlen(DEMO)) != 0)
        return EXIT_USAGE;
    if (!inside) {
        const char *const words[] = { "vmostafa", "lab", "forget", host, name };
        return lab_run("switch", 5, (char **)words);
    }
    int result = store_open();
    if (result)
        return result;
    snprintf(folder, sizeof folder, "../%s", host);
    store_file(folder, CLUSTER_FILE, path);
    bool ok = cluster_load(path, &c);
    store_file("../lab1", CLUSTER_FILE, path);
    ok = ok && cluster_load(path, &one);
    snprintf(folder, sizeof folder, "../%s/%s", host, name);
    char *text = store_read(folder, "config.json");
    ok = ok && text && store_parse(text, &config);
    free(text);
    if (!ok)
        return fail(EXIT_FAILED, "cannot read the settings of %s", name);
    strcpy(c.controller, one.controller);    /* it may have another place now */
    struct cluster_request q = { .op = "delete", .vm = config.vm_id };
    if (config.vm_id && cluster_ask(&c, &q, reply, sizeof reply) < 0)
        return fail(EXIT_FAILED, "the controller does not answer");
    return store_remove(folder);
}

/* Returns what "vmostafa lab up" returns. */
static int start_lab(const struct lab_setup *s)
{
    const char *home = getenv("VMM_LAB_HOME"), *words[20];
    char program[PATH_MAX], hosts[16], cpus[16], memory[16], controller[16];
    unsigned n = 0;
    bool root = geteuid() == 0, terminal = isatty(0);
    ssize_t length = readlink("/proc/self/exe", program, sizeof program - 1);
    if (length <= 0)
        return fail(EXIT_FAILED, "cannot find this program");
    program[length] = '\0';
    if (!root && access(program, X_OK) < 0)
        return fail(EXIT_FAILED, "this program was replaced. Close the window "
                                 "and open it again");
    snprintf(hosts, sizeof hosts, "%u", s->hosts);
    snprintf(cpus, sizeof cpus, "%u", s->cpus);
    snprintf(memory, sizeof memory, "%uM", s->memory_mb);
    snprintf(controller, sizeof controller, "lab%u", s->controller);
    if (!root)
        words[n++] = terminal ? "sudo" : "pkexec";
    words[n++] = program;
    words[n++] = "lab";
    words[n++] = "up";
    words[n++] = "--hosts";
    words[n++] = hosts;
    words[n++] = "--cpus";
    words[n++] = cpus;
    words[n++] = "--mem";
    words[n++] = memory;
    if (s->controller) {
        words[n++] = "--controller";
        words[n++] = controller;
    }
    if (home && *home == '/') {
        words[n++] = "--folder";
        words[n++] = home;
    }
    words[n] = NULL;
    progress(root ? "Starting the hosts" : terminal
             ? "Creating hosts needs your password"
             : "Creating hosts needs your password, in the window that opens "
               "now");
    int status = 0;
    pid_t child = fork();
    if (child == 0) {
        dup2(open("/dev/null", O_WRONLY), 1);
        /* Nobody else decides which "sudo" is meant. */
        setenv("PATH", "/usr/bin:/bin:/usr/sbin:/sbin", 1);
        execvp(words[0], (char *const *)words);
        fail(EXIT_FAILED, "cannot start %s: %s", words[0], strerror(errno));
        _exit(125);
    }
    while (child > 0 && waitpid(child, &status, 0) < 0 && errno == EINTR)
        ;
    int code = child > 0 && WIFEXITED(status) ? WEXITSTATUS(status)
                                              : EXIT_FAILED;
    if (!root && !terminal && code == 126)
        return fail(EXIT_REFUSED, "the password window was closed, so nothing "
                                  "was started");
    if (!root && !terminal && (code == 127 || code == 125))
        return fail(EXIT_FAILED, "the desktop gave no permission. You can do "
                    "the same at a terminal: vmostafa lab setup");
    return code;
}

/* The script for the apps is a whole disk, so nobody has to mount it. The
 * shell skips the empty lines at its end. */
static int make_apps_work(void)
{
    static char text[APPS_SIZE];
    const char *add[] = { "lab", "disk", WORK_DISK_NAME, "--image", NULL,
                          NULL };
    char file[PATH_MAX];
    int result = remove_disk(WORK_DISK_NAME);
    if (result)
        return result;
    memset(text, '\n', sizeof text);
    memcpy(text, apps_script, sizeof apps_script - 1);
    FILE *f = path_in(file, WORK_DISK_NAME ".img") ? fopen(file, "we") : NULL;
    if (!f || (fwrite(text, sizeof text, 1, f) == 1) + (fclose(f) == 0) != 2)
        return fail(EXIT_FAILED, "cannot write %s: %s", file, strerror(errno));
    add[4] = file;
    return jobs_run(add, true);
}

/* One small image with the work for all VMs. */
static int make_work(void)
{
    char folder[PATH_MAX], file[PATH_MAX], path[PATH_MAX];
    const char *add[] = { "lab", "disk", WORK_DISK_NAME, "--image", file,
                          NULL };
    int result = remove_disk(WORK_DISK_NAME), status = 1;
    if (result)
        return result;
    if (!path_in(folder, "demo") || !path_in(file, WORK_DISK_NAME ".img") ||
        (mkdir(folder, 0700) < 0 && errno != EEXIST))
        return fail(EXIT_FAILED, "cannot create %s: %s", folder,
                    strerror(errno));
    for (unsigned i = 0; i < LAB_WORKS; i++) {
        if (!works[i].script)
            continue;
        path_in(path, "demo/%s", works[i].script);
        FILE *f = fopen(path, "we");
        if (!f || (fputs(works[i].text, f) >= 0) + (fclose(f) == 0) != 2)
            return fail(EXIT_FAILED, "cannot write %s: %s", path,
                        strerror(errno));
    }
    int fd = open(file, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    bool ok = fd >= 0 && ftruncate(fd, 32 << 20) == 0;
    if (fd >= 0)
        close(fd);
    fflush(NULL);
    pid_t child = ok ? fork() : -1;
    if (child == 0) {
        setenv("PATH", "/usr/sbin:/usr/bin:/sbin:/bin", 1);
        execlp("mkfs.ext4", "mkfs.ext4", "-q", "-F", "-d", folder, file,
               (char *)NULL);
        _exit(127);
    }
    if (child < 0 || waitpid(child, &status, 0) < 0 || status != 0)
        return fail(EXIT_FAILED, "cannot make a file system in %s", file);
    return jobs_run(add, true);
}

/* Does the lab, or a file in its folder, have a disk with this name? */
static bool disk_exists(const char *name)
{
    char path[PATH_MAX], line[PATH_MAX + 64];
    struct stat st;
    bool found = path_in(path, "%s.img", name) && lstat(path, &st) == 0;
    FILE *f = path_in(path, "disks.list") ? fopen(path, "re") : NULL;
    size_t n = strlen(name);
    while (f && !found && fgets(line, sizeof line, f))
        found = strncmp(line, name, n) == 0 && line[n] == '\t';
    if (f)
        fclose(f);
    return found;
}

/* Its own Debian. It is in the list before it exists, so that it is found
 * whatever happens. */
static int make_system(const char *name, char path[PATH_MAX])
{
    char image[PATH_MAX], file[PATH_MAX];
    const char *add[] = { "lab", "disk", name, "--image", file, NULL };
    int result = lab_disk_path(name, path, file);
    if (result)
        return result;
    if (!find_supplied(APPS_IMAGE, image))
        return fail(EXIT_FAILED, "the image of Debian is missing. First run: "
                                 "make debian");
    if (!add_to_list(DEMO_DISKS, name))
        return fail(EXIT_FAILED, "cannot write the list of demo disks: %s",
                    strerror(errno));
    result = lab_copy_image(image, file);
    return result ? result : jobs_run(add, true);
}

/* A VM has this lock until it ends. */
static bool has_ended(const char *host, const char *name)
{
    char path[PATH_MAX];
    int fd = path_in(path, "%s/%s/lock", host, name)
                 ? open(path, O_RDONLY | O_CLOEXEC) : -1;
    bool ended = fd < 0 || flock(fd, LOCK_SH | LOCK_NB) == 0;
    if (fd >= 0)
        close(fd);
    return ended;
}

/* Each VM says on its console when its apps have answered. They all start at
 * once, so there is one time limit for all of them. */
static int wait_for_apps(unsigned count)
{
    static char names[MOST_VMS][NAME_MAX_LENGTH + 1];
    time_t end = time(NULL) + APPS_WAIT;
    count = read_list(DEMO_VMS, names, count < MOST_VMS ? count : MOST_VMS);
    for (unsigned i = 0; i < count;) {
        char path[PATH_MAX], line[512], host[16] = "";
        bool ready = false, ended;
        for (unsigned h = 1; h <= LAB_MOST && !host[0]; h++) {
            snprintf(host, sizeof host, "lab%u", h);
            if (!exists(host, names[i]))
                host[0] = '\0';
        }
        ended = has_ended(host, names[i]);
        FILE *f = path_in(path, "%s/%s/console.log", host, names[i])
                      ? fopen(path, "re") : NULL;
        while (f && !ready && fgets(line, sizeof line, f))
            ready = strstr(line, APPS_READY) != NULL;
        if (f)
            fclose(f);
        if (ready && !ended) {
            i++;
            continue;
        }
        if (ended || time(NULL) >= end)
            return fail(EXIT_FAILED, "the lab runs, but the apps in %s %s. "
                        "See: vmostafa --host %s log %s", names[i], ended
                        ? "have ended" : "did not answer in time", host,
                        names[i]);
        progress("Debian starts. The apps of %u of %u VMs answer", i, count);
        sleep(1);
    }
    return EXIT_OK;
}

static int start_demo_vm(const struct lab_setup *s, unsigned host,
                         unsigned number)
{
    static unsigned next = 1;
    const struct work *w = work_of(s, host, number);
    char place[16], name[NAME_MAX_LENGTH + 1], memory[16];
    char disk[PATH_MAX], system[PATH_MAX], command[256];
    int result;
    bool taken = true;
    unsigned n = 0;
    /* Your own VMs may have such names, too. */
    for (; taken; next++) {
        snprintf(name, sizeof name, DEMO "%u", next);
        taken = w->without && disk_exists(name);
        for (unsigned h = 1; h <= LAB_MOST; h++) {
            snprintf(place, sizeof place, "lab%u", h);
            taken = taken || exists(place, name);
        }
    }
    snprintf(place, sizeof place, "lab%u", host + 1);
    snprintf(memory, sizeof memory, "%uM", w->memory_mb);
    const char *words[20] = { "--host", place, "run", "--name", name, "--mem",
                              memory };
    n = 7;
    if (!w->network)
        words[n++] = "--no-net";
    if (w->without) {
        if ((result = make_system(name, system)))
            return result;
        words[n++] = "--image";
        words[n++] = system;
        snprintf(command, sizeof command, "vmm.run=/dev/vdb vmm.app=%s%s",
                 w->name, w->without);
    } else if (w->script) {
        snprintf(command, sizeof command, "vmm.run=/disk/%s", w->script);
    }
    if (w->without || w->script) {
        if (!path_in(disk, "disks/" WORK_DISK_NAME ",ro"))
            return EXIT_FAILED;
        words[n++] = "--disk";
        words[n++] = disk;
        words[n++] = "--cmd";
        words[n++] = command;
    }
    if (!add_to_list(DEMO_VMS, name))
        return fail(EXIT_FAILED, "cannot write the list of demo VMs: %s",
                    strerror(errno));
    return jobs_run(words, true);
}

static int fill_lab(const struct lab_setup *s)
{
    char name[16], after[16], seconds[16], strength[32];
    unsigned total = 0, started = 0;
    int result = remove_demo();              /* of a lab that ended suddenly */
    const char *off[] = { "--host", "lab1", "mode", "off", NULL };
    const char *mode[] = { "--host", "lab1", "mode", modes[s->mode], NULL };
    const char *clear[] = { "--host", "lab1", "clear", name, NULL };
    if (result || (result = jobs_run(off, true)))
        return result;
    for (unsigned h = 0; h < s->hosts; h++) {
        total += vms_of(s, h);
        snprintf(name, sizeof name, "lab%u", h + 1);
        jobs_run_silent(clear);              /* refused if it has no mark */
    }
    if (total && s->work != WORK_NOTHING &&
        (result = has_apps(s) ? make_apps_work() : make_work()))
        return result;
    for (unsigned h = 0; h < s->hosts; h++)
        for (unsigned i = 0; i < vms_of(s, h); i++) {
            progress("Starting VM %u of %u", ++started, total);
            if ((result = start_demo_vm(s, h, i)))
                return fail(result, "the lab runs, but a VM could not be "
                                    "started on lab%u", h + 1);
        }
    if (total && has_apps(s) && (result = wait_for_apps(total)))
        return result;
    if (total) {
        /* Starting is hard work, too. It must not look like a fault. */
        progress("All VMs run. Waiting until they are measured");
        sleep(5);
    }
    for (unsigned h = 0; h < s->hosts; h++) {
        snprintf(name, sizeof name, "lab%u", h + 1);
        jobs_run_silent(clear);
    }
    if ((result = jobs_run(mode, true)))
        return result;
    snprintf(after, sizeof after, "%u", s->after);
    snprintf(seconds, sizeof seconds, "%u", s->seconds);
    for (unsigned h = 0; h < s->hosts; h++)
        for (unsigned f = 0; f < LAB_FAULTS; f++) {
            if (!(s->sick[h][f] > 0))
                continue;
            snprintf(name, sizeof name, "lab%u", h + 1);
            snprintf(strength, sizeof strength, "%g", s->sick[h][f]);
            const char *words[] = { "fault", "inject", name,
                                    lab_faults[f].name, strength, "--for",
                                    seconds, "--after", after, NULL };
            if ((result = jobs_run(words, true)))
                return result;
        }
    return EXIT_OK;
}

static void print_plan(const struct lab_setup *s, const struct lab_advice *a)
{
    printf("%s.\n", a->summary);
    for (unsigned i = 0; i < a->notes; i++)
        printf("  Note: %s\n", a->note[i]);
    for (unsigned h = 0; h < s->hosts; h++)
        for (unsigned f = 0; f < LAB_FAULTS; f++)
            if (s->sick[h][f] > 0)
                printf("  lab%u will have %s: %g %s, after %u seconds\n",
                       h + 1, lab_faults[f].name, s->sick[h][f],
                       lab_faults[f].unit, s->after);
}

int lab_setup(int argc, char **argv)
{
    static struct option options[16];
    static struct lab_setup s;
    static struct lab_advice a;
    unsigned n = 0;
    int option, chosen, result;
    bool only_check = false;
    for (; lab_setup_options[n]; n++)
        options[n] = (struct option){ lab_setup_options[n], required_argument,
                                      NULL, 1 };
    options[n] = (struct option){ "check", no_argument, NULL, 2 };
    lab_setup_start(&s);
    while ((option = getopt_long(argc, argv, "", options, &chosen)) != -1) {
        if (option == 2)
            only_check = true;
        else if (option != 1)
            return EXIT_USAGE;
        else if (!lab_setup_set(&s, options[chosen].name, optarg, &a))
            return fail(EXIT_REFUSED, "%s", a.error);
    }
    if (optind != argc)
        return EXIT_USAGE;
    if (!lab_setup_check(&s, &a))
        return fail(EXIT_REFUSED, "%s", a.error);
    if (only_check) {
        print_plan(&s, &a);
        return EXIT_OK;
    }
    if (isatty(1))
        print_plan(&s, &a);
    if (lab_is_running() || daemon_pid(LAB_LOCK))
        return fail(EXIT_REFUSED, "a lab is already running. First: vmostafa lab "
                                  "down --demo");
    /* As root, there is no need to ask. But all files belong to the owner. */
    bool root = geteuid() == 0;
    if (root && (result = start_lab(&s)))
        return result;
    if ((result = lab_be_owner()) || (result = take_turn()) ||
        (!root && (result = start_lab(&s))) || (result = fill_lab(&s)))
        return result;
    unsigned total = 0;
    for (unsigned h = 0; h < s.hosts; h++)
        total += vms_of(&s, h);
    printf("The lab is ready: %u host%s and %u VM%s\n", s.hosts,
           s.hosts == 1 ? "" : "s", total, total == 1 ? "" : "s");
    return EXIT_OK;
}
