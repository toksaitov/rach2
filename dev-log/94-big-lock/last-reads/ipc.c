/* ipc.c: tests/musl/ipcmusl.c in a child of init, a number of times. */
#define main ipcmusl_main
#include "tests/musl/ipcmusl.c"
#undef main
#include <stdlib.h>
#include <sys/reboot.h>
int main(void)
{
    static char *av[] = {"ipcmusl", NULL};
    int i, bad = 0;
    mkdir("/proc", 0755); mkdir("/dev", 0755); mkdir("/sys", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    mkdir("/dev/mqueue", 01777);
    mount("mqueue", "/dev/mqueue", "mqueue", 0, NULL);
    for (i = 0; i < 3; i++) {
        int st;
        pid_t p = fork();
        if (p == 0) { int r = ipcmusl_main(1, av); fflush(stdout); _exit(r); }
        waitpid(p, &st, 0);
        printf("row ipcmusl %d status %x\n", i, st);
        bad |= st;
    }
    printf("ipc: %s\n", bad ? "FAIL" : "OK");
    fflush(stdout); sync(); reboot(RB_POWER_OFF);
    return 0;
}
