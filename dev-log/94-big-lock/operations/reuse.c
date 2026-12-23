/* reuse: what the first store to a page costs after a fork whose child has
 * gone, while the program's other threads hold the page's read-only
 * translation, and whether their own stores then reach the page.
 *
 * In each round every thread reads all pages, one stores a word to each, and
 * the others then store words of their own through what their processors
 * still hold. It prints the mean time of a first store, the longest round's,
 * and how many words are wrong, which must be 0. It wants four processors. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE   4096
#define PAGES  256
#define ROUNDS 40
#define OTHERS 3

static volatile unsigned *words; /* PAGES pages, and one with the round */
static pthread_barrier_t step;
static volatile unsigned sink;

/** Word `i` of page `p`. */
static volatile unsigned *word(int p, int i)
{
    return words + (size_t)p * (PAGE / sizeof(*words)) + i;
}

/** The monotonic clock, in nanoseconds. */
static long long now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

/** Load the translation of every page. */
static void read_all(void)
{
    int p;

    for (p = 0; p < PAGES; p++) {
        sink += *word(p, 0);
    }
}

/** A thread that stores word `arg` of each page once the first has stored. */
static void *other(void *arg)
{
    int me = (int)(long)arg, r, p;

    for (r = 1; r <= ROUNDS; r++) {
        pthread_barrier_wait(&step);
        read_all();
        pthread_barrier_wait(&step);
        while (*word(PAGES, 0) != (unsigned)r) {
        }
        for (p = 0; p < PAGES; p++) {
            *word(p, me) = (unsigned)(r * 1000 + p);
        }
        pthread_barrier_wait(&step);
    }
    return NULL;
}

/** One round of the first thread; the nanoseconds of its stores. */
static long long round_of(int r)
{
    long long took;
    pid_t child = fork();
    int p;

    if (child == 0) {
        _exit(0);
    }
    waitpid(child, NULL, 0);
    pthread_barrier_wait(&step);
    read_all();
    pthread_barrier_wait(&step);
    took = now();
    for (p = 0; p < PAGES; p++) {
        *word(p, 0) = (unsigned)(r * 1000 + p);
    }
    took = now() - took;
    *word(PAGES, 0) = (unsigned)r;
    pthread_barrier_wait(&step);
    return took;
}

int main(void)
{
    pthread_t t[OTHERS];
    long long took, sum = 0, most = 0;
    int r, p, i, wrong = 0;

    words = mmap(NULL, (PAGES + 1) * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (words == MAP_FAILED) {
        perror("reuse: mmap");
        return 1;
    }
    madvise((void *)words, (PAGES + 1) * PAGE, MADV_NOHUGEPAGE);
    for (p = 0; p <= PAGES; p++) {
        *word(p, 0) = 0;
    }
    pthread_barrier_init(&step, NULL, OTHERS + 1);
    for (i = 0; i < OTHERS; i++) {
        pthread_create(&t[i], NULL, other, (void *)(long)(i + 1));
    }
    for (r = 1; r <= ROUNDS; r++) {
        took = round_of(r);
        sum += took;
        most = took > most ? took : most;
        for (p = 0; p < PAGES; p++) {
            for (i = 0; i <= OTHERS; i++) {
                wrong += *word(p, i) != (unsigned)(r * 1000 + p);
            }
        }
    }
    for (i = 0; i < OTHERS; i++) {
        pthread_join(t[i], NULL);
    }
    printf("reuse: a store %lld ns, in the longest round %lld ns, %d words of %d wrong\n",
           sum / ROUNDS / PAGES, most / PAGES, wrong, ROUNDS * PAGES * (OTHERS + 1));
    return wrong != 0;
}
