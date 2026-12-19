/* fcinit.c: check that a write of a few pages of a file the file cache holds
 * whole drops exactly those pages: write a 64 MiB ext2 file, read it all,
 * overwrite 32 pages and one byte in place, and read every page back through
 * read(2) and a new private mapping. Prints `fcinit: ok` and powers off. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>

#define PAGE  4096
#define PAGES 16384u

static unsigned char page[PAGE];
static int fails;

/* The byte every offset of page `i` holds when written with `v`. */
static unsigned char fill(unsigned i, unsigned v)
{
    return (unsigned char)((i * 7u) ^ v);
}

/* The byte page `i` should read after the overwrites, at `off` in it. */
static unsigned char want(unsigned i, unsigned off)
{
    if (i >= 1000u && i < 1032u) {
        return fill(i, 0x3cu);
    }
    if (i == 5000u && off == 100u) {
        return 0xeeu;
    }
    return fill(i, 0xa5u);
}

/* Check page `i` of `p` against `want`, as read by `how`. */
static void check_page(const unsigned char *p, unsigned i, const char *how)
{
    unsigned off;

    for (off = 0; off < PAGE; off++) {
        if (p[off] != want(i, off)) {
            printf("fcinit: fail: %s page %u byte %u reads %u, not %u\n", how, i, off, p[off],
                   want(i, off));
            fails++;
            return;
        }
    }
}

static void cached(const char *tag)
{
    static char buf[1 << 14];
    int fd = open("/proc/meminfo", O_RDONLY);
    ssize_t n;
    char *p, *e;

    if (fd < 0) {
        return;
    }
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    buf[n > 0 ? n : 0] = 0;
    p = strstr(buf, "\nCached:");
    if (p && (e = strchr(p + 1, '\n')) != NULL) {
        *e = 0;
        printf("fcinit: %s:%s\n", tag, p + 1 + 7);
    }
}

int main(void)
{
    unsigned i;
    unsigned char *m;
    int fd;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/mnt", 0755);
    if (mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0) {
        perror("fcinit: mount");
        goto out;
    }
    fd = open("/mnt/f", O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        perror("fcinit: open");
        goto out;
    }
    for (i = 0; i < PAGES; i++) {
        memset(page, fill(i, 0xa5u), PAGE);
        if (write(fd, page, PAGE) != PAGE) {
            perror("fcinit: write");
            goto out;
        }
    }
    fsync(fd);
    for (i = 0; i < PAGES; i++) {
        if (pread(fd, page, PAGE, (off_t)i * PAGE) != PAGE || page[0] != fill(i, 0xa5u)) {
            printf("fcinit: fail: first read of page %u\n", i);
            fails++;
        }
    }
    cached("cached after the reads");
    m = mmap(NULL, (size_t)PAGES * PAGE, PROT_READ, MAP_PRIVATE, fd, 0);
    if (m != MAP_FAILED) {
        for (i = 0; i < PAGES; i++) {
            if (m[(size_t)i * PAGE] != fill(i, 0xa5u)) {
                printf("fcinit: fail: first mapping, page %u\n", i);
                fails++;
            }
        }
        munmap(m, (size_t)PAGES * PAGE);
    }

    for (i = 1000u; i < 1032u; i++) {
        memset(page, fill(i, 0x3cu), PAGE);
        if (pwrite(fd, page, PAGE, (off_t)i * PAGE) != PAGE) {
            perror("fcinit: pwrite");
            fails++;
        }
    }
    page[0] = 0xeeu;
    if (pwrite(fd, page, 1, (off_t)5000u * PAGE + 100u) != 1) {
        perror("fcinit: pwrite byte");
        fails++;
    }
    cached("cached after the writes");

    for (i = 0; i < PAGES; i++) {
        if (pread(fd, page, PAGE, (off_t)i * PAGE) != PAGE) {
            printf("fcinit: fail: read of page %u\n", i);
            fails++;
            continue;
        }
        check_page(page, i, "read");
    }
    m = mmap(NULL, (size_t)PAGES * PAGE, PROT_READ, MAP_PRIVATE, fd, 0);
    if (m == MAP_FAILED) {
        perror("fcinit: mmap");
        fails++;
    } else {
        for (i = 0; i < PAGES; i++) {
            check_page(m + (size_t)i * PAGE, i, "mapping");
        }
        munmap(m, (size_t)PAGES * PAGE);
    }
    close(fd);
    printf(fails ? "fcinit: fail: %d\n" : "fcinit: ok\n", fails);
out:
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
