/**
 * Verify that a modification takes the set-id bits away, and that exec's grant
 * and the clear read the same bit the same way.
 *
 * The rule under test has two halves that POSIX gives different privilege
 * rules, and the probe's job is to keep them apart. A write or a truncate
 * disarms a file unless the caller is privileged, which is the CAP_FSETID
 * analogue: without it any root process would silently disarm `/bin/su` by
 * rewriting it. A chown disarms it whoever asks, which is why `cp` and
 * `install` chown before they chmod. The assertion that separates the two is
 * the root parent's own chown: the same identity that was just exempted from
 * the write clear is not exempt here.
 *
 * Linux requires ownership of a setuid file when chown(-1, -1) would clear
 * its mode. The uid-1000 child checks EPERM and an untouched mode on the
 * root-owned file. Setgid on a file goes with group-execute, or when the
 * caller is outside the group and lacks privilege. A directory keeps both
 * bits on chown.
 *
 * The escalation needs a program and not just a mode, so the probe makes one:
 * the root parent copies the staged `/suidhelper` byte for byte to
 * `mp_sgid0`, which keeps the fixture out of the manifest and out of the
 * set-id allowlist (tools/inspect/setid.allow). It is chmod'd 02700 and
 * chowned `1000:0`, in that order, and the mode must survive the chown:
 * 02700 has no group-execute, so the clear spares its setgid bit. A uid-1000
 * child rewrites a byte of the copy, clearing setgid because the child is
 * outside its group, and a grandchild execs it with
 * `suidhelper`'s `plain` scenario, which exits 0 only if all three uids and
 * all three gids read 1000 and AT_SECURE is 0. The same child then chmods
 * the copy 02710 and stats it back at 0710, because an unprivileged caller
 * who is not in the file's group may not store setgid on a non-directory;
 * that is the half no write clear can reach, since the mode needs no write
 * to appear. `/suidhelper.sgid` (02755:0:5) is the paired positive that
 * `suidprobe` requires in the same image, so the narrowed grant is checked
 * in both directions.
 *
 * Every fixture is minted and removed here, not staged. The probes share one
 * boot, and a probe that disarmed `suidprobe`'s staged fixtures would pass
 * by breaking a later probe's premise.
 *
 * Every operation's return value is checked before its mode is asserted, and
 * every wait checks WIFEXITED before WEXITSTATUS: a signal death has the
 * signal in the low bits and would otherwise decode as exit 0, scoring a
 * crashed child as a passing one. Prints "MODEPROBE OK" and exits 0 only when
 * every case passed; any failure names the step and the answer it got, and
 * exits 1. Writes etude's report records (probe_report.h) for the case
 * ETUDE_CASE names, an assertion for each check `checks` lists, and the
 * branch `dir`, `given` when an argument names a directory to enter and
 * `none`, without `enter-dir`, when none does; a failure, the children's
 * included, leaves the checks after it not run.
 * Freestanding; direct system calls (probe.h).
 *
 * Needs: to start as root, which it uses to empty its own supplementary group
 * list before anything else; a child that drops to uid 1000 with root's group
 * 0 still in that list is in the group of a file owned 1000:0, and the kernel
 * is then right to let it store setgid, which one row forbids. It also
 * needs a writable directory to work in, on a file system with ROOM_BYTES
 * free to a process without privilege, since the uid-1000 child's write that
 * grows a file takes a block ext2 does not give it from the reserved ones,
 * and `/suidhelper` to exec. A failed run removes its fixtures too. The
 * fixtures are made in the working directory, and the optional first argument
 * names one to enter first, so the same rows run on the boot root, on an ext2
 * root and inside a mounted volume.
 *
 * A native run (probe_args.h) gives `ids=OLD:NEW,...`, whose id for 1000
 * stands for it in every row, since 1000 is an account of the machine, and
 * passes it on to the helper's `plain` scenario; and `helper=PATH`, the
 * helper staged in its workspace, in place of `/suidhelper`. Without them
 * the rows use 1000 and `/suidhelper`.
 */

#include "probe.h"
#include "probe_args.h"
#include "probe_report.h"

typedef unsigned int u32;

#define STDOUT 1

#define O_RDONLY    0
#define O_WRONLY    1
#define O_TRUNC     01000
#define O_DIRECTORY 0200000

/* The chown sentinel that keeps a field: (uid_t)-1 as an unsigned word. */
#define KEEP 0xFFFFFFFFu

#define EPERM 1

/* Linux wait-status decode: a normal exit has the low 7 bits clear and the
 * code in bits 8-15; a signal death has the signal in the low 7 bits. */
#define WIFEXITED(s)   (((s) & 0x7F) == 0)
#define WEXITSTATUS(s) (((s) >> 8) & 0xFF)

/* The root parent's own fixtures, all root-owned. */
#define ROOTSUID "mp_root"  /* the 04755 baseline and the write exemption */
#define CHOWNED  "mp_chown" /* chowned away, so the bit must go */
#define DIRSUID  "mp_dir"   /* a directory keeps what a file loses */
#define NOCHG    "mp_nochg" /* the no-change chown a uid-1000 child asks for */

/* The relocation pair, minted back to back and in this order (see _start). */
#define GROW    "mp_grow"
#define BLOCKER "mp_block"

/* Given to uid 1000, which then modifies each one itself. */
#define INPLACE "mp_wr"
#define TRUNCME "mp_trunc"
#define CREATME "mp_creat"
#define SGIDX   "mp_sgid"    /* 02755: group-execute, so setgid goes */
#define SGIDNOX "mp_sgid645" /* 02645: other-execute only, so setgid stays */
#define PLAIN   "mp_plain"   /* 0755: the control */

/* The same rules through a descriptor. `fchown` reaches the same plan by the
 * other dispatch path, and a plan wired into one path only passes every row
 * above and fails these. */
#define FDIRSUID "mp_fdir"     /* a directory keeps its bits through fchown */
#define FCHOWNED "mp_fchown"   /* a file loses them */
#define FSGIDX   "mp_fsgid"    /* 02755: group-execute, so setgid goes */
#define FSGIDNOX "mp_fsgid645" /* 02645: no group-execute, so setgid stays */
#define FNOCHG   "mp_fnochg"   /* the no-change fchown a uid-1000 child asks */

/* The two answers an unprivileged owner gets: a group it may move the file
 * into, and an owner it may not. */
#define GIVEGRP "mp_grp"    /* 1000:0, armed; the child moves the group */
#define REFUSED "mp_refuse" /* 1000:1000, armed; its chown to uid 0 fails */

/* The escalation: a runnable copy of the staged helper, owned 1000:0. */
#define SGID0 "mp_sgid0"

/* The uid and gid that stand for 1000, which `ids` may map. */
static u32 user;

/* Bigger than one node header (357 bytes), so a write of this size can never
 * fit in the slack a `creat` left behind and must resize the node. */
#define GROW_BYTES 1024

/* The prefill every fixture the child writes in place starts with, comfortably
 * larger than the child's own 8-byte write. */
#define FILL_BYTES 64

/* What the fixtures take, with room to spare: some 22 blocks of 4 KiB, one
 * for each of the sixteen files with bytes and the two directories, and the
 * rest for the helper's copy. */
#define ROOM_BYTES (128u * 1024u)

/** The length of the string `s`. */
static u32 slen(const char *s)
{
    u32 n = 0;

    while (s[n]) {
        n++;
    }
    return n;
}

/** Write `s` to standard output. */
static void puts_(const char *s)
{
    syscall3(SYS_WRITE, STDOUT, (long)s, (int)slen(s));
}

/** Print a signed decimal, so a failing line has the answer it got. */
static void putd(int v)
{
    char buf[13];
    int i = 12;
    unsigned int u = (v < 0) ? (unsigned int)(-v) : (unsigned int)v;

    buf[i] = '\0';
    do {
        buf[--i] = (char)('0' + (u % 10u));
        u /= 10u;
    } while (u != 0u);
    if (v < 0) {
        buf[--i] = '-';
    }
    puts_(&buf[i]);
}

/** Print an unsigned octal with a leading zero: the only readable shape for
 * a mode. */
static void puto(u32 v)
{
    char buf[13];
    int i = 12;

    buf[i] = '\0';
    do {
        buf[--i] = (char)('0' + (v & 7u));
        v >>= 3;
    } while (v != 0u);
    buf[--i] = '0';
    puts_(&buf[i]);
}

/* The checks, one assertion each, in the order the probe makes them, and
 * the step each prints when it fails. The steps of `mint`, `copy_file`,
 * `run_helper`, `stat_path` and the removals are not here: they belong to
 * the check after the last one that held, as do `FIXTURES`, `COPY_HELPER`
 * and `REMOVE_FIXTURES`, which name them. */
enum {
    ENTER_DIR,
    EMPTY_GROUPS,
    ROOM,
    MINT_GROW,
    CLOSE_GROW,
    MINT_BLOCKER,
    CLOSE_BLOCKER,
    GIVE_GROW,
    ARM_GROW,
    GROW_MODE,
    FIXTURES,
    MINT_DIR,
    ARM_DIR,
    DIR_MODE,
    MINT_FDIR,
    ARM_FDIR,
    FDIR_MODE,
    BASELINE,
    WRITE_ROOT,
    ROOT_WRITE_KEEPS,
    CHOWN_AWAY,
    CHOWN_CLEARS,
    CHOWN_OWNER,
    CHOWN_DIR,
    CHOWN_DIR_KEEPS,
    OPEN_FCHOWN,
    FCHOWN_AWAY,
    CLOSE_FCHOWN,
    FCHOWN_CLEARS,
    FCHOWN_OWNER,
    OPEN_FDIR,
    FCHOWN_DIR,
    CLOSE_FDIR,
    FCHOWN_DIR_KEEPS,
    FCHOWN_DIR_OWNER,
    OPEN_FSGID,
    FCHOWN_FSGID,
    CLOSE_FSGID,
    FCHOWN_SGID_CLEARS,
    FCHOWN_SGID_OWNER,
    OPEN_FSGID645,
    FCHOWN_FSGID645,
    CLOSE_FSGID645,
    FCHOWN_SGID645_KEEPS,
    FCHOWN_SGID645_OWNER,
    USER_CHILD,
    USER_DROP_GIDS,
    USER_DROP_UIDS,
    NOCHG_CHOWN,
    NOCHG_KEEPS,
    SAMEIDS_CHOWN,
    SAMEIDS_KEEPS,
    WRITE_INPLACE,
    INPLACE_CLEARS,
    WRITE_GROW,
    GROW_CLEARS,
    GROW_SIZE,
    OPEN_TRUNC,
    CLOSE_TRUNC,
    TRUNC_CLEARS,
    TRUNC_SIZE,
    CREAT_EXISTING,
    CLOSE_CREAT,
    CREAT_CLEARS,
    CREAT_SIZE,
    WRITE_SGID,
    SGID_CLEARS,
    CHMOD_SGID,
    CHMOD_SGID_KEEPS,
    WRITE_SGID645,
    SGID645_KEEPS,
    WRITE_PLAIN,
    PLAIN_KEPT,
    OPEN_FNOCHG,
    FNOCHG_FCHOWN,
    FNOCHG_KEEPS,
    FNOCHG_OWNER,
    FNOCHG_TIMES,
    FSAMEIDS_FCHOWN,
    FSAMEIDS_KEEPS,
    FSAMEIDS_TIMES,
    CLOSE_FNOCHG,
    GIVE_GROUP,
    GROUP_CLEARS,
    GROUP_STORED,
    REFUSE_CHOWN,
    REFUSE_KEEPS,
    REFUSE_OWNER,
    REFUSE_TIMES,
    COPY_HELPER,
    ARM_COPY,
    GIVE_COPY,
    COPY_KEEPS,
    ESC_CHILD,
    ESC_DROP_GIDS,
    ESC_DROP_UIDS,
    OPEN_COPY,
    READ_COPY,
    CLOSE_COPY,
    REOPEN_COPY,
    REWRITE_COPY,
    CLOSE_REWRITTEN,
    COPY_WRITE_KEEPS,
    EXEC_02700,
    CHMOD_02710,
    CHMOD_02710_STRIPS,
    EXEC_0710,
    REMOVE_FIXTURES,
    CHECKS
};

static const struct {
    const char *id;
    const char *text;
} checks[CHECKS] = {
    {"enter-dir", "enter the directory named on the command line"},
    {"empty-groups", "empty the supplementary group list"},
    {"room", "the KiB free to an unprivileged user are fewer than the fixtures need"},
    {"mint-grow", "mint the relocation fixture"},
    {"close-grow", "close the relocation fixture"},
    {"mint-blocker", "mint the blocker behind it"},
    {"close-blocker", "close the blocker"},
    {"give-grow", "give the relocation fixture away"},
    {"arm-grow", "arm the relocation fixture"},
    {"grow-mode", "the relocation fixture did not take its mode"},
    {"fixtures", "mint the fixtures"},
    {"mint-dir", "mint the directory"},
    {"arm-dir", "arm the directory"},
    {"dir-mode", "the directory did not take its mode"},
    {"mint-fdir", "mint the descriptor's directory"},
    {"arm-fdir", "arm the descriptor's directory"},
    {"fdir-mode", "the descriptor's directory did not take its mode"},
    {"baseline", "the 04755 baseline"},
    {"write-root", "write as root"},
    {"root-write-keeps", "a privileged write took the bit"},
    {"chown-away", "chown a setuid file away"},
    {"chown-clears", "a chown kept setuid"},
    {"chown-owner", "a chown did not store the owner"},
    {"chown-dir", "chown the directory away"},
    {"chown-dir-keeps", "a chown took a directory's setuid"},
    {"open-fchown", "open the file to be chowned by descriptor"},
    {"fchown-away", "fchown a setuid file away"},
    {"close-fchown", "close the file chowned by descriptor"},
    {"fchown-clears", "an fchown kept setuid"},
    {"fchown-owner", "an fchown did not store the owner"},
    {"open-fdir", "open the directory to be chowned by descriptor"},
    {"fchown-dir", "fchown the directory away"},
    {"close-fdir", "close the directory chowned by descriptor"},
    {"fchown-dir-keeps", "an fchown took a directory's setuid"},
    {"fchown-dir-owner", "an fchown did not store a directory's owner"},
    {"open-fsgid", "open the 02755 file"},
    {"fchown-fsgid", "fchown the 02755 file away"},
    {"close-fsgid", "close the 02755 file"},
    {"fchown-sgid-clears", "an fchown kept setgid with group-execute"},
    {"fchown-sgid-owner", "an fchown did not store the 02755 file's owner"},
    {"open-fsgid645", "open the 02645 file"},
    {"fchown-fsgid645", "fchown the 02645 file away"},
    {"close-fsgid645", "close the 02645 file"},
    {"fchown-sgid645-keeps", "an fchown took setgid without group-execute"},
    {"fchown-sgid645-owner", "an fchown did not store the 02645 file's owner"},
    {"user-child", "the uid-1000 child"},
    {"user-drop-gids", "drop the gids"},
    {"user-drop-uids", "drop the uids"},
    {"nochg-chown", "chown(-1, -1) on a root-owned setuid file"},
    {"nochg-keeps", "a no-change chown disarmed the file"},
    {"sameids-chown", "chown(0, 0) on a root-owned setuid file"},
    {"sameids-keeps", "naming the ids it already had disarmed the file"},
    {"write-inplace", "write in place"},
    {"inplace-clears", "an in-place write kept setuid"},
    {"write-grow", "write past the node"},
    {"grow-clears", "a relocating write kept setuid"},
    {"grow-size", "the relocating write lost bytes"},
    {"open-trunc", "open with O_TRUNC"},
    {"close-trunc", "close the truncated file"},
    {"trunc-clears", "O_TRUNC kept setuid"},
    {"trunc-size", "O_TRUNC left bytes behind"},
    {"creat-existing", "creat an existing set-id file"},
    {"close-creat", "close the recreated file"},
    {"creat-clears", "creat kept setuid"},
    {"creat-size", "creat left bytes behind"},
    {"write-sgid", "write the 02755 file"},
    {"sgid-clears", "a write kept setgid with group-execute"},
    {"chmod-sgid", "chmod the 02755 file back"},
    {"chmod-sgid-keeps", "chmod took setgid from a caller inside the group"},
    {"write-sgid645", "write the 02645 file"},
    {"sgid645-keeps", "a write took setgid without group-execute"},
    {"write-plain", "write the plain file"},
    {"plain-kept", "a write disturbed a plain mode"},
    {"open-fnochg", "open the root-owned setuid file"},
    {"fnochg-fchown", "fchown(-1, -1) on a root-owned setuid file"},
    {"fnochg-keeps", "a no-change fchown disarmed the file"},
    {"fnochg-owner", "a no-change fchown moved the owner"},
    {"fnochg-times", "a no-change fchown moved the times"},
    {"fsameids-fchown", "fchown(0, 0) on a root-owned setuid file"},
    {"fsameids-keeps", "naming the ids it already had, through a descriptor, disarmed the file"},
    {"fsameids-times", "a no-change fchown by name moved the times"},
    {"close-fnochg", "close the root-owned setuid file"},
    {"give-group", "give a file its owner's group"},
    {"group-clears", "a permitted group change kept the set-id bits"},
    {"group-stored", "a permitted group change did not store the group"},
    {"refuse-chown", "give a file away as its unprivileged owner"},
    {"refuse-keeps", "a refused chown took the set-id bits"},
    {"refuse-owner", "a refused chown moved the owner"},
    {"refuse-times", "a refused chown moved the times"},
    {"copy-helper", "copy the staged helper"},
    {"arm-copy", "arm the helper copy"},
    {"give-copy", "give the helper copy away"},
    {"copy-keeps", "the chown took setgid without group-execute"},
    {"esc-child", "the escalation child"},
    {"esc-drop-gids", "drop the gids"},
    {"esc-drop-uids", "drop the uids"},
    {"open-copy", "open the copy to read a byte"},
    {"read-copy", "read a byte of the copy"},
    {"close-copy", "close the copy"},
    {"reopen-copy", "reopen the copy to write it back"},
    {"rewrite-copy", "rewrite a byte of the copy"},
    {"close-rewritten", "close the rewritten copy"},
    {"copy-write-keeps", "a write by a user outside the group kept setgid"},
    {"exec-02700", "exec the 02700 copy"},
    {"chmod-02710", "chmod the copy 02710"},
    {"chmod-02710-strips", "chmod stored setgid for a caller outside the group"},
    {"exec-0710", "exec the 02710 copy"},
    {"remove-fixtures", "remove the fixtures"},
};

/* The last check that held, an index of `checks`, or -1 before the first. */
static int at = -1;

/* Why a check was left out, or NULL for one that was made: the group list
 * is emptied only by root. */
static const char *skip_why[CHECKS];

/* Whether an argument named a directory to enter, the branch `dir`. */
static int dir_given;

/* In a child, the write end of the pipe on which it tells its parent the
 * check it reached; -1 in the parent. */
static int child_fd = -1;

/* The step of a child's failed check, which the parent reports for it. */
static const char *child_step;

/** Whether the strings `a` and `b` are equal. */
static int same(const char *a, const char *b)
{
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/** The check whose step is `step`: the last one that held, or the first of
 * the checks after it; -1 for a step that is no check's. */
static int find(const char *step)
{
    int i;

    if (at >= 0 && same(checks[at].text, step)) {
        return at;
    }
    for (i = at + 1; i < CHECKS; i++) {
        if (same(checks[i].text, step)) {
            return i;
        }
    }
    return -1;
}

/** Record that the check of `step`, if it is one, held. */
static void held(const char *step)
{
    int i = find(step);

    if (i >= 0) {
        at = i;
    }
}

/** In the process that began the report, report every check before `check`
 * as held, `check` as failed with `why`, those after it as not run, a check
 * left out as not run with its reason, and the report's end; with `check`
 * CHECKS, every check that was made held. `enter-dir` is in the branch
 * `given` alone. */
static void report_at(int check, const char *why)
{
    int i;

    if (report_ended || report_getpid() != report_owner) {
        return;
    }
    report_branch("dir", dir_given ? "given" : "none");
    for (i = 0; i < CHECKS; i++) {
        if (i == ENTER_DIR && !dir_given) {
            continue;
        }
        if (skip_why[i] != 0) {
            report_notrun(checks[i].id, skip_why[i]);
        } else if (i < check) {
            report_pass(checks[i].id);
        } else if (i == check) {
            report_fail(checks[i].id, why);
        } else {
            report_notrun(checks[i].id, "an earlier check failed");
        }
    }
    report_end();
}

/* Whether the probe has begun to make its fixtures, so that a name it finds
 * is its own. */
static int minting;

/** Remove whatever fixtures a failed run has made, in the process that made
 * them; a name that is not there is no failure. */
static void sweep(void)
{
    static const char *const files[] = {
        GROW,    BLOCKER, ROOTSUID, CHOWNED, NOCHG,    INPLACE, TRUNCME, CREATME, SGIDX,
        SGIDNOX, PLAIN,   FCHOWNED, FSGIDX,  FSGIDNOX, FNOCHG,  GIVEGRP, REFUSED, SGID0,
    };
    int i;

    if (!minting || report_getpid() != report_owner) {
        return;
    }
    for (i = 0; i < (int)(sizeof(files) / sizeof(files[0])); i++) {
        syscall3(SYS_UNLINK, (long)files[i], 0, 0);
    }
    syscall3(SYS_RMDIR, (long)DIRSUID, 0, 0);
    syscall3(SYS_RMDIR, (long)FDIRSUID, 0, 0);
}

/** End the process at the failed step `step`, a check's or one inside the
 * check after the last that held: a child tells its parent which check
 * failed, and the process that began the report reports it and removes the
 * fixtures. Exits 1. */
static void stop(const char *step)
{
    int i = child_step != 0 ? -1 : find(step);

    if (i < 0) {
        i = at + 1 < CHECKS ? at + 1 : CHECKS - 1;
    }
    if (child_fd >= 0) {
        syscall3(SYS_WRITE, child_fd, (long)&i, (int)sizeof(i));
    }
    report_at(i, child_step != 0 ? child_step : step);
    sweep();
    syscall1(SYS_EXIT, 1);
}

/** End a child whose rows held: tell its parent the last check that held,
 * and exit 0. */
static void child_done(void)
{
    if (child_fd >= 0) {
        syscall3(SYS_WRITE, child_fd, (long)&at, (int)sizeof(at));
    }
    syscall1(SYS_EXIT, 0);
}

/** Print "MODEPROBE FAIL: ", the step and the answer it got, and exit 1. */
static void fail(const char *step, int got)
{
    puts_("MODEPROBE FAIL: ");
    puts_(step);
    puts_(" (got ");
    putd(got);
    puts_(")\n");
    stop(step);
}

/** Fail at `step` unless the answer `got` is exactly `want`: an errno, not
 * merely a sign. */
static void want_eq(const char *step, int got, int want)
{
    if (got != want) {
        fail(step, got);
    }
    held(step);
}

/** Fail at `step` unless the call succeeded, which for open is a descriptor
 * and not just 0. */
static void want_ok(const char *step, int got)
{
    if (got < 0) {
        fail(step, got);
    }
    held(step);
}

/* The one stat buffer: the kernel writes it, the readers below read it. */
static char statbuf[KSTAT_SIZE];

/** stat(2) of `path` into `statbuf`; fail when it does not succeed. */
static void stat_path(const char *path)
{
    int rc = syscall3(SYS_STAT, (long)path, (long)statbuf, 0);

    if (rc != 0) {
        fail("stat64 of a fixture", rc);
    }
}

/** Assert the stored 07777 mode of `path`, always through a fresh path
 * lookup: a clear applied to a stale node pointer after a relocating write
 * leaves the real node untouched, and only a re-resolve can see that. */
static void want_mode(const char *step, const char *path, u32 mode)
{
    u32 got;

    stat_path(path);
    got = *(u32 *)(statbuf + KSTAT_MODE) & 07777u;
    if (got != mode) {
        puts_("MODEPROBE FAIL: ");
        puts_(step);
        puts_(" (mode ");
        puto(got);
        puts_(" not ");
        puto(mode);
        puts_(")\n");
        stop(step);
    }
    held(step);
}

/** Fail unless the working directory's file system has ROOM_BYTES free to a
 * process without privilege; the answer printed is the KiB it has. */
static void want_room(void)
{
    static unsigned long st[KSTATFS_SIZE / sizeof(unsigned long)];
    const char *step = checks[ROOM].text;
    unsigned long long blocks;
    u32 block;
    long rc = probe_statfs(".", st);

    if (rc != 0) {
        fail("statfs of the working directory", (int)rc);
    }
    block = *(u32 *)((char *)st + KSTATFS_BSIZE);
    blocks = *(unsigned long long *)((char *)st + KSTATFS_BAVAIL);
    if (blocks < ROOM_BYTES && (u32)blocks * (block / 512u) < ROOM_BYTES / 512u) {
        fail(step, (int)((u32)blocks * (block / 512u) / 2u));
    }
    held(step);
}

/* The stored times of the last stat, for the rows whose chown must fail
 * without changing either time. */
static unsigned long kept_mtime;
static unsigned long kept_mtime_ns;
static unsigned long kept_ctime;
static unsigned long kept_ctime_ns;

/** Wait until the clock has left the second the times were stamped in, so
 * that a call which wrongly stores the time of day is caught: ext2 keeps
 * whole seconds, and a store inside the same second would read back
 * unchanged. */
static void sleep_past_second(void)
{
    long ts[2];

    ts[0] = 1;
    ts[1] = 100000000u; /* 1.1 s */
    /* interval: the clock must leave the second the times were stamped in */
    syscall3(SYS_NANOSLEEP, (long)ts, 0, 0);
}

/** Keep the stored times of `path` in the kept_ variables, then sleep past
 * the second they were stamped in. */
static void keep_times(const char *path)
{
    stat_path(path);
    kept_mtime = *(unsigned long *)(statbuf + KSTAT_MTIME);
    kept_mtime_ns = *(unsigned long *)(statbuf + KSTAT_MTIME_NSEC);
    kept_ctime = *(unsigned long *)(statbuf + KSTAT_CTIME);
    kept_ctime_ns = *(unsigned long *)(statbuf + KSTAT_CTIME_NSEC);
    sleep_past_second();
}

/** Fail at `step` unless the stored times of `path` are the ones keep_times
 * kept; the answer printed is the status time's seconds. */
static void want_times_kept(const char *step, const char *path)
{
    stat_path(path);
    if (*(unsigned long *)(statbuf + KSTAT_MTIME) != kept_mtime ||
        *(unsigned long *)(statbuf + KSTAT_MTIME_NSEC) != kept_mtime_ns ||
        *(unsigned long *)(statbuf + KSTAT_CTIME) != kept_ctime ||
        *(unsigned long *)(statbuf + KSTAT_CTIME_NSEC) != kept_ctime_ns) {
        fail(step, (int)*(unsigned long *)(statbuf + KSTAT_CTIME));
    }
    held(step);
}

/** Fail at `step` unless `path` is owned by `uid`:`gid`, which a chown row
 * must assert as well as the mode: a path that stored only the mode would
 * pass a row that reads the mode alone. */
static void want_owner(const char *step, const char *path, u32 uid, u32 gid)
{
    stat_path(path);
    if (*(u32 *)(statbuf + KSTAT_UID) != uid) {
        fail(step, (int)*(u32 *)(statbuf + KSTAT_UID));
    }
    if (*(u32 *)(statbuf + KSTAT_GID) != gid) {
        fail(step, (int)*(u32 *)(statbuf + KSTAT_GID));
    }
    held(step);
}

/** Fail at `step` unless the stored size of `path` is `size`: only its low
 * 32 bits are read, since a KRFFS file cannot reach 4 GB and the rest are
 * always zero. */
static void want_size(const char *step, const char *path, u32 size)
{
    u32 got;

    stat_path(path);
    got = *(u32 *)(statbuf + KSTAT_SIZE_AT);
    if (got != size) {
        fail(step, (int)got);
    }
    held(step);
}

/* The bytes every write in this probe emits; the content never matters, only
 * that the write moved some. */
static char blob[GROW_BYTES];

/** Write `count` bytes at offset 0 of `path`, which must already exist; fail
 * at `step` otherwise. */
static void write_bytes(const char *step, const char *path, u32 count)
{
    int fd = syscall3(SYS_OPEN, (long)path, O_WRONLY, 0);

    want_ok(step, fd);
    want_eq(step, syscall3(SYS_WRITE, fd, (long)blob, (int)count), (int)count);
    want_eq(step, syscall3(SYS_CLOSE, fd, 0, 0), 0);
}

/** Become uid and gid 1000 outright, with no saved id to return to. The
 * gids go first: once the effective uid is 1000 the gid calls are refused. */
static void drop_to_1000(void)
{
    want_eq("drop the gids", syscall3(SYS_SETRESGID, user, user, user), 0);
    want_eq("drop the uids", syscall3(SYS_SETRESUID, user, user, user), 0);
}

/** Mint one fixture: create it, give it `fill` bytes of content, hand it to
 * `uid`:`gid`, and only then set its mode. The chown comes first because a
 * chown that changes a field clears the set-id bits whoever asks, so the
 * reverse order would store a mode the next call takes away again. */
static void mint(const char *path, u32 mode, u32 fill, u32 uid, u32 gid)
{
    int fd = syscall3(SYS_CREAT, (long)path, 0644, 0);

    want_ok("mint a fixture", fd);
    if (fill > 0) {
        want_eq("fill a fixture", syscall3(SYS_WRITE, fd, (long)blob, (int)fill), (int)fill);
    }
    want_eq("close a fixture", syscall3(SYS_CLOSE, fd, 0, 0), 0);
    want_eq("give a fixture away", syscall3(SYS_CHOWN, (long)path, (int)uid, (int)gid), 0);
    want_eq("set a fixture's mode", syscall3(SYS_CHMOD, (long)path, (int)mode, 0), 0);
    want_mode("the fixture did not take its mode", path, mode);
}

/** Copy `src` to `dst` byte for byte through one read/write loop. A
 * freestanding probe cannot mint an ELF, and the escalation needs a program,
 * not a mode; copying the staged helper keeps the runnable set-id fixture out
 * of the manifest and out of the set-id allowlist. */
static void copy_file(const char *src, const char *dst)
{
    static char buf[4096];
    int in, out, n;

    in = syscall3(SYS_OPEN, (long)src, O_RDONLY, 0);
    want_ok("open the staged helper", in);
    out = syscall3(SYS_CREAT, (long)dst, 0755, 0);
    want_ok("create the helper copy", out);
    while ((n = syscall3(SYS_READ, in, (long)buf, (int)sizeof(buf))) > 0) {
        want_eq("write the helper copy", syscall3(SYS_WRITE, out, (long)buf, n), n);
    }
    want_eq("read the staged helper", n, 0);
    want_eq("close the staged helper", syscall3(SYS_CLOSE, in, 0, 0), 0);
    want_eq("close the helper copy", syscall3(SYS_CLOSE, out, 0, 0), 0);
}

/** The whole argument `ids=...`, of which `probe_arg` returns the value, or
 * NULL when the probe was given none. */
static char *ids_argument(void)
{
    const char *v = probe_arg("ids", 0);

    return v != 0 ? (char *)v - 4 : 0;
}

/** Exec `path arg` in a fresh child and report what became of it: the
 * program's own exit code, or 128 + errno when the exec was refused. The fork
 * is what makes the two answers distinguishable, since a successful exec
 * leaves nothing behind to report it. */
static int run_helper(const char *path, const char *arg)
{
    int pid, status = 0;
    int reaped;

    pid = syscall1(SYS_FORK, 0);
    if (pid < 0) {
        fail("fork for exec", pid);
    }
    if (pid == 0) {
        static char *argv[4];
        int e;

        argv[0] = (char *)path;
        argv[1] = (char *)arg;
        argv[2] = ids_argument();
        argv[3] = 0;
        e = syscall3(SYS_EXECVE, (long)path, (long)argv, 0);
        syscall1(SYS_EXIT, 128 + ((-e) & 0x7F));
    }
    reaped = syscall3(SYS_WAITPID, pid, (long)&status, 0);
    if (reaped != pid) {
        fail("waitpid for exec", reaped);
    }
    if (!WIFEXITED(status)) {
        fail("exec child died by signal", status & 0x7F);
    }
    return WEXITSTATUS(status);
}

/**
 * The no-change rule, then every clear a uid-1000 caller must suffer on its
 * own files; exits 0, or 1 at the first case that fails. The fixtures were
 * handed over by the root parent, so nothing here is refused for want of a
 * permission and a surviving bit is the kernel's answer, not an unnoticed
 * -EACCES.
 *
 * Linux refuses chown(-1, -1) by a nonowner when it would clear setuid,
 * and also refuses a nonowner naming the file's current IDs. The refusals
 * leave its mode and times alone.
 *
 * A write that grows mp_grow past its node's data room must move the node,
 * since mp_block sits right behind it, and the mode is read through the
 * path again, the only way to see a clear applied through the pointer the
 * write left behind. creat(2) on an existing file truncates, as
 * open(O_WRONLY|O_CREAT|O_TRUNC) does, and the clear goes with the
 * truncation. The chmod of the 02755 file back to 02755 is the paired
 * positive for the escalation child's chmod row: this caller is in the
 * file's group (both are 1000), so the bit it asks for must land, which a
 * blanket strip on every unprivileged chmod would fail. A group change this
 * caller may make, to its own group on a file it owns, clears both bits;
 * a change of owner it may not make must leave the mode, the owner and the
 * times alone, since a clear that ran before the permission check would
 * disarm a file the caller could not chown.
 */
static void user_child(void)
{
    int fd;

    drop_to_1000();

    want_eq("chown(-1, -1) on a root-owned setuid file",
            syscall3(SYS_CHOWN, (long)NOCHG, (int)KEEP, (int)KEEP), -EPERM);
    want_mode("a no-change chown disarmed the file", NOCHG, 04755);
    want_eq("chown(0, 0) on a root-owned setuid file", syscall3(SYS_CHOWN, (long)NOCHG, 0, 0),
            -EPERM);
    want_mode("naming the ids it already had disarmed the file", NOCHG, 04755);

    write_bytes("write in place", INPLACE, 8);
    want_mode("an in-place write kept setuid", INPLACE, 0755);

    write_bytes("write past the node", GROW, GROW_BYTES);
    want_mode("a relocating write kept setuid", GROW, 0755);
    want_size("the relocating write lost bytes", GROW, GROW_BYTES);

    fd = syscall3(SYS_OPEN, (long)TRUNCME, O_WRONLY | O_TRUNC, 0);
    want_ok("open with O_TRUNC", fd);
    want_eq("close the truncated file", syscall3(SYS_CLOSE, fd, 0, 0), 0);
    want_mode("O_TRUNC kept setuid", TRUNCME, 0755);
    want_size("O_TRUNC left bytes behind", TRUNCME, 0);

    fd = syscall3(SYS_CREAT, (long)CREATME, 0644, 0);
    want_ok("creat an existing set-id file", fd);
    want_eq("close the recreated file", syscall3(SYS_CLOSE, fd, 0, 0), 0);
    want_mode("creat kept setuid", CREATME, 0755);
    want_size("creat left bytes behind", CREATME, 0);

    write_bytes("write the 02755 file", SGIDX, 8);
    want_mode("a write kept setgid with group-execute", SGIDX, 0755);
    want_eq("chmod the 02755 file back", syscall3(SYS_CHMOD, (long)SGIDX, 02755, 0), 0);
    want_mode("chmod took setgid from a caller inside the group", SGIDX, 02755);
    write_bytes("write the 02645 file", SGIDNOX, 8);
    want_mode("a write took setgid without group-execute", SGIDNOX, 02645);

    write_bytes("write the plain file", PLAIN, 8);
    want_mode("a write disturbed a plain mode", PLAIN, 0755);

    fd = syscall3(SYS_OPEN, (long)FNOCHG, O_RDONLY, 0);
    want_ok("open the root-owned setuid file", fd);
    keep_times(FNOCHG);
    want_eq("fchown(-1, -1) on a root-owned setuid file",
            syscall3(SYS_FCHOWN, fd, (int)KEEP, (int)KEEP), -EPERM);
    want_mode("a no-change fchown disarmed the file", FNOCHG, 04755);
    want_owner("a no-change fchown moved the owner", FNOCHG, 0, 0);
    want_times_kept("a no-change fchown moved the times", FNOCHG);
    want_eq("fchown(0, 0) on a root-owned setuid file", syscall3(SYS_FCHOWN, fd, 0, 0), -EPERM);
    want_mode("naming the ids it already had, through a descriptor, disarmed the file", FNOCHG,
              04755);
    want_times_kept("a no-change fchown by name moved the times", FNOCHG);
    want_eq("close the root-owned setuid file", syscall3(SYS_CLOSE, fd, 0, 0), 0);

    want_eq("give a file its owner's group", syscall3(SYS_CHOWN, (long)GIVEGRP, (int)KEEP, user),
            0);
    want_mode("a permitted group change kept the set-id bits", GIVEGRP, 0755);
    want_owner("a permitted group change did not store the group", GIVEGRP, user, user);

    keep_times(REFUSED);
    want_eq("give a file away as its unprivileged owner",
            syscall3(SYS_CHOWN, (long)REFUSED, 0, (int)KEEP), -EPERM);
    want_mode("a refused chown took the set-id bits", REFUSED, 04755);
    want_owner("a refused chown moved the owner", REFUSED, user, user);
    want_times_kept("a refused chown moved the times", REFUSED);

    child_done();
}

/**
 * The escalation the mode alone would grant; exits 0, or 1 at the first case
 * that fails. mp_sgid0 is a runnable copy of the helper, 02700 and owned
 * 1000:0, so its executor is its owner and the setgid bit is the only thing
 * that could hand out gid 0.
 *
 * One byte is rewritten with the value it already has: the clear rule cares
 * that a write moved bytes, not which, and the copy has to stay a valid ELF
 * for the exec. An owner outside the file's group may not store setgid on
 * it, so the mode that would have granted gid 0 never lands; no write clear
 * can reach this case, since the mode needs no write to appear.
 */
static void escalation_child(void)
{
    char byte;
    int fd;

    drop_to_1000();

    fd = syscall3(SYS_OPEN, (long)SGID0, O_RDONLY, 0);
    want_ok("open the copy to read a byte", fd);
    want_eq("read a byte of the copy", syscall3(SYS_READ, fd, (long)&byte, 1), 1);
    want_eq("close the copy", syscall3(SYS_CLOSE, fd, 0, 0), 0);
    fd = syscall3(SYS_OPEN, (long)SGID0, O_WRONLY, 0);
    want_ok("reopen the copy to write it back", fd);
    want_eq("rewrite a byte of the copy", syscall3(SYS_WRITE, fd, (long)&byte, 1), 1);
    want_eq("close the rewritten copy", syscall3(SYS_CLOSE, fd, 0, 0), 0);

    want_mode("a write by a user outside the group kept setgid", SGID0, 0700);
    want_eq("exec the 02700 copy", run_helper(SGID0, "plain"), 0);

    want_eq("chmod the copy 02710", syscall3(SYS_CHMOD, (long)SGID0, 02710, 0), 0);
    want_mode("chmod stored setgid for a caller outside the group", SGID0, 0710);
    want_eq("exec the 02710 copy", run_helper(SGID0, "plain"), 0);

    child_done();
}

/** Wait for the child `pid` of `run_child` into `*status`, and read from
 * `fd`, unless it is -1, the check the child reached: -1 when it said none.
 * Returns what the wait returned. */
static int reap_child(int pid, int *status, int fd)
{
    int reaped = syscall3(SYS_WAITPID, pid, (long)status, 0);
    int reached = -1;

    if (fd >= 0) {
        if (syscall3(SYS_READ, fd, (long)&reached, (int)sizeof(reached)) != (int)sizeof(reached) ||
            reached < 0 || reached >= CHECKS) {
            reached = -1;
        }
        syscall1(SYS_CLOSE, fd);
    }
    if (reached >= 0 && reaped == pid && WIFEXITED(*status) && WEXITSTATUS(*status) == 0) {
        at = reached;
    } else if (reached >= 0) {
        at = reached - 1;
        child_step = checks[reached].text;
    }
    return reaped;
}

/** Run one child to completion and require a clean exit 0. WIFEXITED comes
 * first: a signal death has the signal in the low bits and would otherwise
 * decode as exit 0. The child has already named the case it failed, and
 * tells the parent its check on a pipe, so that the report fails that check
 * and holds those before it. */
static void run_child(void (*body)(void), const char *what)
{
    int pid, status = 0;
    int reaped;
    int fds[2] = {-1, -1};

    held(what);
    if (syscall1(SYS_PIPE, (long)fds) != 0) {
        fds[0] = fds[1] = -1;
    }
    pid = syscall1(SYS_FORK, 0);
    if (pid < 0) {
        fail(what, pid);
    }
    if (pid == 0) {
        if (fds[0] >= 0) {
            syscall1(SYS_CLOSE, fds[0]);
        }
        child_fd = fds[1];
        body();
        /* Every body exits itself; 127 fails one that returns. */
        syscall1(SYS_EXIT, 127);
    }
    if (fds[1] >= 0) {
        syscall1(SYS_CLOSE, fds[1]);
    }
    reaped = reap_child(pid, &status, fds[0]);
    if (reaped != pid) {
        fail(what, reaped);
    }
    if (!WIFEXITED(status)) {
        puts_("MODEPROBE FAIL: ");
        puts_(what);
        puts_(": died by signal ");
        putd(status & 0x7F);
        puts_("\n");
        stop(what);
    }
    if (WEXITSTATUS(status) != 0) {
        fail(what, WEXITSTATUS(status));
    }
}

/**
 * Root's own half: a privileged writer keeps the bit, while a chown takes it
 * from a file and not from a directory, asked by the same identity, and the
 * same through a descriptor, where 02755 loses its setgid bit and 02645
 * keeps it. Exits 1 at the first case that fails.
 */
static void root_rows(void)
{
    int fd;

    want_mode("the 04755 baseline", ROOTSUID, 04755);
    write_bytes("write as root", ROOTSUID, 8);
    want_mode("a privileged write took the bit", ROOTSUID, 04755);

    want_eq("chown a setuid file away", syscall3(SYS_CHOWN, (long)CHOWNED, user, user), 0);
    want_mode("a chown kept setuid", CHOWNED, 0755);
    want_owner("a chown did not store the owner", CHOWNED, user, user);
    want_eq("chown the directory away", syscall3(SYS_CHOWN, (long)DIRSUID, user, user), 0);
    want_mode("a chown took a directory's setuid", DIRSUID, 04755);

    fd = syscall3(SYS_OPEN, (long)FCHOWNED, O_WRONLY, 0);
    want_ok("open the file to be chowned by descriptor", fd);
    want_eq("fchown a setuid file away", syscall3(SYS_FCHOWN, fd, user, user), 0);
    want_eq("close the file chowned by descriptor", syscall3(SYS_CLOSE, fd, 0, 0), 0);
    want_mode("an fchown kept setuid", FCHOWNED, 0755);
    want_owner("an fchown did not store the owner", FCHOWNED, user, user);

    fd = syscall3(SYS_OPEN, (long)FDIRSUID, O_RDONLY | O_DIRECTORY, 0);
    want_ok("open the directory to be chowned by descriptor", fd);
    want_eq("fchown the directory away", syscall3(SYS_FCHOWN, fd, user, user), 0);
    want_eq("close the directory chowned by descriptor", syscall3(SYS_CLOSE, fd, 0, 0), 0);
    want_mode("an fchown took a directory's setuid", FDIRSUID, 04755);
    want_owner("an fchown did not store a directory's owner", FDIRSUID, user, user);

    fd = syscall3(SYS_OPEN, (long)FSGIDX, O_WRONLY, 0);
    want_ok("open the 02755 file", fd);
    want_eq("fchown the 02755 file away", syscall3(SYS_FCHOWN, fd, user, user), 0);
    want_eq("close the 02755 file", syscall3(SYS_CLOSE, fd, 0, 0), 0);
    want_mode("an fchown kept setgid with group-execute", FSGIDX, 0755);
    want_owner("an fchown did not store the 02755 file's owner", FSGIDX, user, user);

    fd = syscall3(SYS_OPEN, (long)FSGIDNOX, O_WRONLY, 0);
    want_ok("open the 02645 file", fd);
    want_eq("fchown the 02645 file away", syscall3(SYS_FCHOWN, fd, user, user), 0);
    want_eq("close the 02645 file", syscall3(SYS_CLOSE, fd, 0, 0), 0);
    want_mode("an fchown took setgid without group-execute", FSGIDNOX, 02645);
    want_owner("an fchown did not store the 02645 file's owner", FSGIDNOX, user, user);
}

/** Remove every fixture, the directories last; exits 1 at the first removal
 * that fails. */
static void remove_fixtures(void)
{
    want_eq("remove the baseline file", syscall3(SYS_UNLINK, (long)ROOTSUID, 0, 0), 0);
    want_eq("remove the chowned file", syscall3(SYS_UNLINK, (long)CHOWNED, 0, 0), 0);
    want_eq("remove the no-change file", syscall3(SYS_UNLINK, (long)NOCHG, 0, 0), 0);
    want_eq("remove the in-place file", syscall3(SYS_UNLINK, (long)INPLACE, 0, 0), 0);
    want_eq("remove the relocation fixture", syscall3(SYS_UNLINK, (long)GROW, 0, 0), 0);
    want_eq("remove the blocker", syscall3(SYS_UNLINK, (long)BLOCKER, 0, 0), 0);
    want_eq("remove the truncated file", syscall3(SYS_UNLINK, (long)TRUNCME, 0, 0), 0);
    want_eq("remove the recreated file", syscall3(SYS_UNLINK, (long)CREATME, 0, 0), 0);
    want_eq("remove the 02755 file", syscall3(SYS_UNLINK, (long)SGIDX, 0, 0), 0);
    want_eq("remove the 02645 file", syscall3(SYS_UNLINK, (long)SGIDNOX, 0, 0), 0);
    want_eq("remove the plain file", syscall3(SYS_UNLINK, (long)PLAIN, 0, 0), 0);
    want_eq("remove the helper copy", syscall3(SYS_UNLINK, (long)SGID0, 0, 0), 0);
    want_eq("remove the file chowned by descriptor", syscall3(SYS_UNLINK, (long)FCHOWNED, 0, 0), 0);
    want_eq("remove the descriptor's 02755 file", syscall3(SYS_UNLINK, (long)FSGIDX, 0, 0), 0);
    want_eq("remove the descriptor's 02645 file", syscall3(SYS_UNLINK, (long)FSGIDNOX, 0, 0), 0);
    want_eq("remove the descriptor's no-change file", syscall3(SYS_UNLINK, (long)FNOCHG, 0, 0), 0);
    want_eq("remove the group-change file", syscall3(SYS_UNLINK, (long)GIVEGRP, 0, 0), 0);
    want_eq("remove the refused file", syscall3(SYS_UNLINK, (long)REFUSED, 0, 0), 0);
    want_eq("remove the directory", syscall3(SYS_RMDIR, (long)DIRSUID, 0, 0), 0);
    want_eq("remove the descriptor's directory", syscall3(SYS_RMDIR, (long)FDIRSUID, 0, 0), 0);
}

PROBE_SP_ENTRY;

/**
 * Enter the directory the first positional argument names, if any, make the
 * fixtures, run root's half, the uid-1000 child and the escalation child,
 * and remove every fixture; exits 0, or 1 at the first case that fails.
 *
 * The fixtures are made in the working directory. With no argument the probe
 * works where it was started, which for the test runner is the root of the
 * boot image; a suite that runs the same rows on another file system passes
 * its mount point.
 *
 * The supplementary list is emptied here rather than required of the caller.
 * A child that drops to uid 1000 with root's group 0 still in its list is in
 * the group of a file owned 1000:0, and the kernel is then right to let it
 * store setgid, so the escalation row would pass on a hole it cannot see. A
 * login shell leaves that list holding the primary group; the debug shell the
 * test runner uses leaves it empty.
 *
 * The relocation pair is made first and in this order. `creat` allocates a
 * node with no room for data, so mp_grow is followed by the remainder of the
 * free block it was cut from; allocation is first-fit from the start of the
 * image and every hole before that block was already too small to hold a
 * node header, so the next `creat` takes that remainder. Either way mp_grow
 * ends up followed by a reserved node, and a write that outgrows it must
 * relocate, not extend in place.
 *
 * Root's own half: a privileged writer keeps the bit, or every root process
 * would disarm the programs it maintains, while a chown has no such
 * exemption, asked by the same identity; that pair is the whole difference
 * between the two rules. A directory is armed after it is made and chowned
 * after that, so the chown has a bit to take and visibly does not take it.
 * The same four answers are asked through the descriptor, since a kernel
 * that wired the rule into the pathname call alone passes every row of the
 * path and fails these. The escalation's fixture is chmod'd before it is
 * chowned: 02700 has no group-execute, so the clear the chown runs must spare
 * its setgid bit.
 */
void probe_main(unsigned long *sp)
{
    int fd;

    probe_args((int)sp[0], (char **)(sp + 1));
    report_begin(report_case((char **)(sp + 1) + sp[0] + 1, "guest.default.modeprobe"));
    user = (u32)probe_id(1000);
    dir_given = probe_word(1) != 0;
    if (dir_given) {
        want_eq("enter the directory named on the command line",
                syscall3(SYS_CHDIR, (long)probe_word(1), 0, 0), 0);
    }
    if (syscall3(SYS_GETEUID, 0, 0, 0) == 0) {
        want_eq("empty the supplementary group list", syscall3(SYS_SETGROUPS, 0, 0, 0), 0);
    } else {
        skip_why[EMPTY_GROUPS] = "not started as root";
    }
    want_room();

    minting = 1;
    fd = syscall3(SYS_CREAT, (long)GROW, 0644, 0);
    want_ok("mint the relocation fixture", fd);
    want_eq("close the relocation fixture", syscall3(SYS_CLOSE, fd, 0, 0), 0);
    fd = syscall3(SYS_CREAT, (long)BLOCKER, 0644, 0);
    want_ok("mint the blocker behind it", fd);
    want_eq("close the blocker", syscall3(SYS_CLOSE, fd, 0, 0), 0);
    want_eq("give the relocation fixture away", syscall3(SYS_CHOWN, (long)GROW, user, user), 0);
    want_eq("arm the relocation fixture", syscall3(SYS_CHMOD, (long)GROW, 04755, 0), 0);
    want_mode("the relocation fixture did not take its mode", GROW, 04755);

    mint(ROOTSUID, 04755, FILL_BYTES, 0, 0);
    mint(CHOWNED, 04755, FILL_BYTES, 0, 0);
    mint(NOCHG, 04755, FILL_BYTES, 0, 0);
    mint(INPLACE, 04755, FILL_BYTES, user, user);
    mint(TRUNCME, 04755, FILL_BYTES, user, user);
    mint(CREATME, 04755, FILL_BYTES, user, user);
    mint(SGIDX, 02755, FILL_BYTES, user, user);
    mint(SGIDNOX, 02645, FILL_BYTES, user, user);
    mint(PLAIN, 0755, FILL_BYTES, user, user);
    mint(FCHOWNED, 04755, FILL_BYTES, 0, 0);
    mint(FSGIDX, 02755, FILL_BYTES, 0, 0);
    mint(FSGIDNOX, 02645, FILL_BYTES, 0, 0);
    mint(FNOCHG, 04755, FILL_BYTES, 0, 0);
    mint(GIVEGRP, 06755, FILL_BYTES, user, 0);
    mint(REFUSED, 04755, FILL_BYTES, user, user);

    want_eq("mint the directory", syscall3(SYS_MKDIR, (long)DIRSUID, 0755, 0), 0);
    want_eq("arm the directory", syscall3(SYS_CHMOD, (long)DIRSUID, 04755, 0), 0);
    want_mode("the directory did not take its mode", DIRSUID, 04755);
    want_eq("mint the descriptor's directory", syscall3(SYS_MKDIR, (long)FDIRSUID, 0755, 0), 0);
    want_eq("arm the descriptor's directory", syscall3(SYS_CHMOD, (long)FDIRSUID, 04755, 0), 0);
    want_mode("the descriptor's directory did not take its mode", FDIRSUID, 04755);

    root_rows();

    run_child(user_child, "the uid-1000 child");

    copy_file(probe_arg("helper", "/suidhelper"), SGID0);
    want_eq("arm the helper copy", syscall3(SYS_CHMOD, (long)SGID0, 02700, 0), 0);
    want_eq("give the helper copy away", syscall3(SYS_CHOWN, (long)SGID0, user, 0), 0);
    want_mode("the chown took setgid without group-execute", SGID0, 02700);

    run_child(escalation_child, "the escalation child");

    remove_fixtures();
    report_at(CHECKS, 0);
    puts_("MODEPROBE OK\n");
    syscall1(SYS_EXIT, 0);
}
