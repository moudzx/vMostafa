/* The commands of vmm, except those for the network. */
#define _GNU_SOURCE
#include "cli.h"
#include "cluster.h"
#include "control.h"
#include "json.h"
#include "saved.h"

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

/* The folder of this program, where vmostafa-run is too. */
void own_folder(char path[PATH_MAX])
{
    ssize_t n = readlink("/proc/self/exe", path, PATH_MAX - 1);
    path[n > 0 ? n : 0] = '\0';
    char *slash = strrchr(path, '/');
    if (slash)
        *slash = '\0';
}

/* The supplied files are in the project, or in lib/vmm after installing. */
bool find_supplied(const char *file, char result[PATH_MAX])
{
    static const char *const places[] = { "guest/out", "ml", "../lib/vmm" };
    char own[PATH_MAX], path[PATH_MAX];
    own_folder(own);
    for (unsigned i = 0; i < sizeof places / sizeof places[0]; i++) {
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
    snprintf(text, size, NET_PREFIX "%u", NET_FIRST + c->identity);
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

/* Start vmostafa-run in the background and wait until the guest runs. "restore"
 * is NULL for a normal start. */
int start_vm(const struct vm_config *c, const struct restore *restore)
{
    char program[PATH_MAX], folder[PATH_MAX], messages[PATH_MAX];
    char cluster[PATH_MAX], disks[MOST_DISKS][PATH_MAX + 4], net[80], cpu[8], command[2048];
    const char *argv[40];
    unsigned n = 0;

    own_folder(folder);
    snprintf(program, sizeof program, "%.4000s/vmostafa-run", folder);
    store_folder(c->name, folder);
    store_file(c->name, MESSAGES, messages);

    bool network = c->network && network_is_up(c->number);
    if (restore)
        network = restore->has_net;
    else if (c->network && !network)
        fprintf(stderr, "vmostafa: the network is not ready, so '%s' starts "
                        "without it. Run: sudo vmostafa network up\n", c->name);
    build_command(c, network, command, sizeof command);
    snprintf(cpu, sizeof cpu, "%u", c->cpu);

    argv[n++] = program;
    bool arrives = restore && !restore->file;
    if (arrives) {
        char file[PATH_MAX];
        store_file(".", CLUSTER_FILE, file);
        snprintf(cluster, sizeof cluster, "%s", file);
        argv[n++] = "--incoming";
        argv[n++] = "4";
        argv[n++] = "--cluster";
        argv[n++] = cluster;
    } else {
        argv[n++] = restore ? "--restore" : "--kernel";
        argv[n++] = restore ? restore->file : c->kernel;
    }
    if (c->initrd[0] && !restore) {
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
        char tap[48];
        snprintf(tap, sizeof tap, NET_TAP "%u+" NET_TAP "%u", c->number,
                 c->number + MOST_VMS);
        snprintf(net, sizeof net, "%s,02:76:6d:00:00:%02x",
                 restore && !restore->plugged ? "none" : tap,
                 NET_FIRST + c->identity);
        argv[n++] = "--net";
        argv[n++] = net;
    }
    if (!restore) {
        argv[n++] = "--mem";
        argv[n++] = c->memory;
        argv[n++] = "--cmd";
        argv[n++] = command;
    }
    argv[n++] = "--cpu";
    argv[n++] = cpu;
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
        int incoming = arrives ? fcntl(restore->incoming_fd, F_DUPFD, 10) : -1;
        dup2(null, 0);
        dup2(null, 1);
        dup2(log, 2);
        dup2(pipe_end, 3);
        if (arrives)
            dup2(incoming, 4);
        close_range(arrives ? 5 : 4, ~0u, 0);
        if (chdir("/") < 0)
            _exit(127);
        execv(program, (char *const *)argv);
        dprintf(2, "vmostafa: cannot start %s: %s\n", program, strerror(errno));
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

int make_disk(const char *path, const char *size)
{
    char *end;
    unsigned long long value = strtoull(size, &end, 10);
    value <<= *end == 'G' ? 30 : 20;
    if (*size < '1' || *size > '9' || value > 1ull << 44 ||
        (strcmp(end, "M") != 0 && strcmp(end, "G") != 0))
        return fail(EXIT_USAGE, "--size needs a size such as 512M or 2G");
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0)
        return fail(errno == EEXIST ? EXIT_REFUSED : EXIT_FAILED,
                    "cannot create %s: %s", path, strerror(errno));
    bool ok = ftruncate(fd, (off_t)value) == 0;
    close(fd);
    fflush(NULL);
    pid_t child = ok ? fork() : -1;
    if (child == 0) {
        setenv("PATH", "/usr/sbin:/usr/bin:/sbin:/bin", 1);
        execlp("mkfs.ext4", "mkfs.ext4", "-q", "-F", path, (char *)NULL);
        _exit(127);
    }
    int status = 1;
    if (child < 0 || waitpid(child, &status, 0) < 0 || status != 0) {
        unlink(path);
        return fail(EXIT_FAILED, "cannot make a file system in %s", path);
    }
    return EXIT_OK;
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
                                  "with: vmostafa start %s", c.name, c.name);
    c.number = c.identity = free_number();
    if (c.number == 0)
        return fail(EXIT_FAILED, "there can be at most %d VMs", MOST_VMS);
    if ((result = cluster_register(&c, 0)))
        return result;
    result = store_save(&c);
    if (result == 0)
        result = start_vm(&c, NULL);
    if (result) {
        store_remove(c.name);            /* leave nothing behind */
        cluster_forget(&c);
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
    if ((result = cluster_claim(&c)))
        return result;
    /* A restored copy may have had the address of its original. Now that it
     * starts from the beginning, it gets one of its own. */
    if (c.identity != c.number) {
        c.identity = c.number;
        if ((result = store_save(&c)))
            return result;
    }
    result = start_vm(&c, NULL);
    if (result == EXIT_OK)
        report_start(&c);
    return result == EXIT_USAGE ? EXIT_FAILED : result;
}

/* ---- Saving and restoring ------------------------------------------------ */

/* A full path for a file that may not exist yet. */
static int full_path(const char *file, char path[PATH_MAX])
{
    char folder[PATH_MAX], real[PATH_MAX];
    const char *slash = strrchr(file, '/');
    const char *last = slash ? slash + 1 : file;
    snprintf(folder, sizeof folder, "%.*s",
             slash ? (int)(slash - file) + 1 : 1, slash ? file : ".");
    if (!*last || strcmp(last, ".") == 0 || strcmp(last, "..") == 0)
        return fail(EXIT_USAGE, "'%s' is not the name of a file", file);
    if (!realpath(folder, real))
        return fail(EXIT_FAILED, "cannot open the folder %s: %s", folder,
                    strerror(errno));
    if (snprintf(path, PATH_MAX, "%.3800s/%.200s", real, last) >= 4000 ||
        strlen(last) > 200)
        return fail(EXIT_USAGE, "the name of the file is too long");
    return 0;
}

int command_snapshot(int argc, char **argv)
{
    static struct vm_config c;
    const char *names[2] = { NULL, NULL };
    char path[PATH_MAX], reply[REPLY];
    unsigned count = 0;
    bool stop = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--stop") == 0)
            stop = true;
        else if (argv[i][0] == '-')
            return fail(EXIT_USAGE, "unknown option %s", argv[i]);
        else if (count == 2)
            return EXIT_USAGE;
        else
            names[count++] = argv[i];
    }
    if (count != 2)
        return EXIT_USAGE;
    int result = store_open();
    if (result || (result = store_load(names[0], &c)) ||
        (result = full_path(names[1], path)))
        return result;
    if (!store_is_running(c.name))
        return fail(EXIT_FAILED, "'%s' is not running", c.name);
    if (access(path, F_OK) == 0)
        return fail(EXIT_REFUSED, "%s exists already", path);

    if ((result = client_snapshot(c.name, path, stop, reply, sizeof reply)))
        return result;
    long long bytes = 0, paused = 0;
    json_get_number(reply, "bytes", &bytes);
    json_get_number(reply, "paused_ms", &paused);
    if (bytes < 1 << 20)
        printf("'%s' is saved in %s (%lld KB)\n", c.name, path,
               (bytes + 1023) >> 10);
    else
        printf("'%s' is saved in %s (%lld MB)\n", c.name, path,
               (bytes + (1 << 19)) >> 20);
    if (!stop) {
        for (unsigned i = 0; i < c.disk_count; i++) {
            char copy[PATH_MAX];
            saved_disk_path(path, i, copy, sizeof copy);
            if (!c.disk_read_only[i])
                printf("Disk %u is in   %s\n", i + 1, copy);
        }
        printf("It was paused for %lld ms\n", paused);
        return EXIT_OK;
    }
    for (unsigned i = 0; i < STOP_SECONDS * 50; i++) {
        if (!store_is_running(c.name)) {
            printf("'%s' is stopped. Do not start it or change its disks "
                   "before you restore it\n", c.name);
            return EXIT_OK;
        }
        nanosleep(&(struct timespec){ .tv_nsec = 20000000 }, NULL);
    }
    return fail(EXIT_FAILED, "'%s' does not stop", c.name);
}

struct saved_info {
    struct vm_config  config;
    struct saved_disk disk[MOST_DISKS];
    bool              has_net;
};

/* Read the first parts of a file: what kind of VM is in it? */
static int read_saved(const char *path, struct saved_info *info)
{
    struct saved_reader r;
    struct saved_config config = { 0 };
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        return fail(EXIT_FAILED, "cannot open %s: %s", path, strerror(errno));
    memset(info, 0, sizeof *info);
    bool named = false, sized = false, ok = false;
    static char text[65536 + 1];
    const char *problem = NULL;

    int result = saved_read_start(&r, fd);
    while (result == 0 && !ok && (result = saved_next(&r)) == 0) {
        size_t length = (size_t)r.section.length;
        if (r.section.type == SAVED_VM_CONFIG && length < sizeof text) {
            memset(text, 0, sizeof text);
            result = saved_read(&r, text, length);
            named = result == 0 && store_parse(text, &info->config);
        } else if (r.section.type == SAVED_CONFIG && length >= sizeof config) {
            result = saved_read(&r, &config, sizeof config);
            sized = result == 0;
        } else if (r.section.type == SAVED_DISKS) {
            ok = named && sized && length <= sizeof info->disk &&
                 length == info->config.disk_count * sizeof info->disk[0] &&
                 config.device_count >= info->config.disk_count &&
                 saved_read(&r, info->disk, length) == 0;
            if (!ok && !r.error)
                problem = named ? "the file is damaged"
                                : "it was not saved with this command";
            info->has_net = config.device_count > info->config.disk_count;
            if (!ok)
                break;
            result = saved_finish(&r);
            break;
        }
        if (result == 0)
            result = saved_skip(&r);
    }
    close(fd);
    if (ok && result == 0)
        return 0;
    if (!problem)
        problem = r.error ? r.error : "the file is damaged";
    return fail(EXIT_FAILED, "cannot restore: %s", problem);
}

/* Make a new disk from the copy that belongs to the snapshot, so that the
 * snapshot can be used again. */
static int restore_disk(const char *path, unsigned index,
                        const struct saved_disk *info, const char *target)
{
    char copy[PATH_MAX];
    struct stat st;
    uint32_t crc = 0;
    saved_disk_path(path, index, copy, sizeof copy);
    int from = open(copy, O_RDONLY | O_CLOEXEC);
    if (from < 0)
        return fail(EXIT_FAILED, "cannot open the disk %s: %s", copy,
                    strerror(errno));
    int to = open(target, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (to < 0) {
        int error = errno;
        close(from);
        return fail(error == EEXIST ? EXIT_REFUSED : EXIT_FAILED,
                    "cannot create the disk %s: %s", target, strerror(error));
    }
    int result = 0;
    if (fstat(from, &st) < 0 || (uint64_t)st.st_size != info->size)
        result = fail(EXIT_FAILED, "%s has another size than before", copy);
    else if (saved_copy_disk(from, to, info->size, &crc) < 0)
        result = fail(EXIT_FAILED, "cannot copy %s: %s", copy,
                      strerror(errno));
    else if (crc != info->copy_crc)
        result = fail(EXIT_FAILED, "%s is damaged or was changed", copy);
    close(from);
    if (close(to) < 0 && !result)
        result = fail(EXIT_FAILED, "cannot write %s: %s", target,
                      strerror(errno));
    if (result)
        unlink(target);
    return result;
}

static bool number_is_free(unsigned number)
{
    static char names[MOST_VMS][NAME_MAX_LENGTH + 1];
    unsigned count = store_list(names, MOST_VMS);
    for (unsigned i = 0; i < count; i++) {
        static struct vm_config other;
        if (store_load(names[i], &other) == 0 && other.number == number)
            return false;
    }
    return count < MOST_VMS;
}

int command_restore(int argc, char **argv)
{
    static struct saved_info info;
    static struct vm_config old;
    struct vm_config *c = &info.config;
    const char *file = NULL, *name = NULL;
    char path[PATH_MAX];
    bool no_net = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--no-net") == 0)
            no_net = true;
        else if (strcmp(argv[i], "--name") == 0 && i + 1 < argc)
            name = argv[++i];
        else if (argv[i][0] == '-')
            return fail(EXIT_USAGE, "unknown option %s", argv[i]);
        else if (file)
            return EXIT_USAGE;
        else
            file = argv[i];
    }
    if (!file)
        return EXIT_USAGE;
    if (name && !store_name_is_valid(name))
        return fail(EXIT_USAGE, "'%s' is not a valid name", name);
    if (!realpath(file, path))
        return fail(EXIT_FAILED, "cannot open %s: %s", file, strerror(errno));
    int result = read_saved(path, &info);
    if (result || (result = store_open()) || (result = store_lock()))
        return result;
    if (name)
        strcpy(c->name, name);

    /* A VM that was saved with --stop goes on in its old place. */
    bool copied = false, same = false;
    for (unsigned i = 0; i < c->disk_count; i++)
        copied = copied || info.disk[i].copied;
    if (store_exists(c->name)) {
        if (store_is_running(c->name))
            return fail(EXIT_REFUSED, "'%s' is running. Stop it first, or "
                                      "choose another name with --name",
                        c->name);
        same = !copied && store_load(c->name, &old) == 0 &&
               old.number == c->number && old.disk_count == c->disk_count;
        for (unsigned i = 0; same && i < c->disk_count; i++)
            same = strcmp(old.disk[i], c->disk[i]) == 0;
        if (!same)
            return fail(EXIT_REFUSED, "there is another VM named '%s'. Delete "
                                      "it, or choose another name with --name",
                        c->name);
    }

    /* The guest remembers its address, so it can only be used once. */
    bool own_number = same || number_is_free(c->number);
    bool own_address = own_number && c->identity == c->number;
    bool plugged = info.has_net && !no_net && own_address;
    if (info.has_net && !no_net && !own_address)
        return fail(EXIT_REFUSED, "another VM has the address of this one. "
                                  "Delete that VM, or add --no-net");
    if (plugged && !network_is_up(c->number)) {
        plugged = false;
        fprintf(stderr, "vmostafa: the network is not ready, so '%s' continues "
                        "without it\n", c->name);
    }
    if (!own_number && (c->number = free_number()) == 0)
        return fail(EXIT_FAILED, "there can be at most %d VMs", MOST_VMS);
    /* In a cluster, the controller has to agree. */
    c->vm_id = same ? old.vm_id : 0;
    if (same)
        result = cluster_claim(c);
    else
        result = cluster_register(c, plugged ? c->number : 0);
    if (result)
        return result;

    unsigned made = 0;
    for (; made < c->disk_count && result == 0; made++) {
        if (!info.disk[made].copied)
            continue;
        char target[PATH_MAX];
        const char *slash = strrchr(path, '/');
        snprintf(target, sizeof target, "%.*s/%s-disk%u.img",
                 (int)(slash - path), path, c->name, made + 1);
        result = restore_disk(path, made, &info.disk[made], target);
        if (result)
            break;
        strcpy(c->disk[made], target);
    }
    if (result == 0)
        result = store_save(c);
    if (result == 0) {
        const struct restore restore = { path, -1, info.has_net, plugged };
        result = start_vm(c, &restore);
        if (result && !same)
            store_remove(c->name);
    }
    if (result && !same)
        cluster_forget(c);
    if (result) {                        /* leave nothing behind */
        for (unsigned i = 0; i < made; i++)
            if (info.disk[i].copied)
                unlink(c->disk[i]);
        return result == EXIT_USAGE ? EXIT_FAILED : result;
    }

    char address[32];
    address_of(c, address, sizeof address);
    if (plugged)
        printf("'%s' continues. Its address is %s\n", c->name, address);
    else
        printf("'%s' continues%s\n", c->name,
               info.has_net ? " without a network" : "");
    for (unsigned i = 0; i < c->disk_count; i++)
        if (info.disk[i].copied)
            printf("Disk %u is %s\n", i + 1, c->disk[i]);
    return EXIT_OK;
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
        puts("There are no VMs. Create one with: vmostafa run --name NAME");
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
    return fail(EXIT_FAILED, "'%s' does not stop. Try: vmostafa stop %s --force",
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
        return fail(EXIT_REFUSED, "'%s' is running. First: vmostafa stop %s",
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
    if ((result = cluster_forget(&c)))
        return result;
    for (unsigned i = 0; disks && i < c.disk_count; i++)
        if (unlink(c.disk[i]) < 0 && errno != ENOENT)
            return fail(EXIT_FAILED, "cannot delete %s: %s", c.disk[i],
                        strerror(errno));
    result = store_remove(c.name);
    if (result == 0)
        printf("'%s' is deleted\n", c.name);
    return result;
}

/* ---- limit --------------------------------------------------------------- */

int command_limit(int argc, char **argv)
{
    static struct vm_config c;
    char command[64], answer[4096], *end;
    int result;
    if (argc != 3)
        return EXIT_USAGE;
    long percent = strtol(argv[2], &end, 10);
    if (argv[2][0] < '0' || argv[2][0] > '9' || *end || percent < 1 ||
        percent > 100)
        return fail(EXIT_USAGE, "the limit is 1 to 100 percent of a processor");
    if ((result = store_open()) || (result = store_load(argv[1], &c)))
        return result;
    if (store_is_running(c.name)) {
        snprintf(command, sizeof command,
                 "{\"command\": \"limit\", \"percent\": %ld}\n", percent);
        if ((result = client_send(c.name, command, answer, sizeof answer)))
            return result;
    }
    c.cpu = (unsigned)percent;               /* for the next start, too */
    if ((result = store_save(&c)))
        return result;
    printf("'%s' may use %ld%% of a processor\n", c.name, percent);
    return EXIT_OK;
}
