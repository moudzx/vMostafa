/* Talking to a running VM through its control socket. */
#define _GNU_SOURCE
#include "cli.h"
#include "control.h"
#include "json.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <termios.h>
#include <unistd.h>

#define ESCAPE_KEY 0x01                  /* Ctrl-A */

int client_connect(const char *name)
{
    char path[PATH_MAX];
    store_file(name, CONTROL_SOCKET, path);
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    if (strlen(path) >= sizeof address.sun_path)
        return -1;
    strcpy(address.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    struct timeval limit = { .tv_sec = 5 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
    if (connect(fd, (struct sockaddr *)&address, sizeof address) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Read the one line that answers a command. */
static int read_reply(int fd, char *reply, size_t size)
{
    size_t used = 0;
    while (used + 1 < size) {
        ssize_t n = read(fd, reply + used, 1);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        if (reply[used] == '\n') {
            reply[used] = '\0';
            return 0;
        }
        used++;
    }
    return -1;
}

int client_command(int fd, const char *command, char *reply, size_t size)
{
    if (dprintf(fd, "{\"command\": \"%s\"}\n", command) < 0)
        return -1;
    return read_reply(fd, reply, size);
}

/* Print the error, if the answer is one. */
static int check_reply(const char *reply)
{
    char error[256];
    long long ok = 0;
    if (json_get_number(reply, "ok", &ok) && ok)
        return EXIT_OK;
    if (!json_get_text(reply, "error", error, sizeof error))
        strcpy(error, "unknown error");
    return fail(EXIT_FAILED, "%s", error);
}

/* Connect, send one command, and print the error if there is one. */
int client_ask(const char *name, const char *command, char *reply, size_t size)
{
    int fd = client_connect(name);
    int result = fd < 0 ? -1 : client_command(fd, command, reply, size);
    if (fd >= 0)
        close(fd);
    if (result < 0)
        return fail(EXIT_FAILED, "'%s' does not answer", name);
    return check_reply(reply);
}

/* For commands that take long. The answer comes at the end. */
int client_send(const char *name, const char *command, char *reply,
                size_t size)
{
    int fd = client_connect(name);
    struct timeval forever = { 0, 0 };
    int length = (int)strlen(command);
    bool ok = fd >= 0 &&
              setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &forever,
                         sizeof forever) == 0 &&
              dprintf(fd, "%s", command) == length &&
              read_reply(fd, reply, size) == 0;
    if (fd >= 0)
        close(fd);
    if (!ok)
        return fail(EXIT_FAILED, "'%s' did not answer", name);
    return check_reply(reply);
}

/* Save a VM. The answer comes when the file is complete. */
int client_snapshot(const char *name, const char *file, bool stop,
                    char *reply, size_t size)
{
    char *line = NULL;
    size_t length;
    FILE *f = open_memstream(&line, &length);
    if (f) {
        bool first = true;
        fputc('{', f);
        json_text(f, &first, "command", "snapshot");
        json_text(f, &first, "file", file);
        json_number(f, &first, "stop", stop);
        fputs("}\n", f);
        fclose(f);
    }
    int result = line ? client_send(name, line, reply, size)
                      : fail(EXIT_FAILED, "not enough memory");
    free(line);
    return result;
}

/* ---- The console --------------------------------------------------------- */

static bool write_all(int fd, const char *data, size_t size)
{
    while (size > 0) {
        ssize_t n = write(fd, data, size);
        if (n < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (n <= 0)
            return false;
        data += n;
        size -= (size_t)n;
    }
    return true;
}

/* Remove our escape key from the input. Returns false to leave. */
static bool filter_keys(char *data, ssize_t *size, bool *escape)
{
    ssize_t out = 0;
    for (ssize_t i = 0; i < *size; i++) {
        char c = data[i];
        if (*escape && (c == 'd' || c == 'D'))
            return false;
        if (!*escape && c == ESCAPE_KEY) {
            *escape = true;              /* pressed twice, it goes through */
            continue;
        }
        *escape = false;
        data[out++] = c;
    }
    *size = out;
    return true;
}

int client_console(const char *name)
{
    char buffer[4096];
    int fd = client_connect(name);
    long long ok = 0;
    if (fd < 0 || client_command(fd, "console", buffer, sizeof buffer) < 0) {
        if (fd >= 0)
            close(fd);
        return fail(EXIT_FAILED, "'%s' does not answer", name);
    }
    if (!json_get_number(buffer, "ok", &ok) || !ok) {
        close(fd);
        char error[256] = "unknown error";
        json_get_text(buffer, "error", error, sizeof error);
        return fail(EXIT_FAILED, "%s", error);
    }

    struct termios saved;
    bool terminal = isatty(STDIN_FILENO) && isatty(STDOUT_FILENO) &&
                    tcgetattr(STDIN_FILENO, &saved) == 0;
    if (terminal) {
        /* The supplied Linux says this itself. */
        struct vm_config config;
        if (store_load(name, &config) != 0 || !config.initrd[0])
            fprintf(stderr, "Console of '%s'. To leave it, press Ctrl-A, then D. "
                            "The VM keeps running.\n", name);
        struct termios raw = saved;
        cfmakeraw(&raw);
        raw.c_oflag |= OPOST;
        tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    }
    signal(SIGPIPE, SIG_IGN);

    bool escape = false, ended = false;
    for (;;) {
        struct pollfd fds[2] = {
            { .fd = STDIN_FILENO, .events = POLLIN },
            { .fd = fd,           .events = POLLIN },
        };
        if (poll(fds, 2, -1) < 0 && errno != EINTR)
            break;
        if (fds[1].revents) {
            ssize_t n = read(fd, buffer, sizeof buffer);
            if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) {
                ended = true;
                break;
            }
            if (n > 0 && !write_all(STDOUT_FILENO, buffer, (size_t)n))
                break;
        }
        if (fds[0].revents) {
            ssize_t n = read(STDIN_FILENO, buffer, sizeof buffer);
            if (n < 0 && (errno == EINTR || errno == EAGAIN))
                continue;
            if (n <= 0 || (terminal && !filter_keys(buffer, &n, &escape)))
                break;
            if (n > 0 && !write_all(fd, buffer, (size_t)n)) {
                ended = true;
                break;
            }
        }
    }
    if (terminal) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved);
        fprintf(stderr, "\n%s\n", ended ? "The VM has stopped."
                                        : "The VM keeps running.");
    }
    close(fd);
    return EXIT_OK;
}
