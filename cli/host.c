/*
 * One host of a cluster. Its service tells the controller every two seconds
 * that it is there, takes VMs that arrive from other hosts, and removes what
 * is left of VMs that went away.
 */
#define _GNU_SOURCE
#include "cli.h"
#include "cluster.h"
#include "json.h"
#include "secure.h"

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define HELLO_MS   2000
#define MOST_LINE  131072
#define SPARE_MB   64                    /* what a VM needs besides its memory */

static struct cluster self;
static char reply[CLUSTER_REPLY];

/* The settings of the host are next to the folders of its VMs. */
static void host_file(const char *file, char path[PATH_MAX])
{
    store_file(".", file, path);
}

static bool load_self(void)
{
    char path[PATH_MAX];
    host_file(CLUSTER_FILE, path);
    return cluster_load(path, &self);
}

const struct cluster *cluster_own(void)
{
    return load_self() ? &self : NULL;
}

/* Print why the controller refused. */
int cluster_refused(int answer, const char *text)
{
    char error[256];
    if (answer < 0)
        return fail(EXIT_FAILED, "the controller at %s does not answer. Is it "
                                 "running? Try: vmostafa controller start",
                    self.controller);
    if (!json_get_text(text, "error", error, sizeof error))
        strcpy(error, "the controller refused");
    return fail(EXIT_REFUSED, "%s", error);
}
static int refused(int answer)
{
    return cluster_refused(answer, reply);
}

/* ---- Every VM is known to the controller --------------------------------- */

/* The controller gives each number only once. So only VMs that it does not
 * know are of interest here. */
static unsigned long long used_numbers(const char *except)
{
    static char names[MOST_VMS][NAME_MAX_LENGTH + 1];
    static struct vm_config other;
    unsigned long long used = 0;
    unsigned count = store_list(names, MOST_VMS);
    for (unsigned i = 0; i < count; i++)
        if (strcmp(names[i], except) != 0 &&
            store_load(names[i], &other) == 0 && other.vm_id == 0)
            used |= 1ull << other.number | 1ull << other.identity;
    return used;
}

/* "number" is the one it needs, or 0 if any will do. */
int cluster_register(struct vm_config *c, unsigned number)
{
    if (!load_self())
        return 0;
    struct cluster_request q = {
        .op = "register", .name = c->name, .number = number,
        .avoid = (long long)used_numbers(c->name),
    };
    long long id, given;
    int answer = cluster_ask(&self, &q, reply, sizeof reply);
    if (answer != 1 || !json_get_number(reply, "vm", &id) ||
        !json_get_number(reply, "number", &given))
        return refused(answer);
    c->vm_id = id;
    /* A restored copy without a network keeps its old address inside. */
    if (c->identity == c->number)
        c->identity = (unsigned)given;
    c->number = (unsigned)given;
    return 0;
}

int cluster_claim(const struct vm_config *c)
{
    if (c->vm_id == 0)
        return 0;
    if (!load_self())
        return fail(EXIT_REFUSED, "'%s' belongs to a cluster, but this host "
                                  "does not. Run: vmostafa host start", c->name);
    struct cluster_request q = { .op = "claim", .vm = c->vm_id };
    int answer = cluster_ask(&self, &q, reply, sizeof reply);
    return answer == 1 ? 0 : refused(answer);
}

int cluster_forget(const struct vm_config *c)
{
    if (c->vm_id == 0 || !load_self())
        return 0;
    struct cluster_request q = { .op = "delete", .vm = c->vm_id };
    int answer = cluster_ask(&self, &q, reply, sizeof reply);
    /* If it is gone already or elsewhere, only our folder is left. */
    return answer < 0 ? refused(answer) : 0;
}

/* ---- A VM arrives -------------------------------------------------------- */

static void answer_line(int fd, const char *error)
{
    char *text = NULL;
    size_t size;
    FILE *f = open_memstream(&text, &size);
    if (!f)
        return;
    bool first = true;
    fputc('{', f);
    json_number(f, &first, "ok", error == NULL);
    if (error)
        json_text(f, &first, "error", error);
    fputs("}\n", f);
    if (fclose(f) == 0)
        cluster_send(fd, text, size);
    free(text);
}

static long long memory_mb(const char *text)
{
    char *end;
    long long value = strtoll(text, &end, 10);
    return *end == 'G' ? value * 1024 : value;
}

static bool has_memory(long long needed)
{
    long long free_kb = 0;
    char line[128];
    FILE *f = fopen("/proc/meminfo", "re");
    while (f && fgets(line, sizeof line, f))
        if (sscanf(line, "MemAvailable: %lld", &free_kb) == 1)
            break;
    if (f)
        fclose(f);
    if (free_kb / 1024 < needed + SPARE_MB)
        return false;
    if (self.most_mb == 0)
        return true;
    static char names[MOST_VMS][NAME_MAX_LENGTH + 1];
    static struct vm_config other;
    unsigned count = store_list(names, MOST_VMS);
    for (unsigned i = 0; i < count; i++)
        if (store_is_running(names[i]) && store_load(names[i], &other) == 0)
            needed += memory_mb(other.memory);
    return needed <= self.most_mb;
}

/* Returns NULL if the VM can run here. */
static const char *check_vm(const struct vm_config *c, long long network,
                            long long memory)
{
    static struct vm_config old;
    if (store_exists(c->name)) {
        /* It was here before, and its old process may be about to end. */
        if (store_load(c->name, &old) || old.vm_id != c->vm_id)
            return "the other host has another VM with this name";
        for (unsigned i = 0; store_is_running(c->name); i++) {
            if (i == 250)
                return "the VM still runs on the other host";
            nanosleep(&(struct timespec){ .tv_nsec = 20000000 }, NULL);
        }
        if (store_remove(c->name))
            return "the other host cannot remove the old folder of the VM";
    }
    if (used_numbers(c->name) >> c->number & 1)
        return "the other host has a VM with the same address";
    if (access(c->kernel, R_OK) < 0 ||
        (c->initrd[0] && access(c->initrd, R_OK) < 0))
        return "the other host does not have the kernel of the VM";
    for (unsigned i = 0; i < c->disk_count; i++)
        if (access(c->disk[i], c->disk_read_only[i] ? R_OK : R_OK | W_OK) < 0)
            return "the other host cannot use a disk of the VM";
    if (!has_memory(memory))
        return "the other host does not have enough memory";
    if (network == 2 && !network_is_up(c->number))
        return "the network of the other host is not ready";
    return NULL;
}

/* Until the controller says that it belongs to us, this is only a copy. */
static bool mark_arriving(const char *name)
{
    char path[PATH_MAX];
    store_file(name, STORE_ARRIVING, path);
    int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    return fd >= 0 && close(fd) == 0;
}

/* In a process of its own. */
static void receive_vm(int fd)
{
    static char line[MOST_LINE], text[MOST_LINE];
    static struct vm_config c;
    char key[CLUSTER_KEY + 1], command[16];
    long long vm = 0, network = 0, memory = 0;
    struct timeval limit = { .tv_sec = 5 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
    struct secure *secure = secure_new(fd, self.key, true);
    if (!secure || secure_handshake(secure) != 1 ||
        (fd = secure_socket(secure, true)) < 0) {
        service_say("a stranger was refused");
        return;
    }
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
    if (!cluster_read_line(fd, line, sizeof line))
        return;
    if (!json_get_text(line, "key", key, sizeof key) ||
        !cluster_same_key(key, self.key)) {
        answer_line(fd, "the key is wrong");
        return;
    }
    if (!json_get_text(line, "command", command, sizeof command) ||
        strcmp(command, "receive") != 0 ||
        !json_get_number(line, "vm", &vm) ||
        !json_get_number(line, "network", &network) ||
        !json_get_number(line, "memory_mb", &memory) ||
        !json_get_text(line, "config", text, sizeof text) ||
        !store_parse(text, &c) || c.vm_id != vm || vm == 0) {
        answer_line(fd, "this is not a VM");
        return;
    }
    if (store_lock()) {
        answer_line(fd, "the other host is busy");
        return;
    }
    const char *problem = check_vm(&c, network, memory);
    if (!problem && (store_save(&c) || !mark_arriving(c.name)))
        problem = "the other host cannot save the configuration";
    answer_line(fd, problem);
    if (problem) {
        service_say("%s was refused: %s", c.name, problem);
        return;
    }
    const struct restore restore = { NULL, fd, network != 0, network == 2 };
    service_say("%s arrives", c.name);
    if (start_vm(&c, &restore)) {
        service_say("%s cannot start", c.name);
        store_remove(c.name);
    }
}

/* ---- VMs that went away -------------------------------------------------- */

/* In a process of its own, so that the lock is released at the end. */
static void clean_up_one(const char *name)
{
    static struct vm_config c;
    char path[PATH_MAX], owner[CLUSTER_NAME + 1] = "";
    if (store_lock() || store_load(name, &c) || c.vm_id == 0)
        return;
    struct cluster_request q = { .op = "owner", .vm = c.vm_id };
    int answer = cluster_ask(&self, &q, reply, sizeof reply);
    if (answer < 0 || (answer == 1 && !json_get_text(reply, "owner", owner,
                                                     sizeof owner)))
        return;
    store_file(name, STORE_ARRIVING, path);
    bool arriving = access(path, F_OK) == 0;
    if (strcmp(owner, self.name) == 0) {
        unlink(path);                        /* it has arrived */
    } else if (!store_is_running(name) && (answer == 1 || arriving)) {
        /* If the controller does not know a VM that was really ours, keep
         * it: then something is wrong with the controller. */
        if (store_remove(name) == 0)
            service_say("removed the old copy of %s", name);
    }
}

/* Remove folders of VMs that belong to another host now. This also covers
 * migrations that failed on their way here. */
static void clean_up(void)
{
    static char names[MOST_VMS][NAME_MAX_LENGTH + 1];
    unsigned count = store_list(names, MOST_VMS);
    for (unsigned i = 0; i < count; i++) {
        char path[PATH_MAX];
        store_file(names[i], STORE_ARRIVING, path);
        if (store_is_running(names[i]) && access(path, F_OK) != 0)
            continue;
        pid_t child = fork();
        if (child == 0) {
            clean_up_one(names[i]);
            _exit(0);
        }
        if (child > 0)
            waitpid(child, NULL, 0);
    }
}

/* VMs that were created before this host had a cluster */
static void register_old_vms(void)
{
    static char names[MOST_VMS][NAME_MAX_LENGTH + 1];
    static struct vm_config c;
    unsigned count = store_list(names, MOST_VMS);
    for (unsigned i = 0; i < count; i++) {
        if (store_load(names[i], &c) || c.vm_id != 0 ||
            c.number != c.identity)
            continue;
        if (cluster_register(&c, c.number) == 0)
            store_save(&c);
        else
            fprintf(stderr, "vmostafa: so '%s' stays here and cannot move\n",
                    c.name);
    }
}

/* ---- The service --------------------------------------------------------- */

static volatile sig_atomic_t stopping;

static void on_signal(int number)
{
    (void)number;
    stopping = 1;
}

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int serve(int listen_fd, const char *address)
{
    struct cluster_request hello = { .op = "hello", .address = address };
    long long next = 0, measure_ms = 0;
    bool silent = false;
    int measuring = -1;
    while (!stopping) {
        int child_id;
        while ((child_id = waitpid(-1, NULL, WNOHANG)) > 0)
            if (child_id == measuring) {
                service_say("the measurements ended. They are started again");
                measuring = -1;
                measure_ms = now_ms() + 1000;
            }
        if (measuring < 0 && now_ms() >= measure_ms)
            measuring = measure_start(&self, address);
        if (now_ms() >= next) {
            bool answered =
                cluster_ask(&self, &hello, reply, sizeof reply) == 1;
            if (answered == silent)
                service_say(answered ? "the controller is there again"
                                     : "the controller does not answer");
            silent = !answered;
            if (answered)
                clean_up();
            next = now_ms() + HELLO_MS;
        }
        struct pollfd fds = { .fd = listen_fd, .events = POLLIN };
        long long wait = next - now_ms();
        if (poll(&fds, 1, wait > 0 ? (int)wait : 0) <= 0)
            continue;
        int fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
        if (fd < 0)
            continue;
        pid_t child = fork();
        if (child == 0) {
            signal(SIGTERM, SIG_DFL);
            signal(SIGINT, SIG_DFL);
            close(listen_fd);
            receive_vm(fd);
            _exit(0);
        }
        close(fd);
    }
    struct cluster_request bye = { .op = "bye" };
    cluster_ask(&self, &bye, reply, sizeof reply);
    service_say("stopped");
    return EXIT_OK;
}

static int read_key(const char *file)
{
    FILE *f = fopen(file, "re");
    if (!f)
        return fail(EXIT_FAILED, "cannot open the key %s: %s. Start the "
                                 "controller first, or use --key", file,
                    strerror(errno));
    bool ok = fscanf(f, "%64s", self.key) == 1 &&
              strlen(self.key) == CLUSTER_KEY;
    fclose(f);
    return ok ? 0 : fail(EXIT_FAILED, "this is not a key: %s", file);
}

static int read_options(int argc, char **argv)
{
    static const struct option options[] = {
        { "name",       required_argument, NULL, 'n' },
        { "controller", required_argument, NULL, 'c' },
        { "key",        required_argument, NULL, 'k' },
        { "listen",     required_argument, NULL, 'l' },
        { "mem",        required_argument, NULL, 'm' },
        { NULL, 0, NULL, 0 },
    };
    char ip[CLUSTER_ADDRESS], test[64], path[PATH_MAX];
    const char *key = NULL;
    unsigned port;
    bool known = load_self();
    int option, result;
    if (!known) {
        strcpy(self.controller, "127.0.0.1:7700");
        strcpy(self.listen, "127.0.0.1");
    }
    while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
        switch (option) {
        case 'n':
            if (!store_name_is_valid(optarg))
                return fail(EXIT_USAGE, "a name has 1 to %d letters, digits, "
                                        "'-' or '_'", CLUSTER_NAME);
            if (known && strcmp(self.name, optarg) != 0)
                return fail(EXIT_REFUSED, "this host is already named %s",
                            self.name);
            strcpy(self.name, optarg);
            break;
        case 'c':
            if (strlen(optarg) >= sizeof self.controller ||
                !cluster_split(optarg, ip, sizeof ip, &port))
                return fail(EXIT_USAGE, "--controller needs an address such "
                                        "as 127.0.0.1:7700");
            strcpy(self.controller, optarg);
            break;
        case 'k':
            key = optarg;
            break;
        case 'l':
            snprintf(test, sizeof test, "%.40s:0", optarg);
            if (!cluster_split(test, ip, sizeof ip, &port) ||
                strlen(optarg) >= sizeof self.listen)
                return fail(EXIT_USAGE, "--listen needs an IP address");
            strcpy(self.listen, optarg);
            break;
        case 'm':
            self.most_mb = memory_mb(optarg);
            if (self.most_mb < 16)
                return fail(EXIT_USAGE, "--mem needs a size such as 8G");
            break;
        default:
            return EXIT_USAGE;
        }
    }
    if (optind != argc)
        return EXIT_USAGE;
    if (!self.name[0])
        return fail(EXIT_USAGE, "give this host a name with --name");
    if (key || !known) {
        if (!key) {
            if ((result = controller_folder(path)))
                return result;
            strcat(path, "/key");
        }
        if ((result = read_key(key ? key : path)))
            return result;
    }
    return 0;
}

int command_host(int argc, char **argv)
{
    char lock[PATH_MAX], file[PATH_MAX], address[64], actual[64];
    const char *what = argc > 1 ? argv[1] : "";
    int result = store_open();
    if (result)
        return result;
    host_file("host.lock", lock);
    if (strcmp(what, "status") == 0 && argc == 2) {
        int pid = daemon_pid(lock);
        if (!load_self())
            puts("This host has no cluster");
        else if (pid)
            printf("Host %s runs as process %d\n", self.name, pid);
        else
            printf("Host %s is not running\n", self.name);
        return pid ? EXIT_OK : EXIT_FAILED;
    }
    if (strcmp(what, "stop") == 0 && argc == 2) {
        result = daemon_stop(lock);
        if (result == 0)
            puts("The host is stopped. Its VMs go on, but no VM can arrive");
        return result;
    }
    bool background = strcmp(what, "start") == 0;
    if (!background && strcmp(what, "run") != 0)
        return EXIT_USAGE;
    if ((result = read_options(argc - 1, argv + 1)))
        return result;
    if (daemon_pid(lock))
        return fail(EXIT_REFUSED, "host %s is already running", self.name);
    snprintf(address, sizeof address, "%.20s:0", self.listen);
    int fd = service_listen(address, actual, sizeof actual);
    if (fd < 0)
        return EXIT_FAILED;

    /* After a crash of this service, its old entry has to time out first. */
    struct cluster_request hello = { .op = "hello", .address = actual,
                                     .number = 1 };
    int answer = cluster_ask(&self, &hello, reply, sizeof reply);
    for (unsigned i = 0; answer == 0 && i < 7; i++) {
        sleep(1);
        answer = cluster_ask(&self, &hello, reply, sizeof reply);
    }
    if (answer != 1)
        return refused(answer);
    host_file(CLUSTER_FILE, file);
    if (!cluster_save(file, &self))
        return fail(EXIT_FAILED, "cannot write %s: %s", file,
                    strerror(errno));
    register_old_vms();

    printf("Host %s is ready at %s\n", self.name, actual);
    if (background) {
        host_file("host.log", file);
        if ((result = daemon_start(file)))
            return result;
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGPIPE, SIG_IGN);
    if ((result = daemon_lock(lock)))
        return result;
    daemon_ready();
    service_say("host %s is ready at %s", self.name, actual);
    return serve(fd, actual);
}

/* ---- Commands for all hosts ---------------------------------------------- */

int command_hosts(int argc, char **argv)
{
    if (argc != 1)
        return EXIT_USAGE;
    int result = store_open();
    if (result)
        return result;
    bool known = load_self();
    if (!known && lab_is_running())
        return command_in_lab(argc, argv);
    if (!known)
        return fail(EXIT_FAILED, "this host has no cluster. Run: vmostafa host "
                                 "start --name NAME");
    struct cluster_request q = { .op = "list" };
    int answer = cluster_ask(&self, &q, reply, sizeof reply);
    if (answer != 1)
        return refused(answer);
    printf("%-16s %-8s %-16s %-22s %s\n", "HOST", "STATE", "HEALTH", "ADDRESS",
           "VMS");
    for (unsigned i = 1; ; i++) {
        char name[64], host[CLUSTER_NAME + 1], address[64] = "";
        char health[64] = "-";
        long long online = 0;
        snprintf(name, sizeof name, "host%u", i);
        if (!json_get_text(reply, name, host, sizeof host))
            break;
        snprintf(name, sizeof name, "host%u_address", i);
        json_get_text(reply, name, address, sizeof address);
        snprintf(name, sizeof name, "host%u_online", i);
        json_get_number(reply, name, &online);
        snprintf(name, sizeof name, "host%u_health", i);
        json_get_text(reply, name, health, sizeof health);
        printf("%-16s %-8s %-16s %-22s", host, online ? "online" : "offline",
               online ? health : "-", online ? address : "-");
        unsigned count = 0;
        for (unsigned v = 1; ; v++) {
            char vm[CLUSTER_NAME + 1], owner[CLUSTER_NAME + 1];
            snprintf(name, sizeof name, "vm%u", v);
            if (!json_get_text(reply, name, vm, sizeof vm))
                break;
            snprintf(name, sizeof name, "vm%u_owner", v);
            if (json_get_text(reply, name, owner, sizeof owner) &&
                strcmp(owner, host) == 0)
                printf("%s%s", count++ ? ", " : " ", vm);
        }
        puts(count ? "" : " -");
    }
    return EXIT_OK;
}

/* Show how far it is, until this process is ended. */
static void show_progress(const char *name)
{
    char status[4096];
    for (;;) {
        long long round = 0, sent = 0, left = 0, slower = 0;
        nanosleep(&(struct timespec){ .tv_nsec = 200000000 }, NULL);
        int fd = client_connect(name);
        if (fd >= 0 && client_command(fd, "status", status,
                                      sizeof status) == 0 &&
            json_get_number(status, "rounds", &round)) {
            json_get_number(status, "sent_bytes", &sent);
            json_get_number(status, "left_bytes", &left);
            json_get_number(status, "slowed_by", &slower);
            printf("\rRound %lld: %lld MB sent, %lld MB left", round,
                   sent >> 20, left >> 20);
            if (slower)
                printf(", the VM is slowed down by %lld%%", slower);
            printf("   ");
            fflush(stdout);
        }
        if (fd >= 0)
            close(fd);
    }
}

/* It runs elsewhere now, so our folder can go. The service of this host would
 * do it too, but this is faster. */
static void remove_old(const char *name)
{
    for (unsigned i = 0; store_is_running(name) && i < 250; i++)
        nanosleep(&(struct timespec){ .tv_nsec = 20000000 }, NULL);
    if (store_lock() == 0 && store_exists(name) && !store_is_running(name))
        store_remove(name);
}

int command_migrate(int argc, char **argv)
{
    static const struct option options[] = {
        { "to",     required_argument, NULL, 't' },
        { "pause",  required_argument, NULL, 'p' },
        { "at-most", required_argument, NULL, 'm' },
        { "speed",  required_argument, NULL, 's' },
        { "cancel", no_argument,       NULL, 'c' },
        { "progress", no_argument,     NULL, 'P' },
        { NULL, 0, NULL, 0 },
    };
    static struct vm_config c;
    const char *to = NULL;
    char path[PATH_MAX], answer[4096];
    long long pause = 200, most = 0, speed = 0, *number;
    bool cancel = false, progress = isatty(1);
    int option, result;
    while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
        char *end;
        switch (option) {
        case 't':
            to = optarg;
            break;
        case 'p':
        case 'm':
        case 's':
            number = option == 'p' ? &pause : option == 'm' ? &most : &speed;
            *number = strtoll(optarg, &end, 10);
            if (*optarg < '0' || *optarg > '9' || *end || *number < 1 ||
                *number > 1000000)
                return fail(EXIT_USAGE, "--pause, --at-most and --speed need "
                                        "a whole number");
            break;
        case 'c':
            cancel = true;
            break;
        case 'P':
            progress = true;
            break;
        default:
            return EXIT_USAGE;
        }
    }
    if (optind != argc - 1 || !to == !cancel)
        return EXIT_USAGE;
    if (to && !store_name_is_valid(to))
        return fail(EXIT_USAGE, "'%s' is not a valid name", to);
    if ((result = store_open()) || (result = store_load(argv[optind], &c)))
        return result;
    if (!store_is_running(c.name))
        return fail(EXIT_FAILED, "'%s' is not running", c.name);
    if (cancel)
        return client_ask(c.name, "cancel-migration", answer, sizeof answer);
    if (!load_self())
        return fail(EXIT_FAILED, "this host has no cluster. Run: vmostafa host "
                                 "start --name NAME");
    if (c.vm_id == 0)
        return fail(EXIT_REFUSED, "'%s' is not known to the controller. Run "
                                  "'vmostafa host stop' and 'vmostafa host start'",
                    c.name);

    host_file(CLUSTER_FILE, path);
    char *command = NULL;
    size_t size;
    FILE *f = open_memstream(&command, &size);
    if (!f)
        return fail(EXIT_FAILED, "not enough memory");
    bool first = true;
    fputc('{', f);
    json_text(f, &first, "command", "migrate");
    json_text(f, &first, "cluster", path);
    json_text(f, &first, "to", to);
    json_number(f, &first, "vm", c.vm_id);
    json_number(f, &first, "pause_ms", pause);
    json_number(f, &first, "most_ms", most);
    json_number(f, &first, "speed_mb", speed);
    fputs("}\n", f);
    fclose(f);

    fflush(NULL);
    pid_t child = progress ? fork() : -1;
    if (child == 0)
        show_progress(c.name);
    result = client_send(c.name, command, answer, sizeof answer);
    free(command);
    if (child > 0) {
        kill(child, SIGTERM);
        waitpid(child, NULL, 0);
        printf("\r%-70s\r", "");
        fflush(stdout);
    }
    if (result)
        return result;
    long long rounds = 0, bytes = 0, paused = 0;
    json_get_number(answer, "rounds", &rounds);
    json_get_number(answer, "bytes", &bytes);
    json_get_number(answer, "paused_us", &paused);
    printf("'%s' runs on host %s now. It was paused for %lld.%lld ms "
           "(%lld rounds, %lld MB sent)\n", c.name, to, paused / 1000,
           paused / 100 % 10, rounds, bytes >> 20);
    fflush(stdout);
    remove_old(c.name);
    return EXIT_OK;
}
