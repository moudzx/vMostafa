/*
 * vmostafa: creates and controls virtual machines. Each VM is one vmostafa-run process
 * in the background. They need no central service. Only moving VMs between
 * hosts does.
 */
#include "cli.h"

#include <stdio.h>
#include <string.h>

static const struct {
    const char *name;
    int (*run)(int argc, char **argv);
    const char *arguments, *help;
} commands[] = {
    { "run", command_run, "--name NAME [OPTIONS]",
      "Create a VM and start it" },
    { "start", command_start, "NAME", "Start a VM that has stopped" },
    { "list", command_list, "[--json]", "Show all VMs" },
    { "show", command_show, "NAME [--json]", "Show one VM in detail" },
    { "console", command_console, "NAME", "Open the text console of a VM" },
    { "log", command_log, "NAME", "Print what the VM wrote to its console" },
    { "pause", command_pause, "NAME", "Freeze a VM" },
    { "resume", command_resume, "NAME", "Continue a frozen VM" },
    { "stop", command_stop, "NAME [--force]",
      "Save the disks of a VM and turn it off" },
    { "snapshot", command_snapshot, "NAME FILE [--stop]",
      "Save a VM and its disks. --stop: turn it off, and copy no disks" },
    { "restore", command_restore, "FILE [--name NAME] [--no-net]",
      "Continue a saved VM" },
    { "delete", command_delete, "NAME [--yes] [--disks]",
      "Forget a VM. Its disk images are kept, unless --disks is given" },
    { "migrate", command_migrate, "NAME --to HOST [OPTIONS]",
      "Move a running VM to another host. See below" },
    { "hosts", command_hosts, "", "Show all hosts, and where each VM is" },
    { "watch", command_watch, "[--all] [--once] [--json]",
      "Follow what happens: verdicts, moves and problems" },
    { "why", command_why, "HOST [--raw]", "Explain the verdict about a host" },
    { "mode", command_mode, "[off|advise|auto]",
      "What to do about sick hosts: nothing, give advice, or move VMs" },
    { "dashboard", command_dashboard, "[--port PORT]",
      "Show all of this in a web browser" },
    { "clear", command_clear, "HOST",
      "A host that was marked as sick is healthy again" },
    { "limit", command_limit, "NAME PERCENT",
      "Change how much of a processor a running VM may use" },
    { "host", command_host, "start|stop|status|run [OPTIONS]",
      "Let this host send and receive VMs. See below" },
    { "controller", command_controller, "start|stop|status|run [--listen IP:PORT]",
      "The service that remembers where each VM is" },
    { "lab", command_lab, "setup|up|down|status|disk|exec ...",
      "Simulated hosts on this computer. See below" },
    { "fault", command_fault, "inject HOST FAULT STRENGTH [--for SECONDS] "
      "[--after SECONDS] | "
      "clear [HOST] | list", "Make a host of the lab sick, or healthy again" },
    { "network", command_network, "up|down|status",
      "Prepare the network for VMs. up and down need sudo" },
};
#define COMMANDS (sizeof commands / sizeof commands[0])

static void print_help(FILE *f)
{
    fputs("usage: vmostafa COMMAND\n\n", f);
    for (size_t i = 0; i < COMMANDS; i++) {
        char left[128];
        snprintf(left, sizeof left, "%s %s", commands[i].name,
                 commands[i].arguments);
        fprintf(f, "  %-38s %s\n", left, commands[i].help);
    }
    fputs("\n"
        "Options of run:\n"
        "  --image FILE       disk image that Linux starts from\n"
        "  --disk FILE[,ro]   another disk image. ro: read-only\n"
        "  --kernel FILE      Linux kernel (default: the supplied one)\n"
        "  --initrd FILE      initramfs (default: the supplied one, unless\n"
        "                     --image or --kernel is given)\n"
        "  --mem SIZE         memory, such as 512M or 2G (default 256M)\n"
        "  --cpu PERCENT      most CPU time of one core (default 100)\n"
        "  --no-net           no network card\n"
        "  --cmd TEXT         extra text for the kernel's command line\n"
        "  --console          open the console after the start\n"
        "\n"
        "Options of migrate:\n"
        "  --pause MS         longest pause that is fine (default 200)\n"
        "  --at-most MS       accept this if it cannot get shorter\n"
        "  --speed MB         most megabytes per second (default: no limit)\n"
        "  --cancel           stop a migration that is going on\n"
        "  --progress         show how far it is, also without a terminal\n"
        "\n"
        "Options of host start, only needed the first time:\n"
        "  --name NAME        name of this host\n"
        "  --controller IP:PORT  (default 127.0.0.1:7700)\n"
        "  --key FILE         the controller's key (default: of this computer)\n"
        "  --listen IP        address for other hosts (default 127.0.0.1)\n"
        "  --mem SIZE         most memory for all VMs (default: no limit)\n"
        "\n"
        "The lab:\n"
        "  sudo vmostafa lab up [--hosts 3] [--cpus 2] [--mem 2G]\n"
        "              [--controller HOST]  (default: outside all hosts)\n"
        "  vmostafa lab setup [OPTIONS]        the same, with VMs that are busy and\n"
        "              hosts that get sick. Options of up, and:\n"
        "              --vms N[,N...] --work mixed|disk|cpu|memory|nothing\n"
        "              or real apps: --work web|database|cache|web-database|apps\n"
        "              --sick HOST:FAULT:STRENGTH[,...] --after S --for S\n"
        "              --mode off|advise|auto --check\n"
        "  vmostafa lab disk NAME --size SIZE | --image FILE | --remove\n"
        "  vmostafa lab exec HOST COMMAND...   HOST can also be: switch\n"
        "  vmostafa lab down [--force | --demo]  --demo: also delete the VMs of\n"
        "              the last setup\n"
        "  vmostafa --host lab1 COMMAND...     any command above, on that host\n"
        "\n"
        "Exit codes: 0 success, 1 failed, 2 wrong usage, 3 not found,\n"
        "            4 refused, because it would not be safe\n", f);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        print_help(stderr);
        return EXIT_USAGE;
    }
    if (strcmp(argv[1], "help") == 0 || strcmp(argv[1], "--help") == 0 ||
        strcmp(argv[1], "-h") == 0) {
        print_help(stdout);
        return EXIT_OK;
    }
    if (strcmp(argv[1], "--host") == 0) {
        if (argc < 4)
            return fail(EXIT_USAGE, "usage: vmostafa --host NAME COMMAND");
        const char *host = argv[2];
        argv[2] = "vmostafa";
        return lab_run(host, argc - 2, argv + 2);
    }
    for (size_t i = 0; i < COMMANDS; i++) {
        if (strcmp(argv[1], commands[i].name) != 0)
            continue;
        if (argc == 3 && strcmp(argv[2], "--help") == 0) {
            printf("usage: vmostafa %s %s\n\n%s.\n", commands[i].name,
                   commands[i].arguments, commands[i].help);
            return EXIT_OK;
        }
        int code = commands[i].run(argc - 1, argv + 1);
        if (code == EXIT_USAGE)
            fprintf(stderr, "usage: vmostafa %s %s\n", commands[i].name,
                    commands[i].arguments);
        return code;
    }
    return fail(EXIT_USAGE, "there is no command '%s'. Try: vmostafa help", argv[1]);
}
