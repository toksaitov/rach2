/* endsthread.c: ends.c with a second thread in place of the child. The kernel's
 * own shell does not come back from its end (#6960). */
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>
static void *stay(void *a) { for (;;) pause(); return a; }
int main(void)
{
    pthread_t t;
    pthread_create(&t, NULL, stay, NULL);
    write(1, "ends: begun\n", 12);
    exit(3);
}
