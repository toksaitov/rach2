/* off.c: a process 1 that powers the machine off at once, for run.py. */
#include <sys/reboot.h>
#include <unistd.h>

int main(void)
{
    sync();
    return reboot(RB_POWER_OFF);
}
