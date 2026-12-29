/*
 * vmostafa-run: runs one virtual machine.
 *
 * Exit code: 0 the guest passed, 1 something failed, 2 wrong usage
 */
#include "control.h"
#include "migrate.h"
#include "sandbox.h"
#include "state.h"
#include "vm.h"

#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MB                (1024ull * 1024)
#define DEFAULT_MB        64
#define MIN_MB            16
#define MAX_MB            3072
#define DEMO_RAM          (1 * MB)
#define DEMO_TIMEOUT      3

static int usage(const char *program)
{
    fprintf(stderr,
        "usage: %s --kernel FILE [--initrd FILE] [--disk FILE[,ro]]...\n"
        "               [--net TAP,MAC] [--mem SIZE] [--cpu PERCENT]\n"
        "               [--cmd TEXT] [--timeout SECONDS]\n"
        "               [--control FOLDER [--ready-fd NUMBER]]\n"
        "       %s --restore FILE [the other options, but not --kernel,\n"
        "               --initrd, --mem and --cmd]\n"
        "       %s [hello|invalid|outside|hang]\n"
        "\n"
        "  --kernel FILE      Linux bzImage or test OS image to boot\n"
        "  --restore FILE     continue a VM that was saved\n"
        "  --initrd FILE      initramfs for Linux\n"
        "  --disk FILE[,ro]   disk image, up to four. ro: read-only\n"
        "  --net TAP,MAC      network card, such as tap0,02:00:00:00:00:01\n"
        "  --mem SIZE         guest memory, such as 64M or 1G (default 64M)\n"
        "  --cpu PERCENT      most CPU time of one core, 1 to 100 (default 100)\n"
        "  --cmd TEXT         command line for the guest\n"
        "  --timeout SECONDS  stop the guest after this time (default: never)\n"
        "  --control FOLDER   run in the background, controlled by 'vmostafa'\n"
        "\n"
        "While Linux runs in a terminal, press Ctrl-A, then X, to stop it.\n",
        program, program, program);
    return 2;
}

/* Read a whole number between min and max. Returns false if it is not one. */
static bool parse_number(const char *text, unsigned long min,
                         unsigned long max, char **end, unsigned long *value)
{
    if (*text < '0' || *text > '9')
        return false;
    errno = 0;
    *value = strtoul(text, end, 10);
    return errno == 0 && *value >= min && *value <= max;
}

static bool parse_memory(const char *text, uint64_t *bytes)
{
    char *end;
    unsigned long value;
    if (!parse_number(text, 1, MAX_MB, &end, &value))
        return false;
    if (strcmp(end, "G") == 0)
        value *= 1024;
    else if (strcmp(end, "M") != 0)
        return false;
    /* Large guest pages are 2 MB, so the size must be even. */
    if (value < MIN_MB || value > MAX_MB || value % 2 != 0)
        return false;
    *bytes = value * MB;
    return true;
}

/* "FILE" or "FILE,ro" */
static int add_disk(struct vm *vm, char *text)
{
    size_t length = strlen(text);
    bool read_only = length > 3 && strcmp(text + length - 3, ",ro") == 0;
    if (read_only)
        text[length - 3] = '\0';
    return vm_add_disk(vm, text, read_only);
}

/* "TAP,MAC", such as "tap0,02:00:00:00:00:01" */
static bool parse_net(char *text, uint8_t mac[6])
{
    char *comma = strchr(text, ',');
    if (!comma || comma == text)
        return false;
    *comma = '\0';
    unsigned byte[6];
    int length = 0;
    if (sscanf(comma + 1, "%2x:%2x:%2x:%2x:%2x:%2x%n", &byte[0], &byte[1],
               &byte[2], &byte[3], &byte[4], &byte[5], &length) != 6 ||
        comma[1 + length] != '\0' || length != 17)
        return false;
    for (unsigned i = 0; i < 6; i++)
        mac[i] = (uint8_t)byte[i];
    return (mac[0] & 1) == 0;            /* not a group of receivers */
}

static void report_ready(int fd)
{
    if (fd == 0)
        return;
    if (write(fd, "1", 1) != 1)
        error_errno("cannot report that the VM is ready");
    close(fd);
}

int main(int argc, char **argv)
{
    static const struct option options[] = {
        { "kernel",  required_argument, NULL, 'k' },
        { "restore", required_argument, NULL, 's' },
        { "incoming", required_argument, NULL, 'a' },
        { "cluster", required_argument, NULL, 'l' },
        { "initrd",  required_argument, NULL, 'i' },
        { "disk",    required_argument, NULL, 'd' },
        { "net",     required_argument, NULL, 'n' },
        { "cpu",     required_argument, NULL, 'p' },
        { "control", required_argument, NULL, 'o' },
        { "ready-fd", required_argument, NULL, 'r' },
        { "mem",     required_argument, NULL, 'm' },
        { "cmd",     required_argument, NULL, 'c' },
        { "timeout", required_argument, NULL, 't' },
        { NULL, 0, NULL, 0 },
    };
    const char *kernel = NULL, *initrd = NULL, *cmdline = "", *saved = NULL;
    bool boot_options = false;           /* make no sense with --restore */
    uint64_t ram_size = DEFAULT_MB * MB;
    unsigned long timeout = 0, cpu = 100, ready_fd = 0;
    char *net = NULL;
    const char *folder = NULL, *cluster = NULL;
    unsigned long incoming_fd = 0;
    uint8_t mac[6];
    bool kernel_options = false;
    char *disks[MAX_DISKS];
    unsigned disk_count = 0;
    char *end;
    int option;

    while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
        kernel_options = true;
        switch (option) {
        case 's':
            saved = optarg;
            break;
        case 'a':
            if (!parse_number(optarg, 3, 1000, &end, &incoming_fd) || *end)
                return usage(argv[0]);
            break;
        case 'l':
            cluster = optarg;
            break;
        case 'k':
            kernel = optarg;
            break;
        case 'i':
            initrd = optarg;
            boot_options = true;
            break;
        case 'd':
            if (disk_count == MAX_DISKS) {
                error_msg("a VM can have at most %d disks", MAX_DISKS);
                return 2;
            }
            disks[disk_count++] = optarg;
            break;
        case 'n':
            net = optarg;
            if (!parse_net(net, mac)) {
                error_msg("--net needs an interface and an address, such as "
                          "tap0,02:00:00:00:00:01");
                return 2;
            }
            break;
        case 'p':
            if (!parse_number(optarg, 1, 100, &end, &cpu) || *end) {
                error_msg("--cpu needs a whole number from 1 to 100");
                return 2;
            }
            break;
        case 'o':
            folder = optarg;
            break;
        case 'r':
            if (!parse_number(optarg, 3, 1000, &end, &ready_fd) || *end)
                return usage(argv[0]);
            break;
        case 'm':
            boot_options = true;
            if (!parse_memory(optarg, &ram_size)) {
                error_msg("--mem needs an even size from %dM to %dM",
                          MIN_MB, MAX_MB);
                return 2;
            }
            break;
        case 'c':
            cmdline = optarg;
            boot_options = true;
            break;
        case 't':
            if (!parse_number(optarg, 1, INT_MAX, &end, &timeout) || *end) {
                error_msg("--timeout needs a whole number of seconds");
                return 2;
            }
            break;
        default:
            return usage(argv[0]);
        }
    }

    const char *demo = NULL;
    if (kernel || saved || incoming_fd) {
        if (optind != argc || (saved && (kernel || boot_options)) ||
            (incoming_fd && (kernel || saved || boot_options || !cluster ||
                             !folder)))
            return usage(argv[0]);
    } else {
        demo = optind < argc ? argv[optind] : "hello";
        if (kernel_options || argc - optind > 1 || !demo_exists(demo))
            return usage(argv[0]);
        ram_size = DEMO_RAM;
        timeout = DEMO_TIMEOUT;
    }

    struct vm vm;
    struct saved_reader reader = { .fd = -1 };
    static struct incoming incoming;
    if (sandbox_enter() < 0)
        return 1;
    int result = folder ? control_open(folder, saved != NULL) : 0;
    if (result == 0 && saved)
        result = state_open(saved, &reader, &ram_size);
    if (result == 0 && incoming_fd) {
        /* Whoever started us can go. The rest happens over the connection. */
        report_ready((int)ready_fd);
        ready_fd = 0;
        result = migrate_in_open(&incoming, (int)incoming_fd, cluster);
        ram_size = incoming.hello.ram_size;
    }
    if (result < 0) {
        if (incoming_fd)
            migrate_in_close(&incoming, true);
        control_destroy();
        return 1;
    }
    result = vm_create(&vm, ram_size, demo != NULL);
    vm.incoming = incoming_fd != 0;
    for (unsigned i = 0; i < disk_count && result == 0; i++)
        result = add_disk(&vm, disks[i]);
    if (result == 0 && net)
        result = vm_add_net(&vm, net, mac);
    /* A VM that arrives can be watched and stopped while its memory comes. */
    control_set_arriving(incoming_fd != 0);
    if (result == 0 && incoming_fd)
        result = vcpu_prepare(&vm, (unsigned)cpu);
    if (result == 0 && incoming_fd)
        result = control_start(&vm);
    if (result == 0)
        result = demo  ? demo_load(&vm, demo)
               : saved ? state_load(&vm, &reader)
               : incoming_fd ? migrate_in_load(&incoming, &vm)
                       : boot_kernel(&vm, kernel, initrd, cmdline);
    if (reader.fd >= 0)
        close(reader.fd);
    if (result == 0 && !incoming_fd)
        result = vcpu_prepare(&vm, (unsigned)cpu);
    if (result == 0 && folder && !incoming_fd)
        result = control_start(&vm);
    if (result == 0 && incoming_fd)
        result = migrate_in_commit(&incoming, &vm);
    if (incoming_fd)
        migrate_in_close(&incoming, result < 0);
    if (result == 0)
        control_set_arriving(false);
    if (result == 0) {
        /* Whoever started us can stop waiting now. */
        report_ready((int)ready_fd);
        sandbox_drop_root();
        result = vcpu_run(&vm, (unsigned)timeout);
    }
    control_finish(result);
    vm_destroy(&vm);
    control_destroy();
    return result == 0 ? 0 : 1;
}
