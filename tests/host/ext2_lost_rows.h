/*
 * ext2_lost_rows.h: rows of ext2_journal_hosttest.c, which includes this file,
 * for a write of one file's data that the disk refuses, on ext2, ext3 and ext4.
 *
 * The free blocks of each volume have a removed file's bytes. A file loses
 * bytes over its old ones, in new blocks or after its close, beside a second
 * file that is written and not synced. The mount must go on, tell the first
 * file its error and no other, and lose nothing of the second; and neither at
 * once nor after a loss of power at any write of the row may the first show a
 * byte of the removed one. The one exception is a file with pointers on a
 * volume with a journal, between two commits, as the row says.
 */
#ifndef EXT2_LOST_ROWS_H_
#define EXT2_LOST_ROWS_H_

extern int around_ino_err; /* of ext2_around_host.c, with the next */
extern uint64_t around_ino_err_of;

#define LOST_BYTES 90000 /* of the file that loses some */
#define LOST_OLD   30000 /* of them there before, for one that grows */
#define LOST_OTHER 50000 /* of the second file */

/* How the file comes to the bytes it loses. */
#define LOST_OVER   0 /* over its own old ones */
#define LOST_NEW    1 /* in blocks new to it, after old ones */
#define LOST_CLOSE  2 /* a new file, closed before its bytes go out */
#define LOST_PIECES 3 /* in a new file with holes, whose tree has a leaf */
#define LOST_FULL   4 /* after old ones, in a tree whose root is full by then */

/* What sends them to the disk. */
#define LOST_FSYNC 0
#define LOST_SYNC  1
#define LOST_BACK  2 /* the write-back of the cache, with nobody waiting */
#define LOST_GIVE  3 /* a removal on another volume */
#define LOST_SENDS 4

/* Each way's name, the bytes on the disk before it, with holes in them or none,
 * and the bytes that are refused, of LOST_BYTES. The write-back with nobody
 * waiting has the first LOST_ONE of these refused alone: one buffer of the
 * cache, so that no other refusal starts the work again. */
#define LOST_ONE 4096
static const struct lost_way {
    const char *name;
    uint32_t old, from, to;
} lost_ways[] = {{"over old bytes", LOST_BYTES, 8192, 28672},
                 {"in new blocks", LOST_OLD, 40960, 61440},
                 {"after a close", 0, 8192, 28672},
                 {"between holes", 0, 20480, 45056},
                 {"in a full root", 40960, 49152, 69632}};

/* The parts of a file that LOST_FULL writes: three before the loss, more of the
 * last one, and a fourth. */
static const uint32_t lost_parts[][2] = {
    {0, 4096}, {16384, 20480}, {32768, 40960}, {40960, 81920}, {86016, LOST_BYTES}};
static const char *const lost_sends[] = {"fsync", "sync", "write-back", "give"};

/** Whether the files of the mounted volume of `s` have trees. */
static int lost_tree(const struct shape *s)
{
    return s->features && strstr(s->features, "extent") != 0;
}

/** Fill most of the free blocks of a new volume of `s` with a removed file's
 * bytes, and give the volume. */
static uint8_t *lost_volume(const struct shape *s)
{
    uint8_t *v = volume_make(s);
    struct file f;
    uint32_t at, most;

    row = s->name;
    step = "the old bytes";
    disk_load(v);
    recording = 0;
    went(volume_mount(s->type, 0, ""), "the mount");
    most = (uint32_t)(em->free_blocks * 3 / 4) * em->block_size & ~((1u << 19) - 1);
    went(file_create(&f, FILES), "a create");
    for (at = 0; at < most; at += 1u << 19) {
        went(file_write(&f, at, 1u << 19), "a write");
    }
    went(file_sync(&f, most), "an fsync");
    file_close(&f);
    went(file_remove(FILES), "an unlink");
    went(OPS->sync(&mnt), "a sync");
    went(volume_unmount(), "the unmount");
    memcpy(v, disk, disk_bytes);
    return v;
}

/** The mount goes on: it writes, and no failure is the volume's. */
static void lost_well(void)
{
    check(!mnt.write_error && !(mnt.flags & VFS_MS_RDONLY) && !(dev.flags & BLOCK_WRITE_FAILED) &&
              em->mode == EXT2_MODE_RW && !ext2_failed(em),
          "the mount has failed: error %d, mode %d: %.300s", mnt.write_error, em->mode, records);
}

/** The file `ino`, and no other, has been told of its loss since the last
 * look. */
static void lost_told(uint32_t ino)
{
    check(around_ino_err == -EIO && around_ino_err_of == ino, "error %d is told of file %u, not %u",
          around_ino_err, (unsigned)around_ino_err_of, (unsigned)ino);
    around_ino_err = 0;
    around_ino_err_of = 0;
}

/** Refuse each write of the bytes [`from`, `to`) of file `number`, `times`
 * times, or for ever for -1. */
static void lost_refuse(int number, uint32_t from, uint32_t to, int times)
{
    refuse_file = number;
    refuse_from = from;
    refuse_to = to;
    refuse_times = times;
    refusals = 0;
    refused_over = 0;
}

/** Whether a work runs before the caller goes on: at the disk's refusal, while
 * the cache has not set the data aside yet, so that the work finds none. */
static int lost_early(void)
{
    return bcache_refused(&dev, 0) == 0;
}

/** Send what the cache has of file `f` to the disk in the way `send`, each
 * second time with a work that comes too early (`lost_early`). A file given to
 * a volume with no journal has its error from there at once. */
static void lost_send(struct file *f, int send)
{
    static int turns[LOST_SENDS];
    int rc;

    work_one_early = turns[send]++ & 1 ? lost_early : 0;
    if (send == LOST_FSYNC) {
        rc = OPS->fsync(&mnt, f->open);
    } else if (send == LOST_SYNC) {
        rc = OPS->sync(&mnt);
    } else if (send == LOST_GIVE) {
        rc = OPS->give(&mnt);
        check(em->journal || rc == -EIO, "the removal does not hear of it: %d", rc);
        rc = em->journal ? rc : 0;
    } else {
        rc = ext2_writeback_drain(em);
        rc = rc == 0 ? bcache_writeback(&dev, ~(uint64_t)0) : rc;
        work_one_run();
    }
    work_one_early = 0;
    went(rc, "what sends it");
}

/** Run the work of the mount until none waits. */
static void lost_settle(void)
{
    int i;

    for (i = 0; i < 5 && work_one_waits(); i++) {
        work_one_run();
    }
    check(!work_one_waits() && bcache_refused(&dev, 0) == 0, "%u buffers are refused still",
          bcache_refused(&dev, 0));
}

/** What file `number` may have from here on: `lax` as `struct known` has it, of
 * the bytes `gen`, and `least` bytes of `most`. */
static void lost_expect(int number, int lax, uint32_t gen, uint32_t least, uint32_t most)
{
    known[number].lax = (uint8_t)lax;
    known[number].gen = gen;
    known[number].least = least;
    known[number].most = most;
    promise();
}

/** Open file `number` once more, as another description. */
static void lost_open(struct file *f, int number)
{
    f->number = number;
    f->node = f->open = 0;
    went(OPS->lookup(&mnt, mnt.root, name_of(number), &f->node), "a lookup");
    if (f->node) {
        went(OPS->open(&mnt, f->node, 0, &f->open), "an open");
    }
}

/** Write to `f` what it has before it loses bytes in the way `way`, or with
 * `now` what it then loses some of. */
static void lost_write(struct file *f, int way, int now)
{
    uint32_t old = lost_ways[way].old, at;
    int i;

    if (way == LOST_FULL) {
        for (i = now ? 3 : 0; i < (now ? 5 : 3); i++) {
            const uint32_t *part = lost_parts[i];

            went(file_write(f, part[0], part[1] - part[0]), "a write");
            /* Each is in the tree before the next, which may join it. */
            went(OPS->write_data(&mnt, f->open), "a write of the data");
        }
    } else if (way == LOST_PIECES) {
        for (at = 0; now && at + 12288 <= LOST_BYTES; at += 16384) {
            went(file_write(f, at, 12288), "a write");
        }
    } else if (now) {
        bytes_gen = way == LOST_OVER ? GEN : 0;
        old = way == LOST_OVER ? 0 : old;
        went(file_write(f, old, LOST_BYTES - old), "a write");
        bytes_gen = 0;
    } else if (old > 0) {
        went(file_write(f, 0, old), "a write");
    }
}

/** Write the second file, which nobody syncs. */
static void lost_other(void)
{
    struct file f;

    went(file_create(&f, 1), "a create");
    went(file_write(&f, 0, LOST_OTHER), "a write");
    file_close(&f);
}

/** One row on the volume `made` of shape `s`: file 0 loses bytes in the way
 * `way` when `send` sends them, beside file 1. The stops judged are those from
 * the loss until the volume names none of the bytes. */
static void lost_row(const struct shape *s, const uint8_t *made, int way, int send)
{
    static char name[128];
    uint32_t old = lost_ways[way].old;
    int journal = s->features != 0, seen, promised;
    uint8_t *from = memory(disk_bytes);
    struct file f;
    uint32_t ino;

    snprintf(name, sizeof(name), "%s: %s, by %s", s->name, lost_ways[way].name, lost_sends[send]);
    memset(known, 0, sizeof(known));
    row_begin(made, name);
    recording = 0;
    around_ino_err = 0;
    step = "before the loss";
    went(volume_mount(s->type, 0, ""), "the mount");
    went(file_create(&f, 0), "a create");
    ino = ((struct ext2_node *)f.node)->ino;
    known[0].lax = LAX_OWN;
    lost_write(&f, way, 0);
    if (old > 0) {
        went(file_sync(&f, old), "an fsync");
        known[0].sure_from = way == LOST_FULL ? lost_parts[2][0] : 0;
        known[0].sure = old;
        promise();
    }
    if (way != LOST_FULL) {
        lost_other();
    }

    step = "the loss";
    memcpy(from, disk, disk_bytes);
    npromises = 0;
    recording = 1;
    lost_expect(0, journal && !lost_tree(s) && way != LOST_OVER ? LAX_ANY : LAX_OWN, 0,
                known[0].least, LOST_BYTES);
    lost_refuse(0, lost_ways[way].from,
                send == LOST_BACK ? lost_ways[way].from + LOST_ONE : lost_ways[way].to, -1);
    lost_write(&f, way, 1);
    if (way == LOST_FULL) {
        lost_other(); /* before, it would have had the blocks behind the old ones */
    }
    if ((way == LOST_CLOSE && send != LOST_FSYNC) || send == LOST_GIVE) {
        file_close(&f);
    }
    lost_send(&f, send);
    check(refusals > 0, "void: the disk refused nothing");
    check(way == LOST_OVER || refused_over == FILES + 1, "void: the refused block had file %d's",
          refused_over - 1);
    lost_well();
    lost_told(ino);
    files_judge(known, "at once");

    step = "after the loss";
    went(OPS->sync(&mnt), "the sync after it");
    known[1].must = 1;
    lost_expect(1, 0, 0, LOST_OTHER, LOST_OTHER);
    lost_settle();
    went(OPS->sync(&mnt), "the sync after that");
    lost_expect(0, LAX_OWN, 0, known[0].least, LOST_BYTES);
    files_judge(known, "once given up");
    check(around_ino_err == 0, "a second error %d", around_ino_err);

    recording = 0;
    promised = npromises;
    step = "the bytes again";
    lost_refuse(-1, 0, 0, 0);
    if (!f.open) {
        lost_open(&f, 0);
    }
    went(file_write(&f, 0, LOST_BYTES), "a write");
    went(file_sync(&f, LOST_BYTES), "an fsync");
    lost_expect(0, 0, 0, LOST_BYTES, LOST_BYTES);
    check(around_ino_err == 0, "an error %d for bytes that went", around_ino_err);
    lost_well();
    files_judge(known, "after the bytes went");
    file_close(&f);
    step = "the unmount";
    went(volume_unmount(), "the unmount");
    foreign_seen = 0;
    judge_stop = journal ? cut_judge : plain_judge;
    leaves_out = way == LOST_FULL && lost_tree(s);
    npromises = promised; /* what came later is on no disk judged here */
    past_judge(from);
    free(from);
    judge_stop = cut_judge;
    leaves_out = 0;
    seen = foreign_seen;
    check(seen == 0 || (journal && !lost_tree(s) && way != LOST_OVER), "%d stops show old bytes",
          seen);
    lost_stops += seen;
}

/* The volumes of the rows: ext2 with blocks of both sizes, ext3 with both, and
 * ext4 with every feature, with both, and without checksums. */
static const struct shape *const lost_shapes[] = {&plain_small, &plain[0], &shapes[0], &shapes[3],
                                                  &fours[0],    &fours[1], &fours[3]};
#define LOST_SHAPES ((int)(sizeof(lost_shapes) / sizeof(lost_shapes[0])))

/** Each volume with the loss of the way `way`, sent in the ways that come round
 * for it, so that each type has each. */
static void lost_way(int way)
{
    int i, k;

    for (i = 0; i < LOST_SHAPES; i++) {
        uint8_t *made = lost_volume(lost_shapes[i]);

        for (k = 0; k < 2; k++) {
            lost_row(lost_shapes[i], made, way, (i + 2 * k) % LOST_SENDS);
        }
        free(made);
    }
    printf("lost: %s: %d stops show old bytes through pointers\n", lost_ways[way].name, lost_stops);
}

/** Mount the volume `made` for the row `name` of shape `s`, with file 0 of
 * `size` bytes synced, open in `f`, for -1 none; file 1 written and closed; and
 * the write of the first bytes of file 0 from now on refused `times` times. */
static void lost_begin(const struct shape *s, const uint8_t *made, const char *name, struct file *f,
                       int size, int times, uint32_t flags)
{
    static char title[128];

    snprintf(title, sizeof(title), "%s: %s", s->name, name);
    memset(known, 0, sizeof(known));
    row_begin(made, title);
    recording = 0;
    around_ino_err = 0;
    around_ino_err_of = 0;
    went(volume_mount(s->type, flags, ""), "the mount");
    mnt.flags |= flags;
    went(file_create(f, 0), "a create");
    if (size > 0) {
        went(file_write(f, 0, (uint32_t)size), "a write");
        went(file_sync(f, (uint32_t)size), "an fsync");
    }
    lost_other();
    known[0].lax = LAX_OWN;
    lost_refuse(0, 0, 8192, times);
}

/** The end of such a row: the mount is well and is unmounted, the volume is
 * whole, and a mount to read finds the files as they are known. */
static void lost_end(void)
{
    const char *said;
    int rc;

    lost_well();
    step = "the end";
    went(volume_unmount(), "the unmount");
    lost_refuse(-1, 0, 0, 0);
    said = fsck(disk, "-fn", &rc);
    check(rc == 0, "e2fsck says %d: %.250s", rc, said);
    known[1].must = 1;
    known[1].least = LOST_OTHER;
    went(volume_mount(&vfs_ext4_type, VFS_MS_RDONLY, ""), "a mount to read");
    files_judge(known, "after it");
    went(volume_unmount(), "its unmount");
}

static struct file lost_beside; /* the file that loses bytes inside a removal */

/** The write-back of its bytes. */
static void lost_beside_write(void)
{
    (void)bcache_sync_owned(&dev, ((struct ext2_node *)lost_beside.node)->ino);
}

/** A disk that is well after one refusal loses nothing; a mount that writes at
 * once answers the write; and the file is removed or cut to nothing, the volume
 * unmounted or made read-only, or another file removed, while the bytes are
 * refused. */
static void lost_calls(const struct shape *s, const uint8_t *made)
{
    struct file f, other;
    uint32_t ino;
    int i, rc;

    lost_begin(s, made, "one refusal", &f, 0, 1, 0);
    step = "the fsync";
    went(file_write(&f, 0, 9000), "a write");
    went(file_sync(&f, 9000), "an fsync");
    known[0].lax = 0;
    check(refusals == 1 && around_ino_err == 0 && bcache_refused(&dev, 0) == 0,
          "%d refusals, error %d", refusals, around_ino_err);
    file_close(&f);
    lost_end();

    lost_begin(s, made, "a mount that writes at once", &f, 0, -1, VFS_MS_SYNCHRONOUS);
    step = "the write";
    rc = file_write(&f, 0, 9000);
    if (rc == 9000) {
        rc = OPS->fsync(&mnt, f.open); /* as the VFS has it on such a mount */
        rc = rc == 0 ? around_ino_err : rc;
    }
    check(rc == -EIO && refusals > 0, "the write answers %d after %d refusals", rc, refusals);
    lost_settle();
    file_close(&f);
    lost_end();

    for (i = 0; i < 2; i++) {
        lost_begin(s, made, i ? "cut to nothing" : "removed", &f, 0, -1, 0);
        step = "the loss";
        went(file_write(&f, 0, 9000), "a write");
        lost_send(&f, LOST_FSYNC);
        step = i ? "the cut" : "the removal";
        if (i) {
            OPS->lock_node(&mnt, f.node);
            went(OPS->truncate(&mnt, f.open, 0, 1), "the cut");
            OPS->unlock_node(&mnt, f.node);
        } else {
            went(file_remove(0), "the removal");
        }
        file_close(&f);
        went(OPS->sync(&mnt), "a sync");
        lost_settle();
        known[0].may = (uint8_t)i;
        known[0].most = 0;
        lost_end();
    }

    for (i = 0; i < 2; i++) {
        lost_begin(s, made, i ? "a remount to read" : "an unmount", &f, 0, -1, 0);
        ino = ((struct ext2_node *)f.node)->ino;
        went(file_write(&f, 0, 9000), "a write");
        file_close(&f);
        step = "it";
        if (i) {
            went(OPS->remount(&mnt, VFS_MS_RDONLY, ""), "the remount");
            check(bcache_refused(&dev, 0) == 0, "bytes are refused still");
            went(OPS->remount(&mnt, 0, ""), "the remount to write");
        }
        lost_end();
        lost_told(ino);
    }

    lost_begin(s, made, "another file's removal", &f, 9000, -1, 0);
    went(file_create(&other, 2), "a create");
    went(file_write(&other, 0, 3000), "a write");
    went(file_sync(&other, 3000), "an fsync");
    file_close(&other);
    step = "the removal";
    went(file_write(&f, 0, 9000), "a write in place");
    lost_beside = f;
    if (!em->journal) {
        went(ext2_writeback_drain(em), "a drain");
    }
    rtc_hook = lost_beside_write;
    went(file_remove(2), "the removal");
    check(!rtc_hook && refusals > 0, "void: no write was refused");
    known[2].may = 0;
    went(OPS->sync(&mnt), "a sync");
    lost_settle();
    file_close(&f);
    lost_end();
}

/** Refused bytes that are written again before the work of the mount has given
 * them up go to the disk, and an fsync that answers for them has a stop find
 * them, though the log had their blocks without them, in a leaf that nothing
 * else changes. */
static void lost_again(const struct shape *s, const uint8_t *made)
{
    uint8_t *cut = memory(disk_bytes);
    struct file f;

    lost_begin(s, made, "written again", &f, 0, -1, 0);
    step = "the loss";
    lost_write(&f, LOST_PIECES, 1);
    lost_send(&f, LOST_FSYNC);
    lost_told(((struct ext2_node *)f.node)->ino);
    lost_refuse(-1, 0, 0, 0);
    step = "the bytes again";
    went(file_write(&f, 0, 12288), "a write");
    went(file_sync(&f, 77824), "an fsync");
    check(around_ino_err == 0, "an error %d for bytes that went", around_ino_err);
    memcpy(cut, disk, disk_bytes);
    known[0].sure = 12288;
    file_close(&f);
    lost_end();
    step = "a stop after the fsync";
    known[1].must = 0;
    known[1].least = 0;
    known[1].lax = s->features ? 0 : LAX_OWN;
    (s->features ? cut_judge : plain_judge)(cut, known, "after it");
    free(cut);
}

/** A new file that lost bytes takes another's name: with no journal the rename
 * fails and the other stays, and with one it goes on, as on Linux. */
static void lost_rename(const struct shape *s, const uint8_t *made)
{
    struct file f, old;
    int rc;

    lost_begin(s, made, "a rename", &f, 0, -1, 0);
    went(file_create(&old, 2), "a create");
    went(file_write(&old, 0, 3000), "a write");
    went(file_sync(&old, 3000), "an fsync");
    file_close(&old);
    step = "the rename";
    went(file_write(&f, 0, 9000), "a write");
    file_close(&f);
    OPS->lock_node(&mnt, mnt.root);
    rc = OPS->rename(&mnt, mnt.root, "f0", mnt.root, "f2");
    OPS->unlock_node(&mnt, mnt.root);
    if (s->features) {
        check(rc == 0, "the rename: %d", rc);
        known[2] = known[0]; /* under the other's name its bytes are not the other's */
        went(file_remove(2), "a removal");
        known[2].may = 0;
        known[0].may = 0;
    } else {
        check(rc == -EIO, "the rename answers %d", rc);
    }
    went(OPS->sync(&mnt), "a sync");
    lost_settle();
    lost_end();
}

/** A failed write of the journal, of a block of the volume's own or of a flush
 * stops the mount as before, whatever is refused beside it. With no journal
 * the unmount tries all of it again, on a disk that works again by then, and
 * loses nothing. */
static void lost_stop(const struct shape *s, const uint8_t *made)
{
    static const char *const kinds[] = {"", "the log", "metadata", "a flush"};
    int kind, rc;

    for (kind = s->features ? REFUSE_LOG : REFUSE_META; kind <= REFUSE_FLUSH; kind++) {
        struct file f;

        lost_begin(s, made, kinds[kind], &f, 0, -1, 0);
        went(file_write(&f, 0, 9000), "a write");
        step = "the failure";
        if (kind == REFUSE_META && s->features) {
            went(OPS->sync(&mnt), "a sync");
        }
        refusals = 0;
        refuse_kind = kind;
        rc = OPS->sync(&mnt);
        rc = rc == 0 && refuse_kind ? bcache_sync(&dev) : rc;
        check(!refuse_kind, "void: nothing of the kind was written");
        check(rc == -EIO && (mnt.write_error || ext2_failed(em)), "the mount goes on: %d", rc);
        rc = s->features ? OPS->sync(&mnt) : -EIO; /* with no journal the next one tries again */
        check(rc != 0, "a sync answers 0 on a mount that failed");
        refuse_kind = 0;
        lost_refuse(-1, 0, 0, 0);
        file_close(&f);
        (void)volume_unmount();
        dev.flags &= ~(uint32_t)BLOCK_WRITE_FAILED;
        step = "the volume afterwards";
        known[1].lax = 0;
        /* A mount that stops between two commits leaves the pointers. */
        known[0].lax = lost_tree(s) ? LAX_OWN : LAX_ANY;
        if (!s->features) {
            known[0].lax = 0;
            known[0].must = known[1].must = 1;
            known[0].least = 9000;
            known[1].least = LOST_OTHER;
        }
        (s->features ? cut_judge : plain_judge)(disk, known, "the end");
    }
}

/* A cache block of the volume past what the row below needs, and the two inodes
 * that share it. */
#define HALVES_BLOCK 900
#define HALVES_ONE   101
#define HALVES_OTHER 102

/** The `refusal` and `names` of the row below, whose block names nothing. */
static int halves_refused(void *arg)
{
    (void)arg;
    return 1;
}

static int halves_names(void *arg, uint64_t blk, int level, uint8_t *data)
{
    (void)arg;
    (void)blk;
    (void)level;
    (void)data;
    return 0;
}

/** Give one half of the row's block to an inode, with its bytes in it, and mark
 * the whole block, as the write batch does on a volume of small blocks. */
static void halves_put(struct bbuf *b, int half)
{
    bytes_of(half, 0, 2048);
    memcpy(b->data + half * 2048, bytes, 2048);
    bcache_dirty_owned(b, half ? HALVES_OTHER : HALVES_ONE);
    bcache_data(b, (uint32_t)half * 2048, 2048, half ? HALVES_OTHER : HALVES_ONE, 1);
}

/** Two files' new blocks in one buffer of the cache, on a device without a
 * journal, of which the disk refuses one. The other's is on the disk, waits for
 * a flush as any write does, and is missing no more when it was before. */
static void lost_halves(const uint8_t *made)
{
    uint32_t file, half;
    struct bbuf *b;

    row = "two files in one block";
    disk_load(made);
    dev.flags |= BLOCK_WRITE_THROUGH; /* it has a cache, which a flush empties */
    went(bcache_refusals(&dev, halves_refused, halves_names, 0), "the refusals");
    for (half = 0; half < 2; half++) {
        uint64_t unflushed = dev.writes_unflushed, lba = 0, count = disk_bytes / 512;

        step = half ? "the second refused" : "the first refused";
        lost_refuse((int)half, 0, 2048, -1);
        b = bcache_get(&dev, HALVES_BLOCK);
        halves_put(b, 0);
        halves_put(b, 1);
        bcache_release(b);
        went(bcache_sync_block_ordered(&dev, HALVES_BLOCK), "the write");
        check(refusals > 0, "void: nothing was refused");
        check(dev.writes_unflushed != unflushed, "the write of a half counts for no flush");
        file = half ? HALVES_ONE : HALVES_OTHER;
        check(!bcache_missing(&dev, file, 0, &lba, &count), "the half that went is missing");
        lba = 0;
        count = disk_bytes / 512;
        file = half ? HALVES_OTHER : HALVES_ONE;
        check(bcache_missing(&dev, file, 0, &lba, &count) && count == 4,
              "the refused half is not missing");
    }
    lost_refuse(-1, 0, 0, 0);
    (void)bcache_refusals(&dev, 0, 0, 0);
    disk_load(made);
}

/** The calls that meet refused bytes, and what still stops a mount. */
static void lost_other_rows(void)
{
    int i;

    for (i = 0; i < LOST_SHAPES; i++) {
        uint8_t *made = lost_volume(lost_shapes[i]);

        if (i == 0) {
            lost_halves(made);
        }
        lost_calls(lost_shapes[i], made);
        lost_again(lost_shapes[i], made);
        lost_rename(lost_shapes[i], made);
        lost_stop(lost_shapes[i], made);
        free(made);
    }
}

static void lost_over_rows(void)
{
    lost_way(LOST_OVER);
}

static void lost_new_rows(void)
{
    lost_way(LOST_NEW);
}

static void lost_close_rows(void)
{
    lost_way(LOST_CLOSE);
}

static void lost_pieces_rows(void)
{
    lost_way(LOST_PIECES);
}

static void lost_full_rows(void)
{
    lost_way(LOST_FULL);
}

#endif
