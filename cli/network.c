/*
 * The network for VMs. It has to be prepared once after each start of the
 * computer, because only root may do it. VMs then run without root rights.
 *
 *   VM 1 --- vmm-tap1 --+
 *   VM 2 --- vmm-tap2 --+-- vmm0 (10.77.0.1) --- this computer --- internet
 *   ...                 |
 *
 * VMs reach each other, this computer and the internet. Other computers
 * cannot start a connection to a VM.
 */
#define _GNU_SOURCE
#include "cli.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define NETWORK        NET_PREFIX "0/24"
#define FORWARD        "/proc/sys/net/ipv4/ip_forward"
#define FORWARD_BEFORE "/run/vmm-ip-forward"      /* the setting before us */

/* ---- Helpers ------------------------------------------------------------- */

/* Run a program. "input" is what it reads, or NULL. */
static bool run(const char *input, bool quiet, const char *const *argv)
{
    int in[2];
    if (pipe2(in, O_CLOEXEC) < 0)
        return false;
    fflush(NULL);
    pid_t child = fork();
    if (child == 0) {
        dup2(in[0], 0);
        if (quiet) {
            int null = open("/dev/null", O_WRONLY);
            dup2(null, 1);
            dup2(null, 2);
        }
        /* We are root here, so do not trust the user's PATH. */
        setenv("PATH", "/usr/sbin:/usr/bin:/sbin:/bin", 1);
        execvp(argv[0], (char *const *)argv);
        fprintf(stderr, "vmostafa: cannot run '%s': %s\n", argv[0],
                strerror(errno));
        _exit(127);
    }
    close(in[0]);
    bool ok = child > 0;
    if (ok && input) {
        size_t size = strlen(input);
        ok = write(in[1], input, size) == (ssize_t)size;
    }
    close(in[1]);
    int status = 1;
    while (child > 0 && waitpid(child, &status, 0) < 0 && errno == EINTR)
        ;
    return ok && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static bool write_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0)
        return false;
    bool ok = write(fd, text, strlen(text)) == (ssize_t)strlen(text);
    return close(fd) == 0 && ok;
}

static char read_character(const char *path)
{
    char c = '\0';
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        if (read(fd, &c, 1) != 1)
            c = '\0';
        close(fd);
    }
    return c;
}

static bool interface_exists(const char *name)
{
    return if_nametoindex(name) != 0;
}

/* A TAP is "running" while a VM holds its other end. */
static bool tap_is_used(unsigned number)
{
    struct ifreq request;
    memset(&request, 0, sizeof request);
    snprintf(request.ifr_name, sizeof request.ifr_name, NET_TAP "%u", number);
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return false;
    bool used = ioctl(fd, SIOCGIFFLAGS, &request) == 0 &&
                (request.ifr_flags & IFF_RUNNING);
    close(fd);
    return used;
}

bool network_is_up(unsigned number)
{
    char tap[IF_NAMESIZE];
    snprintf(tap, sizeof tap, NET_TAP "%u", number);
    return interface_exists(NET_BRIDGE) && interface_exists(tap);
}

/*
 * The name server for VMs. This computer often uses a server on its own
 * loopback address, which VMs cannot reach, so look for the real one.
 */
void network_dns(char *address, size_t size)
{
    static const char *const files[] = { "/run/systemd/resolve/resolv.conf",
                                         "/etc/resolv.conf" };
    for (unsigned i = 0; i < 2; i++) {
        FILE *f = fopen(files[i], "re");
        char line[256], server[64];
        struct in_addr ip;
        while (f && fgets(line, sizeof line, f)) {
            if (sscanf(line, "nameserver %63s", server) != 1 ||
                inet_pton(AF_INET, server, &ip) != 1 ||
                (ntohl(ip.s_addr) >> 24) == 127)
                continue;
            snprintf(address, size, "%s", server);
            fclose(f);
            return;
        }
        if (f)
            fclose(f);
    }
    snprintf(address, size, "1.1.1.1");
}

/* Does this computer already use our addresses for something else? */
static bool addresses_are_taken(void)
{
    struct ifaddrs *list, *p;
    bool taken = false;
    struct in_addr ours;
    inet_pton(AF_INET, NET_PREFIX "0", &ours);
    if (getifaddrs(&list) < 0)
        return false;
    for (p = list; p; p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET ||
            !p->ifa_netmask)
            continue;
        uint32_t a = ((struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr;
        uint32_t m = ((struct sockaddr_in *)p->ifa_netmask)->sin_addr.s_addr;
        m &= inet_addr("255.255.255.0");
        if ((a & m) == (ours.s_addr & m))
            taken = true;
    }
    freeifaddrs(list);
    return taken;
}

/* ---- Firewall ------------------------------------------------------------ */

/* The rules go in front of others, so their order here is from last to
 * first. Docker and ufw often refuse forwarded packets by default. */
static const char *const rules[][16] = {
    { "FORWARD", "-o", NET_BRIDGE, "-j", "DROP", NULL },
    { "FORWARD", "-o", NET_BRIDGE, "-m", "conntrack", "--ctstate",
      "RELATED,ESTABLISHED", "-j", "ACCEPT", NULL },
    { "FORWARD", "-i", NET_BRIDGE, "-j", "ACCEPT", NULL },
    { "POSTROUTING", "-s", NETWORK, "!", "-o", NET_BRIDGE, "-j",
      "MASQUERADE", NULL },
};
#define RULES (sizeof rules / sizeof rules[0])

static bool change_rule(const char *action, unsigned rule, bool quiet)
{
    const char *argv[24];
    unsigned n = 0;
    argv[n++] = "iptables";
    argv[n++] = "-w";
    argv[n++] = "-t";
    argv[n++] = strcmp(rules[rule][0], "POSTROUTING") == 0 ? "nat" : "filter";
    argv[n++] = action;
    for (unsigned i = 0; rules[rule][i]; i++)
        argv[n++] = rules[rule][i];
    argv[n] = NULL;
    return run(NULL, quiet, argv);
}

/* ---- Commands ------------------------------------------------------------ */

static void take_down(void)
{
    char batch[4096];
    size_t used = 0;
    for (unsigned i = 0; i < RULES; i++)
        while (change_rule("-D", i, true))
            ;
    for (unsigned i = 1; i <= MOST_TAPS; i++)
        used += (size_t)snprintf(batch + used, sizeof batch - used,
                                 "link del " NET_TAP "%u\n", i);
    snprintf(batch + used, sizeof batch - used, "link del " NET_BRIDGE "\n");
    const char *const ip[] = { "ip", "-force", "-batch", "-", NULL };
    run(batch, true, ip);
    if (read_character(FORWARD_BEFORE) == '0')
        write_file(FORWARD, "0\n");
    unlink(FORWARD_BEFORE);
}

size_t network_batch(char *text, size_t size, const char *address,
                     unsigned long owner)
{
    size_t used = (size_t)snprintf(text, size,
        "link add " NET_BRIDGE " type bridge\n"
        "addr add %s/24 dev " NET_BRIDGE "\n"
        "link set " NET_BRIDGE " up\n", address);
    for (unsigned i = 1; i <= MOST_TAPS; i++)
        used += (size_t)snprintf(text + used, size - used,
            "tuntap add dev " NET_TAP "%u mode tap user %lu\n"
            "link set " NET_TAP "%u master " NET_BRIDGE " up\n",
            i, owner, i);
    return used;
}

static int network_up(void)
{
    if (network_is_up(1)) {
        puts("The network is already up");
        return EXIT_OK;
    }
    if (addresses_are_taken())
        return fail(EXIT_REFUSED, "this computer already uses addresses in "
                                  NETWORK);
    if (interface_exists(NET_BRIDGE))
        return fail(EXIT_REFUSED, "there is another interface named "
                                  NET_BRIDGE);

    /* The VMs belong to the user who called sudo, or who typed the password
     * into the window (pkexec). */
    const char *user = getenv("SUDO_UID");
    if (!user || !*user)
        user = getenv("PKEXEC_UID");
    unsigned long owner = user && *user ? strtoul(user, NULL, 10) : getuid();

    char batch[16384];
    size_t used = network_batch(batch, sizeof batch, NET_PREFIX "1", owner);
    snprintf(batch + used, sizeof batch - used,
             "link set " NET_BRIDGE " address 02:76:6d:00:00:01\n");
    const char *const ip[] = { "ip", "-batch", "-", NULL };
    if (!run(batch, false, ip)) {
        take_down();
        return fail(EXIT_FAILED, "cannot create the network interfaces");
    }
    for (unsigned i = 0; i < RULES; i++)
        if (!change_rule("-I", i, false)) {
            take_down();
            return fail(EXIT_FAILED, "cannot set the firewall rules");
        }
    char before = read_character(FORWARD);
    write_file(FORWARD_BEFORE, before == '1' ? "1\n" : "0\n");
    if (!write_file(FORWARD, "1\n")) {
        take_down();
        return fail(EXIT_FAILED, "cannot turn on forwarding");
    }
    puts("The network is up. VMs get addresses in " NETWORK);
    return EXIT_OK;
}

/* Linux notices up to a second late that a VM has ended. */
static bool is_in_use(void)
{
    for (unsigned i = 1; i <= MOST_TAPS; i++) {
        for (unsigned wait = 0; wait < 100 && tap_is_used(i); wait++)
            nanosleep(&(struct timespec){ .tv_nsec = 20000000 }, NULL);
        if (tap_is_used(i))
            return true;
    }
    return false;
}

static int network_down(bool force)
{
    if (!force && is_in_use())
        return fail(EXIT_REFUSED, "a VM is using the network. Stop it "
                                  "first, or add --force");
    if (!interface_exists(NET_BRIDGE) && !interface_exists(NET_TAP "1")) {
        puts("The network is already down");
        return EXIT_OK;
    }
    take_down();
    if (interface_exists(NET_BRIDGE))
        return fail(EXIT_FAILED, "cannot remove " NET_BRIDGE);
    puts("The network is down");
    return EXIT_OK;
}

/*
 * The same from the window. The desktop asks for the password, so we never
 * see it. The output is a file, and what pkexec says there is replaced.
 */
int network_from_window(bool up)
{
    char program[PATH_MAX];
    ssize_t length = readlink("/proc/self/exe", program, sizeof program - 1);
    if (length <= 0)
        return fail(EXIT_FAILED, "cannot find this program");
    program[length] = '\0';
    if (access(program, X_OK) < 0)
        return fail(EXIT_FAILED, "this program was replaced. Close the window "
                                 "and open it again");
    /* Nobody should type a password for something that is refused anyway. */
    if (!up && is_in_use())
        return fail(EXIT_REFUSED, "a VM is using the network. Stop it first");
    /* What comes next is written over this line. */
    printf("This needs your password, in the window that opens now\r");
    fflush(NULL);
    int status = 0;
    pid_t child = fork();
    if (child == 0) {
        /* Nobody else decides which "pkexec" is meant. */
        setenv("PATH", "/usr/bin:/bin:/usr/sbin:/sbin", 1);
        execlp("pkexec", "pkexec", program, "network", up ? "up" : "down",
               (char *)NULL);
        _exit(127);
    }
    while (child > 0 && waitpid(child, &status, 0) < 0 && errno == EINTR)
        ;
    int code = child > 0 && WIFEXITED(status) ? WEXITSTATUS(status)
                                              : EXIT_FAILED;
    if (code != 126 && code != 127)
        return code;
    if (ftruncate(1, 0) == 0)
        lseek(1, 0, SEEK_SET);
    if (code == 126)
        return fail(EXIT_REFUSED, "the password window was closed, so nothing "
                                  "was changed");
    return fail(EXIT_FAILED, "the desktop gave no permission. You can do the "
                "same at a terminal: sudo vmostafa network %s",
                up ? "up" : "down");
}

int command_network(int argc, char **argv)
{
    bool force = argc == 3 && strcmp(argv[2], "--force") == 0;
    if (argc != 2 && !(force && strcmp(argv[1], "down") == 0))
        return EXIT_USAGE;
    if (strcmp(argv[1], "status") == 0) {
        unsigned vms = 0;
        for (unsigned i = 1; i <= MOST_TAPS; i++)
            vms += tap_is_used(i);
        if (!network_is_up(1))
            puts("The network is down. To start it: sudo vmostafa network up");
        else
            printf("The network is up, and %u of %u addresses are in use\n",
                   vms, MOST_VMS);
        return EXIT_OK;
    }
    bool up = strcmp(argv[1], "up") == 0;
    if (!up && strcmp(argv[1], "down") != 0)
        return EXIT_USAGE;
    if (geteuid() != 0)
        return fail(EXIT_FAILED, "this needs root rights. Run: "
                                 "sudo vmostafa network %s", argv[1]);
    return up ? network_up() : network_down(force);
}
