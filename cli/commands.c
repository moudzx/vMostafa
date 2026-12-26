/* The commands of vmm, except those for the network. */
#define _GNU_SOURCE
#include "cli.h"
#include "control.h"
#include "json.h"

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MESSAGES     "messages.log"
#define REPLY        4096
#define STOP_SECONDS 40                  /* longer than the VM itself needs */

/* ---- Starting ------------------------------------------------------------ */

/* The folder of this program, where vmm-run is too. */
static void own_folder(char path[PATH_MAX])
{
    ssize_t n = readlink("/proc/self/exe", path, PATH_MAX - 1);
    path[n > 0 ? n : 0] = '\0';
    char *slash = strrchr(path, '/');
    if (slash)
        *slash = '\0';
}

/* The supplied kernel is in the project, or in lib/vmm after installing. */
static bool find_supplied(const char *file, char result[PATH_MAX])
{
    static const char *const places[] = { "guest/out", "../lib/vmm" };
    char own[PATH_MAX], path[PATH_MAX];
    own_folder(own);
    for (unsigned i = 0; i < 2; i++) {
        snprintf(path, sizeof path, "%.3900s/%s/%s", own, places[i], file);
        if (realpath(path, result))
            return true;
    }
    result[0] = '\0';
    return false;
}

static bool is_linux(const char *kernel)
{
    char magic[4] = "";
    int fd = open(kernel, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    ssize_t n = pread(fd, magic, sizeof magic, 0x202);
    close(fd);
    return n == 4 && memcmp(magic, "HdrS", 4) == 0;
}

static void address_of(const struct vm_config *c, char *text, size_t size)
{
    snprintf(text, size, NET_PREFIX "%u", NET_FIRST + c->number);
}

/* What the kernel is told: how to start, and its name and address. */
static void build_command(const struct vm_config *c, bool network, char *text,
                          size_t size)
{
    if (!is_linux(c->kernel)) {          /* our test OS */
        snprintf(text, size, "%s", c->command);
        return;
    }
    size_t used = (size_t)snprintf(text, size, "quiet vmm.name=%s", c->name);
    if (c->boot_disk)
        used += (size_t)snprintf(text + used, size - used, " root=/dev/vda %s",
                                 c->disk_read_only[0] ? "ro" : "rw");
    if (network) {
        char address[32], dns[64];
        address_of(c, address, sizeof address);
        network_dns(dns, sizeof dns);
        used += (size_t)snprintf(text + used, size - used,
                                 " ip=%s::" NET_PREFIX "1:255.255.255.0:"
                                 "%s:eth0:off:%s", address, c->name, dns);
    }
    if (c->command[0])
        snprintf(text + used, size - used, " %s", c->command);
}

static void print_messages(const char *name)
{
    char *text = store_read(name, MESSAGES);
    if (text)
        fputs(text, stderr);
    free(text);
}

/* Start vmm-run in the background and wait until the guest runs. */
static int start_vm(const struct vm_config *c)
{
    char program[PATH_MAX], folder[PATH_MAX], messages[PATH_MAX];
    char disks[MOST_DISKS][PATH_MAX + 4], net[64], cpu[8], command[2048];
    const char *argv[40];
    unsigned n = 0;

    own_folder(folder);
    snprintf(program, sizeof program, "%.4000s/vmm-run", folder);
    store_folder(c->name, folder);
    store_file(c->name, MESSAGES, messages);

    bool network = c->network && network_is_up(c->number);
    if (c->network && !network)
        fprintf(stderr, "vmm: the network is not ready, so '%s' starts "
                        "without it. Run: sudo vmm network up\n", c->name);
    build_command(c, network, command, sizeof command);
    snprintf(cpu, sizeof cpu, "%u", c->cpu);

    argv[n++] = program;
    argv[n++] = "--kernel";
    argv[n++] = c->kernel;
    if (c->initrd[0]) {
        argv[n++] = "--initrd";
        argv[n++] = c->initrd;
    }
    for (unsigned i = 0; i < c->disk_count; i++) {
        snprintf(disks[i], sizeof disks[i], "%s%s", c->disk[i],
                 c->disk_read_only[i] ? ",ro" : "");
        argv[n++] = "--disk";
        argv[n++] = disks[i];
    }
    if (network) {
        snprintf(net, sizeof net, NET_TAP "%u,02:76:6d:00:00:%02x", c->number,
                 NET_FIRST + c->number);
        argv[n++] = "--net";
        argv[n++] = net;
    }
    argv[n++] = "--mem";
    argv[n++] = c->memory;
    argv[n++] = "--cpu";
    argv[n++] = cpu;
    argv[n++] = "--cmd";
    argv[n++] = command;
    argv[n++] = "--control";
    argv[n++] = folder;
    argv[n++] = "--ready-fd";
    argv[n++] = "3";
    argv[n] = NULL;

    int ready[2];
    if (pipe2(ready, O_CLOEXEC) < 0)
        return fail(EXIT_FAILED, "pipe: %s", strerror(errno));
    fflush(NULL);
    pid_t child = fork();
    if (child < 0)
        return fail(EXIT_FAILED, "fork: %s", strerror(errno));
    if (child == 0) {
        setsid();                        /* it outlives this terminal */
        int null = open("/dev/null", O_RDWR);
        int log = open(messages, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (null < 0 || log < 0)
            _exit(127);
        /* First move the pipe out of the way of the numbers we need. */
        int pipe_end = fcntl(ready[1], F_DUPFD, 10);
        dup2(null, 0);
        dup2(null, 1);
        dup2(log, 2);
        dup2(pipe_end, 3);
        close_range(4, ~0u, 0);
        if (chdir("/") < 0)
            _exit(127);
        execv(program, (char *const *)argv);
        dprintf(2, "vmm: cannot start %s: %s\n", program, strerror(errno));
        _exit(127);
    }
    close(ready[1]);

    /* One byte means "it runs". No byte means that it ended before that. */
    char byte;
    ssize_t got;
    do
        got = read(ready[0], &byte, 1);
    while (got < 0 && errno == EINTR);
    close(ready[0]);
    if (got == 1)
        return EXIT_OK;
    int status;
    waitpid(child, &status, 0);
    print_messages(c->name);
    return WIFEXITED(status) && WEXITSTATUS(status) == 2 ? EXIT_USAGE
                                                         : EXIT_FAILED;
}

static void report_start(const struct vm_config *c)
{
    char address[32];
    address_of(c, address, sizeof address);
    if (c->network && network_is_up(c->number))
        printf("'%s' is running. Its address is %s\n", c->name, address);
    else
        printf("'%s' is running\n", c->name);
}

/* The lowest number that no other VM has. 0: all are taken. */
static unsigned free_number(void)
{
    static char names[MOST_VMS][NAME_MAX_LENGTH + 1];
    bool taken[MOST_VMS + 1] = { false };
    unsigned count = store_list(names, MOST_VMS);
    for (unsigned i = 0; i < count; i++) {
        struct vm_config other;
        if (store_load(names[i], &other) == 0)
            taken[other.number] = true;
    }
    for (unsigned i = 1; i <= MOST_VMS && count < MOST_VMS; i++)
        if (!taken[i])
            return i;
    return 0;
}

static int use_file(const char *what, const char *path, char result[PATH_MAX])
{
    if (!realpath(path, result))
        return fail(EXIT_FAILED, "cannot open the %s %s: %s", what, path,
                    strerror(errno));
    return 0;
}

static int add_disk(struct vm_config *c, char *text, bool boot)
{
    if (c->disk_count == MOST_DISKS)
        return fail(EXIT_USAGE, "a VM can have at most %d disks", MOST_DISKS);
    size_t length = strlen(text);
    bool read_only = length > 3 && strcmp(text + length - 3, ",ro") == 0;
    if (read_only)
        text[length - 3] = '\0';
    /* The boot disk is always the first one. */
    unsigned slot = c->disk_count;
    if (boot) {
        for (; slot > 0; slot--) {
            strcpy(c->disk[slot], c->disk[slot - 1]);
            c->disk_read_only[slot] = c->disk_read_only[slot - 1];
        }
        c->boot_disk = true;
    }
    c->disk_read_only[slot] = read_only;
    c->disk_count++;
    return use_file("disk", text, c->disk[slot]);
}

int command_run(int argc, char **argv)
{
    static const struct option options[] = {
        { "name",    required_argument, NULL, 'n' },
        { "image",   required_argument, NULL, 'I' },
        { "disk",    required_argument, NULL, 'd' },
        { "kernel",  required_argument, NULL, 'k' },
        { "initrd",  required_argument, NULL, 'i' },
        { "mem",     required_argument, NULL, 'm' },
        { "cpu",     required_argument, NULL, 'p' },
        { "cmd",     required_argument, NULL, 'c' },
        { "no-net",  no_argument,       NULL, 'x' },
        { "console", no_argument,       NULL, 'o' },
        { NULL, 0, NULL, 0 },
    };
    static struct vm_config c;
    bool console = false;
    int option, result = 0;
    c.cpu = 100;
    c.network = true;
    strcpy(c.memory, "256M");

    while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
        char *end;
        switch (option) {
        case 'n':
            if (!store_name_is_valid(optarg))
                return fail(EXIT_USAGE, "a name has 1 to %d letters, digits, "
                                        "'-' or '_'", NAME_MAX_LENGTH);
            strcpy(c.name, optarg);
            break;
        case 'I':
            if (c.boot_disk)
                return fail(EXIT_USAGE, "--image can be given only once");
            result = add_disk(&c, optarg, true);
            break;
        case 'd':
            result = add_disk(&c, optarg, false);
            break;
        case 'k':
            result = use_file("kernel", optarg, c.kernel);
            break;
        case 'i':
            result = use_file("initramfs", optarg, c.initrd);
            break;
        case 'm':
            if (strlen(optarg) >= sizeof c.memory)
                return fail(EXIT_USAGE, "--mem needs a size such as 512M");
            strcpy(c.memory, optarg);
            break;
        case 'p': {
            unsigned long cpu = strtoul(optarg, &end, 10);
            if (*optarg < '0' || *optarg > '9' || *end || cpu < 1 || cpu > 100)
                return fail(EXIT_USAGE, "--cpu needs a whole number from 1 to "
                                        "100");
            c.cpu = (unsigned)cpu;
            break;
        }
        case 'c':
            if (strlen(optarg) >= sizeof c.command)
                return fail(EXIT_USAGE, "--cmd is too long");
            strcpy(c.command, optarg);
            break;
        case 'x':
            c.network = false;
            break;
        case 'o':
            console = true;
            break;
        default:
            return EXIT_USAGE;
        }
        if (result)
            return result;
    }
    if (optind != argc)
        return EXIT_USAGE;
    if (!c.name[0])
        return fail(EXIT_USAGE, "--name is missing");

    if (!c.kernel[0]) {
        if (!find_supplied("bzImage", c.kernel))
            return fail(EXIT_FAILED, "the supplied kernel is missing. Run "
                                     "'make guest', or use --kernel");
        if (!c.initrd[0] && !c.boot_disk &&
            !find_supplied("initramfs.cpio.gz", c.initrd))
            return fail(EXIT_FAILED, "the supplied initramfs is missing. Run "
                                     "'make guest', or use --initrd");
    }

    if ((result = store_open()) || (result = store_lock()))
        return result;
    if (store_exists(c.name))
        return fail(EXIT_REFUSED, "a VM named '%s' exists already. Start it "
                                  "with: vmm start %s", c.name, c.name);
    c.number = free_number();
    if (c.number == 0)
        return fail(EXIT_FAILED, "there can be at most %d VMs", MOST_VMS);
    if ((result = store_save(&c)))
        return result;
    result = start_vm(&c);
    if (result) {
        store_remove(c.name);            /* leave nothing behind */
        return result == EXIT_USAGE ? EXIT_FAILED : result;
    }
    report_start(&c);
    return console ? client_console(c.name) : EXIT_OK;
}

/* Read "NAME [--flag]..." Every flag that is given becomes true. */
static int parse(int argc, char **argv, const char **name,
                 const char *const *flags, bool *values)
{
    *name = NULL;
    for (int i = 1; i < argc; i++) {
        unsigned f = 0;
        if (argv[i][0] != '-') {
            if (*name)
                return EXIT_USAGE;
            *name = argv[i];
            continue;
        }
        while (flags && flags[f] && strcmp(flags[f], argv[i]) != 0)
            f++;
        if (!flags || !flags[f])
            return fail(EXIT_USAGE, "unknown option %s", argv[i]);
        values[f] = true;
    }
    return *name ? 0 : EXIT_USAGE;
}

/* The same, for a VM that must exist. */
static int parse_vm(int argc, char **argv, struct vm_config *c,
                    const char *const *flags, bool *values)
{
    const char *name;
    int result = parse(argc, argv, &name, flags, values);
    if (result || (result = store_open()))
        return result;
    return store_load(name, c);
}

int command_start(int argc, char **argv)
{
    static struct vm_config c;
    int result = parse_vm(argc, argv, &c, NULL, NULL);
    if (result || (result = store_lock()))
        return result;
    if (store_is_running(c.name))
        return fail(EXIT_REFUSED, "'%s' is already running", c.name);
    result = start_vm(&c);
    if (result == EXIT_OK)
        report_start(&c);
    return result == EXIT_USAGE ? EXIT_FAILED : result;
}

/* ---- Showing ------------------------------------------------------------- */

struct vm_state {
    char      state[16];                 /* running, paused, stopped...   */
    char      reply[REPLY];              /* of a running VM, or ""        */
    char      address[32];               /* "" without a network card     */
};

static void find_state(const struct vm_config *c, struct vm_state *s)
{
    memset(s, 0, sizeof *s);
    if (store_is_running(c->name)) {
        int fd = client_connect(c->name);
        bool ok = fd >= 0 && client_command(fd, "status", s->reply,
                                            sizeof s->reply) == 0;
        if (fd >= 0)
            close(fd);
        if (!ok || !json_get_text(s->reply, "state", s->state,
                                  sizeof s->state)) {
            /* It may have ended just now. */
            strcpy(s->state, store_is_running(c->name) ? "unknown"
                                                       : "stopped");
            s->reply[0] = '\0';
        }
        long long packets;
        if (json_get_number(s->reply, "net_sent_packets", &packets))
            address_of(c, s->address, sizeof s->address);
        return;
    }
    /* A VM that was killed could not write down its result. */
    char result[16] = "";
    char *text = store_read(c->name, CONTROL_RESULT);
    if (text)
        json_get_text(text, "result", result, sizeof result);
    free(text);
    strcpy(s->state, strcmp(result, "stopped") == 0 ||
                     strcmp(result, "finished") == 0 ? "stopped" : "failed");
}

static void format_time(long long ms, char *text, size_t size)
{
    long long s = ms / 1000;
    if (s >= 86400)
        snprintf(text, size, "%lldd %lldh", s / 86400, s % 86400 / 3600);
    else if (s >= 3600)
        snprintf(text, size, "%lldh %lldm", s / 3600, s % 3600 / 60);
    else if (s >= 60)
        snprintf(text, size, "%lldm %llds", s / 60, s % 60);
    else
        snprintf(text, size, "%llds", s);
}

static long long number_of(const struct vm_state *s, const char *name)
{
    long long value = 0;
    json_get_number(s->reply, name, &value);
    return value;
}

static void print_json(const struct vm_config *c, const struct vm_state *s)
{
    static const char *const numbers[] = {
        "pid", "uptime_ms", "cpu_ms", "resident_kb", "exits",
        "disk_read_bytes", "disk_written_bytes", "net_sent_packets",
        "net_sent_bytes", "net_received_packets", "net_received_bytes",
        "net_dropped_packets",
    };
    bool first = true;
    putchar('{');
    json_text(stdout, &first, "name", c->name);
    json_text(stdout, &first, "state", s->state);
    json_text(stdout, &first, "address", s->address);
    json_text(stdout, &first, "memory", c->memory);
    json_number(stdout, &first, "cpu_limit", c->cpu);
    json_text(stdout, &first, "kernel", c->kernel);
    printf(", \"disks\": [");
    for (unsigned i = 0; i < c->disk_count; i++) {
        bool inner = true;
        printf(i ? ", {" : "{");
        json_text(stdout, &inner, "file", c->disk[i]);
        printf(", \"read_only\": %s}", c->disk_read_only[i] ? "true" : "false");
    }
    putchar(']');
    for (size_t i = 0; i < sizeof numbers / sizeof numbers[0]; i++) {
        long long value;
        if (json_get_number(s->reply, numbers[i], &value))
            json_number(stdout, &first, numbers[i], value);
    }
    putchar('}');
}

int command_list(int argc, char **argv)
{
    static char names[MOST_VMS][NAME_MAX_LENGTH + 1];
    bool json = argc == 2 && strcmp(argv[1], "--json") == 0;
    if (argc > 2 || (argc == 2 && !json))
        return EXIT_USAGE;
    int result = store_open();
    if (result)
        return result;

    unsigned count = store_list(names, MOST_VMS), shown = 0;
    if (json)
        putchar('[');
    else if (count == 0)
        puts("There are no VMs. Create one with: vmm run --name NAME");
    else
        printf("%-20s %-9s %-8s %-6s %-14s %s\n", "NAME", "STATE", "MEMORY",
               "CPU", "ADDRESS", "UPTIME");
    for (unsigned i = 0; i < count; i++) {
        static struct vm_config c;
        struct vm_state s;
        if (store_load(names[i], &c) != 0)
            continue;                    /* deleted just now, or damaged */
        find_state(&c, &s);
        if (json) {
            fputs(shown ? ",\n " : "", stdout);
            print_json(&c, &s);
        } else {
            char uptime[32] = "-", cpu[8];
            if (s.reply[0])
                format_time(number_of(&s, "uptime_ms"), uptime, sizeof uptime);
            snprintf(cpu, sizeof cpu, "%u%%", c.cpu);
            printf("%-20s %-9s %-8s %-6s %-14s %s\n", c.name, s.state,
                   c.memory, cpu, s.address[0] ? s.address : "-", uptime);
        }
        shown++;
    }
    if (json)
        puts("]");
    return EXIT_OK;
}

int command_show(int argc, char **argv)
{
    static const char *const flags[] = { "--json", NULL };
    static struct vm_config c;
    struct vm_state s;
    bool json = false;
    int result = parse_vm(argc, argv, &c, flags, &json);
    if (result)
        return result;
    find_state(&c, &s);
    if (json) {
        print_json(&c, &s);
        putchar('\n');
        return EXIT_OK;
    }

    printf("Name:       %s\n", c.name);
    printf("State:      %s\n", s.state);
    if (s.reply[0]) {
        char uptime[32], cpu[32];
        long long ms = number_of(&s, "uptime_ms");
        format_time(ms, uptime, sizeof uptime);
        format_time(number_of(&s, "cpu_ms"), cpu, sizeof cpu);
        printf("Uptime:     %s\n", uptime);
        printf("CPU:        %s used, %lld%% on average, limit %u%%\n", cpu,
               ms > 0 ? number_of(&s, "cpu_ms") * 100 / ms : 0, c.cpu);
        printf("Memory:     %s, %lld MB in use on this computer\n", c.memory,
               number_of(&s, "resident_kb") / 1024);
        printf("Process:    %lld\n", number_of(&s, "pid"));
    } else {
        printf("CPU:        limit %u%%\n", c.cpu);
        printf("Memory:     %s\n", c.memory);
    }
    printf("Kernel:     %s\n", c.kernel);
    for (unsigned i = 0; i < c.disk_count; i++)
        printf("Disk %u:     %s%s%s\n", i + 1, c.disk[i],
               c.disk_read_only[i] ? " (read-only)" : "",
               i == 0 && c.boot_disk ? " (boot)" : "");
    if (s.reply[0] && c.disk_count)
        printf("Disk use:   %lld MB read, %lld MB written\n",
               number_of(&s, "disk_read_bytes") >> 20,
               number_of(&s, "disk_written_bytes") >> 20);
    if (s.address[0]) {
        printf("Address:    %s\n", s.address);
        printf("Network:    %lld packets sent, %lld received, %lld dropped\n",
               number_of(&s, "net_sent_packets"),
               number_of(&s, "net_received_packets"),
               number_of(&s, "net_dropped_packets"));
    }
    if (strcmp(s.state, "failed") == 0) {
        puts("Messages:");
        fflush(stdout);
        print_messages(c.name);
    }
    return EXIT_OK;
}

int command_log(int argc, char **argv)
{
    static struct vm_config c;
    int result = parse_vm(argc, argv, &c, NULL, NULL);
    if (result)
        return result;
    static const char *const files[] = { CONTROL_CONSOLE ".1",
                                         CONTROL_CONSOLE };
    for (unsigned i = 0; i < 2; i++) {
        char path[PATH_MAX], buffer[65536];
        store_file(c.name, files[i], path);
        FILE *f = fopen(path, "re");
        size_t n;
        while (f && (n = fread(buffer, 1, sizeof buffer, f)) > 0)
            fwrite(buffer, 1, n, stdout);
        if (f)
            fclose(f);
    }
    return EXIT_OK;
}

/* ---- Controlling --------------------------------------------------------- */

static int parse_running(int argc, char **argv, struct vm_config *c,
                         const char *const *flags, bool *values)
{
    int result = parse_vm(argc, argv, c, flags, values);
    if (result)
        return result;
    if (!store_is_running(c->name))
        return fail(EXIT_FAILED, "'%s' is not running", c->name);
    return 0;
}

static int simple_command(int argc, char **argv, const char *command,
                          const char *done)
{
    static struct vm_config c;
    char reply[REPLY];
    int result = parse_running(argc, argv, &c, NULL, NULL);
    if (result == 0)
        result = client_ask(c.name, command, reply, sizeof reply);
    if (result == 0)
        printf("'%s' is %s\n", c.name, done);
    return result;
}

int command_pause(int argc, char **argv)
{
    return simple_command(argc, argv, "pause", "paused");
}

int command_resume(int argc, char **argv)
{
    return simple_command(argc, argv, "resume", "running");
}

int command_console(int argc, char **argv)
{
    static struct vm_config c;
    int result = parse_running(argc, argv, &c, NULL, NULL);
    return result ? result : client_console(c.name);
}

int command_stop(int argc, char **argv)
{
    static const char *const flags[] = { "--force", NULL };
    static struct vm_config c;
    char reply[REPLY];
    bool force = false;
    int result = parse_running(argc, argv, &c, flags, &force);
    if (result)
        return result;
    result = client_ask(c.name, force ? "kill" : "stop", reply, sizeof reply);
    if (result && store_is_running(c.name))
        return result;
    for (unsigned i = 0; i < STOP_SECONDS * 50; i++) {
        if (!store_is_running(c.name)) {
            char *messages = store_read(c.name, MESSAGES);
            bool forced = messages && strstr(messages, "stopped by force");
            free(messages);
            printf("'%s' is stopped%s\n", c.name, forced
                   ? ". It did not react, so it was turned off by force" : "");
            return EXIT_OK;
        }
        nanosleep(&(struct timespec){ .tv_nsec = 20000000 }, NULL);
    }
    return fail(EXIT_FAILED, "'%s' does not stop. Try: vmm stop %s --force",
                c.name, c.name);
}

/* Is a disk image also used by another VM? */
static bool disk_is_shared(const struct vm_config *c, const char *disk)
{
    static char names[MOST_VMS][NAME_MAX_LENGTH + 1];
    unsigned count = store_list(names, MOST_VMS);
    for (unsigned i = 0; i < count; i++) {
        static struct vm_config other;
        if (strcmp(names[i], c->name) == 0 || store_load(names[i], &other))
            continue;
        for (unsigned d = 0; d < other.disk_count; d++)
            if (strcmp(other.disk[d], disk) == 0)
                return true;
    }
    return false;
}

int command_delete(int argc, char **argv)
{
    static const char *const flags[] = { "--yes", "--disks", NULL };
    static struct vm_config c;
    bool values[2] = { false, false };
    int result = parse_vm(argc, argv, &c, flags, values);
    if (result || (result = store_lock()))
        return result;
    if (store_is_running(c.name))
        return fail(EXIT_REFUSED, "'%s' is running. First: vmm stop %s",
                    c.name, c.name);
    bool disks = values[1] && c.disk_count > 0;
    for (unsigned i = 0; disks && i < c.disk_count; i++)
        if (disk_is_shared(&c, c.disk[i]))
            return fail(EXIT_REFUSED, "another VM uses the disk %s",
                        c.disk[i]);

    if (!values[0]) {
        char answer[16] = "";
        printf("Delete '%s'%s", c.name, disks ? " and these disks?\n" : "?");
        for (unsigned i = 0; disks && i < c.disk_count; i++)
            printf("  %s\n", c.disk[i]);
        printf(" Type yes: ");
        fflush(stdout);
        if (!fgets(answer, sizeof answer, stdin) ||
            strcmp(answer, "yes\n") != 0)
            return fail(EXIT_REFUSED, "nothing was deleted");
    }
    for (unsigned i = 0; disks && i < c.disk_count; i++)
        if (unlink(c.disk[i]) < 0 && errno != ENOENT)
            return fail(EXIT_FAILED, "cannot delete %s: %s", c.disk[i],
                        strerror(errno));
    result = store_remove(c.name);
    if (result == 0)
        printf("'%s' is deleted\n", c.name);
    return result;
}
