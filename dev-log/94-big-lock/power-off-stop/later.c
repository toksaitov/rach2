/* later.c: a process 1 that powers the machine off after three seconds, when no
 * timer of QEMU's own runs any more. */
#include <sys/reboot.h>
#include <unistd.h>

int main(void)
{
    sleep(3);
    sync();
    return reboot(RB_POWER_OFF);
}
