/**
 * fatwriteprobe: FAT32 written from a program, read back after a reboot.
 *
 * `fatwriteprobe write` mounts /dev/disk0p2 on /fw for writing and puts on it a
 * 64 KiB file of a pattern, a long-named file, a directory with a file inside,
 * a renamed file, a removed file, and a file that is fsynced, has an inotify
 * watch follow a file through a rename and its removal while it is open
 * (`watch_follows`), and unmounts cleanly. `fatwriteprobe readback`, on the
 * next boot, mounts the volume and requires every byte and name; the host reads
 * the same volume with mtools and the check. `fatwriteprobe crash` rewrites two
 * hundred files until the machine is killed, and says so once the first is
 * written, which is where the case kills it; `fatwriteprobe repair` mounts what
 * that left, which runs the check, and counts what survived. A second argument
 * names the type to mount in place of `vfat`, as the exfat suite runs the same
 * modes with `exfat`. `fatwriteprobe write-readback` is `write` and then
 * `readback`, with an unmount and a new mount in place of the reboot, for a run
 * that cannot boot again.
 *
 * The mount directory is fw in the working directory, which is `/` on the
 * test image. A native run gives the volume as a loop device
 * (probe_args.h): the first device that `loops=DEVICE,...` names takes the
 * place of /dev/disk0p2. The mode and the type are the first two arguments
 * without `=`.
 *
 * Prints "FATWRITE OK (mode)" or "FATWRITE FAIL: reason". Freestanding;
 * direct system calls (probe.h).
 */

#include "probe.h"
#include "probe_args.h"

#define O_CREAT   0100
#define O_RDONLY  0
#define O_WRONLY  1
#define O_CLOEXEC 02000000
#define F_DUPFD   0

#define MS_RDONLY       1
#define MS_NOSUID       2
#define MS_NOEXEC       8
#define MS_REMOUNT      32
#define MS_BIND         4096
#define MS_MOVE         8192
#define UMOUNT_NOFOLLOW 8
#define MNT_DETACH      2

#define EPERM        1
#define ENOENT       2
#define EACCES       13
#define EMFILE       24
#define EBUSY        16
#define EXDEV        18
#define ENOTDIR      20
#define EINVAL       22
#define EROFS        30
#define ENAMETOOLONG 36

#define STATFS_MAGIC_VFAT 0x4d44

/* inotify(7)'s numbers, asm-x86/unistd_32.h and unistd_64.h. */
#if defined(__x86_64__)
#define SYS_INOTIFY_ADD_WATCH 254
#define SYS_INOTIFY_INIT1     294
#else
#define SYS_INOTIFY_ADD_WATCH 292
#define SYS_INOTIFY_INIT1     332
#endif

#define IN_MODIFY        0x002
#define IN_CLOSE_NOWRITE 0x010
#define IN_DELETE_SELF   0x400
#define IN_NONBLOCK      04000
#define IN_ISDIR         0x40000000

/* The words of an event before its name, and which of them are the mask and the
 * bytes of the name, which fill whole events' words. */
#define EVENT_WORDS 4
#define EVENT_MASK  1
#define EVENT_LEN   3

/** exit(2) with `status`; does not return. */
static void sys_exit(int status) __attribute__((noreturn));
static void sys_exit(int status)
{
    syscall1(SYS_EXIT, status);
    __builtin_unreachable();
}

/** The length of the string `s`. */
static size_t strlen(const char *s)
{
    size_t n = 0;
    while (s[n]) {
        n++;
    }
    return n;
}

/** Write `s` and a newline to standard output. */
static void puts(const char *s)
{
    syscall3(SYS_WRITE, 1, (long)s, (int)strlen(s));
    syscall3(SYS_WRITE, 1, (long)"\n", 1);
}

/** Print "FATWRITE FAIL: " and `why`, and exit 1. */
static void fail(const char *why) __attribute__((noreturn));
static void fail(const char *why)
{
    syscall3(SYS_WRITE, 1, (long)"FATWRITE FAIL: ", 15);
    puts(why);
    sys_exit(1);
}

/** A failure with its number, for the boot's log: print "FATWRITE FAIL: ",
 * `why` and `n` in parentheses, and exit 1. */
static void fail_n(const char *why, int n) __attribute__((noreturn));
static void fail_n(const char *why, int n)
{
    char digits[16];
    int i = 15, neg = n < 0;
    unsigned v = neg ? (unsigned)(-n) : (unsigned)n;

    digits[i] = 0;
    do {
        digits[--i] = (char)('0' + v % 10);
        v /= 10;
    } while (v && i > 1);
    if (neg) {
        digits[--i] = '-';
    }
    syscall3(SYS_WRITE, 1, (long)"FATWRITE FAIL: ", 15);
    syscall3(SYS_WRITE, 1, (long)why, (int)strlen(why));
    syscall3(SYS_WRITE, 1, (long)" (", 2);
    syscall3(SYS_WRITE, 1, (long)(digits + i), (int)strlen(digits + i));
    puts(")");
    sys_exit(1);
}

/* The type mounted: vfat unless the second argument names another, which
 * is how the exfat suite runs the same modes on its volume. */
static const char *fs_type = "vfat";

/** mount(2) of `src` on `target` as `fs_type` with `flags` and `data`: 0, or
 * a negated errno. */
static int do_mount(const char *src, const char *target, unsigned flags, const char *data)
{
    return syscall5(SYS_MOUNT, (long)src, (long)target, (long)fs_type, (int)flags, (long)data);
}

#define FW      "fw"
#define O_TRUNC 01000

/* The volume's node: /dev/disk0p2, or the first device of `loops=`. */
static const char *volume = "/dev/disk0p2";

static unsigned char pattern[65536];
static unsigned char back[65536];

/** Fill `pattern`: byte i is (i * 31 + 7) mod 256. */
static void fill_pattern(void)
{
    unsigned i;

    for (i = 0; i < sizeof(pattern); i++) {
        pattern[i] = (unsigned char)((i * 31 + 7) & 0xFF);
    }
}

/** Write `n` bytes of `data` to `path`, created or truncated: 0, a negated
 * errno, or -1 for a short write. */
static int write_file(const char *path, const void *data, int n)
{
    int fd = syscall3(SYS_OPEN, (long)path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int rc;

    if (fd < 0) {
        return fd;
    }
    rc = syscall3(SYS_WRITE, fd, (long)data, n);
    syscall1(SYS_CLOSE, fd);
    return rc == n ? 0 : (rc < 0 ? rc : -1);
}

/** Read the file `path` into `dst`, at most `cap` bytes: the bytes read, or
 * a negated errno. */
static int read_file(const char *path, void *dst, int cap)
{
    int fd = syscall3(SYS_OPEN, (long)path, O_RDONLY, 0);
    int total = 0, n;

    if (fd < 0) {
        return fd;
    }
    while ((n = syscall3(SYS_READ, fd, (long)dst + total, cap - total)) > 0) {
        total += n;
    }
    syscall1(SYS_CLOSE, fd);
    return n < 0 ? n : total;
}

/** Read the events that the inotify instance `in` has queued: their masks in
 * one, or 0 for none. */
static unsigned events(int in)
{
    static unsigned queued[64 * EVENT_WORDS];
    unsigned mask = 0;
    int i, n;

    n = syscall3(SYS_READ, in, (long)queued, sizeof(queued));
    for (i = 0; i < n / (int)sizeof(queued[0]);) {
        mask |= queued[i + EVENT_MASK];
        i += EVENT_WORDS + (int)(queued[i + EVENT_LEN] / sizeof(queued[0]));
    }
    return mask;
}

/** Require that a watch of a file hears of that file alone once a rename has
 * given its directory entry to the next file, whose number is then the one that
 * the first file had, and that it ends when the file, removed while it is open,
 * is closed; and that a directory which was open before any watch is told of to
 * the directory it is in. Both files are removed. */
static void watch_follows(void)
{
    int dir = syscall3(SYS_OPEN, (long)FW "/Sub Dir", O_RDONLY, 0);
    int in = syscall1(SYS_INOTIFY_INIT1, IN_NONBLOCK);
    int fd;

    if (write_file(FW "/watched.txt", "w", 1) != 0 ||
        (fd = syscall3(SYS_OPEN, (long)FW "/watched.txt", O_WRONLY, 0)) < 0 ||
        syscall3(SYS_INOTIFY_ADD_WATCH, in, (long)FW "/watched.txt", IN_MODIFY | IN_DELETE_SELF) <
            0) {
        fail("the watched file");
    }
    if (syscall2(SYS_RENAME, (long)FW "/watched.txt", (long)FW "/Sub Dir/moved.txt") != 0 ||
        write_file(FW "/watched.txt", "other", 5) != 0) {
        fail("the file in the place of the watched one");
    }
    if (events(in) != 0) {
        fail("a watch told of the file that took its file's place");
    }
    if (syscall3(SYS_WRITE, fd, (long)"x", 1) != 1 || events(in) != IN_MODIFY) {
        fail("a watch not told of a write to its file after a rename");
    }
    if (syscall1(SYS_UNLINK, (long)FW "/watched.txt") != 0 || events(in) != 0) {
        fail("a watch told of the removal of another file");
    }
    if (syscall1(SYS_UNLINK, (long)FW "/Sub Dir/moved.txt") != 0 || events(in) != 0) {
        fail("a watch ended by the removal of a file that is open");
    }
    syscall1(SYS_CLOSE, fd);
    if (!(events(in) & IN_DELETE_SELF)) {
        fail("a watch not told of the end of its file at the close");
    }
    if (dir < 0 || syscall3(SYS_INOTIFY_ADD_WATCH, in, (long)FW, IN_CLOSE_NOWRITE) < 0 ||
        syscall1(SYS_CLOSE, dir) != 0 || events(in) != (IN_CLOSE_NOWRITE | IN_ISDIR)) {
        fail("a watch not told of a directory that was open before it");
    }
    syscall1(SYS_CLOSE, in);
}

/** The `write` mode: mount the volume writable, make each file of the set,
 * and unmount it. */
static void mode_write(void)
{
    int fd;

    fill_pattern();
    syscall2(SYS_MKDIR, (long)FW, 0755);
    if (do_mount(volume, FW, 0, 0) != 0) {
        fail("the writable mount");
    }
    if (write_file(FW "/pattern.bin", pattern, sizeof(pattern)) != 0) {
        fail("the pattern file");
    }
    if (write_file(FW "/Long Name File.txt", "long", 4) != 0) {
        fail("the long-named file");
    }
    if (syscall2(SYS_MKDIR, (long)FW "/Sub Dir", 0755) != 0 ||
        write_file(FW "/Sub Dir/inner.txt", "inner", 5) != 0) {
        fail("the directory and its file");
    }
    if (write_file(FW "/tmp.txt", "moved", 5) != 0 ||
        syscall2(SYS_RENAME, (long)FW "/tmp.txt", (long)FW "/renamed.txt") != 0) {
        fail("the renamed file");
    }
    if (write_file(FW "/gone.txt", "gone", 4) != 0 ||
        syscall1(SYS_UNLINK, (long)FW "/gone.txt") != 0) {
        fail("the removed file");
    }
    watch_follows();
    fd = syscall3(SYS_OPEN, (long)FW "/synced.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0 || syscall3(SYS_WRITE, fd, (long)"synced", 6) != 6 || syscall1(SYS_FSYNC, fd) != 0) {
        fail("the fsynced file");
    }
    syscall1(SYS_CLOSE, fd);
    if (syscall2(SYS_UMOUNT2, (long)FW, 0) != 0) {
        fail("the clean unmount");
    }
    puts("FATWRITE OK (wrote)");
}

/** The `readback` mode: mount the volume read-only and require every byte
 * and name the write mode left, the long name under its folded case and, on
 * vfat, its short alias, and the renamed and removed names gone. */
static void mode_readback(void)
{
    int n, i;

    fill_pattern();
    syscall2(SYS_MKDIR, (long)FW, 0755);
    if (do_mount(volume, FW, MS_RDONLY, 0) != 0) {
        fail("the read-only mount for the read back");
    }
    n = read_file(FW "/pattern.bin", back, sizeof(back));
    if (n != (int)sizeof(pattern)) {
        fail("the pattern file's size after the reboot");
    }
    for (i = 0; i < n; i++) {
        if (back[i] != pattern[i]) {
            fail("the pattern file's bytes after the reboot");
        }
    }
    if (read_file(FW "/Long Name File.txt", back, sizeof(back)) != 4 || back[0] != 'l') {
        fail("the long-named file after the reboot");
    }
    if (read_file(FW "/long name file.txt", back, sizeof(back)) != 4) {
        fail("the long name with its case folded");
    }
    if (fs_type[0] == 'v' && read_file(FW "/LONGNA~1.TXT", back, sizeof(back)) != 4) {
        fail("the alias"); /* FAT32's short alias; exFAT has none */
    }
    if (read_file(FW "/Sub Dir/inner.txt", back, sizeof(back)) != 5) {
        fail("the file in the directory");
    }
    if (read_file(FW "/renamed.txt", back, sizeof(back)) != 5 || back[0] != 'm') {
        fail("the renamed file");
    }
    if (syscall3(SYS_OPEN, (long)FW "/tmp.txt", O_RDONLY, 0) != -ENOENT ||
        syscall3(SYS_OPEN, (long)FW "/gone.txt", O_RDONLY, 0) != -ENOENT) {
        fail("the old and the removed names are gone");
    }
    if (read_file(FW "/synced.txt", back, sizeof(back)) != 6) {
        fail("the fsynced file");
    }
    if (syscall2(SYS_UMOUNT2, (long)FW, 0) != 0) {
        fail("umount2 after the read back");
    }
    puts("FATWRITE OK (read back)");
}

/**
 * The `crash` mode: mount the volume writable and rewrite the files f000 to
 * f199, 1 KiB each, round and round until the machine is killed, so that the
 * kill lands inside a write sequence however long the case waits. It prints
 * FATWRITE WRITING once f000 is written: the volume is then marked dirty,
 * which the first metadata write of a vfat mount does, and the file is on
 * the medium, which the repair mode requires.
 */
static void mode_crash(void)
{
    int i, said = 0;
    static char name[32];

    fill_pattern();
    syscall2(SYS_MKDIR, (long)FW, 0755);
    if (do_mount(volume, FW, 0, 0) != 0) {
        fail("the writable mount for the crash");
    }
    for (i = 0;; i = (i + 1) % 200) {
        name[0] = 'f';
        name[1] = 'w';
        name[2] = '/';
        name[3] = 'f';
        name[4] = (char)('0' + i / 100);
        name[5] = (char)('0' + (i / 10) % 10);
        name[6] = (char)('0' + i % 10);
        name[7] = 0;
        {
            int rc = write_file(name, pattern, 1024);

            if (rc != 0) {
                fail_n("a file of the crash sequence", rc);
            }
        }
        if (!said) {
            puts("FATWRITE WRITING");
            said = 1;
        }
    }
}

/** The `repair` mode: mount what the crash left, which checks the volume, and
 * require a file of the crash sequence in its root. */
static void mode_repair(void)
{
    int fd, n, count = 0;
    static unsigned char dents[4096];

    syscall2(SYS_MKDIR, (long)FW, 0755);
    if (do_mount(volume, FW, 0, 0) != 0) {
        fail("the mount after the crash");
    }
    fd = syscall3(SYS_OPEN, (long)FW, O_RDONLY, 0);
    if (fd < 0) {
        fail("open the volume's root");
    }
    while ((n = syscall3(SYS_GETDENTS64, fd, (long)dents, (int)sizeof(dents))) > 0) {
        int off = 0;

        while (off + 19 < n) {
            unsigned short reclen;
            const char *dn = (const char *)dents + off + 19;

            reclen = (unsigned short)(dents[off + 16] | (dents[off + 17] << 8));
            if (dn[0] == 'f' && dn[1] >= '0' && dn[1] <= '9') {
                count++;
            }
            if (reclen == 0) {
                break;
            }
            off += reclen;
        }
    }
    syscall1(SYS_CLOSE, fd);
    if (count < 1) {
        fail("nothing of the crash sequence survived");
    }
    if (syscall2(SYS_UMOUNT2, (long)FW, 0) != 0) {
        fail("umount2 after the repair");
    }
    puts("FATWRITE OK (repaired)");
}

void probe_main(unsigned long *sp);

PROBE_SP_ENTRY;

/** Take the volume's node from the first device of `loops=`, when it is
 * given. */
static void take_volume(void)
{
    static char first[64];
    const char *loops = probe_arg("loops", "");
    int n;

    for (n = 0; n < (int)sizeof(first) - 1 && loops[n] != '\0' && loops[n] != ','; n++) {
        first[n] = loops[n];
    }
    first[n] = '\0';
    if (n > 0) {
        volume = first;
    }
}

/** Run the mode the first positional argument names, `write` when none, on
 * the type the second names, `vfat` when none, and exit 0. */
void probe_main(unsigned long *sp)
{
    const char *word;
    char mode;
    static const char both[] = "write-readback";
    int k;

    probe_args((int)sp[0], (char **)(sp + 1));
    take_volume();
    word = probe_word(1);
    mode = word != 0 ? word[0] : 'w';
    if (probe_word(2) != 0) {
        fs_type = probe_word(2);
    }
    for (k = 0; word != 0 && both[k] != '\0' && word[k] == both[k]; k++) {
    }
    if (word != 0 && both[k] == '\0' && word[k] == '\0') {
        mode_write();
        mode_readback();
    } else if (mode == 'r' && word[1] == 'e' && word[2] == 'p') {
        mode_repair();
    } else if (mode == 'r') {
        mode_readback();
    } else if (mode == 'c') {
        mode_crash();
    } else {
        mode_write();
    }
    sys_exit(0);
}
