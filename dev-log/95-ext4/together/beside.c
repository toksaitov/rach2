/* beside.c: what the programs of call-refused and ring-refused call in place of
 * reboot and mount when they run beside one another under all.c, by
 * -Dreboot=ended and -Dmount=mounted. A volume is mounted once in a machine,
 * so /dev/disk0 is a bind of the place where all.c has mounted it. */
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>

int ended(int how)
{
    (void)how;
    exit(0);
}

int mounted(const char *what, const char *place, const char *type, unsigned long flags, const void *data)
{
    if (!strcmp(what, "/dev/disk0")) {
        return mount("/w/big", place, NULL, MS_BIND, NULL);
    }
    return mount(what, place, type, flags, data);
}
