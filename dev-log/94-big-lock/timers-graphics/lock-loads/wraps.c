/* The programs of dev-log run as children here, not as process 1: a power off
 * ends the program, and a file system that the first process mounted is there. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int __real_mount(const char *s, const char *t, const char *f, unsigned long fl, const void *d);
int __wrap_mount(const char *s, const char *t, const char *f, unsigned long fl, const void *d)
{
    if (f && (!strcmp(f, "proc") || !strcmp(f, "sysfs") || !strcmp(f, "devtmpfs") || !strcmp(f, "debugfs")))
        return 0;
    return __real_mount(s, t, f, fl, d);
}
int __wrap_reboot(int how)
{
    (void)how;
    fflush(stdout);
    _Exit(0);
}
