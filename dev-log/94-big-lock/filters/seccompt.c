/* seccompt.c: tests/musl/seccompmusl.c as init, with a line for its end. */
#define main seccomp_main
#include "tests/musl/seccompmusl.c"
#undef main
#include "setup.h"
#include <sys/reboot.h>

int main(int argc, char **argv)
{
    char *self[] = {"/sbin/init", NULL};
    int rc;

    if (argc > 1) {
        return seccomp_main(argc, argv);
    }
    setup();
    rc = seccomp_main(1, self);
    printf("seccompt: the check ended with %d\n", rc);
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 0;
}
