/**
 * bootctl: manage the kernels, the menu and the boot loader of a machine's
 * boot disk from the running system.
 *
 * The name is systemd's, because that tool manages a boot partition's kernels
 * and defaults on most Linux machines and the knowledge transfers. The verbs
 * are this project's own trial and commit vocabulary.
 *
 *     bootctl status         what is installed, committed, and booting next
 *     bootctl kernel FILE    stage a kernel into the candidate slot
 *     bootctl config FILE    stage a boot menu into the rewritable slot
 *     bootctl check-config FILE  check a menu before writing it
 *     bootctl grub FILE      write a boot loader into the unused tail slot
 *     bootctl commit         make the booted trial the saved default
 *     bootctl trial ID       boot one entry once, on the next boot only
 *     bootctl cancel         clear an armed trial
 *     bootctl fallback       copy the committed candidate into the fallback
 *     bootctl env KEY [VAL]  read, or set, one allowlisted grubenv key
 *     bootctl rootimage SPEC:/PATH
 *                            boot a root image on a partition once
 *     bootctl image [SPEC:/PATH|none]
 *                            name the root image the candidate boots from
 *                            now on, or none
 *     bootctl generation [candidate|fallback|none]
 *                            boot another record of that image once
 *     bootctl booted         clear GRUB's recordfail: this boot came up
 *     bootctl return         from the fallback, check a damaged root image
 *                            and let the candidate boot it again
 *     bootctl checked [UUID[,UUID...]]
 *                            say that recovery's check ended, and which
 *                            volumes it left with faults
 *     bootctl fsck UUID[,UUID...]
 *                            run recovery's e2fsck -p on those volumes once
 *     bootctl mend           put a damaged menu right, and change nothing else
 *
 * `--target PARTITION` before the verb selects a boot partition other than
 * `/dev/bootpart`, for every verb but `grub` and `commit`.
 *
 * `kernel` validates the named file and the machine's fallback kernel, writes
 * `saved_entry=fallback`, writes the candidate slot, reads it back byte for
 * byte, and sets `next_entry=candidate`, so exactly one reboot tries the new
 * kernel and a power cycle after a crash returns to the fallback. Once that
 * kernel has booted, `commit` makes it the saved default. `kernel` and
 * `fallback` refuse a disk whose slots are smaller than BOOTSLOT_SLOT_BYTES,
 * a disk built before the slots grew, and name `rach2-install --slots`,
 * which moves it.
 *
 * `status` prints the four files' sector extents, what the environment block
 * has, whether a trial is armed or consumed, which slot this boot came from
 * and the slot size of this version's disks. Its extent lines are a test
 * contract: the install suite reads the candidate's first sector from them
 * to corrupt it, so their field order is fixed.
 *
 * A disk takes one writer at a time, so a verb that writes waits up to
 * BUSY_SECONDS for another that does: init's `booted` may meet a person's
 * command. `status` opens the partition for reading alone and holds none up,
 * and it prints no state that a writer had half changed.
 *
 * `config` writes the boot menu GRUB reads after its own stub entries. That
 * file is GRUB script and whoever writes it can direct the boot, which is the
 * same authority `kernel` already has. What the immutable stub guarantees is
 * that a menu which is damaged, or was never written, leaves a bootable
 * machine: every entry the machine needs is defined before the staged file is
 * read. `env` and `trial` write the two grubenv keys the trial and commit
 * state machine depends on, through an allowlist, not as a general editor,
 * because that block has no checksum and GRUB parses it at boot with no
 * recourse if it is malformed.
 *
 * `rootimage` is the trial root: an unreleased system kept as an image
 * file on a partition, the data partition of an installed machine, booted
 * once with the candidate kernel and `rach2.rootimage=SPEC:/PATH`, so that
 * the installed root is not written to try it. It writes an entry
 * `trialroot`, between two marker lines, at the end of the menu slot, keeping
 * the rest of the menu, and arms it. The stub knows no `trialroot`, and it
 * sets its default after it sources the slot, so the block consumes the
 * trial itself and boots it at once; the next boot takes the saved default.
 *
 * `fsck` is the installed system's way to e2fsck: its kernel takes no raw
 * write of a partition, so init, finding a volume the kernel left read-only
 * for e2fsck, has this write a block like the trial root's that boots the
 * recovery system once with `rach2.fsck=UUID,...`, whose init checks those
 * volumes with nothing of the disk mounted and restarts the machine.
 *
 * A volume whose check at the mount kept orphan inodes or lost blocks for
 * e2fsck is mounted writable with its error bit set, so it needs no restart
 * at once, but each mount until e2fsck has run checks all of it again.
 * `booted` finds such volumes and has the next restart, or the next start
 * after a power cut, pass through the same check. That boot has a key of its
 * own, CHECK_KEY, and not `next_entry`, which a trial may need and which
 * `commit` wants empty. `checked`, which recovery's init runs, ends it.
 *
 * A menu is written whole to a second file, /boot/boot.bak, and the two change
 * places by one write (bootslot.h), so that a loss of power leaves the old
 * menu or the new one; that file is then the menu's kept copy. An older
 * version of this tool wrote the slot in place, and a loss of power in that
 * can leave a menu of which GRUB runs a part at every start. Every verb that
 * writes, `booted` among them, puts such a slot right first: from the kept
 * copy when that is whole, and else by taking that part out.
 *
 * `mend` does that alone. Where the part is recovery's check no start comes as
 * far as another verb, so recovery's init runs this before each check.
 *
 * `image` is the permanent root image. Its place is the key
 * `rach2_rootimage` of the environment block and not text in the menu slot,
 * so that a menu staged with `config`, or emptied, and a kernel staged with
 * `kernel` leave it. The stub's candidate entries put it on their line as
 * `rach2.rootimage=`, which the kernel takes before `rach2.root=`. The image
 * has up to three records of what to start, and `generation` names one other
 * than its own for one boot, by the key `rach2_generation`, which the entry
 * empties before it loads the kernel. The key `rach2_record` has the same name
 * and stays until the image came up, so that a boot which a power cut spoilt
 * can be had again.
 *
 * `booted` is Ubuntu's `grub-editenv unset recordfail`, which init runs once
 * a boot from a kernel slot has reached user space, and the system on a root
 * image once it has passed its checks. The menu's candidate
 * entries set `recordfail=1` in the block before they load the kernel, and
 * the stub boots the fallback while it stays set and the candidate is the
 * saved default, so a candidate that resets before user space, as a panic
 * does after its 30 seconds, is not booted again and again. With a root
 * image the fallback leaves the mark, since the system that failed is the
 * image's. `fsck` and `return`, which the fallback's init runs when a power
 * cut left the data partition or the image unfit to mount writable, clear it
 * with the repair, so that the machine goes back to the image with nobody
 * there. Each counts its returns in a key of its own, `rach2_returns` and
 * `rach2_repairs`, since one cut can damage both and the image is judged only
 * once its partition is mended; a boot that came up removes the two, and they
 * stop at RETURNS_MAX and REPAIRS_MAX.
 *
 * Everything the block has for a boot fits its first sector, so that a power
 * cut leaves all of a change or none (bootslot.h). What can grow longer, the
 * list of the volumes that recovery's check left with faults, is a comment in
 * the menu slot.
 */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../rach2/sys/bootline.h"
#include "../rach2/sys/fs/extsuper.h"
#include "bootslot.h"
#include "bootverb.h"
#include "grubslot.h"

/* The most of a menu this tool reads or writes: far more than the 8 KiB
 * slot of the disks this version builds. */
#define MENU_MAX (4 * 1024 * 1024)

/* The longest `rach2.rootimage=` value the kernel reads. */
#define ROOT_IMAGE_MAX 95

/* The ELF class of the kernel of this system's own architecture. The i686
 * kernel runs no x86-64 program, so an x86-64 system takes only its own; the
 * x86-64 kernel runs i386 programs (ia32(7)), so an i686 system takes it too
 * on a processor with long mode, as Debian's i386 systems take its amd64
 * kernel. bootslot.c validates either kind. */
#if defined __x86_64__
#define KERNEL_CLASS 2
#define KERNEL_ARCH  "x86-64"
#else
#define KERNEL_CLASS 1
#define KERNEL_ARCH  "i686"
#endif

static uint8_t image[BOOTSLOT_SLOT_BYTES];
static char errbuf[128];

/* The device fd behind the bootslot_io callbacks. */
static int devfd = -1;

static const char default_boot_partition[] = "/dev/bootpart";
static const char *boot_partition = default_boot_partition;

/**
 * Move `count` sectors between `buf` and the open boot partition from sector
 * `lba`, in one call where the kernel takes it whole, so that a run of a
 * slot is one write command and one cache flush (bootslot.h). Returns 0, or
 * -1 when the device fails or ends.
 */
static int dev_move(uint32_t lba, uint32_t count, uint8_t *buf, int writing)
{
    size_t want = (size_t)count * BOOTSLOT_SECTOR, done = 0;
    ssize_t n;

    if (lseek(devfd, (off_t)lba * BOOTSLOT_SECTOR, SEEK_SET) < 0) {
        return -1;
    }
    while (done < want) {
        n = writing ? write(devfd, buf + done, want - done) : read(devfd, buf + done, want - done);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return -1;
        }
        done += (size_t)n;
    }
    return 0;
}

/** Read `count` sectors of the open boot partition from `lba`; 0, or -1. */
static int dev_read(void *ctx, uint32_t lba, uint32_t count, void *buf)
{
    (void)ctx;
    return dev_move(lba, count, (uint8_t *)buf, 0);
}

/** Write `count` sectors of the open boot partition from `lba`; 0, or -1. */
static int dev_write(void *ctx, uint32_t lba, uint32_t count, const void *buf)
{
    (void)ctx;
    return dev_move(lba, count, (uint8_t *)buf, 1);
}

/* The environment block's keys of the root image (the file header): its
 * place; the record of it to boot once, which GRUB empties when it takes it,
 * and the same name, which stays; and how often the fallback went back to the
 * image since it last came up, after a check of a partition and after one of
 * the image's own file system. */
#define IMAGE_KEY      "rach2_rootimage"
#define GENERATION_KEY "rach2_generation"
#define RECORD_KEY     "rach2_record"
#define RETURNS_KEY    "rach2_returns"
#define REPAIRS_KEY    "rach2_repairs"

/* How often the fallback goes back to a root image that has not come up in
 * between. One return is enough after a power cut; the others are for cuts
 * during a return. The image itself is mended once. */
#define RETURNS_MAX 3
#define REPAIRS_MAX 1

/* The environment block's key of recovery's check of the volumes that were
 * mounted writable with something kept for e2fsck: `armed-N` until the menu
 * boots the N-th run of the check and `ran-N` from then until the run has
 * ended, so that a run the power cut off is known. */
#define CHECK_KEY "rach2_fsck"

/* The key of the time, in seconds since the epoch, at which `fsck` last armed
 * a check at once. The menu's block has it too, but the next block takes that
 * one's place. */
#define TIME_KEY "rach2_fsck_at"

/* How many runs of the check in a row may be cut off before its volumes are
 * left for a person. */
#define CHECKS_MAX 3

/* Room for a list of volumes, each UUID with its comma or the NUL: the eight
 * that one run of the check takes, whose boot line has room for no more, and
 * the 64 that the runs before may have left with faults. */
#define UUID_LEN 36
#define LIST_MAX (8 * (UUID_LEN + 1))
#define LEFT_MAX (64 * (UUID_LEN + 1))

static char cmdline[BOOT_CMDLINE_MAX];
static int cmdline_ready;

/**
 * Read `/proc/cmdline` once, into `cmdline`, which every later look at the
 * boot line reads, without the newline that ends it.
 *
 * Once, because every token this program looks for is looked for in the
 * same text, and a second read that failed where the first succeeded, on a
 * machine short of memory, would otherwise be taken for a token that is not
 * there. The line must end in the newline the kernel ends it with: one cut
 * short may lack a token, such as `rach2.slot=fallback`, and be taken for the
 * line of another entry. One that fills the buffer is refused as cut short, and
 * one with nothing before its newline as empty, since no entry boots with that.
 *
 * @return 0 when the copy is there to read; -1 with errno set when the file
 * does not open or read, and -1 with errno 0 when it has nothing before its
 * newline or does not end in one.
 */
static int cmdline_load(void)
{
    FILE *f;
    size_t n;
    int err;

    if (cmdline_ready) {
        return 0;
    }
    f = fopen("/proc/cmdline", "r");
    if (!f) {
        return -1;
    }
    errno = 0;
    n = fread(cmdline, 1, sizeof(cmdline), f);
    err = ferror(f) ? (errno != 0 ? errno : EIO) : 0;
    fclose(f);
    if (err == 0 && (n <= 1 || n == sizeof(cmdline) || cmdline[n - 1] != '\n')) {
        err = -1;
    }
    if (err != 0) {
        errno = err < 0 ? 0 : err;
        return -1;
    }
    cmdline[n - 1] = '\0';
    cmdline_ready = 1;
    return 0;
}

/** Whether /proc/cmdline has `token` as a whole word; 0 when it does not
 *  read. */
static int cmdline_has(const char *token)
{
    size_t tlen = strlen(token);
    char *p;

    if (cmdline_load() != 0) {
        return 0;
    }
    for (p = cmdline; *p != '\0'; p++) {
        if ((p == cmdline || p[-1] == ' ') && strncmp(p, token, tlen) == 0 &&
            (p[tlen] == ' ' || p[tlen] == '\n' || p[tlen] == '\0')) {
            return 1;
        }
    }
    return 0;
}

/** Whether a word of /proc/cmdline begins with `prefix`; 0 when it does not
 *  read. */
static int cmdline_begins(const char *prefix)
{
    size_t n = strlen(prefix);
    const char *p;

    if (cmdline_load() != 0) {
        return 0;
    }
    for (p = cmdline; *p != '\0'; p++) {
        if ((p == cmdline || p[-1] == ' ') && strncmp(p, prefix, n) == 0) {
            return 1;
        }
    }
    return 0;
}

#if !defined __x86_64__
/** Whether /proc/cpuinfo lists the flag `lm`, long mode, which the x86-64
 *  kernel needs; 0 when it does not read. */
static int long_mode(void)
{
    char line[2048];
    FILE *f = fopen("/proc/cpuinfo", "r");
    int lm = 0;

    while (f != NULL && !lm && fgets(line, sizeof(line), f) != NULL) {
        lm = strncmp(line, "flags", 5) == 0 &&
             (strstr(line, " lm ") != NULL || strstr(line, " lm\n") != NULL);
    }
    if (f != NULL) {
        fclose(f);
    }
    return lm;
}
#endif

/** Whether this system can run the kernel whose ELF header starts `hdr`,
 *  `size` bytes: one of its own class, or, on i686, the x86-64 kernel on a
 *  processor with long mode. */
static int kernel_fits(const uint8_t *hdr, size_t size)
{
    if (size <= 4 || memcmp(hdr, "\177ELF", 4) != 0 || hdr[4] == KERNEL_CLASS) {
        return 1;
    }
#if !defined __x86_64__
    if (hdr[4] == 2) {
        return long_mode();
    }
#endif
    return 0;
}

static struct bootslot bs;

/* The seconds a command waits for another that has the partition, and the
 * nanoseconds between two tries. */
#define BUSY_SECONDS 10
#define BUSY_STEP_NS 20000000L

/** Sleep for one step of a wait that began at `*begun`, on the monotonic
 *  clock. Returns 1, or 0 without a sleep once BUSY_SECONDS have passed. */
static int busy_step(const struct timespec *begun)
{
    struct timespec now, step;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0 || now.tv_sec - begun->tv_sec > BUSY_SECONDS ||
        (now.tv_sec - begun->tv_sec == BUSY_SECONDS && now.tv_nsec >= begun->tv_nsec)) {
        return 0;
    }
    step.tv_sec = 0;
    step.tv_nsec = BUSY_STEP_NS;
    nanosleep(&step, NULL);
    return 1;
}

/** Set `*lock` to a record lock of kind `type` over the whole partition. */
static void whole_lock(struct flock *lock, int type)
{
    memset(lock, 0, sizeof(*lock));
    lock->l_type = (short)type;
    lock->l_whence = SEEK_SET;
}

/**
 * Load the boot line and open the boot partition with `flags`, O_RDWR or
 * O_RDONLY. Returns 0, or -1 having said why.
 *
 * The line is read first and a failure to read it fails the call: the slot
 * checks read from it which entry is running, and an install that could not
 * say that would have nothing to check a commit against.
 *
 * A disk takes one writer at a time (disk(4)), and the kernel refuses a
 * second with EBUSY. An open for writing waits for the other to end, since
 * init's `booted` may meet a person's command, and takes a write lock of the
 * partition, by which `status`, which no open refuses, sees a writer.
 */
static int open_partition(int flags)
{
    struct timespec begun;
    struct flock lock;

    if (cmdline_load() != 0) {
        fprintf(stderr,
                "bootctl: cannot read /proc/cmdline, so which menu entries this "
                "machine booted from is unknown: %s\n",
                errno != 0 ? strerror(errno) : "not a whole line");
        return -1;
    }
    clock_gettime(CLOCK_MONOTONIC, &begun);
    while ((devfd = open(boot_partition, flags)) < 0) {
        int why = errno;

        if (why == EBUSY && busy_step(&begun)) {
            continue;
        }
        if (why == ENOENT && boot_partition == default_boot_partition) {
            fprintf(stderr, "bootctl: this machine has no boot partition "
                            "(no /dev/bootpart)\n");
        } else {
            fprintf(stderr, "bootctl: cannot open %s: %s\n", boot_partition, strerror(why));
        }
        return -1;
    }
    if (flags == O_RDONLY) {
        return 0;
    }
    whole_lock(&lock, F_WRLCK);
    while (fcntl(devfd, F_SETLK, &lock) != 0) {
        int why = errno;

        /* Two may have a file that `--target` names open for writing. */
        if ((why == EAGAIN || why == EACCES) && busy_step(&begun)) {
            continue;
        }
        fprintf(stderr, "bootctl: cannot lock %s: %s\n", boot_partition, strerror(why));
        return -1;
    }
    return 0;
}

/** Validate the volume of the open partition into `bs`. Returns 0, or -1
 *  with the reason in `errbuf`. */
static int slot_read(void)
{
    struct bootslot_io io;

    io.read = dev_read;
    io.write = dev_write;
    io.ctx = NULL;
    return bootslot_open(&bs, &io, errbuf, sizeof(errbuf));
}

/** Print the reason `slot_read` left in `errbuf`. */
static void slot_unread(void)
{
    fprintf(stderr, "bootctl: %s: %s\n", boot_partition, errbuf);
    if (boot_partition != default_boot_partition) {
        fprintf(stderr, "bootctl: this machine's own boot partition is %s\n",
                default_boot_partition);
    }
}

/* The longest record that /dev/kmsg takes is 1024 bytes. */
#define LOG_LINE_MAX 1000

/**
 * Print a line of `bootctl: ` and `form` to standard error and, when it is
 * about this machine's own boot partition, to the kernel's log, which dmesg
 * reads: init runs `booted` before the system log is up, with the console for
 * its standard error.
 */
static void say(const char *form, ...)
{
    char line[KERNEL_LINE_MAX + 128];
    va_list words;
    int fd, n;

    n = snprintf(line, sizeof(line), "bootctl: ");
    va_start(words, form);
    vsnprintf(line + n, sizeof(line) - (size_t)n, form, words);
    va_end(words);
    fprintf(stderr, "%s\n", line);
    fd = boot_partition == default_boot_partition ? open("/dev/kmsg", O_WRONLY) : -1;
    if (fd >= 0) {
        line[LOG_LINE_MAX] = '\0';
        if (write(fd, line, strlen(line)) < 0) {
            fprintf(stderr, "bootctl: cannot write the kernel's log: %s\n", strerror(errno));
        }
        close(fd);
    }
}

/**
 * Open the boot partition for a command that may write it, and validate its
 * volume into `bs`. A verb puts one write before another so that a loss of
 * power between them leaves a disk that boots, and a USB stick may keep the
 * two in its cache in any order, so each write is on the medium when it
 * returns (O_DSYNC). Two FATs that a loss of power left different are made the
 * same. Returns 0, or -1 having said why.
 */
static int open_volume(void)
{
    if (open_partition(O_RDWR | O_DSYNC) != 0) {
        return -1;
    }
    if (slot_read() != 0 || bootslot_settle(&bs, errbuf, sizeof(errbuf)) != 0) {
        slot_unread();
        return -1;
    }
    return 0;
}

/**
 * Print the extent line of file `f`, under `name`; its field order is a
 * test contract.
 *
 * A file whose clusters are not one run, as `bootctl fallback` can leave the
 * fallback, also gets a `runs:` line of each run's first sector and length,
 * since the first sector and the total alone would name other bytes.
 */
static void print_extent(const char *name, const struct bootslot_file *f, uint32_t cluster_sectors,
                         uint32_t data_start)
{
    uint32_t first = data_start + (f->chain[0] - 2) * cluster_sectors;
    uint32_t i, start, runs = 1;

    for (i = 1; i < f->chain_len; i++) {
        if (f->chain[i] != f->chain[i - 1] + 1) {
            runs++;
        }
    }
    printf("bootctl: %s: first sector %u, %u sectors in %u clusters, "
           "%u bytes\n",
           name, first, f->chain_len * cluster_sectors, f->chain_len, f->size);
    if (runs == 1) {
        return;
    }
    printf("bootctl: %s: runs:", name);
    for (start = 0, i = 1; i <= f->chain_len; i++) {
        if (i == f->chain_len || f->chain[i] != f->chain[i - 1] + 1) {
            printf(" %u+%u", data_start + (f->chain[start] - 2) * cluster_sectors,
                   (i - start) * cluster_sectors);
            start = i;
        }
    }
    printf("\n");
}

/**
 * Copy the value of `key` in the environment block `env` to `out`, cut to
 * `size` bytes with its NUL. Returns 1, or 0, with `out` empty, when the
 * block has no such key.
 */
static int env_value(const uint8_t *env, const char *key, char *out, size_t size)
{
    size_t klen = strlen(key), i, n = 0;

    out[0] = '\0';
    for (i = 0; i + klen + 1 <= BOOTSLOT_ENV_BYTES; i++) {
        if ((i != 0 && env[i - 1] != '\n') || memcmp(env + i, key, klen) != 0 ||
            env[i + klen] != '=') {
            continue;
        }
        for (i += klen + 1; i < BOOTSLOT_ENV_BYTES && env[i] != '\n' && n + 1 < size; i++) {
            out[n++] = (char)env[i];
        }
        out[n] = '\0';
        return 1;
    }
    return 0;
}

/**
 * Print one environment value, or a stated absence.
 *
 * The block is 1024 bytes of `key=value` lines with no checksum, so a torn
 * write still parses. `trial_marker` says whether an empty value has the
 * consumed-trial meaning `bootslot_commit` looks for, which is true of
 * `next_entry` and of nothing else: an empty `saved_entry` says only that the
 * key is there with no value.
 */
static void print_env(const uint8_t *env, const char *key, int trial_marker)
{
    char pat[32];
    const char *p = (const char *)env;
    const char *end = p + BOOTSLOT_ENV_BYTES;
    size_t klen;

    pat[0] = '\n';
    strcpy(pat + 1, key);
    strcat(pat, "=");
    klen = strlen(pat);

    while (p < end) {
        if ((size_t)(end - p) >= klen && memcmp(p, pat, klen) == 0) {
            const char *v = p + klen;
            const char *e = v;

            while (e < end && *e != '\n' && *e != '\0') {
                e++;
            }
            if (e == v) {
                if (trial_marker) {
                    printf("bootctl: %s: empty (a trial was consumed)\n", key);
                } else {
                    printf("bootctl: %s: empty\n", key);
                }
            } else {
                printf("bootctl: %s: %.*s\n", key, (int)(e - v), v);
            }
            return;
        }
        p++;
    }
    printf("bootctl: %s: absent\n", key);
}

/**
 * Report the slot this boot came from, which is menu text, not a kernel flag.
 *
 * `recovery` is the third answer: that kernel comes off partition 2 and runs
 * neither slot, which is what makes installing into the candidate safe from
 * there. Committing is still the running candidate's alone.
 */
static void print_booted(void)
{
    if (cmdline_has("rach2.slot=candidate")) {
        printf("bootctl: booted: candidate\n");
    } else if (cmdline_has("rach2.slot=fallback")) {
        printf("bootctl: booted: fallback\n");
    } else if (cmdline_has("rach2.slot=recovery")) {
        printf("bootctl: booted: recovery, from the recovery partition and neither slot\n");
    } else if (cmdline_has("rach2.slot=trialroot")) {
        printf("bootctl: booted: trialroot, the candidate's kernel on a root image\n");
    } else {
        printf("bootctl: booted: not from a slot (no rach2.slot= on /proc/cmdline)\n");
    }
}

/* The lines that open and close the trial root's block in the menu slot. */
static const char TRIAL_BEGIN[] = "# bootctl rootimage: one boot of a root image\n";
static const char TRIAL_END[] = "# bootctl rootimage: end\n";

/* The menu slot's text, and its length without the `#` a write pads with. */
static uint8_t menu[MENU_MAX];
static uint32_t menu_len;

/* The same as the slot had it when `menu_read` read it, from which `menu` then
 * lacks what is taken out. */
static uint8_t slot_text[MENU_MAX];
static uint32_t slot_len;

/** Whether `line` is at `at` in `menu`. A carriage return before its newline
 *  is passed over, as GRUB passes over all of them, and the menu's end will do
 *  for the newline. */
static int menu_at(uint32_t at, const char *line)
{
    for (; *line != '\0'; at++) {
        if (at >= menu_len) {
            return *line == '\n';
        }
        if (*line == '\n' && menu[at] == '\r') {
            continue;
        }
        if (menu[at] != (uint8_t)*line++) {
            return 0;
        }
    }
    return 1;
}

/** The first line of `menu` from `from` on that begins with `line`, or is it
 *  when `line` has a newline, as an offset; `menu_len` when there is none. */
static uint32_t menu_line(uint32_t from, const char *line)
{
    uint32_t at;

    for (at = from; at < menu_len; at++) {
        if ((at == 0 || menu[at - 1] == '\n') && menu_at(at, line)) {
            return at;
        }
    }
    return menu_len;
}

/** The place in `menu` past the line of `at`, or `menu_len`. */
static uint32_t menu_next(uint32_t at)
{
    while (at < menu_len && menu[at++] != '\n') {
    }
    return at;
}

/**
 * Where the block that opens with a line beginning `begin` and closes with
 * the line `end`, which `menu_read` leaves no block without, is in `menu`:
 * `*from` its first byte and `*to` the byte past its end line. Returns 1, or 0
 * when the menu has no such block.
 */
static int menu_block(const char *begin, const char *end, uint32_t *from, uint32_t *to)
{
    *from = menu_line(0, begin);
    if (*from == menu_len) {
        return 0;
    }
    *to = menu_next(menu_line(*from, end));
    return 1;
}

/** Where the trial root's block is in `menu`, as `menu_block` says. */
static int trial_block(uint32_t *from, uint32_t *to)
{
    return menu_block(TRIAL_BEGIN, TRIAL_END, from, to);
}

/* The lines that open and close the block of recovery's check, the first
 * followed by the time it was armed, in seconds since the epoch, or by words
 * when the check waits for the next restart (`write_kept_menu`). */
static const char FSCK_BEGIN[] = "# bootctl fsck: armed at ";
static const char FSCK_END[] = "# bootctl fsck: end\n";

/** Where the block of recovery's check is in `menu`, as `menu_block` says. */
static int fsck_block(uint32_t *from, uint32_t *to)
{
    return menu_block(FSCK_BEGIN, FSCK_END, from, to);
}

/* How the menu slot's line begins that lists the volumes a run of recovery's
 * check ended on and left with faults, which no later run takes until a boot
 * finds their error bit clear. A menu staged with `config` loses it, which
 * costs one more run. */
static const char LEFT_BEGIN[] = "# bootctl fsck: left with faults: ";

/* How the comment begins that stands where a block was with a person's text
 * behind it; `#` fills the rest of its line. */
static const char TAKEN_BEGIN[] = "# bootctl: taken out ";

/* The places in `menu` that became such comments since it was read, which
 * `menu_store` writes one by one, in this order. */
#define TAKEN_MAX 16
static struct {
    uint32_t from, to;
} taken[TAKEN_MAX];
static int taken_count;

/* How often `menu_take` was called. */
static unsigned int takes;

/* Whether `menu_pack` moved text of a person's since the menu was read. */
static int packed;

/** Whether the line at `at` in `menu`, from `skip` bytes on, is one of `#`
 *  alone or has nothing in it. */
static int menu_empty(uint32_t at, size_t skip)
{
    for (at += (uint32_t)skip; at < menu_len && menu[at] != '\n'; at++) {
        if (menu[at] != '#' && menu[at] != '\r') {
            return 0;
        }
    }
    return 1;
}

/** Whether `menu` has nothing of a person's from `at` on: only whole blocks,
 *  the line of the volumes left with faults, and lines with nothing in them. */
static int menu_ours(uint32_t at)
{
    uint32_t end;

    for (; at < menu_len; at = menu_next(end)) {
        end = at;
        if (menu_at(at, TRIAL_BEGIN) || menu_at(at, FSCK_BEGIN)) {
            end = menu_line(at, menu_at(at, TRIAL_BEGIN) ? TRIAL_END : FSCK_END);
            if (end == menu_len) {
                return 0;
            }
        } else if (!menu_at(at, LEFT_BEGIN) && !menu_empty(at, 0) &&
                   !(menu_at(at, TAKEN_BEGIN) && menu_empty(at, strlen(TAKEN_BEGIN)))) {
            return 0;
        }
    }
    return 1;
}

/**
 * Take the bytes of `menu` from `from` to `to`, whose last ends a line or a
 * command, out. With a person's text behind them they become a comment of their
 * length, so that no write of the slot moves that text, which a loss of power
 * could then leave in neither place. What is only bootctl's own moves up. A
 * line that `from` is inside of ends there.
 */
static void menu_take(uint32_t from, uint32_t to)
{
    size_t mark = strlen(TAKEN_BEGIN);
    uint32_t line = from > 0 && menu[from - 1] != '\n';
    int i, n = 0;

    takes++;
    if (taken_count < TAKEN_MAX && !menu_ours(to)) {
        memset(menu + from, '#', to - from);
        /* Not as a sector's last byte: `slot_comment` wants a `#` there. */
        if (line && from % BOOTSLOT_SECTOR != BOOTSLOT_SECTOR - 1) {
            menu[from] = '\n';
        }
        if (to - from > mark + line && (!line || menu[from] == '\n')) {
            memcpy(menu + from + line, TAKEN_BEGIN, mark);
        }
        menu[to - 1] = '\n';
        taken[taken_count].from = from;
        taken[taken_count++].to = to;
        return;
    }
    if (line) {
        menu[from++] = '\n';
    }
    memmove(menu + from, menu + to, menu_len - to);
    menu_len -= to - from;
    for (i = 0; i < taken_count; i++) {
        if (taken[i].from < from) {
            taken[n++] = taken[i];
        }
    }
    taken_count = n;
}

/* What GRUB's lexer makes of the menu: a character or a `$` that no command
 * takes, the end of a line, `;`, `{` and `}`, and the words, of which a NAME
 * has letters, digits and `_` alone. Those from SCRIPT_IF on are more than an
 * argument where a command may begin. */
enum {
    SCRIPT_BAD,
    SCRIPT_LINE,
    SCRIPT_SEMI,
    SCRIPT_LEFT,
    SCRIPT_RIGHT,
    SCRIPT_NAME,
    SCRIPT_WORD,
    SCRIPT_IF,
    SCRIPT_THEN,
    SCRIPT_ELIF,
    SCRIPT_ELSE,
    SCRIPT_FI,
    SCRIPT_FOR,
    SCRIPT_IN,
    SCRIPT_WHILE,
    SCRIPT_DO,
    SCRIPT_DONE,
    SCRIPT_FUNCTION,
    SCRIPT_UNUSED /* a word that GRUB keeps for itself and has no command for */
};

/* The parts of a command that have commands in them: a block in braces, the
 * body of a function, what follows `if` or `elif`, `then` and `else`, and what
 * stands before a loop's `do` and behind it. */
enum { PART_BLOCK, PART_BODY, PART_IF, PART_THEN, PART_ELSE, PART_WHILE, PART_DO };

/* Where the next token of a script stands. */
enum {
    AT_FIRST,    /* where a command must begin, here or on a later line */
    AT_NEXT,     /* the same behind a command, where its part may end too */
    AT_ARGUMENT, /* behind a command's first word */
    AT_END,      /* behind the `}`, `fi` or `done` that ends a command */
    AT_FOR,      /* behind `for`, */
    AT_IN,       /* the name behind it, */
    AT_LIST,     /* and `in` */
    AT_DO,       /* behind the list, where `do` must come */
    AT_FUNCTION, /* behind `function`, */
    AT_BODY      /* and the name behind it, where `{` must come */
};

/* How deep `script_read` follows commands inside commands. */
#define SCRIPT_DEPTH 32

/** A place in a script: the parts that are open there, the innermost last in
 *  `part`, and where in it the next token stands, an AT_ value. */
struct script {
    int depth;
    int at;
    uint8_t part[SCRIPT_DEPTH];
};

/**
 * Copy `menu` from the line of `from` on to `text` as GRUB's reader of lines
 * hands it to the parser: without carriage returns, with a NUL as the end of
 * its line, whose rest is left out, and without the lines that begin with `#`,
 * which it leaves out inside a command and inside quotes too. At most `most`
 * bytes are copied, `*len` of them. Returns the place in `menu` of the next one
 * it would have copied, or `menu_len`.
 */
static uint32_t script_text(uint32_t from, uint8_t *text, uint32_t most, uint32_t *len)
{
    uint32_t at, n = 0;
    int begins = 1, skip = 0; /* the line begins here, or is left out from here on */

    for (at = from; at < menu_len; at++) {
        if (menu[at] == '\r') {
            continue;
        }
        if (begins) {
            skip = menu[at] == '#';
        }
        begins = menu[at] == '\n';
        if (skip) {
            continue;
        }
        if (n == most) {
            break;
        }
        skip = menu[at] == '\0';
        text[n++] = skip ? '\n' : menu[at];
    }
    *len = n;
    return at;
}

/** How many bytes of a variable's name are at `p`: a word of letters, digits
 *  and `_`, a number, or one of `?#*@`; 0 for none. */
static uint32_t script_name(const uint8_t *p)
{
    uint32_t n = 0;

    if (*p != '\0' && strchr("?#*@", *p) != NULL) {
        return 1;
    }
    if (isdigit(*p)) {
        while (isdigit(p[n])) {
            n++;
        }
        return n;
    }
    while (isalnum(p[n]) || p[n] == '_') {
        n++;
    }
    return n;
}

/** How many bytes the variable at `p`, a `$`, has; 0 when it is none, which
 *  GRUB takes for a faulty line. */
static uint32_t script_variable(const uint8_t *p)
{
    uint32_t n;

    if (p[1] != '{') {
        n = script_name(p + 1);
        return n > 0 ? n + 1 : 0;
    }
    n = script_name(p + 2);
    return n > 0 && p[n + 2] == '}' ? n + 3 : 0;
}

/**
 * The place past the quoted text in `text`, of `len` bytes, whose first quote
 * is at `at`, or past `len` when it has no other. `vars` says that a `$` in it
 * begins a variable, as it does between double quotes; `*bad` is set when one
 * does not.
 */
static uint32_t script_quote(const uint8_t *text, uint32_t len, uint32_t at, int vars, int *bad)
{
    uint8_t quote = text[at++];

    while (at < len && text[at] != quote) {
        if (quote == '"' && text[at] == '\\') {
            at++;
        } else if (vars && text[at] == '$' && script_variable(text + at) == 0) {
            *bad = 1;
        }
        at++;
    }
    return at + 1;
}

/** Which word the `len` bytes at `p` are, a SCRIPT_ value. */
static int script_kind(const uint8_t *p, uint32_t len)
{
    static const struct {
        const char *word;
        int kind;
    } words[] = {
        {"if", SCRIPT_IF},       {"then", SCRIPT_THEN},   {"elif", SCRIPT_ELIF},
        {"else", SCRIPT_ELSE},   {"fi", SCRIPT_FI},       {"for", SCRIPT_FOR},
        {"in", SCRIPT_IN},       {"while", SCRIPT_WHILE}, {"until", SCRIPT_WHILE},
        {"do", SCRIPT_DO},       {"done", SCRIPT_DONE},   {"function", SCRIPT_FUNCTION},
        {"case", SCRIPT_UNUSED}, {"esac", SCRIPT_UNUSED}, {"select", SCRIPT_UNUSED},
        {"[[", SCRIPT_BAD},      {"]]", SCRIPT_BAD},
    };
    uint32_t i;

    for (i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
        if (strlen(words[i].word) == len && memcmp(words[i].word, p, len) == 0) {
            return words[i].kind;
        }
    }
    return (isalpha(*p) || *p == '_') && script_name(p) == len ? SCRIPT_NAME : SCRIPT_WORD;
}

/**
 * Read the token at `*at` of `text`, which has `len` bytes, the last a newline,
 * and move `*at` past it. A word that the text ends in, inside its quotes or
 * behind a `\` that joins the next line to it, leaves `*at` past `len`.
 * Returns a SCRIPT_ value.
 */
static int script_token(const uint8_t *text, uint32_t len, uint32_t *at)
{
    uint32_t from = *at, to = from;
    int bad = 0;

    while (to < len && memchr(" \t\n;|&<>{}", text[to], 10) == NULL) {
        if (text[to] == '\'' || text[to] == '"') {
            to = script_quote(text, len, to, text[to] == '"', &bad);
        } else if (text[to] == '$' && text[to + 1] == '"') {
            to = script_quote(text, len, to + 1, 0, &bad);
        } else if (text[to] == '$') {
            uint32_t n = script_variable(text + to);

            if (n == 0) {
                *at = to;
                return SCRIPT_BAD;
            }
            to += n;
        } else {
            to += text[to] == '\\' ? 2 : 1;
        }
    }
    if (to > from) {
        *at = to < len ? to : len + 1;
        return bad ? SCRIPT_BAD : script_kind(text + from, to - from);
    }
    *at = from + 1;
    switch (text[from]) {
    case '\n':
        return SCRIPT_LINE;
    case ';':
        return SCRIPT_SEMI;
    case '{':
        return SCRIPT_LEFT;
    case '}':
        return SCRIPT_RIGHT;
    default:
        return SCRIPT_BAD; /* GRUB has the operators' tokens and no use for them */
    }
}

/** Open `part` in `s`, where the next token then stands at `at`. Returns 0, or
 *  -2 when it is too deep to follow. */
static int script_open(struct script *s, int part, int at)
{
    if (s->depth == SCRIPT_DEPTH) {
        return -2;
    }
    s->part[s->depth++] = (uint8_t)part;
    s->at = at;
    return 0;
}

/** End the innermost part of `s` with `token`, which begins the command's next
 *  part or ends the command. Returns 0, or -1 when it is not the token that
 *  part ends with. */
static int script_part(struct script *s, int token)
{
    static const struct {
        int part, token, next; /* the next part, or -1 for the command's end */
    } ends[] = {
        {PART_BLOCK, SCRIPT_RIGHT, -1},      {PART_BODY, SCRIPT_RIGHT, -1},
        {PART_IF, SCRIPT_THEN, PART_THEN},   {PART_THEN, SCRIPT_ELIF, PART_IF},
        {PART_THEN, SCRIPT_ELSE, PART_ELSE}, {PART_THEN, SCRIPT_FI, -1},
        {PART_ELSE, SCRIPT_FI, -1},          {PART_WHILE, SCRIPT_DO, PART_DO},
        {PART_DO, SCRIPT_DONE, -1},
    };
    uint32_t i;

    for (i = 0; s->depth > 0 && i < sizeof(ends) / sizeof(ends[0]); i++) {
        if (ends[i].part != s->part[s->depth - 1] || ends[i].token != token) {
            continue;
        }
        if (ends[i].next < 0) {
            s->depth--;
            s->at = AT_END;
        } else {
            s->part[s->depth - 1] = (uint8_t)ends[i].next;
            s->at = AT_FIRST;
        }
        return 0;
    }
    return -1;
}

/** Take `token`, which stands where a command may begin, into `s`. Returns as
 *  `script_step` does. */
static int script_command(struct script *s, int token)
{
    switch (token) {
    case SCRIPT_LINE:
        return 0;
    case SCRIPT_NAME:
    case SCRIPT_WORD:
        s->at = AT_ARGUMENT;
        return 0;
    case SCRIPT_IF:
        return script_open(s, PART_IF, AT_FIRST);
    case SCRIPT_WHILE:
        return script_open(s, PART_WHILE, AT_FIRST);
    case SCRIPT_FOR:
        return script_open(s, PART_WHILE, AT_FOR);
    case SCRIPT_FUNCTION:
        return s->depth > 0 ? -1 : script_open(s, PART_BODY, AT_FUNCTION);
    default:
        return s->at == AT_NEXT ? script_part(s, token) : -1;
    }
}

/** Take `token` into `s`, by the grammar of GRUB's parser. Returns 0, -1 when
 *  no command has it there, or -2 when the commands are too deep to follow. */
static int script_step(struct script *s, int token)
{
    int ends = token == SCRIPT_LINE || token == SCRIPT_SEMI;

    switch (s->at) {
    case AT_FOR:
        s->at = AT_IN;
        return token == SCRIPT_NAME ? 0 : -1;
    case AT_IN:
        s->at = AT_LIST;
        return token == SCRIPT_IN ? 0 : -1;
    case AT_LIST:
        s->at = ends ? AT_DO : AT_LIST;
        return ends || token >= SCRIPT_NAME ? 0 : -1;
    case AT_DO:
        return token == SCRIPT_LINE ? 0 : script_part(s, token);
    case AT_FUNCTION:
        s->at = AT_BODY;
        return token == SCRIPT_NAME ? 0 : -1;
    case AT_BODY:
        s->at = token == SCRIPT_LINE ? AT_BODY : AT_FIRST;
        return token == SCRIPT_LINE || token == SCRIPT_LEFT ? 0 : -1;
    case AT_ARGUMENT:
    case AT_END:
        if (ends) {
            s->at = AT_NEXT;
            return 0;
        }
        if (token == SCRIPT_RIGHT && s->depth > 0 && s->part[s->depth - 1] == PART_BLOCK) {
            return script_part(s, token);
        }
        if (s->at == AT_END) {
            return -1;
        }
        return token == SCRIPT_LEFT   ? script_open(s, PART_BLOCK, AT_FIRST)
               : token >= SCRIPT_NAME ? 0
                                      : -1;
    default:
        return script_command(s, token);
    }
}

/** The place of the newline that ends the line of `at` in `text`, whose last
 *  byte is one. */
static uint32_t script_line(const uint8_t *text, uint32_t at)
{
    while (text[at] != '\n') {
        at++;
    }
    return at;
}

/** The place in `menu` past the newline or the `;` that is byte `at` - 1 of
 *  `text`, which `script_text` made of `menu` from `from` on. */
static uint32_t script_past(uint32_t from, uint8_t *text, uint32_t at)
{
    uint32_t len, last = script_text(from, text, at - 1, &len);

    return text[at - 1] == ';' ? last + 1 : menu_next(last);
}

/** Whether `token` ends a command with parts while none is open in `s`. */
static int script_stray(const struct script *s, int token)
{
    return s->depth == 0 && (token == SCRIPT_RIGHT || token == SCRIPT_FI || token == SCRIPT_DONE);
}

/* How many `}`, `fi` and `done` the last `script_read` met that end nothing. */
static int script_strays;

/**
 * Read `menu` from the line of `from` on, where a command may begin, and return
 * how much of it GRUB is through with at its end: all of it, or as far as the
 * outermost command that is still open there, an `if`, a loop, an entry, a
 * function, quoted text or a line that a `\` joins to the next. GRUB reads on
 * for the end of such a command and takes what comes behind it for a part of
 * it. The text is read by the rules of GRUB's lexer and parser
 * (grub-core/script/yylex.l and parser.y), so that nothing GRUB has run is
 * taken for open: at a token that no command has there GRUB drops the command,
 * open parts and all, with the rest of the line, and begins anew at the next.
 * When that line is the last and has no newline, the power cut it off, and the
 * dropped command is taken for open too. A text too deep to follow is taken for
 * whole. With `one`, stop where GRUB is through with the first command, which
 * it runs or drops, and return the place past it, or `from` when it has no end
 * or is too deep to follow.
 */
static uint32_t script_read(uint32_t from, int one)
{
    static uint8_t text[MENU_MAX + 1];
    struct script s = {0, AT_FIRST, {0}};
    uint32_t at = 0, begin = 0, len;
    int cut;

    script_strays = 0;
    (void)script_text(from, text, menu_len, &len);
    cut = len > 0 && text[len - 1] != '\n';
    if (cut) {
        text[len++] = '\n';
    }
    while (at < len) {
        int token, rc;

        if (text[at] == ' ' || text[at] == '\t') {
            at++;
            continue;
        }
        if (text[at] == '#') {
            at = script_line(text, at);
            continue;
        }
        if (s.depth == 0 && (s.at == AT_FIRST || s.at == AT_NEXT)) {
            begin = at;
        }
        token = script_token(text, len, &at);
        rc = at > len ? 0 : script_step(&s, token);
        if (rc == -2) {
            return one ? from : menu_len;
        }
        if (rc != 0) {
            script_strays += script_stray(&s, token);
            at = token == SCRIPT_LINE ? at : script_line(text, at) + 1;
            s.depth = cut && at == len ? s.depth : 0;
            s.at = AT_FIRST;
        }
        if (one && at <= len && s.depth == 0 && (s.at == AT_FIRST || s.at == AT_NEXT)) {
            return script_past(from, text, at);
        }
    }
    if (one) {
        return from;
    }
    return s.depth > 0 || at > len ? script_text(from, text, begin, &len) : menu_len;
}

/** Whether the line at `at` in `menu` begins as a command of a block does, or
 *  is, at the menu's end, as much of that as a cut write left. */
static int menu_own(uint32_t at)
{
    static const char *const heads[] = {
        "menuentry \"Rach2 once from the root image ",
        "if [ \"${next_entry}\" = \"trialroot\" ]; then",
        "if [ \"${next_entry}\" = \"fsck\" ]; then",
        "if [ \"${" CHECK_KEY "}\" = \"armed-",
    };
    uint32_t i, n;

    for (i = 0; i < sizeof(heads) / sizeof(heads[0]); i++) {
        for (n = 0; heads[i][n] != '\0' && at + n < menu_len; n++) {
            if (menu[at + n] != (uint8_t)heads[i][n]) {
                break;
            }
        }
        if (heads[i][n] == '\0' || (n > 0 && at + n == menu_len)) {
            return 1;
        }
    }
    return 0;
}

/** The first line of `menu` from `from` on that begins with `trial` or with
 *  `check`, as an offset; `menu_len` when there is none. */
static uint32_t menu_mark(uint32_t from, const char *trial, const char *check)
{
    uint32_t a = menu_line(from, trial), b = menu_line(from, check);

    return a < b ? a : b;
}

/**
 * Take each block out of `menu` that has lost its last line: its first line and
 * its own commands behind that, each as far as GRUB reads it, since what stayed
 * of one would be run at every start. GRUB runs what else stands there, such as
 * an entry that a person has put behind the block, and it stays.
 */
static void menu_uncut(void)
{
    uint32_t at = 0, from, to, next;
    int trial;

    while ((from = menu_mark(at, TRIAL_BEGIN, FSCK_BEGIN)) < menu_len) {
        to = menu_next(from);
        trial = menu_at(from, TRIAL_BEGIN);
        at = menu_line(to, trial ? TRIAL_END : FSCK_END);
        if (at < menu_mark(to, TRIAL_BEGIN, FSCK_BEGIN)) {
            continue;
        }
        while (menu_own(to) && (next = script_read(to, 1)) > to) {
            to = next;
        }
        menu_take(from, to);
        at = from;
    }
}

/* What `menu_read` found in the slot that a person is to know: its kind, and
 * how its first line begins. */
enum {
    NOTE_JOINED, /* a line without an end that a block's first command joined */
    NOTE_PIECE,  /* the rest of a block without its first line */
    NOTE_ENTRY,  /* a whole entry before it, a person's perhaps, which stays */
    NOTE_LOOSE,  /* what is started at every start, a person's perhaps too */
    NOTE_OPEN    /* a command of a person's without an end, the menu's last */
};
#define NOTES_MAX 4
#define NOTE_TEXT 64
static struct {
    int kind;
    char text[NOTE_TEXT];
} notes[NOTES_MAX];
static int note_count;
static int mend_count; /* how many things were left out that GRUB runs so */
static int open_noted; /* whether one of the notes is a NOTE_OPEN */

/* Whether the slot is as only a loss of power leaves it, and how the line
 * begins that shows it. */
static int damaged;
static char damage[NOTE_TEXT];

/** Put the beginning of the line at `at` in `menu` in `text`. */
static void menu_quote(uint32_t at, char text[NOTE_TEXT])
{
    size_t n = 0;

    while (at < menu_len && isblank(menu[at])) {
        at++;
    }
    for (; at < menu_len && isprint(menu[at]) && n + 1 < NOTE_TEXT; at++) {
        text[n++] = (char)menu[at];
    }
    text[n] = '\0';
}

/** Note that a loss of power has damaged the slot at the line `at` of `menu`,
 *  unless it was noted already. */
static void menu_damage(uint32_t at)
{
    if (!damaged) {
        menu_quote(at, damage);
    }
    damaged = 1;
}

/** Note the line at `at` in `menu` as one of `kind`, a NOTE_ value. */
static void menu_note(int kind, uint32_t at)
{
    if (kind == NOTE_JOINED || kind == NOTE_PIECE || kind == NOTE_LOOSE) {
        menu_damage(at);
    }
    mend_count += kind == NOTE_JOINED || kind == NOTE_PIECE;
    open_noted |= kind == NOTE_OPEN;
    if (note_count < NOTES_MAX) {
        menu_quote(at, notes[note_count].text);
        notes[note_count++].kind = kind;
    }
}

/** Print what `menu_read` noted to `out`. `mended` says that the slot has been
 *  written without what is taken out, as the next command that writes does. */
static void print_notes(FILE *out, int mended)
{
    static const char *const says[] = {
        "the line \"%s\" has no end, and GRUB takes the start of the block behind it for a part of "
        "it and runs the rest at every start; ",
        "from the line \"%s\" on there is the rest of a block that a loss of power cut; ",
        "the entry \"%s\" before it may be of that block or a person's own; it stays",
        "\"%s\" is started at every start with no menu shown; it may be the rest of an entry "
        "that a loss of power cut, or a person's own, and stays until bootctl config puts a menu "
        "in",
        "\"%s\" has no end, and GRUB runs nothing from there on; it stays until a command puts a "
        "block in the menu",
    };
    int i;

    for (i = 0; i < note_count; i++) {
        fprintf(out, "bootctl: boot.cfg: ");
        fprintf(out, says[notes[i].kind], notes[i].text);
        fprintf(out, "%s\n",
                notes[i].kind > NOTE_PIECE ? ""
                : mended                   ? "it is taken out"
                                           : "the next command that writes takes it out");
    }
}

/* The lines of each block from the one before its last back to its first, as
 * every version of `bootctl` has written them. A `*` stands for any text. */
#define LINE_SEARCH "    search --no-floppy --fs-uuid --set=root *"
#define LINE_GFX    "    if [ \"$grub_platform\" = pc ]; then set gfxpayload=auto; fi"
#define LINE_ROOT   "    multiboot2 /boot/kernel rach2.rootimage=* rach2.slot=trialroot*"
static const char *const trial_lines[] = {
    "fi",
    "    boot",
    LINE_GFX,
    LINE_ROOT,
    LINE_SEARCH,
    "    save_env next_entry",
    "    set next_entry=",
    "if [ \"${next_entry}\" = \"trialroot\" ]; then",
    "}",
    "    boot",
    LINE_GFX,
    LINE_ROOT,
    LINE_SEARCH,
    "menuentry \"*Rach2 once from the root image *\" --id trialroot {",
    "# bootctl rootimage: one boot of a root image",
    NULL,
};
#define TRIAL_IF_LINES 8  /* how many of them are the block's `if`, */
#define TRIAL_COMMANDS 14 /* and how many that and its entry */
static const char *const fsck_lines[] = {
    "fi",
    "    boot",
    LINE_GFX,
    "    module2 /boot/recovery.krffs",
    "    multiboot2 /boot/recovery rach2.root=ram rach2.slot=recovery rach2.fsck=*",
    LINE_SEARCH,
    "    save_env *",
    "    set *=*",
    "if [ \"${*}\" = \"*\"* ]; then",
    "# bootctl fsck: armed at *",
    NULL,
};

/** Whether the `len` bytes at `p` are `form`, one of a block's lines. */
static int line_is(const uint8_t *p, uint32_t len, const char *form)
{
    uint32_t i;

    for (; *form != '\0' && *form != '*'; form++, p++, len--) {
        if (len == 0 || *p != (uint8_t)*form) {
            return 0;
        }
    }
    if (*form == '\0' || form[1] == '\0') {
        return *form != '\0' || len == 0;
    }
    for (i = 0; i <= len; i++) {
        if (line_is(p + i, len - i, form + 1)) {
            return 1;
        }
    }
    return 0;
}

/**
 * Whether the `len` bytes at `p` are the end of `form`, one of a block's lines.
 * They begin in its own words, or in the text that a `*` stands for when enough
 * of its own words come behind that to know them by, or always with `any`; but
 * not in the last text of a line, which may be anything.
 */
static int line_ends(const uint8_t *p, uint32_t len, const char *form, int any)
{
    for (; *form != '\0' && strcmp(form, "*") != 0; form++) {
        if ((any || *form != '*' || strlen(form) > 8) && line_is(p, len, form)) {
            return 1;
        }
    }
    return 0;
}

/** Where the line of `menu` begins that the byte before `at` is in. */
static uint32_t line_start(uint32_t at)
{
    for (at--; at > 0 && menu[at - 1] != '\n'; at--) {
    }
    return at;
}

/** Where the text of the line of `menu` ends that ends before `at`. */
static uint32_t line_stop(uint32_t line, uint32_t at)
{
    return at - 1 > line && menu[at - 2] == '\r' ? at - 2 : at - 1;
}

/** Whether `menu` has from `line` to `to` the start of one of `lines`, behind
 *  the line that comes before it in the block. */
static int line_begins(uint32_t line, uint32_t to, const char *const *lines)
{
    uint32_t before = line > 0 ? line_start(line) : 0, i;
    int n;

    for (n = 0; line > 0 && lines[n + 1] != NULL; n++) {
        for (i = 0; line + i < to && lines[n][i] != '*'; i++) {
            if (menu[line + i] != (uint8_t)lines[n][i]) {
                break;
            }
        }
        if ((line + i == to || lines[n][i] == '*') &&
            line_is(menu + before, line_stop(before, line) - before, lines[n + 1])) {
            return 1;
        }
    }
    return 0;
}

/**
 * Where in the line of `menu` from `line` to `end` the rest of `form` begins,
 * one of a block's lines that a cut write left the end of, at a sector's start.
 * What stands before it on the line goes with it when it is the `#` that filled
 * the slot or bootctl's own. Returns `end` when there is no such rest.
 */
static uint32_t line_rest(uint32_t line, uint32_t end, const char *form)
{
    static const char own[] = "# bootctl ";
    uint32_t pad = line, sector = end / BOOTSLOT_SECTOR * BOOTSLOT_SECTOR;
    int ours;

    if (sector < line) {
        return end;
    }
    while (pad < sector && menu[pad] == '#') {
        pad++;
    }
    ours = sector > line &&
           (pad == sector || line_begins(line, sector, trial_lines) ||
            line_begins(line, sector, fsck_lines) ||
            (sector - line >= sizeof(own) - 1 && memcmp(menu + line, own, sizeof(own) - 1) == 0));
    if (!line_ends(menu + sector, end - sector, form, ours)) {
        return end;
    }
    return ours ? line : sector;
}

/**
 * Take the rest of a block out of `menu` whose last line is at `end` and which
 * has lost its first: the line, those of `lines` that stand before it in their
 * order, and the end of one more. A `fi` or a `}` among them that ends a
 * command before them has cut that command short, which goes too. Only the
 * entry of a trial root whose first line alone is gone may be a person's, kept
 * for good: it stays and is noted. With `begun` a first line stands somewhere
 * before `end`, and only the end of a line that a write cut shows that it is
 * another block's. Returns whether it took anything.
 */
static int menu_piece(uint32_t end, const char *const *lines, int begun)
{
    uint32_t at = end, line, stop, condition = end, open, len = menu_len;
    int n, cut = 0;

    for (n = 0; at > 0 && lines[n] != NULL; n++, at = line) {
        condition = n == TRIAL_IF_LINES ? at : condition;
        line = line_start(at);
        stop = line_stop(line, at);
        if (!line_is(menu + line, stop - line, lines[n])) {
            open = line_rest(line, stop, lines[n]);
            cut = open < stop;
            at = cut ? open : at;
            break;
        }
    }
    if (begun && !cut) {
        return 0;
    }
    if (lines == trial_lines && n == TRIAL_COMMANDS && !cut) {
        line = at;
        at = condition;
    } else {
        line = menu_len;
        menu_len = at;
        open = script_read(0, 0);
        menu_len = len;
        at = open < at ? open : at;
    }
    if (n > 0 || cut) {
        menu_note(NOTE_PIECE, at);
    }
    if (line < at) {
        menu_note(NOTE_ENTRY, line);
    }
    menu_take(at, menu_next(end));
    return 1;
}

/** Take the rest of each block that has lost its first line out of `menu`
 *  (`menu_piece`). An older `bootctl` wrote a menu over the one before it, and
 *  a cut there left the end of the older one behind the start of the other. */
static void menu_unpiece(void)
{
    uint32_t at = 0, end;
    int trial;

    while ((end = menu_mark(at, TRIAL_END, FSCK_END)) < menu_len) {
        trial = menu_at(end, TRIAL_END);
        if (!menu_piece(end, trial ? trial_lines : fsck_lines,
                        menu_line(at, trial ? TRIAL_BEGIN : FSCK_BEGIN) < end)) {
            at = menu_next(end);
        }
    }
}

/**
 * Note the kernel that a `boot` in no command starts, when a `}`, `fi` or
 * `done` that ends nothing comes behind it: all of it may be the rest of an
 * entry whose start a loss of power took. GRUB starts that kernel at every
 * start, while a `boot` with no kernel before it is only an error to it.
 */
static void menu_loose(void)
{
    static const char *const loads[] = {"multiboot", "linux", "chainloader"};
    uint32_t at, next, p, load = menu_len, i;
    int boot = 0;

    (void)script_read(0, 0);
    if (script_strays == 0) {
        return;
    }
    for (at = 0; at < menu_len && (next = script_read(at, 1)) > at; at = next) {
        if (script_strays > 0 && boot) {
            menu_note(NOTE_LOOSE, load);
            return;
        }
        for (p = at; p < next && (menu[p] == '#' || isspace(menu[p]));) {
            p = menu[p] == '#' ? menu_next(p) : p + 1;
        }
        for (i = 0; i < sizeof(loads) / sizeof(loads[0]); i++) {
            if (next - p > strlen(loads[i]) && memcmp(menu + p, loads[i], strlen(loads[i])) == 0) {
                load = p;
            }
        }
        boot |= load < menu_len && next - p > 4 && memcmp(menu + p, "boot", 4) == 0 &&
                (isspace(menu[p + 4]) || menu[p + 4] == ';');
    }
}

/**
 * Take out of `menu` each command without an end that has a whole block behind
 * it, such as a line whose `\` joins the block to it, when GRUB is through
 * with the command inside that block: it drops the command there and runs what
 * is left of the block at every start. An older `bootctl` put a block behind
 * such a line.
 */
static void menu_unjoin(void)
{
    uint32_t at = 0, end, open, len;

    while ((at = menu_mark(at, TRIAL_BEGIN, FSCK_BEGIN)) < menu_len) {
        end = menu_next(menu_line(at, menu_at(at, TRIAL_BEGIN) ? TRIAL_END : FSCK_END));
        len = menu_len;
        menu_len = at;
        open = script_read(0, 0);
        menu_len = len;
        if (open < at && script_read(open, 1) < end) {
            menu_note(NOTE_JOINED, open);
            menu_take(open, at);
            at = open;
        } else {
            at = end;
        }
    }
}

/** Whether the `len` bytes at `p` are one of a block's lines, or the beginning
 *  of one, which a cut write leaves. What a `*` stands for may be cut too when
 *  the words before it are enough to know the line by. */
static int line_own(const uint8_t *p, uint32_t len)
{
    static const char *const *const blocks[] = {trial_lines, fsck_lines};
    const char *const *form;
    uint32_t i, k;

    for (k = 0; k < sizeof(blocks) / sizeof(blocks[0]); k++) {
        for (form = blocks[k]; *form != NULL; form++) {
            for (i = 0; i < len && p[i] == (uint8_t)(*form)[i]; i++) {
            }
            if (i == len || (i > 11 && (*form)[i] == '*') || line_is(p, len, *form)) {
                return 1;
            }
        }
    }
    return line_is(p, len, "# bootctl *");
}

/** Whether `menu` has nothing from `at` on but lines of a block. */
static int menu_block_only(uint32_t at)
{
    uint32_t next, stop;

    for (; at < menu_len; at = next) {
        next = menu_next(at);
        stop = menu[next - 1] == '\n' ? line_stop(at, next) : next;
        if (!menu_own(at) && !line_own(menu + at, stop - at)) {
            return 0;
        }
    }
    return 1;
}

/**
 * Judge the text of a menu slot that has been read into `menu`, and set
 * `menu_len` to its length. What a loss of power cut short is left out. A
 * command that has no end, the user's or a block's, goes with all that was
 * written behind it since (`script_read`): GRUB takes that for a part of the
 * open command and runs none of it, as it would run no block put there now;
 * one of the user's is noted. A block that has lost its last line, there or
 * before, goes alone (`menu_uncut`), and so does one that has lost its first
 * (`menu_unpiece`), and a line joined to a block (`menu_unjoin`); GRUB would
 * run a part of the block at every start, and both are noted.
 *
 * Every write of a menu fills the slot with `#` from the text's last newline
 * on, or from a sector's start when the power cut it. So a text that ends with
 * a sector, in a line or in a command, was cut, unless it fills the slot.
 */
static void menu_judge(void)
{
    unsigned int before;
    uint32_t len, open;
    int ends;

    taken_count = 0;
    note_count = 0;
    mend_count = 0;
    open_noted = 0;
    packed = 0;
    damaged = 0;
    menu_len = bs.menu.size;
    while (menu_len > 0 && menu[menu_len - 1] == '#') {
        menu_len--;
    }
    ends = menu_len > 0 && menu_len < bs.menu.size && menu_len % BOOTSLOT_SECTOR == 0;
    if (ends && (menu[menu_len - 1] != '\n' || script_read(0, 0) < menu_len)) {
        menu_damage(line_start(menu_len));
    }
    do {
        len = menu_len;
        before = takes;
        menu_unpiece();
        open = script_read(0, 0);
        if (open < menu_len && !menu_block_only(open)) {
            menu_note(NOTE_OPEN, open);
        }
        menu_len = open;
        menu_uncut();
    } while (menu_len < len || takes != before);
    menu_unjoin();
    menu_loose();
}

/** Read the menu slot of the open volume into `menu` and judge it. Returns 0,
 *  or -1 with the reason in `errbuf`: the disk has no slot, or it does not
 *  read. */
static int menu_read(void)
{
    if (!bs.have_menu) {
        snprintf(errbuf, sizeof(errbuf),
                 "this disk has no menu slot; it was built before one existed");
        return -1;
    }
    if (bs.menu.size > sizeof(menu)) {
        snprintf(errbuf, sizeof(errbuf), "the menu slot is larger than this tool reads");
        return -1;
    }
    if (bootslot_read_menu(&bs, menu, errbuf, sizeof(errbuf)) != 0) {
        return -1;
    }
    for (slot_len = bs.menu.size; slot_len > 0 && menu[slot_len - 1] == '#'; slot_len--) {
    }
    memcpy(slot_text, menu, slot_len);
    menu_judge();
    return 0;
}

/** Read the menu's kept copy into `menu`, in place of the slot's text, and
 *  judge it. Returns whether there is one, whole and with nothing to note; if
 *  not, `menu` has no menu until it is read again. */
static int kept_menu(void)
{
    if (bootslot_read_spare(&bs, menu, errbuf, sizeof(errbuf)) != 1) {
        return 0;
    }
    menu_judge();
    return !damaged && note_count == 0;
}

/** Whether `menu` has a line of the `len` bytes at `p`, or with `cut` one that
 *  begins with them. */
static int menu_has(const uint8_t *p, uint32_t len, int cut)
{
    uint32_t at, end;

    for (at = 0; at < menu_len; at = menu_next(at)) {
        end = at + len;
        if (end <= menu_len && memcmp(menu + at, p, len) == 0 &&
            (cut || end == menu_len || menu[end] == '\r' || menu[end] == '\n')) {
            return 1;
        }
    }
    return 0;
}

/** The place in `slot_text` past the line of `at`; `*stop` is where the line's
 *  text ends. */
static uint32_t slot_next(uint32_t at, uint32_t *stop)
{
    uint32_t next = at;

    while (next < slot_len && slot_text[next++] != '\n') {
    }
    *stop = next - (slot_text[next - 1] == '\n');
    *stop -= *stop > at && slot_text[*stop - 1] == '\r';
    return next;
}

/** Whether the lines of `slot_text` from `at` on are a block's as far as one of
 *  the comments that bootctl puts around its blocks. */
static int slot_own(uint32_t at)
{
    uint32_t next, stop;

    for (; at < slot_len; at = next) {
        next = slot_next(at, &stop);
        if (line_is(slot_text + at, stop - at, "# bootctl *")) {
            return 1;
        }
        if (!line_own(slot_text + at, stop - at)) {
            break;
        }
    }
    return 0;
}

/** Say each line that the slot had when it was read and `menu`, which has been
 *  written over it, has not, but for the lines of bootctl's blocks and lines of
 *  `#` alone. `why` says where it is missing. */
static void say_lost(const char *why)
{
    uint32_t at, next, stop, p;
    int own = 0;

    for (at = 0; at < slot_len; at = next) {
        next = slot_next(at, &stop);
        own = slot_own(at) || (own && line_own(slot_text + at, stop - at));
        for (p = at; p < stop && (slot_text[p] == '#' || isblank(slot_text[p])); p++) {
        }
        if (!own && p < stop &&
            !menu_has(slot_text + at, stop - at, stop == slot_len && slot_text[stop - 1] != '\n')) {
            say("boot.cfg: %s: %.*s", why, (int)(stop - at), (const char *)slot_text + at);
        }
        own &= !line_is(slot_text + at, stop - at, "# bootctl *: end");
    }
}

/** Take every block out of `menu` that opens with a line beginning `begin` and
 *  closes with the line `end`, since GRUB would run an older one of two first.
 *  Returns whether there was a block. */
static int menu_drop(const char *begin, const char *end)
{
    uint32_t from, to;
    int had = 0;

    while (menu_block(begin, end, &from, &to)) {
        menu_take(from, to);
        had = 1;
    }
    return had;
}

/** `menu_read`, having said why when it fails. */
static int menu_load(void)
{
    if (menu_read() != 0) {
        fprintf(stderr, "bootctl: %s\n", errbuf);
        return -1;
    }
    return 0;
}

/**
 * Find what to write at `at` in `menu`, a sector's start, so that GRUB is
 * through there with what begins at `from`, a line's start: a token that no
 * command takes, behind the quote that is open, for which GRUB drops the
 * command, open parts and all. Behind a `#` on the same line it is a part of
 * the comment. Puts it in `stop` and returns its length, or 0 when a quoted
 * text goes on behind a comment line that `at` is in, which no such text ends.
 */
static uint32_t script_stop(uint32_t from, uint32_t at, uint8_t stop[4])
{
    static const char *const stops[] = {"x&\n", "x\"&\n", "x'&\n", "\nx&\n"};
    uint32_t i, n = 0, size, len = menu_len;
    uint8_t was[4];

    memcpy(was, menu + at, sizeof(was));
    for (i = 0; n == 0 && i < sizeof(stops) / sizeof(stops[0]); i++) {
        size = (uint32_t)strlen(stops[i]);
        memcpy(menu + at, stops[i], size);
        menu_len = at + size;
        if (script_read(from, 0) == menu_len) {
            memcpy(stop, stops[i], size);
            n = size;
        }
    }
    memcpy(menu + at, was, sizeof(was));
    menu_len = len;
    return n;
}

/** Make sector `n` of the menu slot, and of `menu`, which has the slot's bytes,
 *  those at `want`, and read it back. Returns 0, or -1 having said why not. */
static int slot_put(uint32_t n, const uint8_t *want)
{
    static uint8_t back[BOOTSLOT_SECTOR];
    uint32_t each = bs.cluster_sectors;
    uint32_t lba = bs.data_start + (bs.menu.chain[n / each] - 2) * each + n % each;

    if (memcmp(menu + n * BOOTSLOT_SECTOR, want, BOOTSLOT_SECTOR) == 0) {
        return 0;
    }
    if (dev_write(NULL, lba, 1, want) != 0 || dev_read(NULL, lba, 1, back) != 0 ||
        memcmp(back, want, BOOTSLOT_SECTOR) != 0) {
        fprintf(stderr, "bootctl: the menu slot did not read back what was written\n");
        return -1;
    }
    memcpy(menu + n * BOOTSLOT_SECTOR, want, BOOTSLOT_SECTOR);
    return 0;
}

/**
 * Write the comment that `want` has from `from` to `to` over the commands that
 * the menu slot has there, with what is behind them whole for GRUB after each
 * write. `menu` has the slot's bytes. The commands go from their last sector
 * back, since GRUB would run the end of an `if` that has lost its beginning at
 * every start, and each sector gets a `script_stop` for what the sectors before
 * it leave open, which would else take in what is behind. A piece too short
 * for one is ended by the `#` of the sector before it. Nothing is written when
 * a sector has no such stop, and the write of the whole menu that follows then
 * does all of it. Returns 0, or -1 having said why not.
 */
static int slot_comment(uint32_t from, uint32_t to, const uint8_t *want)
{
    static uint8_t sector[BOOTSLOT_SECTOR];
    uint32_t first = from / BOOTSLOT_SECTOR, last = (to - 1) / BOOTSLOT_SECTOR, n, at, size, len;
    uint32_t line = from > 0 && menu[from - 1] != '\n' ? line_start(from) : from;
    uint8_t stop[4];

    for (n = last; n > first; n--) {
        if (script_stop(line, n * BOOTSLOT_SECTOR, stop) == 0) {
            return 0;
        }
    }
    for (n = last; n > first; n--) {
        at = n * BOOTSLOT_SECTOR;
        size = to - at < BOOTSLOT_SECTOR ? to - at : BOOTSLOT_SECTOR;
        len = script_stop(line, at, stop);
        if (len > size) {
            continue;
        }
        memcpy(sector, menu + at, sizeof(sector));
        memset(sector, '#', size);
        memcpy(sector, stop, len);
        if (at + size == to) {
            sector[size - 1] = '\n';
        }
        if (slot_put(n, sector) != 0) {
            return -1;
        }
    }
    for (n = first; n <= last; n++) {
        at = n * BOOTSLOT_SECTOR;
        len = n == first ? from - at : 0;
        size = to - at < BOOTSLOT_SECTOR ? to - at : BOOTSLOT_SECTOR;
        memcpy(sector, menu + at, sizeof(sector));
        memcpy(sector + len, want + at + len, size - len);
        if (slot_put(n, sector) != 0) {
            return -1;
        }
    }
    return 0;
}

/** Make the kept copy of the menu when the disk has none and has room for it.
 *  Returns 0, also when it has no room, or -1 having said why not. */
static int spare_ready(void)
{
    if (bootslot_make_spare(&bs, errbuf, sizeof(errbuf)) != 0) {
        fprintf(stderr, "bootctl: %s\n", errbuf);
        return -1;
    }
    return 0;
}

/**
 * Write `menu` to the menu slot, by way of its kept copy, which leaves the old
 * menu or the new one at a loss of power. On a disk with no room for that copy
 * the slot is written in place: first the comments in place of what was taken
 * out in front of a person's text (`slot_comment`), one after another, and then
 * the rest, which begins behind that text. A loss of power there leaves all of
 * that text, but for one that `menu_pack` moved. What goes with a command that
 * had no end is said. Returns 0, or -1 having said why not.
 */
static int menu_store(void)
{
    static uint8_t want[MENU_MAX];
    uint32_t len = menu_len;
    int i, rc = 0;

    if (spare_ready() != 0) {
        return -1;
    }
    if (bs.have_spare == 1) {
        taken_count = 0;
    } else if (packed) {
        say("boot.cfg: the menu is full and the disk has no room for a copy of it; a loss of "
            "power while it is written can lose its last entries");
    }
    memcpy(want, menu, len);
    if (taken_count > 0 && bootslot_read_menu(&bs, menu, errbuf, sizeof(errbuf)) != 0) {
        fprintf(stderr, "bootctl: %s\n", errbuf);
        rc = -1;
    }
    for (i = 0; rc == 0 && i < taken_count; i++) {
        if (taken[i].to <= len) {
            menu_len = bs.menu.size;
            rc = slot_comment(taken[i].from, taken[i].to, want);
        }
    }
    taken_count = 0;
    memcpy(menu, want, len);
    menu_len = len;
    if (rc == 0 && bootslot_write_menu(&bs, menu, menu_len, errbuf, sizeof(errbuf)) != 0) {
        fprintf(stderr, "bootctl: %s\n", errbuf);
        rc = -1;
    }
    if (rc == 0 && open_noted) {
        say_lost("taken out");
    }
    return rc;
}

/**
 * Put the menu slot, which `menu_read` has just read, right when a loss of
 * power has damaged it, saying so. The kept copy takes its place when it is
 * whole, and each line of the slot that the copy has not is said. Without such
 * a copy the slot is written without what makes GRUB run a part of a block at
 * every start, since such a machine comes to its system no more. A slot with no
 * such thing is not written. Returns 0, or -1 when the slot does not take the
 * write, which is said.
 */
static int slot_mend(void)
{
    char at[NOTE_TEXT];
    int rc;

    if (damaged) {
        strcpy(at, damage);
        if (kept_menu()) {
            if (bootslot_write_menu(&bs, menu, menu_len, errbuf, sizeof(errbuf)) != 0) {
                fprintf(stderr, "bootctl: %s\n", errbuf);
                return -1;
            }
            say("boot.cfg: a loss of power has damaged it at \"%s\"; it is put back from its "
                "kept copy, boot.bak",
                at);
            say_lost("not in the kept copy");
            return 0;
        }
        if (menu_load() != 0) {
            return -1;
        }
    }
    rc = mend_count > 0 ? menu_store() : 0;
    if (note_count > 0) {
        print_notes(stderr, rc == 0);
    }
    return rc;
}

/**
 * `open_volume`, and then `slot_mend`. A slot that does not read or does not
 * take the write fails nothing here, since the command may be about something
 * else.
 */
static int open_slot(void)
{
    if (open_volume() != 0) {
        return -1;
    }
    if (bs.have_menu && menu_read() == 0) {
        (void)slot_mend();
    }
    return 0;
}

/** Mend the menu slot and change nothing else, for recovery's init. Returns 0,
 *  for a slot that is whole and a disk without one too, or 1 having said why it
 *  could not. */
static int cmd_mend(void)
{
    if (open_volume() != 0) {
        return 1;
    }
    return !bs.have_menu || (menu_load() == 0 && slot_mend() == 0) ? 0 : 1;
}

/** Take the comments that stand where blocks were out of `menu`, for the room
 *  they have. The text behind them moves up, and a loss of power while it is
 *  written in place can leave the slot without it. */
static void menu_pack(void)
{
    uint32_t at = 0, next;

    while ((at = menu_line(at, TAKEN_BEGIN)) < menu_len) {
        next = menu_next(at);
        if (menu_empty(at, strlen(TAKEN_BEGIN))) {
            packed |= !menu_ours(next);
            memmove(menu + at, menu + next, menu_len - next);
            menu_len -= next - at;
        } else {
            at = next;
        }
    }
    taken_count = 0;
}

/**
 * Put the `len` bytes of `text` at the end of `menu`, on lines of their own.
 * When the slot has no room for them, the comments that stand where blocks were
 * make room first. Returns 0, or -1 having said that the menu with `what` does
 * not fit.
 */
static int menu_add(const char *text, size_t len, const char *what)
{
    uint32_t line = menu_len > 0 && menu[menu_len - 1] != '\n';

    if (menu_len + line + len > bs.menu.size) {
        menu_pack();
        line = menu_len > 0 && menu[menu_len - 1] != '\n';
    }
    if (menu_len + line + len > bs.menu.size) {
        fprintf(stderr, "bootctl: the menu with %s does not fit the %u-byte slot\n", what,
                (unsigned)bs.menu.size);
        return -1;
    }
    if (line) {
        menu[menu_len++] = '\n';
    }
    memcpy(menu + menu_len, text, len);
    menu_len += (uint32_t)len;
    return 0;
}

/** Whether `s` begins with a volume's UUID as `blkid` prints it, in
 *  lower case. */
static int uuid_at(const char *s)
{
    int i;

    for (i = 0; i < UUID_LEN; i++) {
        if ((i == 8 || i == 13 || i == 18 || i == 23)
                ? s[i] != '-'
                : !((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) {
            return 0;
        }
    }
    return 1;
}

/** The UUID after the one at `p` in a list separated by commas, or its end. */
static const char *list_next(const char *p)
{
    return p[UUID_LEN] == ',' ? p + UUID_LEN + 1 : p + UUID_LEN;
}

/** Where `uuid` is in `list`, UUIDs separated by commas; NULL when it is
 *  not there. */
static char *list_find(char *list, const char *uuid)
{
    char *p;

    for (p = list; strlen(p) >= UUID_LEN; p += UUID_LEN + 1) {
        if (strncmp(p, uuid, UUID_LEN) == 0) {
            return p;
        }
        if (p[UUID_LEN] == '\0') {
            break;
        }
    }
    return NULL;
}

/** Add the UUID at `uuid` to `list`, of `size` bytes, unless it is there.
 *  Returns 0, or -1 when the list is full and lacks it. */
static int list_add(char *list, size_t size, const char *uuid)
{
    size_t n = strlen(list);

    if (list_find(list, uuid) != NULL) {
        return 0;
    }
    if (n + 1 + UUID_LEN >= size) {
        return -1;
    }
    sprintf(list + n, "%s%.*s", n > 0 ? "," : "", UUID_LEN, uuid);
    return 0;
}

/** Take `uuid` out of `list`, if it is there. */
static void list_drop(char *list, const char *uuid)
{
    char *p = list_find(list, uuid);

    if (p == NULL) {
        return;
    }
    if (p[UUID_LEN] == ',') {
        memmove(p, p + UUID_LEN + 1, strlen(p + UUID_LEN + 1) + 1);
    } else {
        *(p > list ? p - 1 : p) = '\0';
    }
}

/** Put the volumes of the line LEFT_BEGIN of `menu` in `list`, as far as they
 *  are UUIDs, since a cut write can leave a part of the line. */
static void left_load(char list[LEFT_MAX])
{
    const char *p = (const char *)menu + menu_line(0, LEFT_BEGIN), *end;

    list[0] = '\0';
    end = (const char *)menu + menu_len;
    for (p += p < end ? strlen(LEFT_BEGIN) : 0; end - p >= UUID_LEN && uuid_at(p);
         p += UUID_LEN + 1) {
        if (list_add(list, LEFT_MAX, p) != 0 || end - p == UUID_LEN || p[UUID_LEN] != ',') {
            return;
        }
    }
}

/**
 * Put `list` in the line LEFT_BEGIN of `menu`, which `menu_store` or
 * `write_fsck_menu` then writes, in place of the line there was; an empty
 * list leaves none. Returns 0, or -1 having said why: it does not fit the
 * slot.
 */
static int left_put(const char *list)
{
    static char line[sizeof(LEFT_BEGIN) + LEFT_MAX + 1];
    uint32_t from = menu_line(0, LEFT_BEGIN);

    if (from < menu_len) {
        menu_take(from, menu_next(from));
    }
    if (list[0] == '\0') {
        return 0;
    }
    return menu_add(line, (size_t)sprintf(line, "%s%s\n", LEFT_BEGIN, list),
                    "the volumes recovery's check left");
}

/** Print the volumes that recovery's check left with faults, if any. */
static void print_left(void)
{
    static char list[LEFT_MAX];

    left_load(list);
    if (list[0] != '\0') {
        printf("bootctl: recovery's check left faults on: %s\n", list);
    }
}

/**
 * Find the first boot word that begins with `key` in `menu` between `from` and
 * `to`, as an offset in `*at`, with its length, which a line's end of either
 * kind bounds as a blank does. Returns 1, or 0 when there is none.
 */
static int menu_boot_word(const char *key, uint32_t from, uint32_t to, uint32_t *at, int *len)
{
    uint32_t n = (uint32_t)strlen(key), end;

    for (; from + n <= to; from++) {
        if (memcmp(menu + from, key, n) == 0) {
            for (end = from + n; end < to && !isspace(menu[end]); end++) {
            }
            *at = from;
            *len = (int)(end - from);
            return 1;
        }
    }
    return 0;
}

/** Print what `rach2.rootimage=` the trial block in `menu` names, as
 *  `bootctl: trial root: SPEC:/PATH`; nothing when it has no block. */
static void print_trial_root(void)
{
    static const char key[] = "rach2.rootimage=";
    uint32_t from, to, at;
    int len;

    if (trial_block(&from, &to) && menu_boot_word(key, from, to, &at, &len)) {
        printf("bootctl: trial root: %.*s\n", len - (int)strlen(key),
               (const char *)menu + at + strlen(key));
    }
}

/**
 * The time the block of recovery's check in `menu` was armed at, in
 * `*armed`. Returns 1, or 0 when the menu has no block or its first line
 * has no time.
 */
static int fsck_armed_at(unsigned long *armed)
{
    uint32_t from, to, at;
    unsigned long t = 0;

    if (!fsck_block(&from, &to)) {
        return 0;
    }
    at = from + (uint32_t)strlen(FSCK_BEGIN);
    if (at >= menu_len || menu[at] < '0' || menu[at] > '9') {
        return 0;
    }
    for (; at < menu_len && menu[at] >= '0' && menu[at] <= '9'; at++) {
        t = t * 10 + (unsigned long)(menu[at] - '0');
    }
    *armed = t;
    return 1;
}

/** Print the volumes the block of recovery's check in `menu` names and the
 *  time it was armed, as `bootctl: recovery's check: rach2.fsck=LIST, armed
 *  at T`; nothing when it has no block. */
static void print_fsck_check(void)
{
    uint32_t from, to, at;
    unsigned long armed;
    int len;

    if (fsck_block(&from, &to) && fsck_armed_at(&armed) &&
        menu_boot_word("rach2.fsck=", from, to, &at, &len)) {
        printf("bootctl: recovery's check: %.*s, armed at %lu\n", len, (const char *)menu + at,
               armed);
    }
}

/**
 * Print the kernel slots' size on this version's disks, a line rach2-install
 * reads, and, when this disk's slots are smaller, that they refuse a kernel
 * and the command that moves them.
 */
static void print_slot_size(void)
{
    printf("bootctl: slot size: %u bytes\n", (unsigned)BOOTSLOT_SLOT_BYTES);
    if (bootslot_layout_current(&bs, errbuf, sizeof(errbuf)) != 0) {
        printf("bootctl: slot size: %s\n", errbuf);
    }
}

/**
 * Say why the open volume's slots refuse a kernel, when they are smaller than
 * this version's; 0 when they are not, or 1 having said why.
 */
static int layout_refused(void)
{
    if (bootslot_layout_current(&bs, errbuf, sizeof(errbuf)) == 0) {
        return 0;
    }
    fprintf(stderr, "bootctl: %s\n", errbuf);
    fprintf(stderr,
            "bootctl: the candidate slot is %u bytes and the fallback %u; this version's "
            "are %u\n",
            (unsigned)bs.kernel.size, (unsigned)bs.fallback.size, (unsigned)BOOTSLOT_SLOT_BYTES);
    return 1;
}

/* What one reading of the partition found, beside `bs`, `menu` and
 * `menu_len`. */
struct reading {
    int slot_read; /* whether the volume and its environment block read */
    int menu_read; /* whether the menu slot did, 0 also for a disk without one */
    int kept;      /* whether it is damaged and has a kept copy to be put back */
    uint8_t env[BOOTSLOT_ENV_BYTES];
};

/** Read all that `status` prints into `bs`, `menu`, `menu_len` and `*now`.
 *  What does not read is marked there, with the reason in `errbuf`. */
static void partition_read(struct reading *now)
{
    memset(now, 0, sizeof(*now));
    now->slot_read =
        slot_read() == 0 && bootslot_read_env(&bs, now->env, errbuf, sizeof(errbuf)) == 0;
    now->menu_read = now->slot_read && bs.have_menu && menu_read() == 0;
    if (now->menu_read && damaged) {
        now->kept = kept_menu();
        now->menu_read = menu_read() == 0;
    }
}

/**
 * Read all that `status` prints as one state of the partition. A command
 * that writes meanwhile may have changed the menu slot and not yet the
 * environment block, so the partition is read twice, and the readings count
 * when they agree and no command had it locked for writing between them. Only
 * a command that ended during the first and another that undid it during the
 * second could make two such readings agree on half a change. Returns 0, or
 * -1 having said why, as when BUSY_SECONDS brought no such pair.
 */
static int status_read(struct reading *now)
{
    static struct reading was;
    static struct bootslot bs_was;
    static uint8_t menu_was[MENU_MAX];
    struct timespec begun;
    struct flock lock;
    uint32_t len_was;

    clock_gettime(CLOCK_MONOTONIC, &begun);
    do {
        partition_read(&was);
        memcpy(&bs_was, &bs, sizeof(bs));
        len_was = was.menu_read ? menu_len : 0;
        memcpy(menu_was, menu, len_was);
        whole_lock(&lock, F_RDLCK);
        if (fcntl(devfd, F_GETLK, &lock) != 0) {
            fprintf(stderr, "bootctl: cannot tell whether another command writes %s: %s\n",
                    boot_partition, strerror(errno));
            return -1;
        }
        partition_read(now);
        if (lock.l_type == F_UNLCK && memcmp(now, &was, sizeof(was)) == 0 &&
            (!now->slot_read || memcmp(&bs, &bs_was, sizeof(bs)) == 0) &&
            (!now->menu_read || (menu_len == len_was && memcmp(menu, menu_was, len_was) == 0))) {
            if (!now->slot_read) {
                slot_unread();
                return -1;
            }
            return 0;
        }
    } while (busy_step(&begun));
    fprintf(stderr, "bootctl: another command is changing %s, so its state cannot be told\n",
            boot_partition);
    return -1;
}

/** Print the files' extents, the environment's keys, those of a root image
 *  only when there is one, the booted slot and the slot size; 0, or 1 having
 *  said why not. The partition is opened for reading alone, so that a status
 *  never holds up a command that writes it, such as the `booted` of a system
 *  that comes up. */
static int cmd_status(void)
{
    static struct reading now;
    char value[BOOTSLOT_ENV_BYTES];

    if (open_partition(O_RDONLY) != 0 || status_read(&now) != 0) {
        return 1;
    }
    print_extent("candidate", &bs.kernel, bs.cluster_sectors, bs.data_start);
    print_extent("fallback", &bs.fallback, bs.cluster_sectors, bs.data_start);
    print_extent("grubenv", &bs.grubenv, bs.cluster_sectors, bs.data_start);
    if (bs.have_menu) {
        print_extent("boot.cfg", &bs.menu, bs.cluster_sectors, bs.data_start);
    } else {
        printf("bootctl: boot.cfg: absent (a disk built before the menu slot existed)\n");
    }
    if (bs.have_spare == 1) {
        print_extent("boot.bak", &bs.spare, bs.cluster_sectors, bs.data_start);
    }

    print_env(now.env, "saved_entry", 0);
    print_env(now.env, "next_entry", 1);
    if (env_value(now.env, IMAGE_KEY, value, sizeof(value)) && value[0] != '\0') {
        printf("bootctl: root image: %s\n", value);
        print_env(now.env, GENERATION_KEY, 1);
        print_env(now.env, RECORD_KEY, 0);
        print_env(now.env, "recordfail", 0);
        print_env(now.env, RETURNS_KEY, 0);
        print_env(now.env, REPAIRS_KEY, 0);
    }
    if (env_value(now.env, CHECK_KEY, value, sizeof(value))) {
        print_env(now.env, CHECK_KEY, 0);
    }
    if (now.menu_read) {
        print_trial_root();
        print_fsck_check();
        print_left();
        if (now.kept) {
            printf("bootctl: boot.cfg: a loss of power has damaged it at \"%s\"; the next command "
                   "that writes puts it back from its kept copy, boot.bak\n",
                   damage);
        } else {
            print_notes(stdout, 0);
        }
    }
    print_booted();
    print_slot_size();
    return 0;
}

/**
 * Make the running candidate the saved default.
 *
 * The boot line must have `rach2.slot=candidate`, and `bootslot_commit`
 * requires the empty `next_entry` a consumed trial leaves. Returns 0, or 1
 * having said why not.
 */
static int cmd_commit(void)
{
    if (!cmdline_has("rach2.slot=candidate")) {
        fprintf(stderr, "bootctl: only a machine running the candidate may "
                        "commit it (rach2.slot=candidate is not on "
                        "/proc/cmdline)\n");
        return 1;
    }
    if (open_slot() != 0) {
        return 1;
    }
    if (bootslot_commit(&bs, errbuf, sizeof(errbuf)) != 0) {
        fprintf(stderr, "bootctl: %s\n", errbuf);
        return 1;
    }
    printf("bootctl: committed: the candidate is the saved default\n");
    return 0;
}

/**
 * Stage the kernel in `path` into the candidate slot for one trial boot.
 *
 * The boot line must have `rach2.slot=candidate`, `rach2.slot=fallback` or
 * `rach2.slot=recovery`. A file larger than a slot, or a kernel that
 * cannot run this system's programs (`kernel_fits`), fails before the disk
 * is opened, and a disk whose slots are smaller than this version's
 * (`layout_refused`) before it is written; `bootslot_install` checks the
 * file and the fallback and does the writes the file header lists.
 * Returns 0, or 1 having said why not.
 */
static int cmd_kernel(const char *path)
{
    FILE *f;
    size_t size;

    if (!cmdline_has("rach2.slot=candidate") && !cmdline_has("rach2.slot=fallback") &&
        !cmdline_has("rach2.slot=recovery")) {
        fprintf(stderr, "bootctl: this boot did not come from a kernel slot "
                        "(no rach2.slot= on /proc/cmdline)\n");
        return 1;
    }
    f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "bootctl: cannot open '%s'\n", path);
        return 1;
    }
    size = fread(image, 1, sizeof(image), f);
    if (ferror(f)) {
        fclose(f);
        fprintf(stderr, "bootctl: reading '%s' failed\n", path);
        return 1;
    }
    if (size == sizeof(image) && fgetc(f) != EOF) {
        fclose(f);
        fprintf(stderr, "bootctl: '%s' is larger than a kernel slot, %u bytes\n", path,
                (unsigned)BOOTSLOT_SLOT_BYTES);
        return 1;
    }
    fclose(f);
    if (!kernel_fits(image, size)) {
        fprintf(stderr, "bootctl: '%s' is not a kernel that runs this system's %s programs\n", path,
                KERNEL_ARCH);
        return 1;
    }
    if (open_slot() != 0 || layout_refused()) {
        return 1;
    }
    if (bootslot_install(&bs, image, (uint32_t)size, errbuf, sizeof(errbuf)) != 0) {
        fprintf(stderr, "bootctl: %s\n", errbuf);
        return 1;
    }
    printf("bootctl: installed: %u bytes in the candidate slot; the next boot "
           "tries it once, and a failure falls back\n",
           (unsigned)size);
    printf("bootctl: run `bootctl commit` after the new kernel boots\n");
    return 0;
}

/* The environment key that names the kiosk's program for the menu, and the
 * most bytes its value may have. */
#define KIOSK_KEY      "rach2_kiosk"
#define KIOSK_NAME_MAX 64

/* The environment keys this tool will write. grubenv is a fixed 1024-byte block
 * with no checksum that GRUB parses at boot with no recourse if it is
 * malformed, and two of its keys are the whole trial and commit state machine,
 * so this is an allowlist and not a general editor. `rach2_kiosk` is the name
 * of the kiosk's program, which the menu's kiosk entry shows as its title and
 * without which the entry is not defined; desktopctl(1) writes it. */
static const char *const ENV_KEYS[] = {"saved_entry", "next_entry", KIOSK_KEY};
#define ENV_KEY_COUNT ((int)(sizeof(ENV_KEYS) / sizeof(ENV_KEYS[0])))

/* The menu ids `trial` may arm. Every one of these is an entry the stub both
 * defines and consumes a trial for; a value the stub does not consume would
 * stay in the block forever, arming nothing and blocking every later commit.
 * `recovery` is here because partition 2 has the kernel and the RAM image its
 * entry loads: arming it is how a machine that still boots is sent to the
 * image that can rewrite its root, which is the only way in when the root is
 * damaged but the machine is not yet stopped. A disk built without those files
 * still defines the entry, and arming it there costs a boot that falls back,
 * not a machine that will not start. */
static const char *const ENTRY_IDS[] = {"candidate", "fallback", "recovery"};

/* What `saved_entry` may hold. It is the same set, so the check `cmd_env`
 * makes against it fails for no value the check against `ENTRY_IDS` passes;
 * the list stands apart because what the stub accepts as a default and what it
 * consumes as a trial are separate rules. The stub reads the saved default
 * for the two kernel entries and for recovery, because a repair is not one
 * boot: rewriting a root takes minutes, and a machine that lost power in the
 * middle of one has to come back to the image that was doing the rewriting,
 * not to a kernel that cannot mount what is there. The kernel debug shell is
 * not in either list: it is reached by adding `rach2.rescue` to a boot line,
 * and a machine saved into it would have no init and no way in. */
static const char *const SAVED_IDS[] = {"candidate", "fallback", "recovery"};
#define ENTRY_ID_COUNT ((int)(sizeof(ENTRY_IDS) / sizeof(ENTRY_IDS[0])))
#define SAVED_ID_COUNT ((int)(sizeof(SAVED_IDS) / sizeof(SAVED_IDS[0])))

/** Whether `word` is one of the `count` strings of `list`. */
static int allowed(const char *const *list, int count, const char *word)
{
    int i;

    for (i = 0; i < count; i++) {
        if (strcmp(list[i], word) == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * Count bytes one GRUB argument takes in the Multiboot line. GRUB quotes
 * arguments with spaces and escapes literal quotes and backslashes.
 * Advance *at past the word, within [*at, end).
 */
static size_t menu_word(const char **at, const char *end)
{
    const char *start = *at, *p = start;
    size_t n = 0;
    int quote = 0, space = 0;

    while (p < end) {
        int c = *p++;

        if (!quote && strchr(" \t\r;", c)) {
            p--;
            break;
        }
        if (c == '\\' && quote != '\'' && p < end) {
            c = *p++;
            if (c == '\n') {
                continue;
            }
        } else if (c == '\"' || c == '\'') {
            if (c == quote) {
                quote = 0;
                continue;
            }
            if (!quote) {
                quote = c;
                continue;
            }
        }
        space |= c == ' ';
        n += (c == '\\' || c == '\"' || c == '\'') ? 2 : 1;
    }
    *at = p;
    if ((size_t)(p - start) == sizeof("${rach2_image}") - 1 &&
        memcmp(start, "${rach2_image}", sizeof("${rach2_image}") - 1) == 0) {
        return sizeof("rach2.rootimage= rach2.generation=candidate") - 1 + ROOT_IMAGE_MAX;
    }
    return n + (space ? 2 : 0);
}

/**
 * Return the Multiboot argument length of a direct command in [*at, end).
 * Stop at its next command separator and advance *at to the next command.
 */
static size_t menu_command(const char **at, const char *end)
{
    const char *p = *at, *word;
    size_t length = 0, n;
    unsigned int argc = 0;
    int boot = 0;

    while (p < end) {
        if (*p == '\\' && p + 1 < end && p[1] == '\n') {
            p += 2;
            continue;
        }
        if (*p == ' ' || *p == '\t' || *p == '\r') {
            p++;
            continue;
        }
        if (*p == '#') {
            p = end;
            break;
        }
        if (*p == ';') {
            p++;
            break;
        }
        word = p;
        n = menu_word(&p, end);
        if (argc == 0) {
            if ((p - word == 4 && memcmp(word, "then", 4) == 0) ||
                (p - word == 4 && memcmp(word, "else", 4) == 0)) {
                continue;
            }
            boot = (p - word == 9 && memcmp(word, "multiboot", 9) == 0) ||
                   (p - word == 10 && memcmp(word, "multiboot2", 10) == 0);
        } else if (boot && argc >= 2) {
            length += n + (argc > 2);
        }
        argc++;
    }
    *at = p;
    return length;
}

/**
 * Check direct multiboot commands in a menu, counting their arguments as
 * GRUB puts them in the boot record. The fixed menu's image and generation
 * expansion is counted at its maximum. Returns 0, or 1 with the first
 * overlong command's line number and byte count. GRUB code that computes or
 * sources other boot commands must check those commands where they are made.
 */
static int menu_lines_ok(const char *name, const uint8_t *text, size_t size)
{
    const char *p = (const char *)text, *limit = p + size, *end;
    unsigned int line = 1, first;
    size_t length;

    while (p < limit) {
        first = line;
        end = p;
        do {
            end = memchr(end, '\n', (size_t)(limit - end));
            line++;
        } while (end && end > p && end[-1] == '\\' && ++end < limit);
        if (!end) {
            end = limit;
        }
        while (p < end) {
            length = menu_command(&p, end);
            if (length > KERNEL_LINE_MAX) {
                fprintf(stderr, "bootctl: %s:%u: kernel command line is %u bytes, limit %d\n", name,
                        first, (unsigned)length, KERNEL_LINE_MAX);
                return 1;
            }
        }
        p = end < limit ? end + 1 : end;
    }
    return 0;
}

/**
 * Read and check a menu, and stage it in the rewritable slot if requested.
 * Check mode accepts stdin as `-` and needs no boot partition. Staging also
 * requires a menu slot large enough to hold the file. A last line that has no
 * newline is given one, since the slot's padding would join its last word, a
 * `fi` or a `}`, and GRUB would drop the command it ends. Returns 0, or 1 with
 * a diagnostic. This does not check GRUB script syntax or completeness.
 */
static int cmd_config(const char *path, int check)
{
    static uint8_t text[MENU_MAX];
    FILE *f;
    size_t size;
    int extra = EOF, failed;

    f = check && strcmp(path, "-") == 0 ? stdin : fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "bootctl: cannot open '%s'\n", path);
        return 1;
    }
    size = fread(text, 1, sizeof(text), f);
    if (size == sizeof(text)) {
        extra = fgetc(f);
    }
    failed = ferror(f);
    if (f != stdin) {
        fclose(f);
    }
    if (failed) {
        fprintf(stderr, "bootctl: reading '%s' failed\n", path);
        return 1;
    }
    if (extra != EOF) {
        fprintf(stderr, "bootctl: '%s' is larger than this tool reads\n", path);
        return 1;
    }
    if (size == 0 || memchr(text, 0, size) != NULL) {
        fprintf(stderr, "bootctl: '%s' is empty or contains a nul byte\n", path);
        return 1;
    }
    if (menu_lines_ok(path, text, size) != 0) {
        return 1;
    }
    if (check) {
        return 0;
    }
    if (open_volume() != 0) {
        return 1;
    }
    if (!bs.have_menu) {
        fprintf(stderr, "bootctl: this disk has no menu slot; it was built before one existed\n");
        return 1;
    }
    if (size > bs.menu.size) {
        fprintf(stderr, "bootctl: '%s' is %u bytes and the menu slot has %u\n", path,
                (unsigned)size, (unsigned)bs.menu.size);
        return 1;
    }
    if (text[size - 1] != '\n' && size < bs.menu.size && size < sizeof(text)) {
        text[size++] = '\n';
    }
    if (spare_ready() != 0) {
        return 1;
    }
    if (bootslot_write_menu(&bs, text, (uint32_t)size, errbuf, sizeof(errbuf)) != 0) {
        fprintf(stderr, "bootctl: %s\n", errbuf);
        return 1;
    }
    printf("bootctl: staged: %u bytes of menu in a %u-byte slot\n", (unsigned)size,
           (unsigned)bs.menu.size);
    return 0;
}

/**
 * Check a value of `rach2_kiosk`, a menu entry's title; 0 when it may be
 * written, or 1 having said why not.
 *
 * GRUB's block reader takes a backslash for an escape, and its menu draws
 * ASCII, so the value is printable ASCII with no backslash, of at most
 * KIOSK_NAME_MAX bytes; GRUB does not parse a variable's value again when it
 * expands it in the title, so a quote or a `$` in it is only text.
 */
static int kiosk_name_ok(const char *value)
{
    size_t i;

    for (i = 0; value[i] != '\0'; i++) {
        if (value[i] < 0x20 || value[i] > 0x7e || value[i] == '\\') {
            fprintf(stderr, "bootctl: %s takes printable ASCII with no backslash\n", KIOSK_KEY);
            return 1;
        }
    }
    if (i > KIOSK_NAME_MAX) {
        fprintf(stderr, "bootctl: %s takes at most %d bytes\n", KIOSK_KEY, KIOSK_NAME_MAX);
        return 1;
    }
    return 0;
}

/**
 * Read one environment key, or set it to `value` when that is not NULL.
 * Returns 0, or 1 having said why not.
 *
 * A value of `rach2_kiosk` must pass `kiosk_name_ok`, and an empty one
 * removes the key, which takes the kiosk's entry off the menu. Of the other
 * two keys, a value with a control character fails, since the block is lines
 * of `key=value` and a newline would write a second assignment nobody asked
 * for. Both keys name a menu entry, so a value must be one `trial` may arm,
 * or the restriction on `trial` would mean nothing. An empty value fails
 * outright: for `next_entry` it is the marker a trial boot leaves and
 * `commit` requires, so a tool that wrote it would let a kernel that never
 * ran be committed. `saved_entry` must also be an entry the stub reads the
 * saved default for, or it would report a default the machine ignores.
 */
static int cmd_env(const char *key, const char *value)
{
    static uint8_t env[BOOTSLOT_ENV_BYTES];

    if (!allowed(ENV_KEYS, ENV_KEY_COUNT, key)) {
        fprintf(stderr, "bootctl: not a key this tool writes: '%s'\n", key);
        return 1;
    }
    if (value && strcmp(key, KIOSK_KEY) == 0) {
        if (kiosk_name_ok(value) != 0 || open_slot() != 0) {
            return 1;
        }
        if (value[0] == '\0') {
            if (bootslot_env_drop(&bs, key, errbuf, sizeof(errbuf)) != 0) {
                fprintf(stderr, "bootctl: %s\n", errbuf);
                return 1;
            }
            printf("bootctl: %s: absent\n", key);
            return 0;
        }
        if (bootslot_env_set(&bs, key, value, errbuf, sizeof(errbuf)) != 0) {
            fprintf(stderr, "bootctl: %s\n", errbuf);
            return 1;
        }
        printf("bootctl: %s: %s\n", key, value);
        return 0;
    }
    if (value) {
        size_t i;

        for (i = 0; value[i] != '\0'; i++) {
            if (value[i] < 0x20 || value[i] == 0x7f) {
                fprintf(stderr, "bootctl: a value may not carry control characters\n");
                return 1;
            }
        }
        if (value[0] == '\0') {
            fprintf(stderr, "bootctl: an empty value is the marker a trial boot leaves; "
                            "use `bootctl cancel` to clear a trial\n");
            return 1;
        }
        if (!allowed(ENTRY_IDS, ENTRY_ID_COUNT, value)) {
            fprintf(stderr, "bootctl: not a menu entry this tool arms: '%s'\n", value);
            return 1;
        }
        if (strcmp(key, "saved_entry") == 0 && !allowed(SAVED_IDS, SAVED_ID_COUNT, value)) {
            fprintf(stderr,
                    "bootctl: '%s' is a boot and not a default; arm it for one "
                    "boot with `bootctl trial %s`\n",
                    value, value);
            return 1;
        }
    }
    if (open_slot() != 0) {
        return 1;
    }
    if (!value) {
        if (bootslot_read_env(&bs, env, errbuf, sizeof(errbuf)) != 0) {
            fprintf(stderr, "bootctl: %s\n", errbuf);
            return 1;
        }
        print_env(env, key, strcmp(key, "next_entry") == 0);
        return 0;
    }
    if (bootslot_env_set(&bs, key, value, errbuf, sizeof(errbuf)) != 0) {
        fprintf(stderr, "bootctl: %s\n", errbuf);
        return 1;
    }
    printf("bootctl: %s: %s\n", key, value);
    return 0;
}

/**
 * Whether `word` of `len` bytes is one a trial root's line, or recovery's
 * check's, leaves out: one that chooses the root, the slot, the debug shell
 * or a check, which the block sets itself or which would take its place, and
 * a path a loader put first.
 */
static int trial_drops(const char *word, size_t len)
{
    static const char *const prefixes[] = {
        "rach2.root=", "rach2.rootfstype=", "rach2.rootimage=", "rach2.slot=",
        "init=",       "rach2.fsck",        "rach2.generation="};
    static const char *const flags[] = {"rach2.fsdisk", "rach2.fswindow", "rach2.rescue"};
    size_t i;

    if (word[0] == '/') {
        return 1;
    }
    for (i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); i++) {
        if (len >= strlen(prefixes[i]) && strncmp(word, prefixes[i], strlen(prefixes[i])) == 0) {
            return 1;
        }
    }
    for (i = 0; i < sizeof(flags) / sizeof(flags[0]); i++) {
        if (len == strlen(flags[i]) && strncmp(word, flags[i], len) == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * Put in `tokens`, each after a space, the words of this boot's line that a
 * trial root keeps, those `trial_drops` does not leave out, and their length
 * in `*used`. Returns 0, or -1 having said why: they do not fit the kernel's
 * line.
 */
static int trial_tokens(char tokens[KERNEL_LINE_MAX + 1], size_t *used)
{
    const char *p;
    size_t n;

    *used = 0;
    tokens[0] = '\0';
    for (p = cmdline; *p != '\0'; p += n) {
        while (*p == ' ' || *p == '\t' || *p == '\n') {
            p++;
        }
        for (n = 0; p[n] != '\0' && p[n] != ' ' && p[n] != '\t' && p[n] != '\n'; n++) {
        }
        if (n == 0 || trial_drops(p, n)) {
            continue;
        }
        if (*used + n + 2 > KERNEL_LINE_MAX + 1) {
            fprintf(stderr, "bootctl: this boot's line is too long to carry to the trial\n");
            return -1;
        }
        tokens[(*used)++] = ' ';
        memcpy(tokens + *used, p, n);
        *used += n;
        tokens[*used] = '\0';
    }
    return 0;
}

/** Put the FAT serial of the volume whose first sector is `sector` in
 *  `serial`, as GRUB's `search --fs-uuid` names it, `XXXX-XXXX` in upper
 *  case. */
static void fat_serial(const uint8_t *sector, char serial[10])
{
    int at = memcmp(sector + 82, "FAT32   ", 8) == 0 ? 67 : 39; /* BS_VolID of FAT32, FAT12/16 */
    uint32_t id = (uint32_t)sector[at] | (uint32_t)sector[at + 1] << 8 |
                  (uint32_t)sector[at + 2] << 16 | (uint32_t)sector[at + 3] << 24;

    sprintf(serial, "%04X-%04X", (unsigned)(id >> 16), (unsigned)(id & 0xFFFFu));
}

/**
 * Put the open boot partition's FAT serial in `serial`, as `fat_serial`
 * gives it: the stub's entries find their kernel by it. Returns 0, or -1
 * having said why: the first sector does not read.
 */
static int boot_serial(char serial[10])
{
    uint8_t sector[BOOTSLOT_SECTOR];

    if (dev_read(0, 0, 1, sector) != 0) {
        fprintf(stderr, "bootctl: the boot partition's first sector does not read\n");
        return -1;
    }
    fat_serial(sector, serial);
    return 0;
}

/* The disk numbers the kernel gives, DISK_MAX in rach2/sys/block/disk.h. */
#define DISK_NODES 8

/** Read the first sector of the node `path` into `sector`; 0, or -1. */
static int node_sector(const char *path, uint8_t sector[BOOTSLOT_SECTOR])
{
    int fd = open(path, O_RDONLY);
    ssize_t n;

    if (fd < 0) {
        return -1;
    }
    n = read(fd, sector, BOOTSLOT_SECTOR);
    close(fd);
    return n == BOOTSLOT_SECTOR ? 0 : -1;
}

/**
 * Put the FAT serial of the recovery partition, entry 2 of the open boot
 * partition's disk, in `serial`, as `fat_serial` gives it: the stub's
 * recovery entry finds its kernel by it. The disk is the one whose
 * `/dev/diskNp1` has the boot partition's first sector, which holds the
 * volume's serial; disks that are copies of each other must agree on their
 * recovery partition's serial, as GRUB, which searches by it, would take
 * either. Returns 0, or -1 having said why: no disk's entry 2 is a FAT
 * volume, or two disks name different ones.
 */
static int recovery_serial(char serial[10])
{
    uint8_t boot[BOOTSLOT_SECTOR], first[BOOTSLOT_SECTOR];
    char node[24], found[10];
    int n;

    if (dev_read(0, 0, 1, boot) != 0) {
        fprintf(stderr, "bootctl: the boot partition's first sector does not read\n");
        return -1;
    }
    serial[0] = '\0';
    for (n = 0; n < DISK_NODES; n++) {
        snprintf(node, sizeof(node), "/dev/disk%dp1", n);
        if (node_sector(node, first) != 0 || memcmp(first, boot, sizeof(boot)) != 0) {
            continue;
        }
        snprintf(node, sizeof(node), "/dev/disk%dp2", n);
        if (node_sector(node, first) != 0 || first[510] != 0x55 || first[511] != 0xAA ||
            (memcmp(first + 82, "FAT32   ", 8) != 0 && memcmp(first + 54, "FAT", 3) != 0)) {
            continue;
        }
        fat_serial(first, found);
        if (serial[0] != '\0' && strcmp(serial, found) != 0) {
            fprintf(stderr, "bootctl: two disks have this boot partition and different recovery "
                            "partitions\n");
            return -1;
        }
        memcpy(serial, found, sizeof(found));
    }
    if (serial[0] == '\0') {
        fprintf(stderr, "bootctl: the boot partition's disk has no FAT recovery partition as "
                        "its entry 2\n");
        return -1;
    }
    return 0;
}

/* Room for a block, which has the boot line at most twice, the names of the
 * root image or of recovery's volumes, and some 1100 bytes of its own. */
#define BLOCK_MAX (4 * KERNEL_LINE_MAX + 2048)

/**
 * Take the trial block out of `menu`, if it has one, and write the menu slot
 * as `menu` with a new one at its end that boots `spec` with `tokens` once,
 * from the kernel on the partition of serial `serial`. Returns 0, or -1 having
 * said why: it does not fit the slot, or the slot does not write.
 */
static int write_trial_menu(const char *spec, const char *serial, const char *tokens)
{
    static char block[BLOCK_MAX];
    int w;

    (void)menu_drop(TRIAL_BEGIN, TRIAL_END);
    w = snprintf(block, sizeof(block),
                 "%s"
                 "menuentry \"Rach2 once from the root image %s\" --id trialroot {\n"
                 "    search --no-floppy --fs-uuid --set=root %s\n"
                 "    multiboot2 /boot/kernel rach2.rootimage=%s rach2.slot=trialroot%s\n"
                 "    if [ \"$grub_platform\" = pc ]; then set gfxpayload=auto; fi\n"
                 "    boot\n"
                 "}\n"
                 "if [ \"${next_entry}\" = \"trialroot\" ]; then\n"
                 "    set next_entry=\n"
                 "    save_env next_entry\n"
                 "    search --no-floppy --fs-uuid --set=root %s\n"
                 "    multiboot2 /boot/kernel rach2.rootimage=%s rach2.slot=trialroot%s\n"
                 "    if [ \"$grub_platform\" = pc ]; then set gfxpayload=auto; fi\n"
                 "    boot\n"
                 "fi\n"
                 "%s",
                 TRIAL_BEGIN, spec, serial, spec, tokens, serial, spec, tokens, TRIAL_END);
    if (menu_add(block, (size_t)w, "the trial root's entry") != 0) {
        return -1;
    }
    return menu_store();
}

/** Whether `spec` is `SPEC:/PATH` of at most ROOT_IMAGE_MAX bytes, of the
 *  characters a boot line carries as they are; says why not. */
static int root_image_spec(const char *spec)
{
    const char *colon = strstr(spec, ":/");
    const char *p;

    for (p = spec; *p != '\0'; p++) {
        if (!((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') ||
              strchr("._,=:/+-", *p))) {
            fprintf(stderr, "bootctl: '%s' has a character a boot line cannot carry\n", spec);
            return 0;
        }
    }
    if (!colon || colon == spec || colon[2] == '\0' || strlen(spec) > ROOT_IMAGE_MAX) {
        fprintf(stderr, "bootctl: '%s' is not SPEC:/PATH of at most %d bytes\n", spec,
                ROOT_IMAGE_MAX);
        return 0;
    }
    return 1;
}

/**
 * Stage a one-boot entry for the root image `spec`, `SPEC:/PATH`, and arm
 * it. `SPEC` names the partition by the forms of `rach2.root=` that have no
 * space in them, `PARTUUID=`, `GPTID=GUID,N`, `UUID=` or `/dev/diskNpM`.
 *
 * The entry boots the candidate slot's kernel, which `bootctl kernel` may
 * have just staged, with `rach2.rootimage=SPEC:/PATH`, `rach2.slot=trialroot`
 * and the rest of this boot's line, so that the trial root has this
 * machine's network and console. The entry goes into the menu slot between
 * TRIAL_BEGIN and TRIAL_END, in place of an earlier one; the rest of the
 * menu is kept. Returns 0, or 1 having said why not.
 */
static int cmd_rootimage(const char *spec)
{
    static char tokens[KERNEL_LINE_MAX + 1];
    char serial[10];
    size_t used, length;

    if (!root_image_spec(spec) || open_slot() != 0 || menu_load() != 0 ||
        trial_tokens(tokens, &used) != 0) {
        return 1;
    }
    length = strlen("rach2.rootimage= rach2.slot=trialroot") + strlen(spec) + used;
    if (length > KERNEL_LINE_MAX) {
        fprintf(stderr, "bootctl: the trial's line is %u bytes, limit %d\n", (unsigned)length,
                KERNEL_LINE_MAX);
        return 1;
    }
    if (boot_serial(serial) != 0 || write_trial_menu(spec, serial, tokens) != 0) {
        return 1;
    }
    if (bootslot_env_set(&bs, "next_entry", "trialroot", errbuf, sizeof(errbuf)) != 0) {
        fprintf(stderr, "bootctl: %s\n", errbuf);
        return 1;
    }
    printf("bootctl: armed: the next boot starts the candidate's kernel on %s once; the boot "
           "after it takes the saved default\n",
           spec);
    return 0;
}

/** Read the open volume's environment block into `env`; 0, or -1 having said
 *  why not. */
static int env_load(uint8_t env[BOOTSLOT_ENV_BYTES])
{
    if (bootslot_read_env(&bs, env, errbuf, sizeof(errbuf)) != 0) {
        fprintf(stderr, "bootctl: %s\n", errbuf);
        return -1;
    }
    return 0;
}

/** Make the `n` changes of `changes` to the open volume's environment block
 *  in one write; 0, or -1 having said why not. */
static int env_change(const struct bootslot_env_change *changes, int n)
{
    if (bootslot_env_edit(&bs, changes, n, errbuf, sizeof(errbuf)) != 0) {
        fprintf(stderr, "bootctl: %s\n", errbuf);
        return -1;
    }
    return 0;
}

/**
 * Say which root image the candidate boots, or make it boot `spec`,
 * `SPEC:/PATH` in the forms of `rootimage`, from the next boot on; `none`
 * gives the candidate back the root its entry names.
 *
 * The block's other keys of an image, and the failure mark, which tells of
 * the root there was before, are removed in the same write. A disk whose
 * fixed menu does not read the key, one made before it did, is refused,
 * since its candidate would go on booting the partition. Returns 0, or 1
 * having said why not.
 */
static int cmd_image(const char *spec)
{
    static uint8_t env[BOOTSLOT_ENV_BYTES];
    struct bootslot_env_change changes[] = {{IMAGE_KEY, NULL},   {GENERATION_KEY, NULL},
                                            {RECORD_KEY, NULL},  {RETURNS_KEY, NULL},
                                            {REPAIRS_KEY, NULL}, {"recordfail", NULL}};
    char value[BOOTSLOT_ENV_BYTES];
    int none = spec && strcmp(spec, "none") == 0;
    int known;

    if ((spec && !none && !root_image_spec(spec)) || open_slot() != 0) {
        return 1;
    }
    if (!spec) {
        if (env_load(env) != 0) {
            return 1;
        }
        (void)env_value(env, IMAGE_KEY, value, sizeof(value));
        printf("bootctl: root image: %s\n", value[0] != '\0' ? value : "none");
        return 0;
    }
    if (!none) {
        known = bootslot_stub_has(&bs, "${" IMAGE_KEY "}", errbuf, sizeof(errbuf));
        if (known < 0) {
            fprintf(stderr, "bootctl: %s\n", errbuf);
            return 1;
        }
        if (!known) {
            fprintf(stderr, "bootctl: this disk's menu was made before root images; rach2-install "
                            "--update gives it one that boots them\n");
            return 1;
        }
        changes[0].value = spec;
    }
    if (env_change(changes, (int)(sizeof(changes) / sizeof(changes[0]))) != 0) {
        return 1;
    }
    if (none) {
        printf("bootctl: root image: none; the candidate boots the root its entry names\n");
    } else {
        printf("bootctl: root image: %s; the candidate boots it from the next boot on\n", spec);
    }
    return 0;
}

/* The records of a root image that one boot may take in place of its own,
 * by the names `rach2.generation=` gives them (nix-init(8)). */
static const char *const GENERATION_IDS[] = {"candidate", "fallback"};

/**
 * Say which record of the root image the next boot of the candidate takes, and
 * the name of one that a boot took and nothing has judged since, or make it
 * `name` for one boot; `none` takes the choice back, and with it the empty key
 * that a boot of another record leaves. Returns 0, or 1 having said why not.
 */
static int cmd_generation(const char *name)
{
    static uint8_t env[BOOTSLOT_ENV_BYTES];
    struct bootslot_env_change changes[2] = {{GENERATION_KEY, NULL}, {RECORD_KEY, NULL}};
    char value[BOOTSLOT_ENV_BYTES];
    int none = name && strcmp(name, "none") == 0;

    if (name && !none && !allowed(GENERATION_IDS, 2, name)) {
        fprintf(stderr, "bootctl: not a record of a root image: '%s'\n", name);
        return 1;
    }
    if (open_slot() != 0 || env_load(env) != 0) {
        return 1;
    }
    if (!name) {
        print_env(env, GENERATION_KEY, 1);
        if (env_value(env, GENERATION_KEY, value, sizeof(value)) && value[0] == '\0' &&
            env_value(env, RECORD_KEY, value, sizeof(value))) {
            print_env(env, RECORD_KEY, 0);
        }
        return 0;
    }
    if (!none && (!env_value(env, IMAGE_KEY, value, sizeof(value)) || value[0] == '\0')) {
        fprintf(stderr, "bootctl: the candidate has no root image; name one with "
                        "`bootctl image SPEC:/PATH`\n");
        return 1;
    }
    if (!none) {
        changes[0].value = changes[1].value = name;
    } else if (!env_value(env, GENERATION_KEY, value, sizeof(value))) {
        printf("bootctl: generation: the next boot takes the image's own\n");
        return 0;
    }
    if (env_change(changes, 2) != 0) {
        return 1;
    }
    if (none) {
        printf("bootctl: generation: the next boot takes the image's own\n");
    } else {
        printf("bootctl: generation: the next boot of the candidate takes the image's %s once\n",
               name);
    }
    return 0;
}

/* A root image that did not come up. */
struct failed_image {
    int returns;        /* how often the fallback went back to it after a check of a partition */
    int repairs;        /* and after one of the image, both since it last came up */
    const char *record; /* the record whose one boot had no verdict, or NULL */
};

/** The digit at `key` of the block `env`; 0 with no such key, and `most` for
 *  any other value. */
static int env_count(const uint8_t *env, const char *key, int most)
{
    char value[BOOTSLOT_ENV_BYTES];

    if (!env_value(env, key, value, sizeof(value))) {
        return 0;
    }
    return value[0] >= '0' && value[0] <= '9' && value[1] == '\0' ? value[0] - '0' : most;
}

/**
 * Whether this boot is the fallback's after the candidate's root image did
 * not come up, and the machine would go back to that image if it could: the
 * block names an image and has the mark its own record's boot leaves, the
 * candidate is the saved default, and no trial is armed. Fills `f` when so. A
 * block armed by a bootctl that wrote no RECORD_KEY is taken to have had the
 * candidate, which is what a switch arms.
 */
static int image_failed(const uint8_t *env, struct failed_image *f)
{
    char value[BOOTSLOT_ENV_BYTES];

    if (!cmdline_has("rach2.slot=fallback") || !env_value(env, IMAGE_KEY, value, sizeof(value)) ||
        value[0] == '\0' || !env_value(env, "recordfail", value, sizeof(value)) ||
        value[0] == '\0' || !env_value(env, "saved_entry", value, sizeof(value)) ||
        strcmp(value, "candidate") != 0 ||
        (env_value(env, "next_entry", value, sizeof(value)) && value[0] != '\0')) {
        return 0;
    }
    f->returns = env_count(env, RETURNS_KEY, RETURNS_MAX);
    f->repairs = env_count(env, REPAIRS_KEY, REPAIRS_MAX);
    f->record = NULL;
    if (env_value(env, GENERATION_KEY, value, sizeof(value)) && value[0] == '\0') {
        (void)env_value(env, RECORD_KEY, value, sizeof(value));
        f->record = strcmp(value, "fallback") == 0 ? "fallback" : "candidate";
    }
    return 1;
}

/**
 * Put in `changes`, which has room for four, those that let the candidate
 * boot its root image again: the failure mark removed, the return counted in
 * `key` as the one after `times`, and, on the first of its kind, the record
 * `f` names booted again, since what stopped the image stopped it too.
 * Returns how many there are. The count is in static storage.
 */
static int return_changes(struct bootslot_env_change *changes, const char *key, int times,
                          const struct failed_image *f)
{
    static char count[2];
    int n = 2;

    count[0] = (char)('0' + times + 1);
    changes[0].key = "recordfail";
    changes[0].value = NULL;
    changes[1].key = key;
    changes[1].value = count;
    if (times == 0 && f->record != NULL) {
        changes[n].key = RECORD_KEY;
        changes[n++].value = f->record;
        changes[n].key = GENERATION_KEY;
        changes[n++].value = f->record;
    }
    return n;
}

/* How long after recovery's check was armed it is not armed again, in
 * seconds: a fault the check does not mend, or a check that does not end,
 * then costs a round of boots an hour, and the machine does not keep
 * restarting. */
#define FSCK_AGAIN_SECONDS 3600

/** Whether `list` is one or more volumes' UUIDs, as `blkid` prints them, in
 *  lower case and separated by commas; says why not. */
static int fsck_list_ok(const char *list)
{
    const char *p = list;

    while (uuid_at(p) && p[UUID_LEN] == ',') {
        p += UUID_LEN + 1;
    }
    if (uuid_at(p) && p[UUID_LEN] == '\0') {
        return 1;
    }
    fprintf(stderr, "bootctl: '%s' is not UUIDs separated by commas\n", list);
    return 0;
}

/**
 * Whether `fsck` armed a check less than FSCK_AGAIN_SECONDS before `now`, or
 * at a time the clock has not reached, by the block `env`; says so.
 */
static int fsck_too_soon(const uint8_t *env, unsigned long now)
{
    char value[24];
    unsigned long armed;

    if (!env_value(env, TIME_KEY, value, sizeof(value)) || value[0] < '0' || value[0] > '9') {
        return 0;
    }
    armed = strtoul(value, NULL, 10);
    if (now >= armed && now - armed >= FSCK_AGAIN_SECONDS) {
        return 0;
    }
    fprintf(stderr,
            "bootctl: recovery's check was armed at %lu and the clock reads %lu; it is "
            "not armed again within %d seconds\n",
            armed, now, FSCK_AGAIN_SECONDS);
    return 1;
}

/**
 * Take the block of recovery's check out of `menu`, if it has one, and write
 * the menu slot as `menu` with a new one at its end, which boots the recovery
 * kernel of the partition of serial `serial` once with `rach2.fsck=LIST` and
 * `tokens`. `when` ends the block's first line, after FSCK_BEGIN. The block
 * acts when GRUB's `test` holds for `test`, and first saves `set`, `KEY=VALUE`,
 * in the environment block, so that it acts once. Returns 0, or -1 having
 * said why: it does not fit the slot, or the slot does not write.
 */
static int write_fsck_menu(const char *when, const char *test, const char *set, const char *serial,
                           const char *list, const char *tokens)
{
    static char block[BLOCK_MAX];
    int w;

    (void)menu_drop(FSCK_BEGIN, FSCK_END);
    w = snprintf(block, sizeof(block),
                 "%s%s\n"
                 "if [ %s ]; then\n"
                 "    set %s\n"
                 "    save_env %.*s\n"
                 "    search --no-floppy --fs-uuid --set=root %s\n"
                 "    multiboot2 /boot/recovery rach2.root=ram rach2.slot=recovery "
                 "rach2.fsck=%s%s\n"
                 "    module2 /boot/recovery.krffs\n"
                 "    if [ \"$grub_platform\" = pc ]; then set gfxpayload=auto; fi\n"
                 "    boot\n"
                 "fi\n"
                 "%s",
                 FSCK_BEGIN, when, test, set, (int)strcspn(set, "="), set, serial, list, tokens,
                 FSCK_END);
    if (menu_add(block, (size_t)w, "recovery's check") != 0) {
        return -1;
    }
    return menu_store();
}

/**
 * Arm one boot of the recovery system that runs `e2fsck -p` on the ext2, ext3
 * and ext4 volumes whose UUIDs `list` names, separated by commas, and then
 * restarts the machine, whose next boot takes the saved default. init runs this
 * on an installed system whose kernel left a volume read-only for e2fsck or
 * refused it, since that kernel takes no raw write of a partition and
 * recovery's, with nothing of the disk mounted, does.
 *
 * The entry boots the kernel and RAM image of the recovery partition, entry 2
 * of the boot partition's disk, found by its FAT serial (`recovery_serial`),
 * with `rach2.root=ram`, `rach2.slot=recovery`, `rach2.fsck=LIST` and the
 * rest of this boot's line, so that recovery has this machine's network and
 * console. It goes into the menu slot between FSCK_BEGIN, which carries the
 * time it was armed, and FSCK_END, in place of an earlier one; the rest of
 * the menu is kept. The stub does not know `fsck`, and the block consumes
 * the trial itself as the trial root's does. The check is not armed again
 * within FSCK_AGAIN_SECONDS of the last arming, whose time is written with the
 * trial (TIME_KEY), or when the clock reads earlier than it.
 *
 * When the fallback runs this because the candidate's root image did not
 * come up (`image_failed`), the volume it could not mount writable is the
 * likely reason, so the same write lets the candidate boot the image again
 * after the check. Those rounds are bounded by RETURNS_MAX and not by the
 * hour, so that a second power cut soon after the first is mended too.
 * Returns 0, or 1 having said why not.
 */
static int cmd_fsck(const char *list)
{
    static char tokens[KERNEL_LINE_MAX + 1];
    static uint8_t env[BOOTSLOT_ENV_BYTES];
    struct bootslot_env_change changes[6] = {{"next_entry", "fsck"}, {TIME_KEY, NULL}};
    struct failed_image f;
    unsigned long now = (unsigned long)time(NULL);
    char serial[10], when[24];
    size_t used;
    int back, n = 2;

    if (!fsck_list_ok(list) || open_slot() != 0 || menu_load() != 0 || env_load(env) != 0 ||
        trial_tokens(tokens, &used) != 0) {
        return 1;
    }
    back = image_failed(env, &f) && f.returns < RETURNS_MAX;
    if (!back && fsck_too_soon(env, now)) {
        return 1;
    }
    if (strlen("rach2.root=ram rach2.slot=recovery rach2.fsck=") + strlen(list) + used >
        KERNEL_LINE_MAX) {
        fprintf(stderr, "bootctl: the check's line would pass the kernel's %d bytes\n",
                KERNEL_LINE_MAX);
        return 1;
    }
    snprintf(when, sizeof(when), "%lu", now);
    if (recovery_serial(serial) != 0 || write_fsck_menu(when, "\"${next_entry}\" = \"fsck\"",
                                                        "next_entry=", serial, list, tokens) != 0) {
        return 1;
    }
    changes[1].value = when;
    if (back) {
        n += return_changes(changes + n, RETURNS_KEY, f.returns, &f);
    }
    if (env_change(changes, n) != 0) {
        return 1;
    }
    if (back) {
        printf("bootctl: return: the candidate boots its root image again after the check, time "
               "%d of %d\n",
               f.returns + 1, RETURNS_MAX);
    }
    printf("bootctl: armed: the next boot runs recovery's e2fsck -p on %s once and restarts; "
           "the boot after it takes the saved default\n",
           list);
    return 0;
}

/** Arm one boot of `id`, and only of an entry the stub defines; 0, or 1
 *  having said why not. */
static int cmd_trial(const char *id)
{
    uint32_t from, to;

    if (strcmp(id, "trialroot") != 0 && !allowed(ENTRY_IDS, ENTRY_ID_COUNT, id)) {
        fprintf(stderr, "bootctl: not a menu entry this disk has: '%s'\n", id);
        return 1;
    }
    if (open_slot() != 0) {
        return 1;
    }
    if (strcmp(id, "trialroot") == 0 && (menu_load() != 0 || !trial_block(&from, &to))) {
        fprintf(stderr, "bootctl: the menu has no trial root; stage one with "
                        "`bootctl rootimage SPEC:/PATH`\n");
        return 1;
    }
    if (bootslot_env_set(&bs, "next_entry", id, errbuf, sizeof(errbuf)) != 0) {
        fprintf(stderr, "bootctl: %s\n", errbuf);
        return 1;
    }
    printf("bootctl: armed: the next boot tries %s once\n", id);
    return 0;
}

/**
 * Copy the committed candidate into the fallback file and verify the copy.
 *
 * Candidate installs leave the fallback unchanged; this is how a committed
 * kernel becomes the fallback. `bootslot_fallback` fails while a trial is
 * armed or while the candidate is not the saved default. Returns 0, or 1
 * having said why not.
 */
static int cmd_fallback(void)
{
    if (open_slot() != 0 || layout_refused()) {
        return 1;
    }
    if (bootslot_fallback(&bs, errbuf, sizeof(errbuf)) != 0) {
        fprintf(stderr, "bootctl: %s\n", errbuf);
        return 1;
    }
    printf("bootctl: fallback: %u bytes written from the committed candidate and read back\n",
           (unsigned)bs.kernel.size);
    printf("bootctl: run `bootctl trial fallback` to boot it once\n");
    return 0;
}

/**
 * Clear an armed trial, so the next boot takes the saved default.
 *
 * Remove the key rather than write the empty marker that `commit` requires.
 * That marker is written when GRUB selects a trial, before loading its kernel.
 * Returns 0, or 1 having said why not.
 */
static int cmd_cancel(void)
{
    if (open_slot() != 0) {
        return 1;
    }
    if (bootslot_env_drop(&bs, "next_entry", errbuf, sizeof(errbuf)) != 0) {
        fprintf(stderr, "bootctl: %s\n", errbuf);
        return 1;
    }
    printf("bootctl: cancelled: the next boot takes the saved default\n");
    return 0;
}

/**
 * Write the menu slot without the block of recovery's check, which has had its
 * boot. Returns 0, also for a menu with no such block, or -1 having said why
 * not.
 */
static int forget_fsck(void)
{
    if (!bs.have_menu) {
        return 0;
    }
    if (menu_load() != 0) {
        return -1;
    }
    return menu_drop(FSCK_BEGIN, FSCK_END) ? menu_store() : 0;
}

/* Where an installed system has the data partition, which holds the root
 * image. */
#define DATA_POINT "/data"

/** Read the start of the superblock on the volume or in the file `path` into
 *  `sb`. Returns 1, or 0 when it does not read or is not of ext2, ext3 or
 *  ext4. */
static int volume_super(const char *path, uint8_t sb[EXTSUPER_BYTES])
{
    int fd = open(path, O_RDONLY);
    ssize_t n;

    if (fd < 0) {
        return 0;
    }
    n = lseek(fd, EXTSUPER_AT, SEEK_SET) < 0 ? -1 : read(fd, sb, EXTSUPER_BYTES);
    close(fd);
    return n == EXTSUPER_BYTES && extsuper_type(sb) != NULL;
}

/* What this boot's mounts kept for e2fsck. */
struct kept {
    char list[LIST_MAX];            /* the volumes recovery is to check */
    char left[LEFT_MAX];            /* those it left with faults */
    char data[UUID_LEN + 1];        /* the volume on DATA_POINT, or empty */
    char image_uuid[UUID_LEN + 1];  /* the root image's, when it is to be checked */
    char image[ROOT_IMAGE_MAX + 1]; /* and its path on the data partition */
};

/**
 * Judge the mounted file system of superblock `sb`, shown as `name`,
 * and put its UUID in `uuid`. One with no error bit is taken off `k->left`.
 * Returns 1 when recovery is to check it: the bit is set, and no run of the
 * check has ended and left it so.
 */
static int kept_judge(struct kept *k, const char *name, const uint8_t *sb, char uuid[UUID_LEN + 1])
{
    extsuper_uuid(sb, uuid);
    if ((extsuper_unclean(sb) & EXTSUPER_ERRORS) == 0) {
        list_drop(k->left, uuid);
        return 0;
    }
    if (list_find(k->left, uuid) != NULL) {
        fprintf(stderr,
                "bootctl: %s: recovery's check left faults on it; from recovery, run e2fsck -f -y "
                "on it\n",
                name);
        return 0;
    }
    return 1;
}

/**
 * Find in /proc/mounts the ext2, ext3 and ext4 volumes of disks that are
 * mounted writable with their error bit set, and the root image of this boot
 * when its file system is so, into `k`, whose `left` the caller has set. The
 * kernel's check sets the bit before the mount takes a write when it kept
 * orphan inodes, lost blocks or counts for e2fsck, and so does a fault met
 * later. A volume mounted read-only is init's, which restarts for it at once
 * (`cmd_fsck`). A bind mount has its volume's source, so a source may come
 * more than once. The image waits while its volume is one that recovery's
 * check left with faults, since recovery mounts only a mended volume. A volume
 * past the eight of one run waits for the run after it.
 */
static void kept_volumes(struct kept *k)
{
    static const char word[] = "rach2.rootimage=";
    char line[1024], source[64], point[256], type[16], options[16], uuid[UUID_LEN + 1];
    char path[sizeof(DATA_POINT) + ROOT_IMAGE_MAX + 1], seen[LIST_MAX] = "";
    uint8_t sb[EXTSUPER_BYTES];
    const char *p;
    FILE *f = fopen("/proc/mounts", "r");

    while (f != NULL && fgets(line, sizeof(line), f) != NULL) {
        if (sscanf(line, "%63s %255s %15s %15s", source, point, type, options) != 4 ||
            !extsuper_named(type) || strncmp(source, "/dev/disk", 9) != 0 ||
            strncmp(options, "rw", 2) != 0 || !volume_super(source, sb)) {
            continue;
        }
        extsuper_uuid(sb, uuid);
        if (strcmp(point, DATA_POINT) == 0) {
            strcpy(k->data, uuid);
        }
        if (list_find(seen, uuid) == NULL && kept_judge(k, source, sb, uuid)) {
            (void)list_add(k->list, sizeof(k->list), uuid);
        }
        (void)list_add(seen, sizeof(seen), uuid);
    }
    if (f != NULL) {
        fclose(f);
    }
    p = strstr(cmdline, word);
    p = p != NULL ? strstr(p, ":/") : NULL;
    if (p == NULL || k->data[0] == '\0' || list_find(k->left, k->data) != NULL ||
        strcspn(p + 1, " \t\n") > ROOT_IMAGE_MAX) {
        return;
    }
    snprintf(path, sizeof(path), "%s%.*s", DATA_POINT, (int)strcspn(p + 1, " \t\n"), p + 1);
    if (volume_super(path, sb) && kept_judge(k, path, sb, uuid)) {
        strcpy(k->image_uuid, uuid);
        strcpy(k->image, path + strlen(DATA_POINT));
        (void)list_add(k->list, sizeof(k->list), k->data);
    }
}

/**
 * Write `menu` with the block that boots recovery once, as the `run`-th run in
 * a row, to check what `k` names and restart whatever it finds. A trial armed
 * for the next boot goes first, and so does a repair that has made recovery
 * the saved default. The block's first line has no time, since it waits for a
 * restart. Returns 0, or -1 having said why not.
 */
static int write_kept_menu(const struct kept *k, int run)
{
    static char tokens[KERNEL_LINE_MAX + 1], words[2 * KERNEL_LINE_MAX];
    char serial[10], test[128], ran[32];
    size_t used;

    if (trial_tokens(tokens, &used) != 0) {
        return -1;
    }
    strcpy(words, " rach2.fsckreturn");
    if (k->image[0] != '\0') {
        sprintf(words + strlen(words), " rach2.fsckimage=%s:%s", k->data, k->image);
    }
    strcat(words, tokens);
    if (strlen("rach2.root=ram rach2.slot=recovery rach2.fsck=") + strlen(k->list) + strlen(words) >
        KERNEL_LINE_MAX) {
        fprintf(stderr, "bootctl: the check's line would pass the kernel's %d bytes\n",
                KERNEL_LINE_MAX);
        return -1;
    }
    snprintf(test, sizeof(test),
             "\"${%s}\" = \"armed-%d\" -a -z \"${next_entry}\" -a \"${saved_entry}\" != "
             "\"recovery\"",
             CHECK_KEY, run);
    snprintf(ran, sizeof(ran), "%s=ran-%d", CHECK_KEY, run);
    return recovery_serial(serial) != 0
               ? -1
               : write_fsck_menu("the next restart", test, ran, serial, k->list, words);
}

/**
 * Have the next restart pass through recovery's `e2fsck -p` when this boot's
 * mounts kept something for e2fsck (`kept_volumes`), and take the check back
 * when they did not. `env` is the environment block as it was read.
 *
 * A run that ended has removed CHECK_KEY (`cmd_checked`), so each stop of the
 * machine costs one run at most, and a volume that a run left with faults is
 * in the menu's line of them and costs no more. A run that the power cut off,
 * or whose e2fsck was not started or was ended by a signal, left `ran-N`, and
 * the next is armed as N + 1; after CHECKS_MAX of them the volumes are left
 * like those, so that a check that never ends cannot make every restart a long
 * one. When the line has no room for one of them, the last `ran-N` stays, which
 * has the same effect. A disk with no menu slot gets no check.
 */
static void arm_kept(const uint8_t *env)
{
    static struct kept k;
    static char was[LEFT_MAX];
    struct bootslot_env_change change = {CHECK_KEY, NULL};
    char state[16], armed[16];
    const char *p;
    int run = 1, full = 0;

    if (!bs.have_menu || menu_load() != 0) {
        return;
    }
    (void)env_value(env, CHECK_KEY, state, sizeof(state));
    left_load(k.left);
    strcpy(was, k.left);
    kept_volumes(&k);
    if (sscanf(state, "armed-%d", &run) != 1 && sscanf(state, "ran-%d", &run) == 1) {
        run++;
    }
    if (k.list[0] != '\0' && (run < 1 || run > CHECKS_MAX)) {
        fprintf(stderr,
                "bootctl: recovery's check of %s did not end %d times; it is not armed "
                "again\n",
                k.list, CHECKS_MAX);
        for (p = k.list; *p != '\0'; p = list_next(p)) {
            full |= list_add(k.left, sizeof(k.left), p);
        }
        if (k.image[0] != '\0') {
            full |= list_add(k.left, sizeof(k.left), k.image_uuid);
        }
        k.list[0] = '\0';
        change.value = full ? state : NULL;
    }
    if (left_put(k.left) != 0) {
        return;
    }
    if (k.list[0] != '\0') {
        if (write_kept_menu(&k, run) != 0) {
            return;
        }
        snprintf(armed, sizeof(armed), "armed-%d", run);
        change.value = armed;
    } else if (strcmp(was, k.left) != 0 && menu_store() != 0) {
        return;
    }
    if (strcmp(state, change.value ? change.value : "") != 0 && env_change(&change, 1) != 0) {
        return;
    }
    if (k.list[0] != '\0') {
        printf("bootctl: booted: the last stop left something for e2fsck on %s; the next restart "
               "runs recovery's e2fsck -p first\n",
               k.list);
    }
}

/**
 * End a run of recovery's check that `arm_kept` armed, for recovery's init:
 * add the volumes of `list`, which the run left with faults, if any, to the
 * menu's line of them, and then remove CHECK_KEY. When one cannot be recorded
 * nothing is changed, so that the run counts as one that did not end and
 * CHECKS_MAX bounds it. Returns 0, or 1 having said why not.
 */
static int cmd_checked(const char *list)
{
    static char left[LEFT_MAX];
    struct bootslot_env_change change = {CHECK_KEY, NULL};
    const char *p;

    if ((list && !fsck_list_ok(list)) || open_slot() != 0) {
        return 1;
    }
    if (list) {
        if (menu_load() != 0) {
            return 1;
        }
        left_load(left);
        for (p = list; *p != '\0'; p = list_next(p)) {
            if (list_add(left, sizeof(left), p) != 0) {
                fprintf(stderr,
                        "bootctl: checked: more than %d volumes have faults; none of these is "
                        "recorded, and the check counts as one that did not end\n",
                        LEFT_MAX / (UUID_LEN + 1));
                return 1;
            }
        }
        if (left_put(left) != 0 || menu_store() != 0) {
            return 1;
        }
    }
    if (env_change(&change, 1) != 0) {
        return 1;
    }
    if (list) {
        printf("bootctl: checked: e2fsck -p left faults on %s; it is not run again for them\n",
               list);
    } else {
        printf("bootctl: checked: every volume is mended\n");
    }
    return 0;
}

/**
 * Remove `recordfail` from the environment block, as Ubuntu's boot does
 * with `grub-editenv unset recordfail`, so that the stub boots the saved
 * default again. Writes nothing when the block has no such line, which is
 * every boot but one after a candidate entry.
 *
 * On the fallback of a machine whose candidate has a root image the mark
 * stays, and the next boot is the fallback's again: the image did not come
 * up, and `fsck` and `return` decide whether it is tried again. A fallback
 * that boots the image itself, with the previous kernel, came up as any system
 * does, and its mark goes. On the image booted by the candidate
 * itself the record of a boot of another generation, the counts of the
 * fallback's returns and the time of recovery's last check, since the next
 * fault is a new one, go with the mark in one write, and then that check's
 * block in the menu. `env` is the block. Returns 0, or 1 having said why not.
 */
static int clear_mark(const uint8_t *env)
{
    static const char *const passed[] = {RETURNS_KEY, REPAIRS_KEY, TIME_KEY};
    struct bootslot_env_change changes[6] = {{"recordfail", NULL}};
    char value[BOOTSLOT_ENV_BYTES];
    int on_image = cmdline_has("rach2.slot=candidate") && cmdline_begins("rach2.rootimage=");
    int marked, n = 1;
    size_t i;

    marked = env_value(env, "recordfail", value, sizeof(value));
    if (marked && cmdline_has("rach2.slot=fallback") && !cmdline_begins("rach2.rootimage=") &&
        env_value(env, IMAGE_KEY, value, sizeof(value)) && value[0] != '\0') {
        printf("bootctl: booted: the candidate's root image did not come up; its mark stays, and "
               "the saved default boots the fallback\n");
        return 0;
    }
    if (on_image) {
        if (env_value(env, GENERATION_KEY, value, sizeof(value)) && value[0] == '\0') {
            changes[n++].key = GENERATION_KEY;
            changes[n++].key = RECORD_KEY;
        }
        for (i = 0; i < sizeof(passed) / sizeof(passed[0]); i++) {
            if (env_value(env, passed[i], value, sizeof(value))) {
                changes[n++].key = passed[i];
            }
        }
    }
    if ((marked || n > 1) && env_change(changes, n) != 0) {
        return 1;
    }
    if (marked) {
        printf("bootctl: booted: recordfail cleared; the next boot takes the saved default\n");
    }
    return on_image && forget_fsck() != 0 ? 1 : 0;
}

/** Whether `menu` has a command outside bootctl's whole blocks. */
static int menu_person(void)
{
    uint32_t at, p;

    for (at = 0; at < menu_len; at = menu_next(at)) {
        if (menu_at(at, TRIAL_BEGIN) || menu_at(at, FSCK_BEGIN)) {
            at = menu_line(at, menu_at(at, TRIAL_BEGIN) ? TRIAL_END : FSCK_END);
            continue;
        }
        for (p = at; p < menu_len && isblank(menu[p]); p++) {
        }
        if (p < menu_len && menu[p] != '#' && menu[p] != '\r' && menu[p] != '\n') {
            return 1;
        }
    }
    return 0;
}

/**
 * Make the kept copy one of the menu that this boot came up with, when that is
 * whole, as after a write by an older version of this tool or by another
 * program. A menu with nothing of a person's gets none until a command writes
 * it. One that has something to note leaves the copy there was. Says why when
 * the copy is not made.
 */
static void menu_keep(void)
{
    if (!bs.have_menu || menu_read() != 0 || damaged || note_count > 0 || menu_len != slot_len ||
        memcmp(menu, slot_text, slot_len) != 0 || (bs.have_spare != 1 && !menu_person()) ||
        spare_ready() != 0 || bs.have_spare != 1) {
        return;
    }
    if (bootslot_write_menu(&bs, menu, menu_len, errbuf, sizeof(errbuf)) != 0) {
        fprintf(stderr, "bootctl: %s\n", errbuf);
    }
}

/**
 * Note that this boot has come up: put a damaged menu right (`open_slot`),
 * clear the mark of a failed boot (`clear_mark`), have the next restart mend
 * what this boot's mounts kept for e2fsck (`arm_kept`), and keep a copy of the
 * menu (`menu_keep`). Returns 0, or 1 having said why the mark stays; a check
 * that could not be armed is said and fails nothing, since the system runs and
 * its next boot tries again.
 */
static int cmd_booted(void)
{
    static uint8_t env[BOOTSLOT_ENV_BYTES];
    int rc;

    if (open_slot() != 0 || env_load(env) != 0) {
        return 1;
    }
    rc = clear_mark(env);
    if (cmdline_has("rach2.slot=candidate") || cmdline_has("rach2.slot=fallback")) {
        arm_kept(env);
    }
    menu_keep();
    return rc;
}

/* The program that checks the root image's file system on the fallback. */
#define E2FSCK_PROGRAM "/sbin/e2fsck"

/**
 * Whether the file system in the file `path` waits for e2fsck: its error bit
 * is set, as the kernel leaves one whose check at the mount met a fault, its
 * superblock has a wrong checksum, which a power cut in its write leaves, or
 * its journal is still to be replayed, as it stays when the replay fails. A
 * cut before the replay leaves the same mark, and the replay e2fsck then does
 * is the one the kernel would have done. Returns 0 for a file that does not
 * read or holds no ext2, ext3 or ext4.
 */
static int image_damaged(const char *path)
{
    uint8_t sb[EXTSUPER_BYTES];

    return volume_super(path, sb) &&
           (extsuper_unclean(sb) & (EXTSUPER_ERRORS | EXTSUPER_JOURNAL | EXTSUPER_TORN)) != 0;
}

/**
 * Run `e2fsck -p` on the file `path` and wait for it. Returns its exit
 * status, or -1 when it did not run or a signal ended it.
 */
static int check_image(const char *path)
{
    int status;
    pid_t pid;

    fflush(NULL);
    pid = fork();
    if (pid < 0) {
        return -1;
    }
    if (pid == 0) {
        execl(E2FSCK_PROGRAM, "e2fsck", "-p", path, (char *)NULL);
        _exit(127);
    }
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            return -1;
        }
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/**
 * Check the root image that did not come up, and let the candidate boot it
 * again when the check mended it; the caller restarts the machine on 0.
 *
 * init runs this on the fallback, after it has found no volume that recovery
 * must check at once, so the data partition is mounted writable on /data. One
 * with a journal is so with its error bit set too, which the kernel never
 * checks, and what set it may have stopped the image: when `booted` has armed
 * recovery's check for the next restart, the machine restarts for it, and the
 * image is tried after it, RETURNS_MAX times at most as after `fsck`. A cut
 * can leave the image's own file system with a fault the kernel's check stops
 * at, which sets its error bit and mounts it read-only, or with a journal that
 * does not replay or a superblock cut short, which the kernel refuses. `e2fsck
 * -p` mends any of the three in the file. It is done REPAIRS_MAX times between
 * two boots that came up, whatever checks of the partition came before it: a
 * system that breaks its image at each boot stays on the fallback after the
 * second.
 * Returns 0, or 1 when the machine is to stay, having said why unless the
 * candidate has no image or its last boot came up.
 */
static int cmd_return(void)
{
    static uint8_t env[BOOTSLOT_ENV_BYTES];
    char value[BOOTSLOT_ENV_BYTES], path[ROOT_IMAGE_MAX + sizeof(DATA_POINT)];
    struct bootslot_env_change changes[4];
    struct failed_image f;
    const char *colon;
    int status;

    if (open_slot() != 0 || env_load(env) != 0 || !image_failed(env, &f)) {
        return 1;
    }
    (void)env_value(env, IMAGE_KEY, value, sizeof(value));
    colon = strstr(value, ":/");
    if (!colon || strlen(value) > ROOT_IMAGE_MAX) {
        fprintf(stderr, "bootctl: return: %s=%s is not SPEC:/PATH\n", IMAGE_KEY, value);
        return 1;
    }
    if (f.returns < RETURNS_MAX && env_value(env, CHECK_KEY, path, sizeof(path)) &&
        strncmp(path, "armed-", 6) == 0) {
        if (env_change(changes, return_changes(changes, RETURNS_KEY, f.returns, &f)) != 0) {
            return 1;
        }
        printf("bootctl: return: the candidate boots its root image again after the check, time "
               "%d of %d\n",
               f.returns + 1, RETURNS_MAX);
        return 0;
    }
    snprintf(path, sizeof(path), "%s%s", DATA_POINT, colon + 1);
    if (f.repairs >= REPAIRS_MAX || !image_damaged(path)) {
        fprintf(stderr,
                "bootctl: return: the root image did not come up, and %s; the fallback stays, and "
                "`bootctl trial candidate` boots the image once\n",
                f.repairs >= REPAIRS_MAX ? "it was mended already"
                                         : "its file system waits for no check");
        return 1;
    }
    status = check_image(path);
    if (status != 0 && status != 1) {
        fprintf(stderr, "bootctl: return: e2fsck -p of %s: status %d; the fallback stays\n", path,
                status);
        return 1;
    }
    if (env_change(changes, return_changes(changes, REPAIRS_KEY, f.repairs, &f)) != 0) {
        return 1;
    }
    printf("bootctl: return: %s is mended; the candidate boots it again\n", path);
    return 0;
}

/* Linux's BLKGETSIZE64, a block device's size in bytes, where the headers
 * lack it. */
#ifndef BLKGETSIZE64
#define BLKGETSIZE64 _IOR(0x12, 114, size_t)
#endif
/* Linux's HDIO_GETGEO and its `struct hd_geometry`, which musl does not
 * declare. Its `start` is the node's first sector on the disk. */
#define HDIO_GETGEO 0x0301
struct hd_geometry {
    unsigned char heads;
    unsigned char sectors;
    unsigned short cylinders;
    unsigned long start;
};

static uint8_t core[GRUBSLOT_MAX_IMAGE_SECTORS * BOOTSLOT_SECTOR];
static uint8_t back[BOOTSLOT_SECTOR];

/* An open `/dev/grubcore` and the disk LBA its byte 0 is at. */
struct grubcore {
    int fd;
    uint32_t first;
};

/**
 * Lay out the window an open `/dev/grubcore` covers, from what the kernel
 * says of it: its first sector on the disk by `HDIO_GETGEO`, as `fdisk` reads a
 * partition's, and its length by `BLKGETSIZE64`. The entry sector's blocklist
 * is not consulted; it is what the window is used to judge. Returns 0, or -1
 * having said why not.
 */
static int grubcore_window(int fd, struct grubslot_window *w)
{
    struct hd_geometry geo;
    uint64_t bytes = 0;

    if (ioctl(fd, HDIO_GETGEO, &geo) != 0 || ioctl(fd, BLKGETSIZE64, &bytes) != 0) {
        fprintf(stderr, "bootctl: the kernel did not say where /dev/grubcore is: %s\n",
                strerror(errno));
        return -1;
    }
    if (grubslot_window((uint64_t)geo.start, bytes / BOOTSLOT_SECTOR, w, errbuf, sizeof(errbuf)) !=
        0) {
        fprintf(stderr, "bootctl: %s\n", errbuf);
        return -1;
    }
    return 0;
}

/**
 * Read or write one sector of an open `/dev/grubcore` at a disk LBA.
 *
 * `grubslot_install` names sectors by their LBA on the disk, as the blocklist
 * does; the window's byte 0 is its first sector, so an LBA before that one is
 * outside it and fails here, and one past its end fails in the kernel.
 * Returns 0, or -1.
 */
static int grubcore_io(void *ctx, uint32_t lba, uint8_t *buf, int writing)
{
    const struct grubcore *g = (const struct grubcore *)ctx;

    if (lba < g->first || lseek(g->fd, (off_t)(lba - g->first) * BOOTSLOT_SECTOR, SEEK_SET) < 0) {
        return -1;
    }
    if (writing) {
        return write(g->fd, buf, BOOTSLOT_SECTOR) == BOOTSLOT_SECTOR ? 0 : -1;
    }
    return read(g->fd, buf, BOOTSLOT_SECTOR) == BOOTSLOT_SECTOR ? 0 : -1;
}

/**
 * Replace GRUB's core image, writing the tail that is not in use.
 *
 * The window is where the kernel publishes `/dev/grubcore`: the post-MBR gap of
 * an MBR disk, the BIOS boot partition of a GPT disk. The order is what makes
 * the replacement safe. The image goes into the inactive tail, the whole tail
 * is read back and compared, and only then is the window's first sector, the
 * entry sector, rewritten to point at it. A failure anywhere before that last
 * sector leaves the old entry sector and the old tail selected, and the machine
 * boots as it did. Sector 0 is outside the window, so neither the partition
 * table nor the boot code's pointer to the entry sector is ever written.
 *
 * What remains is one sector. A torn or bad write to the entry sector makes
 * GRUB unreachable, and recovery cannot help because GRUB is what loads it.
 * Nothing here defends against that: the exposure is a single sector written
 * after the replacement has been verified, and removing it would take
 * something below GRUB that this machine does not have. Returns 0, or 1
 * having said why not.
 */
static int cmd_grub(const char *path)
{
    FILE *f;
    size_t size;
    uint32_t sectors, target;
    struct grubslot_window w;
    struct grubcore g;
    int rc;

    f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "bootctl: cannot open '%s'\n", path);
        return 1;
    }
    size = fread(core, 1, sizeof(core), f);
    if (ferror(f)) {
        fclose(f);
        fprintf(stderr, "bootctl: reading '%s' failed\n", path);
        return 1;
    }
    if (size == sizeof(core) && fgetc(f) != EOF) {
        fclose(f);
        fprintf(stderr, "bootctl: '%s' does not fit a tail slot\n", path);
        return 1;
    }
    fclose(f);
    if (grubslot_prepare(core, (uint32_t)sizeof(core), (uint32_t)size, &sectors, errbuf,
                         sizeof(errbuf)) != 0) {
        fprintf(stderr, "bootctl: '%s': %s\n", path, errbuf);
        return 1;
    }

    /* The tail slot is on the medium before the entry sector names it. */
    g.fd = open("/dev/grubcore", O_RDWR | O_DSYNC);
    if (g.fd < 0) {
        fprintf(stderr, "bootctl: this machine has no boot loader window (no /dev/grubcore)\n");
        return 1;
    }
    if (grubcore_window(g.fd, &w) != 0) {
        close(g.fd);
        return 1;
    }
    if (sectors - 1u > w.tail) {
        close(g.fd);
        fprintf(stderr,
                "bootctl: '%s' is %u sectors and a tail slot of this window holds %u "
                "after the entry sector: the core image does not fit a tail slot\n",
                path, (unsigned)sectors, (unsigned)w.tail);
        return 1;
    }
    g.first = w.entry;
    rc =
        grubslot_install(&w, &g, grubcore_io, core, sectors, back, &target, errbuf, sizeof(errbuf));
    close(g.fd);
    if (rc != 0) {
        fprintf(stderr, "bootctl: %s\n", errbuf);
        return 1;
    }
    printf("bootctl: installed: %u sectors of boot loader in the tail at LBA %u; "
           "the entry sector at LBA %u now points there\n",
           (unsigned)sectors, (unsigned)target, (unsigned)w.entry);
    return 0;
}

/** Print the usage lines on standard error. */
static void usage(void)
{
    fprintf(stderr, "usage: bootctl status\n");
    fprintf(stderr, "       bootctl kernel <file>\n");
    fprintf(stderr, "       bootctl config <file>\n");
    fprintf(stderr, "       bootctl check-config <file|->\n");
    fprintf(stderr, "       bootctl grub <file>\n");
    fprintf(stderr, "       bootctl commit\n");
    fprintf(stderr, "       bootctl trial <entry>\n");
    fprintf(stderr, "       bootctl cancel\n");
    fprintf(stderr, "       bootctl fallback\n");
    fprintf(stderr, "       bootctl env <key> [value]\n");
    fprintf(stderr, "       bootctl rootimage <spec>:<path>\n");
    fprintf(stderr, "       bootctl image [<spec>:<path>|none]\n");
    fprintf(stderr, "       bootctl generation [candidate|fallback|none]\n");
    fprintf(stderr, "       bootctl booted\n");
    fprintf(stderr, "       bootctl return\n");
    fprintf(stderr, "       bootctl checked [<uuid>[,<uuid>...]]\n");
    fprintf(stderr, "       bootctl fsck <uuid>[,<uuid>...]\n");
    fprintf(stderr, "       bootctl mend\n");
    fprintf(stderr, "       bootctl --target <partition> <command> ...\n");
}

/**
 * Resolve the command line and run the verb it names. Returns the verb's
 * status, or 1 after the usage lines for a line that names no verb.
 *
 * Kernel installation requires a recognized `rach2.slot=` token; commit
 * requires `rach2.slot=candidate`. Boot-partition commands require readable
 * `/proc/cmdline` and use `/dev/bootpart` unless `--target` selects another
 * partition. GRUB replacement uses `/dev/grubcore`.
 *
 * The kernel selects the boot disk from `rach2.boot=`, otherwise from an
 * identity-selected root, otherwise from disk 0. `--target` selects another
 * boot partition for this invocation; `grub` and `commit` do not accept it,
 * since both act on the booted disk: `grub` writes through `/dev/grubcore`,
 * the booted disk's boot loader window, and `commit` accepts the running
 * kernel, which came from the booted disk. Either would act on one disk while
 * reporting the other.
 */
int main(int argc, char **argv)
{
    const char *arg;
    const char *arg2;

    if (argc >= 3 && strcmp(argv[1], "--target") == 0) {
        boot_partition = argv[2];
        argv[2] = argv[0];
        argv += 2;
        argc -= 2;
        if (argc >= 2 && (strcmp(argv[1], "grub") == 0 || strcmp(argv[1], "commit") == 0)) {
            fprintf(stderr,
                    "bootctl: --target does not take '%s': it acts on the disk this "
                    "machine booted from\n",
                    argv[1]);
            return 1;
        }
    }

    switch (bootverb_parse(argc, argv, &arg, &arg2)) {
    case BOOTVERB_STATUS:
        return cmd_status();
    case BOOTVERB_COMMIT:
        return cmd_commit();
    case BOOTVERB_CANCEL:
        return cmd_cancel();
    case BOOTVERB_FALLBACK:
        return cmd_fallback();
    case BOOTVERB_KERNEL:
        return cmd_kernel(arg);
    case BOOTVERB_CONFIG:
        return cmd_config(arg, 0);
    case BOOTVERB_CHECK_CONFIG:
        return cmd_config(arg, 1);
    case BOOTVERB_GRUB:
        return cmd_grub(arg);
    case BOOTVERB_TRIAL:
        return cmd_trial(arg);
    case BOOTVERB_ENV:
        return cmd_env(arg, arg2);
    case BOOTVERB_ROOTIMAGE:
        return cmd_rootimage(arg);
    case BOOTVERB_IMAGE:
        return cmd_image(arg);
    case BOOTVERB_GENERATION:
        return cmd_generation(arg);
    case BOOTVERB_BOOTED:
        return cmd_booted();
    case BOOTVERB_RETURN:
        return cmd_return();
    case BOOTVERB_FSCK:
        return cmd_fsck(arg);
    case BOOTVERB_CHECKED:
        return cmd_checked(arg);
    case BOOTVERB_MEND:
        return cmd_mend();
    default:
        break;
    }

    if (argc >= 2 && !bootverb_known(argv[1])) {
        fprintf(stderr, "bootctl: not a command this tool takes: '%s'\n", argv[1]);
    }
    usage();
    return 1;
}
