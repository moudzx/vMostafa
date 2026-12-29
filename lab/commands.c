/* The commands "vmostafa lab" and "vmostafa fault", and "vmostafa --host NAME". */
#define _GNU_SOURCE
#include "cli.h"
#include "lab.h"

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

/* ---- Talking to the service ---------------------------------------------- */

static int lab_connect(bool quiet)
{
    struct sockaddr_un address = { .sun_family = AF_UNIX,
                                   .sun_path = LAB_SOCKET };
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd >= 0 &&
        connect(fd, (struct sockaddr *)&address, sizeof address) == 0)
        return fd;
    int error = errno;
    if (fd >= 0)
        close(fd);
    if (quiet)
        return -1;
    if (error == EACCES)
        fail(EXIT_REFUSED, "the lab belongs to somebody else");
    else
        fail(EXIT_FAILED, "there is no lab. Run: sudo vmostafa lab up");
    return -1;
}

static bool lab_send(int fd, const char *const *words, unsigned count,
                     const int *files, unsigned file_count)
{
    static char text[LAB_MESSAGE];
    size_t used = 0;
    for (unsigned i = 0; i < count; i++) {
        size_t n = strlen(words[i]) + 1;
        if (used + n > sizeof text - 1)
            return fail(false, "the command is too long");
        memcpy(text + used, words[i], n);
        used += n;
    }
    union { struct cmsghdr align; char bytes[CMSG_SPACE(3 * sizeof(int))]; } c;
    struct iovec piece = { text, used };
    struct msghdr message = { .msg_iov = &piece, .msg_iovlen = 1 };
    if (file_count) {
        memset(&c, 0, sizeof c);
        message.msg_control = &c;
        message.msg_controllen = CMSG_SPACE(file_count * sizeof(int));
        struct cmsghdr *h = CMSG_FIRSTHDR(&message);
        h->cmsg_level = SOL_SOCKET;
        h->cmsg_type = SCM_RIGHTS;
        h->cmsg_len = CMSG_LEN(file_count * sizeof(int));
        memcpy(CMSG_DATA(h), files, file_count * sizeof(int));
    }
    return sendmsg(fd, &message, MSG_NOSIGNAL) == (ssize_t)used ||
           fail(false, "the lab does not answer");
}

/* Print the answer. The first byte is the exit code. */
static int lab_answer(int fd)
{
    char text[8192];
    ssize_t n;
    do
        n = recv(fd, text, sizeof text - 1, 0);
    while (n < 0 && errno == EINTR);
    if (n < 1)
        return fail(EXIT_FAILED, "the lab does not answer");
    text[n] = '\0';
    if (text[0] != EXIT_OK && text[1])
        fail(text[0], "%s", text + 1);
    else if (text[1])
        puts(text + 1);
    return (unsigned char)text[0];
}

static int lab_ask(const char *const *words, unsigned count, const int *files,
                   unsigned file_count)
{
    int fd = lab_connect(false);
    if (fd < 0)
        return EXIT_FAILED;
    int result = lab_send(fd, words, count, files, file_count)
                     ? lab_answer(fd) : EXIT_FAILED;
    close(fd);
    return result;
}

/* ---- Running a program in a host ----------------------------------------- */

static int run_fd = -1;
static void pass_on(int number)
{
    char byte = (char)number;
    int saved = errno;
    if (send(run_fd, &byte, 1, MSG_NOSIGNAL) < 0) {
        /* It has ended already, and we will see that in a moment. */
    }
    errno = saved;
}

int lab_run(const char *host, int argc, char **argv)
{
    const char *words[LAB_WORDS];
    static const int files[] = { 0, 1, 2 };
    char folder[PATH_MAX];
    unsigned count = 0;
    const char *terminal = getenv("TERM");
    words[count++] = "run";
    words[count++] = host;
    words[count++] = getcwd(folder, sizeof folder) ? folder : "/";
    words[count++] = terminal ? terminal : "";
    for (int i = 0; i < argc; i++) {
        if (count == LAB_WORDS - 1)
            return fail(EXIT_USAGE, "the command is too long");
        words[count++] = argv[i];
    }
    if ((run_fd = lab_connect(false)) < 0)
        return EXIT_FAILED;
    if (!lab_send(run_fd, words, count, files, 3))
        return EXIT_FAILED;
    signal(SIGINT, pass_on);
    signal(SIGTERM, pass_on);
    signal(SIGHUP, pass_on);
    signal(SIGQUIT, pass_on);
    return lab_answer(run_fd);
}

/* ---- vmostafa lab ------------------------------------------------------------- */

/* "sudo" tells who has called it, and the password window (pkexec) does, too.
 * Without root rights, nobody else can be the owner. */
int lab_owner(struct lab_options *lab)
{
    const char *uid = getenv("SUDO_UID"), *own = getenv("VMM_LAB_HOME");
    if (!uid || !*uid)
        uid = getenv("PKEXEC_UID");
    if (geteuid() != 0)
        uid = NULL;
    struct passwd *entry =
        getpwuid(uid && *uid ? (uid_t)strtoul(uid, NULL, 10) : getuid());
    if (!entry)
        return fail(EXIT_FAILED, "you have no entry in the list of users");
    lab->uid = entry->pw_uid;
    lab->gid = entry->pw_gid;
    snprintf(lab->user, sizeof lab->user, "%s", entry->pw_name);
    snprintf(lab->home, sizeof lab->home, "%.3000s", entry->pw_dir);
    if (own && *own == '/')
        snprintf(lab->folder, sizeof lab->folder, "%.3500s", own);
    else
        snprintf(lab->folder, sizeof lab->folder,
                 "%.3000s/.local/share/vmm-lab", entry->pw_dir);
    ssize_t n = readlink("/proc/self/exe", lab->program,
                         sizeof lab->program - 1);
    if (n <= 0)
        return fail(EXIT_FAILED, "cannot find this program");
    lab->program[n] = '\0';
    return 0;
}

/* The folders belong to the user, so make them with his rights. */
static int make_folders(const struct lab_options *lab)
{
    char path[PATH_MAX];
    static const char *const names[] = { "controller", "disks", "switch" };
    bool ok = setegid(lab->gid) == 0 && seteuid(lab->uid) == 0;
    snprintf(path, sizeof path, "%s", lab->folder);
    ok = ok && store_make_folders(path) == 0;
    for (unsigned i = 0; ok && i < 3 + lab->hosts; i++) {
        if (i < 3)
            snprintf(path, sizeof path, "%.4000s/%s", lab->folder, names[i]);
        else
            snprintf(path, sizeof path, "%.4000s/lab%u", lab->folder, i - 2);
        ok = mkdir(path, 0700) == 0 || errno == EEXIST;
    }
    int error = errno;
    if (seteuid(0) < 0 || setegid(0) < 0)
        abort();
    return ok ? 0 : fail(EXIT_FAILED, "cannot create %s: %s", path,
                         strerror(error));
}

static int lab_up(int argc, char **argv)
{
    static const struct option options[] = {
        { "hosts", required_argument, NULL, 'n' },
        { "cpus",  required_argument, NULL, 'c' },
        { "mem",   required_argument, NULL, 'm' },
        { "controller", required_argument, NULL, 'o' },
        { "folder", required_argument, NULL, 'f' },
        { NULL, 0, NULL, 0 },
    };
    static struct lab_options lab;
    unsigned long value;
    int option, result;
    lab.hosts = 3;
    lab.cpus = 2;
    lab.memory_mb = 2048;
    while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
        char *end = NULL;
        if (option == '?')
            return EXIT_USAGE;
        value = strtoul(optarg, &end, 10);
        /* The password window forgets VMM_LAB_HOME, so this is the same. */
        if (option == 'f' && *optarg == '/' &&
            setenv("VMM_LAB_HOME", optarg, 1) == 0)
            continue;
        if (option == 'o' && strncmp(optarg, "lab", 3) == 0 &&
            optarg[3] >= '1' && optarg[3] <= '0' + LAB_MOST && !optarg[4])
            lab.controller = (unsigned)(optarg[3] - '0');
        else if (option == 'n' && !*end && value >= 1 && value <= LAB_MOST)
            lab.hosts = (unsigned)value;
        else if (option == 'c' && !*end && value >= 1 && value <= 64)
            lab.cpus = (unsigned)value;
        else if (option == 'm' && value >= 1 && value < 1000000 &&
                 (strcmp(end, "M") == 0 || strcmp(end, "G") == 0))
            lab.memory_mb = (unsigned)(*end == 'G' ? value * 1024 : value);
        else
            return fail(EXIT_USAGE, "--hosts needs 1 to %d, --cpus 1 to 64, "
                                    "--mem a size such as 2G, and "
                                    "--controller a host such as lab1",
                        LAB_MOST);
    }
    if (optind != argc)
        return EXIT_USAGE;
    if (lab.controller > lab.hosts)
        return fail(EXIT_USAGE, "the controller cannot run on lab%u: there "
                                "are only %u hosts", lab.controller,
                    lab.hosts);
    if (geteuid() != 0)
        return fail(EXIT_FAILED, "this needs root rights. Run: sudo vmostafa lab "
                                 "up");
    if ((result = lab_owner(&lab)))
        return result;
    if (mkdir(LAB_RUN, 0755) < 0 && errno != EEXIST)
        return fail(EXIT_FAILED, "cannot create %s: %s", LAB_RUN,
                    strerror(errno));
    if (daemon_pid(LAB_LOCK))
        return fail(EXIT_REFUSED, "the lab is already running");
    if (!lab_clean())                        /* what a crash left behind */
        return fail(EXIT_FAILED, "an old lab cannot be removed completely");
    if ((result = make_folders(&lab)))
        return result;
    static char greeting[PATH_MAX + 512];
    snprintf(greeting, sizeof greeting,
             "The lab has %u hosts: lab1 to lab%u. For example:\n"
             "  vmostafa lab disk web --size 256M\n"
             "  vmostafa --host lab1 run --name web --disk %s/disks/web\n"
             "  vmostafa fault inject lab1 disk-delay severe\n",
             lab.hosts, lab.hosts, lab.folder);
    daemon_greeting = greeting;
    if ((result = daemon_start(LAB_RUN "/log")) ||
        (result = daemon_lock(LAB_LOCK)))
        return result;
    return lab_service(&lab);
}

static int lab_down(bool force)
{
    static const char *const words[] = { "down" };
    int test = lab_connect(true);
    if (test >= 0)
        close(test);
    if (test < 0) {
        if (geteuid() != 0)
            return fail(EXIT_NOT_FOUND, "the lab is not running. If a crash "
                        "left something behind: sudo vmostafa lab down");
        return lab_clean() ? (puts("The lab is down"), EXIT_OK)
                           : fail(EXIT_FAILED, "something is left");
    }
    if (!force) {
        /* Save the disks of all VMs. This program does that in each host. */
        static char *const stop[] = { "vmostafa", "lab", "stop-vms", NULL };
        for (unsigned i = 1; i <= LAB_MOST; i++) {
            char name[16], path[PATH_MAX];
            static struct lab_options lab;
            snprintf(name, sizeof name, "lab%u", i);
            if (lab_owner(&lab))
                return EXIT_FAILED;
            snprintf(path, sizeof path, "/sys/fs/cgroup/vmm-lab/%s", name);
            if (access(path, F_OK) < 0)
                break;
            /* A host that stands still cannot stop its VMs. */
            const char *const clear[] = { "clear", name };
            int fd = lab_connect(false);
            if (fd < 0 || !lab_send(fd, clear, 2, NULL, 0))
                return EXIT_FAILED;
            char ignored[256];
            if (recv(fd, ignored, sizeof ignored, 0) < 0)
                return fail(EXIT_FAILED, "the lab does not answer");
            close(fd);
            lab_run(name, 3, (char **)stop);
        }
    }
    int fd = lab_connect(false);
    if (fd < 0 || !lab_send(fd, words, 1, NULL, 0))
        return EXIT_FAILED;
    close(fd);
    for (unsigned i = 0; i < 750; i++) {
        if (access(LAB_SOCKET, F_OK) < 0) {
            puts("The lab is down");
            return EXIT_OK;
        }
        usleep(20000);
    }
    return fail(EXIT_FAILED, "the lab does not stop. See %s/log", LAB_RUN);
}

/* Inside a host: stop all its VMs, several at once. */
static int stop_vms(void)
{
    static char names[MOST_VMS][NAME_MAX_LENGTH + 1];
    int result = store_open();
    if (result)
        return result;
    unsigned count = store_list(names, MOST_VMS);
    for (unsigned i = 0; i < count; i++)
        if (store_is_running(names[i]) && fork() == 0) {
            char *argv[] = { "stop", names[i], NULL };
            exit(command_stop(2, argv));
        }
    while (waitpid(-1, NULL, 0) > 0)
        ;
    return EXIT_OK;
}

static int lab_disk(int argc, char **argv)
{
    static const struct option options[] = {
        { "size",   required_argument, NULL, 's' },
        { "image",  required_argument, NULL, 'i' },
        { "remove", no_argument,       NULL, 'r' },
        { NULL, 0, NULL, 0 },
    };
    const char *size = NULL, *image = NULL;
    char path[PATH_MAX], real[PATH_MAX];
    bool gone = false, created = false;
    int option;
    while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
        if (option == 's')
            size = optarg;
        else if (option == 'i')
            image = optarg;
        else if (option == 'r')
            gone = true;
        else
            return EXIT_USAGE;
    }
    if (optind != argc - 1 || !!size + !!image + gone != 1)
        return EXIT_USAGE;
    const char *words[] = { "disk", argv[optind], real };
    if (!store_name_is_valid(argv[optind]))
        return fail(EXIT_USAGE, "'%s' is not a valid name", argv[optind]);
    if (gone)
        return lab_ask(words, 2, NULL, 0);
    if (size) {
        /* A new, empty image, with a file system so that Linux can use it. */
        static struct lab_options lab;
        if (lab_owner(&lab))
            return EXIT_FAILED;
        snprintf(path, sizeof path, "%.3900s/%s.img", lab.folder,
                 argv[optind]);
        int result = make_disk(path, size);
        if (result)
            return result;
        created = true;
        image = path;
    }
    int fd = realpath(image, real) ? open(real, O_RDWR | O_CLOEXEC) : -1;
    if (fd < 0)
        return fail(EXIT_FAILED, "cannot open %s: %s", image, strerror(errno));
    int result = lab_ask(words, 3, &fd, 1);
    if (result && created)
        unlink(path);
    return result;
}

/* With "sudo", files would belong to root, and the lab could not use them. */
int lab_be_owner(void)
{
    static struct lab_options lab;
    if (geteuid() != 0)
        return EXIT_OK;
    int result = lab_owner(&lab);
    if (result)
        return result;
    return lab.uid == 0 || (initgroups(lab.user, lab.gid) == 0 &&
                            setgid(lab.gid) == 0 && setuid(lab.uid) == 0)
               ? EXIT_OK : fail(EXIT_FAILED, "cannot change the user");
}

int command_lab(int argc, char **argv)
{
    const char *what = argc > 1 ? argv[1] : "";
    if (strcmp(what, "up") == 0)
        return lab_up(argc - 1, argv + 1);
    if (strcmp(what, "setup") == 0)
        return lab_setup(argc - 1, argv + 1);
    if (strcmp(what, "down") == 0 &&
        (argc == 2 || (argc == 3 && strcmp(argv[2], "--force") == 0)))
        return lab_down(argc == 3);
    /* Nothing below needs root rights. */
    int result = lab_be_owner();
    if (result)
        return result;
    if (strcmp(what, "down") == 0 && argc == 3 &&
        strcmp(argv[2], "--demo") == 0) {
        result = lab_remove_demo();
        int other = lab_down(false);
        return other ? other : result;
    }
    if (strcmp(what, "forget") == 0 && argc == 4)
        return lab_forget(argv[2], argv[3]);
    if (strcmp(what, "status") == 0 && argc == 2) {
        const char *words[] = { "status" };
        return lab_ask(words, 1, NULL, 0);
    }
    if (strcmp(what, "disk") == 0)
        return lab_disk(argc - 1, argv + 1);
    if (strcmp(what, "exec") == 0 && argc >= 4)
        return lab_run(argv[2], argc - 3, argv + 3);
    if (strcmp(what, "stop-vms") == 0 && argc == 2)
        return stop_vms();
    return EXIT_USAGE;
}

bool lab_is_running(void)
{
    return access(LAB_SOCKET, R_OK | W_OK) == 0;
}

int lab_disk_path(const char *name, char path[PATH_MAX], char file[PATH_MAX])
{
    static struct lab_options lab;
    int result = lab_owner(&lab);
    snprintf(path, PATH_MAX, "%.3900s/disks/%s", lab.folder, name);
    snprintf(file, PATH_MAX, "%.3900s/%s.img", lab.folder, name);
    return result;
}

int command_in_lab(int argc, char **argv)
{
    char *words[16] = { "vmostafa" };
    if (argc > 14)
        return EXIT_USAGE;
    for (int i = 0; i < argc; i++)
        words[i + 1] = argv[i];
    return lab_run("lab1", argc + 1, words);
}

/* ---- vmostafa fault ----------------------------------------------------------- */

static int print_faults(void)
{
    printf("%-12s %6s %8s %8s  %-8s %s\n", "FAULT", "mild", "medium", "severe",
           "UNIT", "WHAT HAPPENS");
    for (unsigned i = 0; i < LAB_FAULTS; i++) {
        const struct lab_fault_type *t = &lab_faults[i];
        printf("%-12s %6g %8g %8g  %-8s %s\n", t->name, t->level[0],
               t->level[1], t->level[2], t->unit, t->help);
    }
    return EXIT_OK;
}

int command_fault(int argc, char **argv)
{
    const char *what = argc > 1 ? argv[1] : "";
    if (argc == 1 || (argc == 2 && strcmp(what, "list") == 0))
        return print_faults();
    if (strcmp(what, "clear") == 0 && argc <= 3) {
        const char *words[] = { "clear", argc == 3 ? argv[2] : "all" };
        return lab_ask(words, 2, NULL, 0);
    }
    if (strcmp(what, "inject") == 0 && argc >= 5 && argc % 2 == 1) {
        const char *words[] = { "inject", argv[2], argv[3], argv[4], "0", "0" };
        for (int i = 5; i < argc; i += 2)
            if (strcmp(argv[i], "--for") == 0)
                words[4] = argv[i + 1];
            else if (strcmp(argv[i], "--after") == 0)
                words[5] = argv[i + 1];
            else
                return EXIT_USAGE;
        return lab_ask(words, 6, NULL, 0);
    }
    return EXIT_USAGE;
}
