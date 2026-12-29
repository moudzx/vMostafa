/* Commands for people who want to know why something happened. */
#define _GNU_SOURCE
#include "cli.h"
#include "cluster.h"
#include "json.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static char reply[CLUSTER_REPLY];

/* Returns the cluster to ask. NULL: "result" says why not, or the command has
 * been run inside the lab instead. */
static const struct cluster *find_cluster(int argc, char **argv, int *result)
{
    if ((*result = store_open()))
        return NULL;
    const struct cluster *c = cluster_own();
    if (!c)
        *result = lab_is_running()
            ? command_in_lab(argc, argv)
            : fail(EXIT_FAILED, "this host has no cluster. Run: vmostafa host "
                                "start --name NAME");
    return c;
}

static int ask(const struct cluster *c, const struct cluster_request *q)
{
    int answer = cluster_ask(c, q, reply, sizeof reply);
    return answer == 1 ? EXIT_OK : cluster_refused(answer, reply);
}

int command_mode(int argc, char **argv)
{
    int result;
    char mode[16];
    long long halted = 0;
    if (argc > 2)
        return EXIT_USAGE;
    if (argc == 2 && strcmp(argv[1], "off") != 0 &&
        strcmp(argv[1], "advise") != 0 && strcmp(argv[1], "auto") != 0)
        return EXIT_USAGE;
    const struct cluster *c = find_cluster(argc, argv, &result);
    struct cluster_request q = { .op = "mode",
                                 .name = argc == 2 ? argv[1] : "" };
    if (!c || (result = ask(c, &q)))
        return result;
    if (!json_get_text(reply, "mode", mode, sizeof mode))
        return fail(EXIT_FAILED, "the controller is from another version");
    json_get_number(reply, "halted", &halted);
    puts(strcmp(mode, "off") == 0
             ? "off: sick hosts are shown, but nothing is done"
         : strcmp(mode, "advise") == 0
             ? "advise: you are told what to do about sick hosts"
             : "auto: VMs leave sick hosts by themselves");
    if (halted)
        puts("It has stopped, because two moves did not help. To continue: "
             "vmostafa mode auto");
    return EXIT_OK;
}

int command_clear(int argc, char **argv)
{
    int result;
    if (argc != 2 || !store_name_is_valid(argv[1]))
        return EXIT_USAGE;
    const struct cluster *c = find_cluster(argc, argv, &result);
    struct cluster_request q = { .op = "clear", .name = argv[1] };
    if (!c || (result = ask(c, &q)))
        return result;
    printf("%s may get VMs again\n", argv[1]);
    return EXIT_OK;
}

int command_why(int argc, char **argv)
{
    static char raw[CLUSTER_REPLY];
    int result;
    bool only_raw = argc == 3 && strcmp(argv[2], "--raw") == 0;
    if (argc != 2 + only_raw || !store_name_is_valid(argv[1]))
        return EXIT_USAGE;
    const struct cluster *c = find_cluster(argc, argv, &result);
    struct cluster_request q = { .op = "why", .name = argv[1] };
    if (!c || (result = ask(c, &q)))
        return result;
    if (only_raw) {                          /* see detect/measure.c */
        if (!json_get_text(reply, "raw", raw, sizeof raw))
            return fail(EXIT_FAILED, "%s has not sent measurements yet",
                        argv[1]);
        fputs(raw, stdout);
        return EXIT_OK;
    }
    for (unsigned i = 1; ; i++) {
        char name[32], line[512];
        snprintf(name, sizeof name, "line%u", i);
        if (!json_get_text(reply, name, line, sizeof line))
            return EXIT_OK;
        puts(line);
    }
}

static void print_event(const char *line, bool json)
{
    long long time_ms = 0;
    char type[16] = "", host[64] = "", vm[64] = "", text[1024] = "", when[32];
    if (json) {
        puts(line);
        return;
    }
    json_get_number(line, "time_ms", &time_ms);
    json_get_text(line, "type", type, sizeof type);
    json_get_text(line, "host", host, sizeof host);
    json_get_text(line, "vm", vm, sizeof vm);
    json_get_text(line, "text", text, sizeof text);
    time_t seconds = (time_t)(time_ms / 1000);
    struct tm t;
    strftime(when, sizeof when, "%F %T", localtime_r(&seconds, &t));
    printf("%s  %-9s %s%s%s%s%s\n", when, type, host, host[0] && vm[0] ? "/"
           : "", vm, host[0] || vm[0] ? ": " : "", text);
}

int command_watch(int argc, char **argv)
{
    bool all = false, once = false, json = false, silent = false;
    int result;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--all") == 0)
            all = true;
        else if (strcmp(argv[i], "--once") == 0)
            once = true;
        else if (strcmp(argv[i], "--json") == 0)
            json = true;
        else
            return EXIT_USAGE;
    }
    const struct cluster *c = find_cluster(argc, argv, &result);
    if (!c)
        return result;
    long long after = all ? 0 : -20;         /* the last 20 */
    for (;;) {
        struct cluster_request q = { .op = "events", .number = after };
        long long last = 0;
        int answer = cluster_ask(c, &q, reply, sizeof reply);
        if (answer != 1 && (once || !silent))
            result = cluster_refused(answer, reply);
        if (answer != 1 && once)
            return result;
        silent = answer != 1;
        unsigned count = 0;
        while (answer == 1) {
            char name[32], line[2048];
            snprintf(name, sizeof name, "event%u", count + 1);
            if (!json_get_text(reply, name, line, sizeof line))
                break;
            count++;
            json_get_number(line, "n", &after);
            print_event(line, json);
        }
        fflush(stdout);
        if (answer == 1 && json_get_number(reply, "last", &last)) {
            if (count == 0)
                after = last;                /* also if there was none yet */
            if (after < last)
                continue;                    /* there is more */
        }
        if (once)
            return EXIT_OK;
        sleep(1);
    }
}
