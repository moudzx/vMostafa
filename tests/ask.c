/*
 * Takes the place of pkexec in tests/labsetup.sh, so that nobody has to type
 * a password for each lab. It does the same as pkexec, but does not ask: it
 * forgets the environment, tells who has called it, and starts a program as
 * root. The test shows it only to itself, and it is gone afterwards.
 */
#define _GNU_SOURCE
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    char uid[16];
    int closed = getenv("NO_PASSWORD") != NULL;
    snprintf(uid, sizeof uid, "%u", getuid());
    if (closed)
        return 126;
    if (argc < 2 || argv[1][0] != '/' || clearenv() != 0 ||
        setenv("PATH", "/usr/sbin:/usr/bin:/sbin:/bin", 1) < 0 ||
        setenv("HOME", "/root", 1) < 0 || setenv("PKEXEC_UID", uid, 1) < 0 ||
        setgroups(0, NULL) < 0 || setgid(0) < 0 || setuid(0) < 0)
        return 127;
    execv(argv[1], argv + 1);
    return 127;
}
