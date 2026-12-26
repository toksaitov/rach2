/*
 * fat_number_rows.h: rows of fat32_hosttest.c and exfat_hosttest.c, which
 * include this file after fat_undo_rows.h, for the watches of inotify, which
 * know a file by its number. A file's number there is the place of its entry,
 * so a rename, an exchange and a removal change it. After each of them, with
 * the file's node in memory and with none, a file's watch must have the number
 * that `getattr` gives the file, and no other file may have it. The model below
 * stands in for sys/io/inotify.c: a watch is the number it is kept under.
 */
#ifndef FAT_NUMBER_ROWS_H_
#define FAT_NUMBER_ROWS_H_

#include "../../rach2/sys/io/inotify.h"

extern int host_spin_held;

/* The watches: of the old name's file, and of the one that is replaced or
 * exchanged with it. */
enum number_watch { NUMBER_OLD, NUMBER_NEW, NUMBER_WATCHES };

static uint64_t number_of[NUMBER_WATCHES];
static int number_on[NUMBER_WATCHES];
/* The changes of a number told, and those told with no spinlock held or to a
 * number that a watch still had. */
static int numbers_told, numbers_loose, numbers_joined;

/** Move the watches of the file `was` to `now`, and with `swap` those of `now`
 * to `was`. */
void inotify_renumber(struct vfs_mount *m, uint64_t was, uint64_t now, int swap)
{
    int i;

    (void)m;
    numbers_told++;
    numbers_loose += host_spin_held == 0;
    for (i = 0; i < NUMBER_WATCHES; i++) {
        if (number_on[i] && number_of[i] == was) {
            number_of[i] = now;
        } else if (number_on[i] && number_of[i] == now) {
            number_of[i] = was;
            numbers_joined += !swap;
        }
    }
}

/** End the watches of the file `ino`. */
void inotify_gone(struct vfs_mount *m, uint64_t ino)
{
    int i;

    (void)m;
    for (i = 0; i < NUMBER_WATCHES; i++) {
        if (number_of[i] == ino) {
            number_on[i] = 0;
        }
    }
}

/** Whether the mount has a watch. */
int inotify_mount_watched(const struct vfs_mount *m)
{
    (void)m;
    return number_on[NUMBER_OLD] || number_on[NUMBER_NEW];
}

/** The number of `node`, or 0 when `getattr` fails. */
static uint64_t number_now(void *node)
{
    struct vfs_stat st;

    return node && OPS->getattr(&mnt, node, &st) == 0 ? st.ino : 0;
}

/** Watch the file `node`. */
static void number_watch(int which, void *node)
{
    number_of[which] = number_now(node);
    number_on[which] = 1;
}

/** Whether the watch `which` is on the file that `name` in `dir` names. */
static int number_names(int which, void *dir, const char *name)
{
    void *n = 0;
    int same = OPS->lookup(&mnt, dir, name, &n) == 0 && number_on[which] &&
               number_now(n) == number_of[which];

    if (n) {
        OPS->put(&mnt, n);
    }
    return same;
}

/** Give back the nodes of the two names, the parent kept. */
static void number_drop(void)
{
    if (undo_old) {
        OPS->put(&mnt, undo_old);
    }
    if (undo_new) {
        OPS->put(&mnt, undo_new);
    }
    undo_old = undo_new = 0;
}

/** Make the names of `kind` with a watch on each, and keep their nodes with
 * `held`: whether they were made. */
static int number_setup(int kind, int held)
{
    int made;

    number_on[NUMBER_OLD] = number_on[NUMBER_NEW] = 0;
    made = undo_setup(kind);
    check(made, "the volume of a number's row");
    if (made) {
        number_watch(NUMBER_OLD, undo_old);
        if (undo_new) {
            number_watch(NUMBER_NEW, undo_new);
        }
        if (!held) {
            number_drop();
        }
    }
    numbers_told = numbers_loose = numbers_joined = 0;
    return made;
}

/** Give back what the row holds, and unmount. */
static void number_teardown(void)
{
    number_drop();
    if (undo_src) {
        OPS->put(&mnt, undo_src);
        undo_src = 0;
    }
    unmount_image();
    number_on[NUMBER_OLD] = number_on[NUMBER_NEW] = 0;
}

/** Require `ok` of the row of `what`, with the nodes held or not. */
static void number_check(int ok, const char *what, int held, const char *claim)
{
    char line[200];

    snprintf(line, sizeof(line), "%s with %s: %s", what, held ? "its nodes held" : "no node held",
             claim);
    check(ok, line);
}

/** The rename `kind` of the watched file. */
static void number_rename_row(int kind, int held)
{
    const char *what = undo_names[kind];

    if (!number_setup(kind, held)) {
        return;
    }
    number_check(undo_change(kind) == 0, what, held, "it is made");
    number_check(numbers_loose == 0 && numbers_joined == 0, what, held,
                 "each number changes under the spinlock, to one no watch has");
    if (kind == UNDO_DIR) {
        number_check(number_names(NUMBER_OLD, mnt.root, UNDO_NEW) && numbers_told == 0, what, held,
                     "a directory keeps its number");
    } else {
        number_check(number_names(NUMBER_OLD, kind == UNDO_HERE ? undo_src : mnt.root,
                                  kind == UNDO_HERE ? UNDO_NEAR : UNDO_NEW),
                     what, held, "the watch has the file's new number");
    }
    if (undo_new) {
        number_check(number_on[NUMBER_NEW] && number_of[NUMBER_NEW] == number_now(undo_new), what,
                     held, "the replaced one's watch has its number while it is held");
        OPS->put(&mnt, undo_new);
        undo_new = 0;
        number_check(!number_on[NUMBER_NEW], what, held, "and ends at the last put");
    }
    number_check(number_of[NUMBER_OLD] != number_of[NUMBER_NEW], what, held,
                 "the replaced one's watch is not on the other file");
    number_teardown();
}

/** The removal `kind` of the watched file or directory, whose entry the next
 * file made in the directory takes, and then the removal of that file, which is
 * held. */
static void number_remove_row(int kind, int held)
{
    const char *what = undo_names[kind];
    uint64_t was;
    void *next;

    if (!number_setup(kind, held)) {
        return;
    }
    was = number_of[NUMBER_OLD];
    number_check(undo_change(kind) == 0 && numbers_loose == 0, what, held, "it is made");
    next = make_file(undo_src, UNDO_OLD);
    number_check(next != 0 && number_of[NUMBER_OLD] != number_now(next), what, held,
                 "the watch is not on the next file of the name");
    if (kind == UNDO_UNLINK) {
        number_check(number_now(next) == was, what, held, "which has the number of the first");
    }
    if (next) {
        number_watch(NUMBER_NEW, next);
        number_check(OPS->unlink(&mnt, undo_src, UNDO_OLD) == 0 &&
                         number_of[NUMBER_NEW] == number_now(next) &&
                         number_of[NUMBER_NEW] != number_of[NUMBER_OLD],
                     what, held, "and has another than the first when it is removed too");
        OPS->put(&mnt, next);
        number_check(!number_on[NUMBER_NEW], what, held, "its watch ends at its last put");
    }
    if (held) {
        number_check(number_on[NUMBER_OLD] && number_of[NUMBER_OLD] == number_now(undo_old), what,
                     held, "the watch has the number of the node held");
        OPS->put(&mnt, undo_old);
        undo_old = 0;
        number_check(!number_on[NUMBER_OLD], what, held, "and ends at the last put");
    }
    number_teardown();
}

/** The exchange of the watched file with another file, or with a directory,
 * which the call names first with `other_first`. */
static void number_exchange_row(int with_dir, int other_first, int held)
{
    const char *what = !with_dir     ? "an exchange of two files"
                       : other_first ? "an exchange of a directory with a file"
                                     : "an exchange of a file with a directory";
    int rc;

    if (!number_setup(UNDO_FREE, 1)) {
        return;
    }
    undo_new = undo_make(mnt.root, UNDO_NEW, with_dir, "two");
    number_watch(NUMBER_NEW, undo_new);
    if (!held) {
        number_drop();
    }
    if (other_first) {
        rc = OPS->rename_flags(&mnt, mnt.root, UNDO_NEW, undo_src, UNDO_OLD, VFS_RENAME_EXCHANGE);
    } else {
        rc = OPS->rename_flags(&mnt, undo_src, UNDO_OLD, mnt.root, UNDO_NEW, VFS_RENAME_EXCHANGE);
    }
    number_check(rc == 0 && numbers_told == 1 && numbers_loose == 0 && numbers_joined == 0, what,
                 held, "it is made in one step under the spinlock");
    number_check(number_names(NUMBER_OLD, mnt.root, UNDO_NEW), what, held,
                 "the first file's watch goes with it");
    number_check(number_names(NUMBER_NEW, undo_src, UNDO_OLD), what, held,
                 "and the other's with the other");
    number_teardown();
}

/** Run the rows, of a driver with an exchange also those of one. */
static void number_rows(void)
{
    int held;

    for (held = 0; held <= 1; held++) {
        number_rename_row(UNDO_OVER, held);
        number_rename_row(UNDO_FREE, held);
        number_rename_row(UNDO_DIR, held);
        number_rename_row(UNDO_HERE, held);
        number_remove_row(UNDO_UNLINK, held);
        number_remove_row(UNDO_RMDIR, held);
        if (OPS->rename_flags) {
            number_exchange_row(0, 0, held);
            number_exchange_row(1, 0, held);
            number_exchange_row(1, 1, held);
        }
    }
}

#endif /* FAT_NUMBER_ROWS_H_ */
