/*
 * vmm-run: runs one virtual machine.
 *
 * Exit code: 0 the guest passed, 1 something failed, 2 wrong usage
 */
#include "vm.h"

#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
        "               [--mem SIZE] [--cmd TEXT] [--timeout SECONDS]\n"
        "       %s [hello|invalid|outside|hang]\n"
        "\n"
        "  --kernel FILE      Linux bzImage or test OS image to boot\n"
        "  --initrd FILE      initramfs for Linux\n"
        "  --disk FILE[,ro]   disk image, up to four. ro: read-only\n"
        "  --mem SIZE         guest memory, such as 64M or 1G (default 64M)\n"
        "  --cmd TEXT         command line for the guest\n"
        "  --timeout SECONDS  stop the guest after this time (default: never)\n"
        "\n"
        "While Linux runs in a terminal, press Ctrl-A, then X, to stop it.\n",
        program, program);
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

int main(int argc, char **argv)
{
    static const struct option options[] = {
        { "kernel",  required_argument, NULL, 'k' },
        { "initrd",  required_argument, NULL, 'i' },
        { "disk",    required_argument, NULL, 'd' },
        { "mem",     required_argument, NULL, 'm' },
        { "cmd",     required_argument, NULL, 'c' },
        { "timeout", required_argument, NULL, 't' },
        { NULL, 0, NULL, 0 },
    };
    const char *kernel = NULL, *initrd = NULL, *cmdline = "";
    uint64_t ram_size = DEFAULT_MB * MB;
    unsigned long timeout = 0;
    bool kernel_options = false;
    char *disks[MAX_DISKS];
    unsigned disk_count = 0;
    char *end;
    int option;

    while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
        kernel_options = true;
        switch (option) {
        case 'k':
            kernel = optarg;
            break;
        case 'i':
            initrd = optarg;
            break;
        case 'd':
            if (disk_count == MAX_DISKS) {
                error_msg("a VM can have at most %d disks", MAX_DISKS);
                return 2;
            }
            disks[disk_count++] = optarg;
            break;
        case 'm':
            if (!parse_memory(optarg, &ram_size)) {
                error_msg("--mem needs an even size from %dM to %dM",
                          MIN_MB, MAX_MB);
                return 2;
            }
            break;
        case 'c':
            cmdline = optarg;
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
    if (kernel) {
        if (optind != argc)
            return usage(argv[0]);
    } else {
        demo = optind < argc ? argv[optind] : "hello";
        if (kernel_options || argc - optind > 1 || !demo_exists(demo))
            return usage(argv[0]);
        ram_size = DEMO_RAM;
        timeout = DEMO_TIMEOUT;
    }

    struct vm vm;
    int result = vm_create(&vm, ram_size, demo != NULL);
    for (unsigned i = 0; i < disk_count && result == 0; i++)
        result = add_disk(&vm, disks[i]);
    if (result == 0)
        result = demo ? demo_load(&vm, demo)
                      : boot_kernel(&vm, kernel, initrd, cmdline);
    if (result == 0)
        result = vcpu_run(&vm, (unsigned)timeout);
    vm_destroy(&vm);
    return result == 0 ? 0 : 1;
}
