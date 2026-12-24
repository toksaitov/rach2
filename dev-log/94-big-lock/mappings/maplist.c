/*
 * maplist.c: six processes that map and unmap private files of a type whose
 * mappings are on one list, and count what they read: maplist SECONDS,TYPE,
 * with /dev/disk0 of that type.
 */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define N 6

/** Six processes map and unmap a file of their own twice a turn, and each byte
 * read must be the file's. */
int main(int argc, char **argv)
{
    int secs = argc > 1 ? atoi(argv[1]) : 8, i, st, bad = 0;
    static char page[4096];
    long total = 0;
    int out[2];
    if (pipe(out))
        return 1;
    if (mount("/dev/disk0", "/mnt",
              argc > 1 && strchr(argv[1], ',') ? strchr(argv[1], ',') + 1 : "vfat", 0, NULL) != 0) {
        perror("maplist: mount");
        return 1;
    }
    for (i = 0; i < N; i++) {
        if (fork() == 0) {
            char name[32];
            int fd;
            long n = 0;
            time_t end = time(NULL) + secs;
            sprintf(name, "/mnt/f%d", i);
            fd = open(name, O_RDWR | O_CREAT, 0600);
            memset(page, 'a' + i, sizeof(page));
            if (fd < 0 || write(fd, page, sizeof(page)) != sizeof(page))
                _exit(2);
            while (time(NULL) < end) {
                char *m = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0),
                     *k = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
                if (m == MAP_FAILED || k == MAP_FAILED || m[7] != 'a' + i || k[9] != 'a' + i)
                    _exit(3);
                munmap(m, 4096);
                munmap(k, 4096);
                n += 2;
            }
            if (write(out[1], &n, sizeof(n)) != sizeof(n))
                _exit(4);
            _exit(0);
        }
    }
    while (wait(&st) > 0)
        bad += st != 0;
    close(out[1]);
    {
        long n;
        while (read(out[0], &n, sizeof(n)) == sizeof(n))
            total += n;
    }
    printf("maplist: %ld mappings, %d bad: %s\n", total, bad, bad ? "FAIL" : "OK");
    return bad != 0;
}
