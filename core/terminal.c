/*
 * While Linux runs, the guest should see every key, including Ctrl-C.
 * "Raw" mode does that. The old settings must always come back, or the
 * user's terminal stays unusable.
 */
#include "vm.h"

#include <termios.h>
#include <unistd.h>

static struct termios saved;
static volatile bool  raw;

int terminal_enter_raw(void)
{
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO))
        return 0;                    /* a pipe or file: nothing to change */
    if (tcgetattr(STDIN_FILENO, &saved) < 0)
        return error_errno("tcgetattr");

    struct termios settings = saved;
    cfmakeraw(&settings);
    settings.c_oflag |= OPOST;       /* keep normal line endings for output */
    if (tcsetattr(STDIN_FILENO, TCSANOW, &settings) < 0)
        return error_errno("tcsetattr");
    raw = true;
    return 0;
}

bool terminal_is_raw(void)
{
    return raw;
}

void terminal_restore(void)
{
    if (raw) {
        raw = false;
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved);
    }
}
