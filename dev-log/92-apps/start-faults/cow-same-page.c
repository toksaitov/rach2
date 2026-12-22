/* Four threads change separate bytes of each copy-on-write page. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE 4096
#define PAGES 2048
#define THREADS 4
static volatile unsigned char *pages;
static pthread_barrier_t barrier;

/** Wait for every thread to reach the same page. */
static void meet(void)
{
    int rc = pthread_barrier_wait(&barrier);
    if (rc && rc != PTHREAD_BARRIER_SERIAL_THREAD)
        _exit(2);
}

/** Make a read-only translation, then change this thread's byte. */
static void *touch(void *arg)
{
    unsigned int i, j, id = *(unsigned int *)arg;
    for (i = 0; i < PAGES; i++) {
        volatile unsigned char *p = pages + i * PAGE;
        if (p[id] != 1)
            _exit(3);
        meet();
        p[id] = id + 2;
        meet();
        for (j = 0; j < THREADS; j++)
            if (p[j] != j + 2)
                _exit(4);
    }
    return NULL;
}

/** Keep the parent's frame alive and check it after the child's stores. */
int main(void)
{
    unsigned int i, j, ids[THREADS];
    pthread_t t[THREADS];
    pid_t pid;
    int status = 0;
    pages = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pages == MAP_FAILED || madvise((void *)pages, PAGES * PAGE, MADV_NOHUGEPAGE))
        return 1;
    for (i = 0; i < PAGES; i++)
        for (j = 0; j < THREADS; j++)
            pages[i * PAGE + j] = 1;
    pid = fork();
    if (pid == 0) {
        if (pthread_barrier_init(&barrier, NULL, THREADS))
            _exit(5);
        for (i = 0; i < THREADS; i++) {
            ids[i] = i;
            if (pthread_create(&t[i], NULL, touch, &ids[i]))
                _exit(6);
        }
        for (i = 0; i < THREADS; i++)
            if (pthread_join(t[i], NULL))
                _exit(7);
        _exit(0);
    }
    if (pid < 0) {
        perror("fork");
        return 1;
    }
    if (waitpid(pid, &status, 0) != pid || status != 0) {
        fprintf(stderr, "same-page: child status %d\n", status);
        return 1;
    }
    for (i = 0; i < PAGES; i++)
        for (j = 0; j < THREADS; j++)
            if (pages[i * PAGE + j] != 1)
                return 1;
    puts("SAMEPAGE OK");
    return 0;
}
