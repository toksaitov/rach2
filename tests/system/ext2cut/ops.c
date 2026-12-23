/*
 * ops.c: the ext2cut load of every operation whose writes ext2 orders, run by
 * several processes at once from a seed the console prints: files made,
 * grown, overwritten, truncated and removed, with a pointer block at each
 * level; renames in a directory and between two, over a file and over an
 * empty directory; hard links; short and long symbolic links; extended
 * attributes, among them a block shared by several files; O_TMPFILE files
 * named later or never; files removed while open; with fsync, fdatasync, a
 * directory's fsync and sync between, and, when asked, a nearly full volume
 * and memory pressure that makes the cache write back by itself; files added
 * as Nix adds store paths, behind a lock file whose removal frees a block;
 * and an end that has ext2 keep frees through a remount, an ENOSPC and a
 * mount stopped by a fault.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#include "cut.h"

/* A file's bytes are records of RECORD bytes, each naming the file, the
 * generation of its write and its own offset, as replay.py reads them. */
#define RECORD    32
/* A file's bytes lie below FLAT, or in the chunks of SLOT. */
#define FLAT      65536
#define NSLOT     3
#define MAXOBJ    96
#define MAXHELD   3
#define MAXFILL   2048
#define MAXSHARE  8
#define NAREA     3
/* The most directories of ours from an area down to a file, without
 * `cut.deep=`, and the most that one may ask for. */
#define MAXDEPTH  3
#define DEEPDEPTH 6

/* The first chunk behind the single, the double and the triple indirect
 * block, with blocks of 4 KiB. */
static const long long SLOT[NSLOT] = {12, 12 + 1024, 12 + 1024 + 1024 * 1024};

struct obj {
    char kind;      /* 0 free, 'f' file, 'h' hard link, 'l' symlink, 'd' directory */
    char name[40];  /* its name in its parent */
    int parent;     /* the index of its 'd' parent, or -1 - its area */
    unsigned id;    /* the number its name and its bytes carry */
    unsigned gen;   /* the generation of its last write */
    long long size; /* a file's size after its last change */
    unsigned far;   /* the slots a file was written at, a bit each */
    int target;     /* a hard link's file, -1 once the file was replaced */
    int synced;     /* the host holds its path to its synced state */
};

static struct obj obj[MAXOBJ];
static char area[NAREA][32];
static int held[MAXHELD] = {-1, -1, -1};
static unsigned long long rng;
static unsigned next_id = 1;
static char who;
static long procs, me, nfill[2], nshare, deepest = MAXDEPTH;
static unsigned char filled[2][MAXFILL];
static unsigned char unshared[MAXSHARE];

/** The next number of the process's generator, xorshift64*. */
static unsigned long long draw(void)
{
    rng ^= rng >> 12;
    rng ^= rng << 25;
    rng ^= rng >> 27;
    return rng * 2685821657736338717ULL;
}

/** A number from 0 to `n` - 1. */
static long pick(long n)
{
    return n > 0 ? (long)(draw() % (unsigned long long)n) : 0;
}

/** Go on past `rc` < 0 when it is ENOSPC, the answer of a volume that is
 * full or out of inodes, or one of `also`, 0 for none; fail on another.
 * Return whether the call succeeded. */
static int done(long rc, int also, const char *what)
{
    if (rc >= 0)
        return 1;
    require(errno == ENOSPC || (also && errno == also), what);
    return 0;
}

/** The path of object `k`. */
static void path(int k, char *buf, size_t size)
{
    if (obj[k].parent < 0) {
        snprintf(buf, size, "%s/%s", area[-1 - obj[k].parent], obj[k].name);
    } else {
        char up[160];

        path(obj[k].parent, up, sizeof(up));
        snprintf(buf, size, "%s/%s", up, obj[k].name);
    }
}

/** A free slot of the table, or -1. */
static int fresh(void)
{
    int k;

    for (k = 0; k < MAXOBJ; k++)
        if (!obj[k].kind)
            return k;
    return -1;
}

/** A random object of kind `kind` for which `ok` holds, or -1. */
static int any(char kind, int (*ok)(int))
{
    int k, n = 0, chosen = -1;

    for (k = 0; k < MAXOBJ; k++)
        if (obj[k].kind == kind && (!ok || ok(k)) && pick(++n) == 0)
            chosen = k;
    return chosen;
}

/** A parent for a new name: an area, or now and then a directory of ours. */
static int place(void)
{
    int d = pick(4) == 0 ? any('d', NULL) : -1;

    return d >= 0 ? d : -1 - (int)pick(NAREA);
}

/** Fill `buf` with the records of a write of `len` bytes at `at` of the file
 * numbered `id`, generation `gen`. */
static void records(char *buf, unsigned id, unsigned gen, long long at, long len)
{
    long k;

    for (k = 0; k < len; k += RECORD) {
        char line[RECORD + 8];
        int n = snprintf(line, sizeof(line), "%c.%06x %04x %012llx", who, id & 0xFFFFFF,
                         gen & 0xFFFF, at + k);

        memset(buf + k, ' ', RECORD);
        memcpy(buf + k, line, n);
        buf[k + RECORD - 1] = '\n';
    }
}

/** Write `len` bytes of records at `at` of the open file `fd`; return
 * whether all went, ENOSPC answering no. */
static int put_records(int fd, unsigned id, unsigned gen, long long at, long len)
{
    static char buf[FLAT];
    long rc;

    records(buf, id, gen, at, len);
    rc = pwrite(fd, buf, len, at);
    if (rc == len)
        return 1;
    require(rc >= 0 || errno == ENOSPC, "write records");
    return 0;
}

/** Note the size of file `k` from its open `fd`, cut to whole records when a
 * write stopped part way. */
static void resize(int k, int fd)
{
    struct stat st;

    require(fstat(fd, &st) == 0, "fstat");
    if (st.st_size % RECORD) {
        require(ftruncate(fd, st.st_size - st.st_size % RECORD) == 0, "cut a part record");
        st.st_size -= st.st_size % RECORD;
    }
    obj[k].size = st.st_size;
}

/** A length of records, mostly short, now and then past the direct
 * blocks. */
static long length(void)
{
    switch (pick(4)) {
    case 0:
        return RECORD * (1 + pick(16));
    case 1:
        return RECORD * (1 + pick(128));
    case 2:
        return RECORD * (1 + pick(1024));
    default:
        return RECORD * (1 + pick(FLAT / RECORD));
    }
}

/** The digest of file `k` from its open `fd`, over the chunks it may hold
 * bytes in, ascending, each once: those below FLAT, the first slot among
 * them, and the slots past FLAT it was written at. */
static unsigned long file_digest(int k, int fd)
{
    long long chunks[FLAT / CHUNK + NSLOT];
    int n = 0, s;

    for (n = 0; n < FLAT / CHUNK; n++)
        chunks[n] = n;
    for (s = 0; s < NSLOT; s++)
        if ((obj[k].far & (1u << s)) && SLOT[s] >= FLAT / CHUNK)
            chunks[n++] = SLOT[s];
    return digest(fd, obj[k].size, chunks, n);
}

/** fsync the directory `p`. */
static void sync_path(const char *p)
{
    int fd = open(p, O_RDONLY | O_DIRECTORY);

    require(fd >= 0 && fsync(fd) == 0 && close(fd) == 0, p);
}

/** fsync the directories above object `k`, its parent's first. */
static void sync_up(int k)
{
    char p[192];
    int d = obj[k].parent;

    for (; d >= 0; d = obj[d].parent) {
        path(d, p, sizeof(p));
        sync_path(p);
    }
    sync_path(area[-1 - d]);
}

/** Tell the host that file or symlink `k` is synced, as it reads now. */
static void note(int k)
{
    char p[192], target[4096];
    struct stat st;
    int fd;
    long n;

    path(k, p, sizeof(p));
    if (obj[k].kind == 'l') {
        n = readlink(p, target, sizeof(target));
        require(n > 0, p);
        say("ext2cut: synced l %s %ld %08lx\n", p, n, crc32(0, target, (unsigned long)n));
    } else {
        fd = open(p, O_RDONLY);
        require(fd >= 0 && fstat(fd, &st) == 0, p);
        if (st.st_size != obj[k].size)
            fail("%s holds %lld bytes, where its writes left %lld", p, (long long)st.st_size,
                 obj[k].size);
        say("ext2cut: synced f %s %lld %08lx\n", p, obj[k].size, file_digest(k, fd));
        require(close(fd) == 0, p);
    }
    obj[k].synced = 1;
}

/** Before object `k` changes or goes, end what the host holds for it, and
 * for the files below it when it is a directory. */
static void unsync(int k)
{
    char p[192];
    int j;

    if (obj[k].kind == 'd') {
        for (j = 0; j < MAXOBJ; j++)
            if (obj[j].kind && obj[j].parent == k)
                unsync(j);
        return;
    }
    if (obj[k].synced) {
        path(k, p, sizeof(p));
        change(p);
        obj[k].synced = 0;
    }
}

/** Whether object `j` is `k` or lies in directory `k`. */
static int below(int j, int k)
{
    for (; j >= 0; j = obj[j].parent)
        if (j == k)
            return 1;
    return 0;
}

/** Before object `k`, whose entry was `was`, takes the name its entry holds
 * now, tell the host where each synced file at or below it goes. */
static void moving(int k, const struct obj *was)
{
    struct obj now = obj[k];
    char p[192], q[192];
    int j;

    for (j = 0; j < MAXOBJ; j++) {
        if (!obj[j].kind || obj[j].kind == 'd' || !obj[j].synced || !below(j, k))
            continue;
        obj[k] = *was;
        path(j, p, sizeof(p));
        obj[k] = now;
        path(j, q, sizeof(q));
        move(p, q);
    }
}

/** Object `k` keeps the name of `was` when its rename failed; tell the host
 * that its files stay where they were. */
static void stay(int k, const struct obj *was)
{
    struct obj failed = obj[k];

    obj[k] = *was;
    moving(k, &failed);
}

/** The directories of ours from the area down to object `k`, `k` among
 * them when it is one. */
static int depth(int k)
{
    int n = 0;

    for (; k >= 0; k = obj[k].parent)
        n += obj[k].kind == 'd';
    return n;
}

/** The levels of directories at and below directory `k`, 1 for one that
 * holds none. */
static int height(int k)
{
    int j, h, most = 1;

    for (j = 0; j < MAXOBJ; j++) {
        if (obj[j].kind != 'd' || obj[j].parent != k)
            continue;
        h = 1 + height(j);
        if (h > most)
            most = h;
    }
    return most;
}

/** A parent for directory `k`, or for a new one when `k` is -1: an area,
 * or now and then a directory of ours that `k` does not hold and under which
 * the tree stays within `deepest`. */
static int dir_place(int k)
{
    int d = pick(2) ? any('d', NULL) : -1;

    if (d >= 0 && k >= 0 && below(d, k))
        d = -1;
    if (d >= 0 && depth(d) + (k >= 0 ? height(k) : 1) > deepest)
        d = -1;
    return d >= 0 ? d : -1 - (int)pick(NAREA);
}

/** Whether object `k` is a file with no hard link to it. */
static int unlinked(int k)
{
    int j;

    for (j = 0; j < MAXOBJ; j++)
        if (obj[j].kind == 'h' && obj[j].target == k)
            return 0;
    return 1;
}

/** Whether directory `k` holds nothing. */
static int empty(int k)
{
    int j;

    for (j = 0; j < MAXOBJ; j++)
        if (obj[j].kind && obj[j].parent == k)
            return 0;
    return 1;
}

/** Whether object `k` is a file whose bytes lie below FLAT alone. */
static int flat(int k)
{
    return obj[k].far == 0 && obj[k].size <= FLAT;
}

/** Whether object `k` has a size. */
static int sized(int k)
{
    return obj[k].size > 0;
}

/** Make a file of records, synced now and then. */
static void op_create(void)
{
    char p[192];
    int k = fresh(), fd, ok;
    long len = length();

    if (k < 0)
        return;
    obj[k] = (struct obj){'f', "", place(), next_id++, 1, 0, 0, -1, 0};
    snprintf(obj[k].name, sizeof(obj[k].name), "%c.%x", who, obj[k].id);
    path(k, p, sizeof(p));
    fd = open(p, O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (!done(fd, 0, p)) {
        obj[k].kind = 0;
        return;
    }
    ok = put_records(fd, obj[k].id, obj[k].gen, 0, len);
    resize(k, fd);
    if (ok && pick(3) == 0) {
        require(fsync(fd) == 0, p);
        sync_up(k);
        require(close(fd) == 0, p);
        note(k);
        return;
    }
    require(close(fd) == 0, p);
}

/**
 * Make file `k`, a free slot, as Nix adds a store path: a lock file beside
 * it first, then the file, synced one time in `odds`, then the lock's name
 * removed and a byte written into it, so that its close frees a block. Each
 * free is one ext2 keeps while the volume has room (ext2.Readme.md). ENOSPC
 * gives the file up.
 */
static void lock_round(int k, long odds)
{
    char p[192], lock[200];
    int l, fd, ok;

    obj[k] = (struct obj){'f', "", place(), next_id++, 1, 0, 0, -1, 0};
    snprintf(obj[k].name, sizeof(obj[k].name), "%c.%x", who, obj[k].id);
    path(k, p, sizeof(p));
    snprintf(lock, sizeof(lock), "%s.lock", p);
    l = open(lock, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (!done(l, 0, lock)) {
        obj[k].kind = 0;
        return;
    }
    fd = open(p, O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (done(fd, 0, p)) {
        ok = put_records(fd, obj[k].id, obj[k].gen, 0, RECORD * (1 + pick(128)));
        resize(k, fd);
        if (ok && pick(odds) == 0) {
            require(fsync(fd) == 0, p);
            sync_up(k);
            require(close(fd) == 0, p);
            note(k);
        } else {
            require(close(fd) == 0, p);
        }
    } else {
        obj[k].kind = 0;
    }
    require(unlink(lock) == 0, lock);
    (void)done(write(l, "d", 1), 0, lock);
    require(close(l) == 0, lock);
}

/** Add one to eight files in a row as Nix adds store paths. */
static void op_lock(void)
{
    int n = 1 + (int)pick(8), k;

    while (n-- > 0 && (k = fresh()) >= 0)
        lock_round(k, 4);
}

/** Make a file with a block at offset 0 and behind some of the pointer
 * blocks, the triple indirect among them now and then. */
static void op_sparse(void)
{
    char p[192];
    int k = fresh(), fd, s;

    if (k < 0)
        return;
    obj[k] = (struct obj){'f', "", place(), next_id++, 1, 0, 0, -1, 0};
    snprintf(obj[k].name, sizeof(obj[k].name), "%c.%x", who, obj[k].id);
    path(k, p, sizeof(p));
    fd = open(p, O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (!done(fd, 0, p)) {
        obj[k].kind = 0;
        return;
    }
    put_records(fd, obj[k].id, obj[k].gen, 0, RECORD * (1 + pick(128)));
    for (s = 0; s < NSLOT; s++)
        if (pick(3) != 0 && put_records(fd, obj[k].id, obj[k].gen, SLOT[s] * CHUNK, CHUNK))
            obj[k].far |= 1u << s;
    resize(k, fd);
    if (pick(3) == 0) {
        require(fdatasync(fd) == 0, p);
        sync_up(k);
        require(close(fd) == 0, p);
        note(k);
        return;
    }
    require(close(fd) == 0, p);
}

/** Append records to a file whose bytes lie below FLAT. */
static void op_append(void)
{
    char p[192];
    int k = any('f', flat), fd;
    long len = length();

    if (k < 0 || obj[k].size + len > FLAT)
        return;
    unsync(k);
    path(k, p, sizeof(p));
    fd = open(p, O_WRONLY | O_APPEND);
    require(fd >= 0, p);
    obj[k].gen++;
    put_records(fd, obj[k].id, obj[k].gen, obj[k].size, len);
    resize(k, fd);
    require(close(fd) == 0, p);
}

/** Overwrite records in place, below FLAT or a slot written before. */
static void op_overwrite(void)
{
    char p[192];
    int k = any('f', sized), fd, s = (int)pick(NSLOT);
    long long at;
    long len;

    if (k < 0)
        return;
    if ((obj[k].far & (1u << s)) && SLOT[s] * CHUNK < obj[k].size && pick(2)) {
        at = SLOT[s] * CHUNK;
        len = CHUNK;
    } else {
        long long top = obj[k].size < FLAT ? obj[k].size : FLAT;

        at = RECORD * pick((long)(top / RECORD));
        len = RECORD * (1 + pick((long)((top - at) / RECORD)));
    }
    unsync(k);
    path(k, p, sizeof(p));
    fd = open(p, O_WRONLY);
    require(fd >= 0, p);
    obj[k].gen++;
    put_records(fd, obj[k].id, obj[k].gen, at, len);
    if (pick(4) == 0) {
        require(fdatasync(fd) == 0, p);
        sync_up(k);
        require(close(fd) == 0, p);
        note(k);
        return;
    }
    require(close(fd) == 0, p);
}

/** Truncate a file shorter: to nothing, inside its first blocks, or below
 * one of its slots, which frees the pointer blocks of that level. */
static void op_shorten(void)
{
    char p[192];
    int k = any('f', sized), s;
    long long to;

    if (k < 0)
        return;
    s = (int)pick(NSLOT);
    if ((obj[k].far & (1u << s)) && pick(2))
        to = SLOT[s] * CHUNK - RECORD * pick(4);
    else if (pick(4) == 0)
        to = 0;
    else
        to = RECORD * pick((long)((obj[k].size < FLAT ? obj[k].size : FLAT) / RECORD));
    if (to >= obj[k].size)
        return;
    unsync(k);
    path(k, p, sizeof(p));
    require(truncate(p, to) == 0, p);
    obj[k].size = to;
    for (s = 0; s < NSLOT; s++)
        if (SLOT[s] * CHUNK >= to)
            obj[k].far &= ~(1u << s);
}

/** Truncate a file longer, a hole at its end. */
static void op_lengthen(void)
{
    char p[192];
    int k = any('f', NULL);
    long long to;

    if (k < 0)
        return;
    to = obj[k].size + RECORD * (1 + pick(4096));
    if (pick(4) == 0)
        to = SLOT[pick(NSLOT)] * CHUNK + RECORD * pick(128);
    if (to <= obj[k].size)
        return;
    unsync(k);
    path(k, p, sizeof(p));
    if (!done(truncate(p, to), 0, p))
        return;
    obj[k].size = to;
}

/** Write a file's next generation under a second name and rename it over
 * the first, synced before now and then, as an editor saves. Its hard links
 * keep the old inode, and the first of them stands for the old file from
 * then on. Nothing happens when `k` is -1. */
static void replace(int k)
{
    char p[192], q[200];
    int fd, ok, j, heir = -1;
    long len = length();

    if (k < 0)
        return;
    path(k, p, sizeof(p));
    snprintf(q, sizeof(q), "%s.n", p);
    fd = open(q, O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (!done(fd, 0, q))
        return;
    ok = put_records(fd, obj[k].id, obj[k].gen + 1, 0, len);
    if (!ok) {
        require(close(fd) == 0 && unlink(q) == 0, q);
        return;
    }
    if (pick(2))
        require(fsync(fd) == 0, q);
    for (j = 0; j < MAXOBJ; j++) {
        if (obj[j].kind != 'h' || obj[j].target != k)
            continue;
        if (heir < 0) {
            struct obj link = obj[j];

            heir = j;
            obj[j] = obj[k];
            obj[j].parent = link.parent;
            memcpy(obj[j].name, link.name, sizeof(obj[j].name));
        } else {
            obj[j].target = heir;
        }
    }
    if (heir >= 0 && obj[k].synced) {
        path(heir, q, sizeof(q));
        move(p, q);
        snprintf(q, sizeof(q), "%s.n", p);
        obj[k].synced = 0;
    }
    unsync(k);
    require(close(fd) == 0, q);
    require(rename(q, p) == 0, q);
    obj[k].gen++;
    obj[k].size = len;
    obj[k].far = 0;
    if (pick(3) == 0) {
        sync_up(k);
        note(k);
    }
}

/** Replace one of the files, as `replace` does. */
static void op_replace(void)
{
    replace(any('f', NULL));
}

/** Rename a file, a symlink or a directory in its directory, or into
 * another. */
static void op_rename(void)
{
    static const char kinds[] = "ffld";
    char p[192], q[192];
    struct obj was;
    int k = any(kinds[pick(4)], NULL);
    size_t at;

    if (k < 0)
        return;
    path(k, p, sizeof(p));
    was = obj[k];
    if (pick(2))
        obj[k].parent = obj[k].kind == 'd' ? dir_place(k) : place();
    at = (size_t)snprintf(obj[k].name, sizeof(obj[k].name), "%c.%x", who, obj[k].id);
    if (pick(2))
        snprintf(obj[k].name + at, sizeof(obj[k].name) - at, ".r%lx", pick(256));
    path(k, q, sizeof(q));
    if (strcmp(p, q) == 0 || access(q, F_OK) == 0) {
        obj[k] = was;
        return;
    }
    if (obj[k].kind == 'd')
        dir_move(p, q);
    moving(k, &was);
    if (!done(rename(p, q), 0, q))
        stay(k, &was);
}

/** Rename a directory, with what it holds, over an empty one. */
static void op_rename_over_dir(void)
{
    char p[192], q[192];
    struct obj was;
    int e = any('d', empty), m = any('d', NULL);

    if (e < 0 || m < 0 || e == m || below(e, m) || depth(e) - 1 + height(m) > deepest)
        return;
    path(m, p, sizeof(p));
    path(e, q, sizeof(q));
    was = obj[m];
    obj[m].parent = obj[e].parent;
    memcpy(obj[m].name, obj[e].name, sizeof(obj[m].name));
    dir_move(p, q);
    moving(m, &was);
    removing(q);
    if (!done(rename(p, q), 0, q)) {
        stay(m, &was);
        return;
    }
    obj[e].kind = 0;
}

/** Whether object `k` is synced. */
static int is_synced(int k)
{
    return obj[k].synced;
}

/** Sync file `k` and the directories above it, and name it synced. */
static void sync_file(int k)
{
    char p[192];
    int fd;

    path(k, p, sizeof(p));
    fd = open(p, O_RDONLY);
    require(fd >= 0 && fsync(fd) == 0 && close(fd) == 0, p);
    sync_up(k);
    note(k);
}

/** Make one or two new directories, or up to one fewer than `cut.deep=`, each
 * in the one before, and with no sync between move a synced file into the
 * last: by rename, by a link and the removal of the old name, or by a link and
 * a new file renamed over the old name; or rename a directory of ours there. A
 * stop must leave the file a path, which the medium may lack for every new
 * directory on it. */
static void op_movenew(void)
{
    char p[192], q[192];
    struct obj was;
    int way = (int)pick(4), n = 1 + (int)pick(deepest - 1), top, k, i, j, last = -1;

    k = way == 3 ? any('d', NULL) : any('f', is_synced);
    if (k < 0 && way != 3) {
        k = any('f', NULL);
        if (k >= 0)
            sync_file(k);
    }
    if (k < 0)
        return;
    if (way == 3) {
        if (height(k) + n > deepest)
            n = (int)deepest - height(k);
        if (n < 1)
            return;
        top = -1 - (int)pick(NAREA);
    } else {
        top = place();
        if (top >= 0 && depth(top) + n > deepest)
            top = -1 - (int)pick(NAREA);
    }
    for (i = 0; i < n; i++) {
        j = fresh();
        if (j < 0)
            return;
        obj[j] = (struct obj){'d', "", i ? last : top, next_id++, 0, 0, 0, -1, 0};
        snprintf(obj[j].name, sizeof(obj[j].name), "%c.%x", who, obj[j].id);
        path(j, q, sizeof(q));
        if (!done(mkdir(q, 0755), 0, q)) {
            obj[j].kind = 0;
            return;
        }
        last = j;
    }
    path(k, p, sizeof(p));
    was = obj[k];
    obj[k].parent = last;
    path(k, q, sizeof(q));
    if (way == 0 || way == 3) {
        if (way == 3)
            dir_move(p, q);
        moving(k, &was);
        if (!done(rename(p, q), 0, q))
            stay(k, &was);
    } else if (way == 1) {
        if (!done(link(p, q), EMLINK, q)) {
            obj[k] = was;
            return;
        }
        moving(k, &was);
        require(unlink(p) == 0, p);
    } else {
        obj[k] = was;
        j = fresh();
        if (j < 0)
            return;
        obj[j] = (struct obj){'h', "", last, obj[k].id, 0, 0, 0, k, 0};
        snprintf(obj[j].name, sizeof(obj[j].name), "%c.%x.l%x", who, obj[k].id, next_id++);
        path(j, q, sizeof(q));
        if (!done(link(p, q), EMLINK, q)) {
            obj[j].kind = 0;
            return;
        }
        replace(k);
    }
}

/** Give a file another name, in its directory or another. */
static void op_link(void)
{
    char p[192], q[192];
    int f = any('f', NULL), k = fresh();

    if (f < 0 || k < 0)
        return;
    obj[k] = (struct obj){'h', "", place(), obj[f].id, 0, 0, 0, f, 0};
    snprintf(obj[k].name, sizeof(obj[k].name), "%c.%x.l%x", who, obj[f].id, next_id++);
    path(f, p, sizeof(p));
    path(k, q, sizeof(q));
    if (!done(link(p, q), EMLINK, q))
        obj[k].kind = 0;
}

/** Remove a file's name, or every name of it but one, which then stands
 * for it. */
static void op_unlink(void)
{
    char p[192];
    int f = any('f', NULL), j, last = -1, all = pick(2);

    if (f < 0)
        return;
    for (j = 0; j < MAXOBJ; j++) {
        if (obj[j].kind != 'h' || obj[j].target != f)
            continue;
        if (last >= 0 || !all) {
            path(j, p, sizeof(p));
            require(unlink(p) == 0, p);
            obj[j].kind = 0;
        }
        if (all && last < 0)
            last = j;
    }
    if (!all && pick(2))
        return;
    path(f, p, sizeof(p));
    if (last >= 0) {
        struct obj was = obj[f];

        obj[f].parent = obj[last].parent;
        memcpy(obj[f].name, obj[last].name, sizeof(obj[f].name));
        obj[last].kind = 0;
        moving(f, &was);
    } else {
        unsync(f);
        obj[f].kind = 0;
    }
    require(unlink(p) == 0, p);
}

/** Remove a hard link alone. */
static void op_unlink_link(void)
{
    char p[192];
    int k = any('h', NULL);

    if (k < 0)
        return;
    path(k, p, sizeof(p));
    require(unlink(p) == 0, p);
    obj[k].kind = 0;
}

/** The target of the symbolic link numbered `id`, `len` bytes: its name
 * and a colon, repeated. */
static void target_of(char *buf, unsigned id, long len)
{
    char unit[24];
    int n = snprintf(unit, sizeof(unit), "%c.%x:", who, id);
    long k;

    for (k = 0; k < len; k++)
        buf[k] = unit[k % n];
    buf[len] = 0;
}

/** Make a symbolic link, short enough for its inode or long enough for a
 * block, synced now and then. */
static void op_symlink(void)
{
    static char target[4096];
    char p[192];
    int k = fresh();
    long len = pick(2) ? 1 + pick(56) : 64 + pick(3000);

    if (k < 0)
        return;
    obj[k] = (struct obj){'l', "", place(), next_id++, 0, len, 0, -1, 0};
    snprintf(obj[k].name, sizeof(obj[k].name), "%c.%x", who, obj[k].id);
    target_of(target, obj[k].id, len);
    path(k, p, sizeof(p));
    if (!done(symlink(target, p), 0, p)) {
        obj[k].kind = 0;
        return;
    }
    if (pick(3) == 0) {
        sync_up(k);
        note(k);
    }
}

/** Remove a symbolic link. */
static void op_unlink_symlink(void)
{
    char p[192];
    int k = any('l', NULL);

    if (k < 0)
        return;
    unsync(k);
    path(k, p, sizeof(p));
    require(unlink(p) == 0, p);
    obj[k].kind = 0;
}

/** Set, replace or remove an attribute of one of our files. */
static void op_xattr(void)
{
    char p[192], key[16], value[1024];
    int k = any('f', NULL);
    long len = 8 + pick(900), j;
    char unit[24];
    int n;

    if (k < 0)
        return;
    path(k, p, sizeof(p));
    snprintf(key, sizeof(key), "user.k%ld", pick(4));
    if (pick(3) == 0) {
        require(removexattr(p, key) == 0 || errno == ENODATA, p);
        return;
    }
    n = snprintf(unit, sizeof(unit), "own %c.%06x ", who, obj[k].id & 0xFFFFFF);
    for (j = 0; j < len; j++)
        value[j] = unit[j % n];
    done(setxattr(p, key, value, (size_t)len, 0), 0, p);
}

/** Change or remove the attribute of a file whose block the host made
 * shared, which takes the file's reference off the block. */
static void op_xattr_shared(void)
{
    char p[64], value[256];
    long k = pick(nshare), j;
    char unit[24];
    int n;

    if (nshare == 0 || k % procs != me || unshared[k])
        return;
    snprintf(p, sizeof(p), VOLUME "/x/x.%lx", k);
    if (pick(2)) {
        require(removexattr(p, "user.s") == 0 || errno == ENODATA, p);
        return;
    }
    n = snprintf(unit, sizeof(unit), "own x.%06lx ", k);
    for (j = 0; j < 200; j++)
        value[j] = unit[j % n];
    done(setxattr(p, "user.s", value, 200, 0), 0, p);
}

/** Make a file with no name, write it, and name it, or close it so that
 * it goes. */
static void op_tmpfile(void)
{
    char p[192], dir[160];
    int k = fresh(), fd;
    long len = length();

    if (k < 0)
        return;
    obj[k] = (struct obj){'f', "", place(), next_id++, 1, 0, 0, -1, 0};
    snprintf(obj[k].name, sizeof(obj[k].name), "%c.%x", who, obj[k].id);
    if (obj[k].parent >= 0)
        path(obj[k].parent, dir, sizeof(dir));
    else
        snprintf(dir, sizeof(dir), "%s", area[-1 - obj[k].parent]);
    fd = open(dir, O_TMPFILE | O_RDWR, 0644);
    if (!done(fd, 0, dir)) {
        obj[k].kind = 0;
        return;
    }
    if (!put_records(fd, obj[k].id, obj[k].gen, 0, len) || pick(3) == 0) {
        if (pick(2))
            require(fsync(fd) == 0, "fsync O_TMPFILE");
        require(close(fd) == 0, dir);
        obj[k].kind = 0;
        return;
    }
    resize(k, fd);
    if (pick(2))
        require(fsync(fd) == 0, "fsync O_TMPFILE");
    path(k, p, sizeof(p));
    if (!done(linkat(fd, "", AT_FDCWD, p, AT_EMPTY_PATH), 0, p)) {
        require(close(fd) == 0, dir);
        obj[k].kind = 0;
        return;
    }
    if (pick(3) == 0) {
        require(fsync(fd) == 0, p);
        sync_up(k);
        require(close(fd) == 0, p);
        note(k);
        return;
    }
    require(close(fd) == 0, p);
}

/** Close a file removed while open. */
static void drop_held(int h)
{
    if (held[h] >= 0) {
        require(close(held[h]) == 0, "close a removed file");
        held[h] = -1;
    }
}

/** Remove a file with no other name while it is open, and write it on; it
 * goes at its last close, some operations later. */
static void op_remove_open(void)
{
    char p[192];
    int k = any('f', unlinked), h = (int)pick(MAXHELD), fd;

    if (k < 0)
        return;
    drop_held(h);
    unsync(k);
    path(k, p, sizeof(p));
    fd = open(p, O_RDWR);
    require(fd >= 0, p);
    require(unlink(p) == 0, p);
    obj[k].kind = 0;
    if (obj[k].size + 4096 <= FLAT)
        put_records(fd, obj[k].id, obj[k].gen + 1, obj[k].size, RECORD * (1 + pick(128)));
    if (pick(3) == 0)
        require(fsync(fd) == 0, "fsync a removed file");
    held[h] = fd;
}

/** Make a directory in an area, or now and then in one of ours. */
static void op_mkdir(void)
{
    char p[192];
    int k = fresh();

    if (k < 0)
        return;
    obj[k] = (struct obj){'d', "", dir_place(-1), next_id++, 0, 0, 0, -1, 0};
    snprintf(obj[k].name, sizeof(obj[k].name), "%c.%x", who, obj[k].id);
    path(k, p, sizeof(p));
    if (!done(mkdir(p, 0755), 0, p))
        obj[k].kind = 0;
}

/** Remove an empty directory. */
static void op_rmdir(void)
{
    char p[192];
    int k = any('d', empty);

    if (k < 0)
        return;
    path(k, p, sizeof(p));
    removing(p);
    require(rmdir(p) == 0, p);
    obj[k].kind = 0;
}

/** Sync a file and the directories above it, and name it synced. */
static void op_fsync(void)
{
    char p[192];
    int k = any(pick(4) ? 'f' : 'l', NULL), fd;

    if (k < 0)
        return;
    if (obj[k].kind == 'f') {
        path(k, p, sizeof(p));
        fd = open(p, O_RDONLY);
        require(fd >= 0, p);
        require((pick(2) ? fsync(fd) : fdatasync(fd)) == 0, p);
        require(close(fd) == 0, p);
    }
    sync_up(k);
    note(k);
}

/** Sync a directory alone, or the whole system, which names a few of our
 * files synced. */
static void op_sync(void)
{
    int j, k;

    if (pick(3)) {
        sync_path(area[pick(NAREA)]);
        return;
    }
    sync();
    for (j = 0; j < 3; j++) {
        k = any(pick(4) ? 'f' : 'l', NULL);
        if (k >= 0)
            note(k);
    }
}

/** Remove one of the names that fill the shared areas, a hole in a full
 * directory block. */
static void op_unfill(void)
{
    char p[64];
    int a = (int)pick(2);
    long i;

    if (nfill[a] == 0)
        return;
    i = pick(nfill[a]);
    if (i % procs != me || filled[a][i])
        return;
    snprintf(p, sizeof(p), "%s/fill.%04ld", area[a], i);
    require(unlink(p) == 0, p);
    filled[a][i] = 1;
}

/** Remove one of the files of /x that share an attribute block, which
 * lowers the block's count as the inode goes. */
static void op_unshare(void)
{
    char p[64];
    long k = pick(nshare);

    if (nshare == 0 || k % procs != me || unshared[k])
        return;
    snprintf(p, sizeof(p), VOLUME "/x/x.%lx", k);
    require(unlink(p) == 0, p);
    unshared[k] = 1;
}

/* The operations, by the name cut.only= takes, with their weight in the
 * draw. */
static struct {
    const char *name;
    int weight;
    void (*run)(void);
} OPS[] = {
    {"create", 10, op_create},
    {"sparse", 2, op_sparse},
    {"append", 6, op_append},
    {"overwrite", 6, op_overwrite},
    {"shorten", 4, op_shorten},
    {"lengthen", 3, op_lengthen},
    {"replace", 5, op_replace},
    {"rename", 8, op_rename},
    {"overdir", 2, op_rename_over_dir},
    {"movenew", 4, op_movenew},
    {"link", 4, op_link},
    {"unlink", 5, op_unlink},
    {"unlinklink", 3, op_unlink_link},
    {"symlink", 5, op_symlink},
    {"unsymlink", 3, op_unlink_symlink},
    {"xattr", 5, op_xattr},
    {"shared", 2, op_xattr_shared},
    {"tmpfile", 5, op_tmpfile},
    {"removeopen", 3, op_remove_open},
    {"mkdir", 3, op_mkdir},
    {"rmdir", 2, op_rmdir},
    {"fsync", 5, op_fsync},
    {"sync", 3, op_sync},
    {"unfill", 1, op_unfill},
    {"unshare", 2, op_unshare},
    {"lock", 4, op_lock},
};

#define NOPS ((int)(sizeof(OPS) / sizeof(OPS[0])))

/** Leave in the draw only the operations that `cut.only=`, a list joined
 * by commas, names, when the kernel's arguments give it; the last such
 * argument counts, as `opt` takes it. */
static void only(void)
{
    const char *list = word("cut.only=");
    char name[16];
    int i, n;

    if (list == NULL)
        return;
    for (i = 0; i < NOPS; i++) {
        const char *at = list;
        int named = 0;

        while (*at && *at != ' ' && *at != '\n') {
            for (n = 0; *at && *at != ',' && *at != ' ' && *at != '\n' && n < 15; at++)
                name[n++] = *at;
            name[n] = 0;
            named |= strcmp(name, OPS[i].name) == 0;
            if (*at == ',')
                at++;
        }
        if (!named)
            OPS[i].weight = 0;
    }
}

/** Become process `p` of a load: its letter, its generator drawn from the
 * seed and its areas, the shared two and its own. */
static void enter(long seed, long p)
{
    me = p;
    who = (char)('a' + p);
    rng = (unsigned long long)seed * 0x9E3779B97F4A7C15ULL + (unsigned long long)p + 1;
    snprintf(area[0], sizeof(area[0]), VOLUME "/s0");
    snprintf(area[1], sizeof(area[1]), VOLUME "/s1");
    snprintf(area[2], sizeof(area[2]), VOLUME "/p%ld", p);
}

/** Process `p` of the load: `n` operations drawn from the seed. */
static void worker(long seed, long p, long n)
{
    int total = 0, i, w;
    long k;

    enter(seed, p);
    only();
    for (i = 0; i < NOPS; i++)
        total += OPS[i].weight;
    require(total > 0, "cut.only= names no operation");
    for (k = 0; k < n; k++) {
        w = (int)pick(total);
        for (i = 0; w >= OPS[i].weight; i++)
            w -= OPS[i].weight;
        OPS[i].run();
    }
    for (i = 0; i < MAXHELD; i++)
        drop_held(i);
    _exit(0);
}

/** Touch `mib` MiB of memory, let it go and take it again, until killed,
 * so that the cache gives buffers back and writes dirty ones to do so. */
static void hog(long mib)
{
    size_t size = (size_t)mib << 20, at;
    char *p;

    for (;;) {
        p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p != MAP_FAILED) {
            for (at = 0; at < size; at += 4096)
                p[at] = 1;
            munmap(p, size);
        }
        usleep(20000);
    }
}

/** Write `value` to the file of /proc/sys `p`. */
void sysctl(const char *p, const char *value)
{
    int fd = open(p, O_WRONLY);

    require(fd >= 0 && write(fd, value, strlen(value)) == (ssize_t)strlen(value) && close(fd) == 0,
            p);
}

/** Fill the volume with one file until `leave` KiB stay free. */
static void ballast(long leave)
{
    static char buf[1 << 20];
    struct statvfs sv;
    long long want;
    int fd;
    long rc;

    require(statvfs(VOLUME, &sv) == 0, "statvfs");
    want = (long long)sv.f_bfree * (long long)sv.f_frsize - (long long)leave * 1024;
    fd = open(VOLUME "/ballast", O_CREAT | O_WRONLY, 0644);
    require(fd >= 0, "ballast");
    memset(buf, 'b', sizeof(buf));
    while (want > 0) {
        rc = write(fd, buf, want < (long long)sizeof(buf) ? (size_t)want : sizeof(buf));
        if (rc < 0 && errno == ENOSPC)
            break;
        require(rc > 0, "write the ballast");
        want -= rc;
    }
    require(fsync(fd) == 0 && close(fd) == 0, "sync the ballast");
}

/** Count the files of the attribute block the host shared, /v/x/x.N with N
 * in hex. */
static long count_shared(void)
{
    char p[64];
    long n;

    for (n = 0; n < MAXSHARE; n++) {
        snprintf(p, sizeof(p), VOLUME "/x/x.%lx", n);
        if (access(p, F_OK) != 0)
            break;
    }
    return n;
}

/* The blocks past the reserved ones a volume must have free for ext2 to
 * keep a free, EXT2_LATE_ROOM of ext2_internal.h. */
#define LATE_ROOM 256

/** Add `n` files as Nix does (`lock_round`), each synced one time in 16,
 * and forget those not synced, so that the slots last. */
static void rounds(int n)
{
    int k;

    while (n-- > 0 && (k = fresh()) >= 0) {
        lock_round(k, 16);
        if (!obj[k].synced)
            obj[k].kind = 0;
    }
}

/** Append to /v/ballast until the volume has `room` blocks free past the
 * reserved ones, or until ENOSPC when `room` is below 0. ext2 decides ENOSPC
 * for a whole write, so a write it refuses is halved down to a block. */
static void fill_to(long long room)
{
    static char buf[1 << 20];
    struct statvfs sv;
    long long want, most = sizeof(buf);
    long rc;
    int fd = open(VOLUME "/ballast", O_CREAT | O_WRONLY | O_APPEND, 0644);

    require(fd >= 0, "ballast");
    memset(buf, 'b', sizeof(buf));
    for (;;) {
        require(statvfs(VOLUME, &sv) == 0, "statvfs");
        want = room < 0 ? most : ((long long)sv.f_bavail - room) * (long long)sv.f_frsize;
        if (want <= 0)
            break;
        rc = write(fd, buf, want < most ? (size_t)want : (size_t)most);
        if (rc < 0 && errno == ENOSPC && most > 4096) {
            most /= 2;
            continue;
        }
        if (rc < 0 && errno == ENOSPC)
            break;
        require(rc > 0, "write the ballast");
    }
    require(close(fd) == 0, "ballast");
}

/** Remount the volume with `flags` and the `errors=` policy of the load,
 * and say so. */
static void remount(unsigned long flags)
{
    const char *errors = strstr(cmdline, "cut.trap") != NULL ? "errors=remount-ro" : NULL;

    require(mount("/dev/disk0", VOLUME, "ext2", MS_REMOUNT | flags, errors) == 0,
            flags & MS_RDONLY ? "remount read-only" : "remount writable");
    say("ext2cut: remounted %s\n", flags & MS_RDONLY ? "read-only" : "writable");
}

/**
 * The end of the load under `cut.coda`, by the first process once the others
 * have ended, for the frees ext2 keeps (ext2.Readme.md): a hundred files
 * added as Nix adds them, more than the 64 frees a mount keeps; a remount
 * read-only and back, and a hundred more; the volume filled to leave a few
 * kept frees above ext2's room, forty files, and then filled to ENOSPC,
 * which must make the kept frees and take their blocks, and the ballast cut
 * back; and under `cut.trap`, thirty files, a failed read of the inode table
 * block of /trap, which the host fails once and which stops the mount with
 * frees kept, a sync of the stopped mount, a remount writable, and thirty
 * files more.
 */
static void coda(long seed)
{
    struct statvfs sv;
    struct stat st;
    long long was;
    char q[64];
    int fd;

    require(procs < 8, "cut.coda with eight processes");
    enter(seed, procs);
    snprintf(q, sizeof(q), VOLUME "/p%ld", procs);
    if (!done(mkdir(q, 0755), 0, q))
        snprintf(area[2], sizeof(area[2]), VOLUME "/s1");
    rounds(100);
    remount(MS_RDONLY);
    fd = open(VOLUME "/s0/ro", O_CREAT | O_WRONLY, 0644);
    require(fd < 0 && errno == EROFS, "a create on the volume read-only");
    remount(0);
    rounds(100);
    was = stat(VOLUME "/ballast", &st) == 0 ? (long long)st.st_size : 0;
    fill_to(LATE_ROOM + 48);
    rounds(40);
    fill_to(-1);
    /* statfs counts kept frees free, so blocks free here are frees ENOSPC
     * left kept. */
    require(statvfs(VOLUME, &sv) == 0, "statvfs");
    say("ext2cut: filled, %llu blocks free\n", (unsigned long long)sv.f_bfree);
    require(sv.f_bfree < 8, "the kept frees made at ENOSPC");
    require(truncate(VOLUME "/ballast", was) == 0, "cut the ballast back");
    if (strstr(cmdline, "cut.trap") == NULL)
        return;
    rounds(30);
    require(stat(VOLUME "/trap", &st) < 0 && errno == EIO, "the failed read of /trap");
    fd = open(VOLUME "/s0/stopped", O_CREAT | O_WRONLY, 0644);
    require(fd < 0 && errno == EROFS, "a create on the stopped mount");
    sync();
    say("ext2cut: stopped\n");
    remount(0);
    require(stat(VOLUME "/trap", &st) == 0, "/trap after the remount");
    rounds(30);
}

/* The ways cut.load=truncs has ext2 make the frees it keeps, a phase each
 * (ext2.Readme.md): a sync; an fsync of the cut files alone, or of the new
 * ones alone; the writeback, every 50 ms; a list of more frees than the 64 a
 * mount keeps; and ENOSPC. */
enum { BY_SYNC, BY_FSYNC_CUT, BY_FSYNC_NEW, BY_WRITEBACK, BY_FULL, BY_ENOSPC, PHASES };
static const char *const PHASE[PHASES] = {"sync",      "fsync-cut", "fsync-new",
                                          "writeback", "full",      "enospc"};
/* The processes of cut.load=truncs that cut files, and those beside them
 * that make directories and files; the files a cutter holds at once, and
 * the pairs of a directory and its file a maker holds. */
#define CUTTERS  2
#define MAKERS   2
#define HOLD     3
#define PAIRS    12
/* The most blocks of a cut file. */
#define CUT_MOST 64

/** Tell the host that file `k`, synced, is as it reads now, as `note` does,
 * with the digest over each chunk below its size. */
static void note_whole(int k)
{
    long long chunks[CUT_MOST] = {0};
    char p[192];
    struct stat st;
    int fd, n;

    path(k, p, sizeof(p));
    fd = open(p, O_RDONLY);
    require(fd >= 0 && fstat(fd, &st) == 0, p);
    if (st.st_size != obj[k].size)
        fail("%s holds %lld bytes, where its writes left %lld", p, (long long)st.st_size,
             obj[k].size);
    for (n = 0; n < CUT_MOST && (long long)n * CHUNK < obj[k].size; n++)
        chunks[n] = n;
    say("ext2cut: synced f %s %lld %08lx\n", p, obj[k].size, digest(fd, obj[k].size, chunks, n));
    require(close(fd) == 0, p);
    obj[k].synced = 1;
}

/** Make file `k`, a free slot, of `blocks` blocks of records in the area of
 * the process, synced with the directories above it, so that the device
 * holds the pointers to its blocks, and named synced. Whether it was made:
 * ENOSPC gives it up, or leaves it shorter. */
static int make_blocks(int k, long blocks)
{
    char p[192];
    long long at, size = (long long)blocks * CHUNK;
    int fd, ok = 1;

    obj[k] = (struct obj){'f', "", -1 - 2, next_id++, 1, 0, 0, -1, 0};
    snprintf(obj[k].name, sizeof(obj[k].name), "%c.%x", who, obj[k].id);
    path(k, p, sizeof(p));
    fd = open(p, O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (!done(fd, 0, p)) {
        obj[k].kind = 0;
        return 0;
    }
    for (at = 0; ok && at < size; at += FLAT)
        ok = put_records(fd, obj[k].id, 1, at, size - at < FLAT ? (long)(size - at) : FLAT);
    resize(k, fd);
    require(fsync(fd) == 0 && close(fd) == 0, p);
    sync_up(k);
    note_whole(k);
    return 1;
}

/** Cut file `k` to nothing, or remove it, which frees its blocks as
 * `ext2_punch` does, with what phase `phase` does after it: an fsync of the
 * cut file, named synced empty, in BY_FSYNC_CUT; a sync one time in two in
 * BY_SYNC; a sleep past the writeback's age in BY_WRITEBACK. */
static void cut_file(int k, int phase)
{
    char p[192];
    int fd;

    unsync(k);
    path(k, p, sizeof(p));
    if (pick(2)) {
        require(unlink(p) == 0, p);
        obj[k].kind = 0;
    } else {
        require(truncate(p, 0) == 0, p);
        obj[k].size = 0;
        if (phase == BY_FSYNC_CUT) {
            fd = open(p, O_WRONLY);
            require(fd >= 0 && fsync(fd) == 0 && close(fd) == 0, p);
            note(k);
        }
    }
    if (phase == BY_SYNC && pick(2))
        sync();
    if (phase == BY_WRITEBACK)
        usleep(100000);
}

/**
 * A cutter of cut.load=truncs in phase `phase`: `n` files of 1 to CUT_MOST
 * blocks made in its area and synced, each then cut to nothing or removed,
 * HOLD at a time, so that ext2 keeps their frees while the makers beside it
 * take blocks of the same group; at the end the empty files removed. In
 * BY_FULL the files are of a block or two, three times as many, all cut in
 * a row past the room of the list; in BY_ENOSPC they are all made and then
 * all cut, and the frees left kept for the fill that follows.
 */
static void cutter(int phase, long n)
{
    int live[MAXOBJ], holding = 0, i, k;
    char p[192];

    if (phase == BY_FULL)
        n *= 3;
    for (i = 0; i < n; i++) {
        k = fresh();
        if (k < 0)
            break;
        if (!make_blocks(k, phase == BY_FULL ? 1 + pick(2) : 1 + pick(CUT_MOST)))
            continue;
        live[holding++] = k;
        if (holding > HOLD && phase != BY_FULL && phase != BY_ENOSPC) {
            cut_file(live[0], phase);
            memmove(live, live + 1, --holding * sizeof(live[0]));
        }
    }
    for (i = 0; i < holding; i++)
        cut_file(live[i], phase);
    for (k = 0; k < MAXOBJ; k++)
        if (obj[k].kind == 'f') {
            unsync(k);
            path(k, p, sizeof(p));
            require(unlink(p) == 0, p);
            obj[k].kind = 0;
        }
}

/** Remove the pair of directory `d` and its file `f`, -1 for none. */
static void drop_pair(int d, int f)
{
    char p[192];

    if (f >= 0) {
        unsync(f);
        path(f, p, sizeof(p));
        require(unlink(p) == 0, p);
        obj[f].kind = 0;
    }
    path(d, p, sizeof(p));
    removing(p);
    require(rmdir(p) == 0, p);
    obj[d].kind = 0;
}

/**
 * A maker of cut.load=truncs in phase `phase`: `n` directories made in its
 * area, each with a file of 1 to 4 blocks, synced in BY_FSYNC_NEW alone; the
 * oldest pair removed once PAIRS are held, and every one at the end.
 */
static void maker(int phase, long n)
{
    int ring[PAIRS][2], pairs = 0, i, d, f, fd;
    char p[192];

    for (i = 0; i < n; i++) {
        if (pairs == PAIRS) {
            drop_pair(ring[0][0], ring[0][1]);
            memmove(ring, ring + 1, --pairs * sizeof(ring[0]));
        }
        d = fresh();
        if (d < 0)
            break;
        obj[d] = (struct obj){'d', "", -1 - 2, next_id++, 0, 0, 0, -1, 0};
        snprintf(obj[d].name, sizeof(obj[d].name), "%c.%x", who, obj[d].id);
        path(d, p, sizeof(p));
        if (!done(mkdir(p, 0755), 0, p)) {
            obj[d].kind = 0;
            continue;
        }
        f = fresh();
        if (f >= 0) {
            obj[f] = (struct obj){'f', "", d, next_id++, 1, 0, 0, -1, 0};
            snprintf(obj[f].name, sizeof(obj[f].name), "%c.%x", who, obj[f].id);
            path(f, p, sizeof(p));
        }
        fd = f < 0 ? -1 : open(p, O_CREAT | O_EXCL | O_WRONLY, 0644);
        if (f < 0) {
            /* No slot is left for the file: the directory stays empty. */
        } else if (!done(fd, 0, p)) {
            obj[f].kind = 0;
            f = -1;
        } else {
            put_records(fd, obj[f].id, 1, 0, CHUNK * (1 + pick(4)));
            resize(f, fd);
            if (phase == BY_FSYNC_NEW) {
                require(fsync(fd) == 0, p);
                sync_up(f);
            }
            require(close(fd) == 0, p);
            if (phase == BY_FSYNC_NEW)
                note(f);
        }
        ring[pairs][0] = d;
        ring[pairs++][1] = f;
        if (phase == BY_WRITEBACK)
            usleep(20000);
    }
    while (pairs > 0) {
        pairs--;
        drop_pair(ring[pairs][0], ring[pairs][1]);
    }
}

/** Run as processes `first` to `last` - 1 of cut.load=truncs in phase
 * `phase`, the cutters and then the makers, each with names of its own, and
 * wait for them. */
static void team(long seed, int phase, long first, long last, long n)
{
    pid_t pid[CUTTERS + MAKERS];
    long p;
    int status;

    for (p = first; p < last; p++) {
        pid[p] = fork();
        require(pid[p] >= 0, "fork");
        if (pid[p] != 0)
            continue;
        enter(seed, p);
        rng ^= (unsigned long long)(phase + 1) * 0xD1B54A32D192ED03ULL;
        next_id = ((unsigned)phase + 1) << 12;
        if (p < CUTTERS)
            cutter(phase, n);
        else
            maker(phase, 2 * n);
        _exit(0);
    }
    for (p = first; p < last; p++) {
        require(waitpid(pid[p], &status, 0) == pid[p], "wait");
        require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "a process of the load");
    }
}

/** Read the first line of the file of /proc/sys `p` into `buf`. */
static void sysctl_get(const char *p, char *buf, size_t size)
{
    int fd = open(p, O_RDONLY);
    long n;

    require(fd >= 0, p);
    n = read(fd, buf, size - 1);
    require(n > 0 && close(fd) == 0, p);
    buf[n] = 0;
    buf[strcspn(buf, "\n")] = 0;
}

/**
 * The load of cut.load=truncs: files of 1 to 64 blocks, synced, then cut to
 * nothing or removed by CUTTERS processes while MAKERS make directories with
 * a file in each in the same block group, on a volume of one group filled
 * until `cut.room=` blocks are free past the reserved ones and the 256 below
 * which ext2 keeps no free, so that the frees it keeps meet allocations
 * soon after they are made. Each process makes `cut.files=` files, or twice
 * as many pairs, a phase for each way the frees are made (PHASE). In
 * BY_ENOSPC the cutters run first and leave their frees kept, then a filler
 * writes the ballast to ENOSPC, which makes them and takes their blocks,
 * while the makers run; then the ballast is cut back.
 */
void truncs_load(void)
{
    static const char *const flusher[2] = {"/proc/sys/vm/dirty_writeback_centisecs",
                                           "/proc/sys/vm/dirty_expire_centisecs"};
    long seed = opt("cut.seed=", 6315), n = opt("cut.files=", 12), room = opt("cut.room=", 400);
    char q[64], was[2][32];
    struct stat st;
    pid_t pid;
    int phase, i, status;

    require(n > 0 && n * 3 <= MAXOBJ && room >= 0, "the load's arguments");
    procs = CUTTERS + MAKERS;
    require(mkdir(VOLUME "/s0", 0755) == 0 && mkdir(VOLUME "/s1", 0755) == 0, "mkdir");
    for (i = 0; i < procs; i++) {
        snprintf(q, sizeof(q), VOLUME "/p%d", i);
        require(mkdir(q, 0755) == 0, q);
    }
    fill_to(LATE_ROOM + room);
    sync();
    say("ext2cut: ready\n");
    for (phase = 0; phase < PHASES; phase++) {
        say("ext2cut: phase %s\n", PHASE[phase]);
        if (phase == BY_WRITEBACK)
            for (i = 0; i < 2; i++) {
                sysctl_get(flusher[i], was[i], sizeof(was[i]));
                sysctl(flusher[i], "5");
            }
        if (phase != BY_ENOSPC) {
            team(seed, phase, 0, procs, n);
        } else {
            require(stat(VOLUME "/ballast", &st) == 0, "stat the ballast");
            team(seed, phase, 0, CUTTERS, n / 6 + 1);
            pid = fork();
            require(pid >= 0, "fork");
            if (pid == 0) {
                fill_to(-1);
                _exit(0);
            }
            team(seed, phase, CUTTERS, procs, n);
            require(waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
                        WEXITSTATUS(status) == 0,
                    "the fill");
            require(truncate(VOLUME "/ballast", st.st_size) == 0, "cut the ballast back");
        }
        if (phase == BY_WRITEBACK)
            for (i = 0; i < 2; i++)
                sysctl(flusher[i], was[i]);
    }
    say("ext2cut: truncs done\n");
}

/* The ways cut.load=renames renames a file in its directory: to a free name,
 * over another file, to a free name and back again, and as an editor saves,
 * a new file renamed over the old one. */
enum { TO_FREE, OVER, THERE_BACK, SAVE, WAYS };
/* The renames of a round: each way for an old name the device has and for
 * one it never had, with and without an fsync of the file after, and of the
 * directory. */
#define VARIANTS    (WAYS * 2 * 4)
/* The most processes beside the renames, and the files each holds. */
#define BESIDE      4
#define BESIDE_HOLD 6

/** Make in /v/s0 file `k`, a free slot, of up to a block of records, with
 * the number `id` and the generation `gen`, named `name`. */
static void make_small(int k, unsigned id, unsigned gen, const char *name)
{
    char p[192];
    int fd;

    obj[k] = (struct obj){'f', "", -1, id, gen, 0, 0, -1, 0};
    snprintf(obj[k].name, sizeof(obj[k].name), "%s", name);
    path(k, p, sizeof(p));
    fd = open(p, O_CREAT | O_EXCL | O_WRONLY, 0644);
    require(fd >= 0, p);
    require(put_records(fd, id, gen, 0, RECORD * (1 + pick(CHUNK / RECORD))), p);
    resize(k, fd);
    require(close(fd) == 0, p);
}

/** Make in /v/s0 a new file in free slot `k`, named by its number. */
static void make_new(int k)
{
    char name[40];
    unsigned id = next_id++;

    snprintf(name, sizeof(name), "%c.%x", who, id);
    make_small(k, id, 1, name);
}

/** Make in /v/s0 the file renamed by a rename of way `way`, in a free
 * slot, and return the slot: for a rename over file `victim`, a file of its
 * number and next generation, whose bytes the victim's name may then hold,
 * and else a new file named by its number. */
static int make_source(int way, int victim)
{
    char name[48];
    int k = fresh();

    if (way != OVER) {
        make_new(k);
        return k;
    }
    snprintf(name, sizeof(name), "%s.o", obj[victim].name);
    make_small(k, obj[victim].id, obj[victim].gen + 1, name);
    return k;
}

/** fsync file `k` and not its directory: ext2 keeps the new name with it. */
static void sync_alone(int k)
{
    char p[192];
    int fd;

    path(k, p, sizeof(p));
    fd = open(p, O_RDONLY);
    require(fd >= 0 && fsync(fd) == 0 && close(fd) == 0, p);
}

/** Rename file `k` in its directory to `to`, telling the host first when
 * it is synced. */
static void rename_to(int k, const char *to)
{
    char p[192], q[192];
    struct obj was = obj[k];

    path(k, p, sizeof(p));
    snprintf(obj[k].name, sizeof(obj[k].name), "%s", to);
    path(k, q, sizeof(q));
    moving(k, &was);
    require(rename(p, q) == 0, q);
}

/**
 * A process beside the renames, until `*stop` is set: make and remove files
 * in /v/s0, at most BESIDE_HOLD at once, so that names come and go in the
 * block of the renames between the steps of each. Of the new files one in
 * four is synced, and named synced, one in four followed by an fsync of the
 * directory, and the others left in the cache, so that some of the names
 * removed are on the device and some never were. The files left go at the
 * end.
 */
static void beside(const volatile int *stop)
{
    int live[BESIDE_HOLD], holding = 0, i, k;
    char p[192];

    while (!*stop || holding > 0) {
        if (*stop || holding == BESIDE_HOLD || (holding > 0 && pick(2))) {
            i = (int)pick(holding);
            k = live[i];
            live[i] = live[--holding];
            unsync(k);
            path(k, p, sizeof(p));
            require(unlink(p) == 0, p);
            obj[k].kind = 0;
            continue;
        }
        make_new(k = fresh());
        live[holding++] = k;
        switch (pick(4)) {
        case 0:
            sync_alone(k);
            note(k);
            break;
        case 1:
            sync_path(area[0]);
            break;
        default:
            break;
        }
    }
}

/**
 * Round `r` of cut.load=renames: VARIANTS renames in /v/s0 by one process,
 * which without others beside it lets no other write of the directory's
 * block come between a new file and its rename. Rename `v` goes in way `v` %
 * WAYS; for an old name the device has, made before the round's sync, when
 * `v` / WAYS is odd, and else for one it never had, made just before the
 * rename, or for a save a new file not synced before its rename, which is
 * synced first otherwise; then, by the bits of `v` / (2 * WAYS), the file is
 * synced, and named synced, and the directory synced. The files of the round
 * go at its end.
 */
static void rename_round(int r)
{
    int src[VARIANTS], victim[VARIANTS], v, way, had, after, k;
    char name[48], p[192];

    for (v = 0; v < VARIANTS; v++) {
        way = v % WAYS;
        had = v / WAYS % 2;
        src[v] = victim[v] = -1;
        if (way == OVER)
            make_new(victim[v] = fresh());
        if (way == SAVE || had)
            src[v] = make_source(way, victim[v]);
    }
    sync();
    for (k = 0; k < MAXOBJ; k++)
        if (obj[k].kind == 'f')
            note(k);
    for (v = 0; v < VARIANTS; v++) {
        way = v % WAYS;
        had = v / WAYS % 2;
        after = v / (2 * WAYS);
        k = src[v] >= 0 ? src[v] : make_source(way, victim[v]);
        switch (way) {
        case TO_FREE:
            snprintf(name, sizeof(name), "%s.r%x", obj[k].name, r);
            rename_to(k, name);
            break;
        case OVER:
            snprintf(name, sizeof(name), "%s", obj[victim[v]].name);
            unsync(victim[v]);
            obj[victim[v]].kind = 0;
            rename_to(k, name);
            break;
        case THERE_BACK:
            snprintf(name, sizeof(name), "%s", obj[k].name);
            snprintf(p, sizeof(p), "%s.t", name);
            rename_to(k, p);
            rename_to(k, name);
            break;
        default:
            snprintf(name, sizeof(name), "%s.n", obj[k].name);
            src[v] = fresh();
            make_small(src[v], obj[k].id, obj[k].gen + 1, name);
            if (had) {
                sync_alone(src[v]);
                note(src[v]);
            }
            snprintf(name, sizeof(name), "%s", obj[k].name);
            unsync(k);
            obj[k].kind = 0;
            k = src[v];
            rename_to(k, name);
            break;
        }
        if (after & 1)
            sync_alone(k);
        if (after & 2)
            sync_path(area[0]);
        if (after & 1)
            note(k);
    }
    for (k = 0; k < MAXOBJ; k++)
        if (obj[k].kind == 'f') {
            unsync(k);
            path(k, p, sizeof(p));
            require(unlink(p) == 0, p);
            obj[k].kind = 0;
        }
}

/**
 * The load of cut.load=renames: `cut.rounds=` rounds of renames of files in
 * one block of /v/s0 (`rename_round`), each named in the notes the host
 * reads when it is synced, by one process, with `cut.beside=` more that make
 * and remove names in that block meanwhile (`beside`).
 */
void renames_load(void)
{
    long seed = opt("cut.seed=", 6315), count = opt("cut.rounds=", 4);
    long others = opt("cut.beside=", 0), r, p;
    pid_t pid[BESIDE];
    struct stat st;
    int *stop, status;

    require(count > 0 && count < 256 && others >= 0 && others <= BESIDE, "the load's arguments");
    stop = mmap(NULL, CHUNK, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    require(stop != MAP_FAILED, "map the stop word");
    require(mkdir(VOLUME "/s0", 0755) == 0 && mkdir(VOLUME "/s1", 0755) == 0, "mkdir");
    sync();
    say("ext2cut: ready\n");
    for (p = 0; p < others; p++) {
        pid[p] = fork();
        require(pid[p] >= 0, "fork");
        if (pid[p] == 0) {
            enter(seed, p + 1);
            beside(stop);
            _exit(0);
        }
    }
    enter(seed, 0);
    for (r = 0; r < count; r++)
        rename_round((int)r);
    *stop = 1;
    for (p = 0; p < others; p++) {
        require(waitpid(pid[p], &status, 0) == pid[p], "wait");
        require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "a process of the load");
    }
    require(stat(VOLUME "/s0", &st) == 0 && st.st_size == CHUNK, "/v/s0 in one block");
    say("ext2cut: renames done\n");
}

/** Make the directories the processes work in, one of each and the two they
 * share, with the names of /fill that `nfill` asks for in those two. */
static void areas_make(void)
{
    char q[64];
    long p, a, i;

    require(mkdir(VOLUME "/s0", 0755) == 0 && mkdir(VOLUME "/s1", 0755) == 0, "mkdir");
    for (p = 0; p < procs; p++) {
        snprintf(q, sizeof(q), VOLUME "/p%ld", p);
        require(mkdir(q, 0755) == 0, q);
    }
    if (nfill[0] || nfill[1]) {
        int fd = open(VOLUME "/fill", O_CREAT | O_EXCL | O_WRONLY, 0644);

        require(fd >= 0 && close(fd) == 0, "fill");
    }
    for (a = 0; a < 2; a++)
        for (i = 0; i < nfill[a]; i++) {
            snprintf(q, sizeof(q), VOLUME "/s%ld/fill.%04ld", a, i);
            require(link(VOLUME "/fill", q) == 0, q);
        }
}

/**
 * The load of cut.load=ops: `cut.procs=` processes of `cut.ops=` operations
 * each, drawn from `cut.seed=`, on two shared directories, /v/s0 and /v/s1,
 * filled first with `cut.fill0=` and `cut.fill1=` names of one file so that
 * each spans blocks, and one directory each. `cut.leave=` KiB leaves the
 * volume nearly full; `cut.hog=` MiB of memory taken and given back without
 * end, and `cut.flusher`, which has the flusher write back every 50 ms,
 * make the cache write by itself. `cut.only=` narrows the operations to
 * those it names, and `cut.deep=` lets directories nest deeper than MAXDEPTH.
 * `cut.coda` ends the load with `coda`.
 */
void ops_load(void)
{
    long seed = opt("cut.seed=", 6315), n = opt("cut.ops=", 300), hogmib = opt("cut.hog=", 0);
    long leave = opt("cut.leave=", -1), p;
    pid_t hogger = -1, pid;
    int status;

    procs = opt("cut.procs=", 4);
    nfill[0] = opt("cut.fill0=", 0);
    nfill[1] = opt("cut.fill1=", 0);
    deepest = opt("cut.deep=", MAXDEPTH);
    require(procs > 0 && procs <= 8 && n > 0 && nfill[0] <= MAXFILL && nfill[1] <= MAXFILL &&
                deepest >= MAXDEPTH && deepest <= DEEPDEPTH,
            "the load's arguments");
    say("ext2cut: seed %ld, %ld processes of %ld operations\n", seed, procs, n);
    areas_make();
    nshare = count_shared();
    if (leave >= 0)
        ballast(leave);
    if (strstr(cmdline, "cut.flusher") != NULL) {
        sysctl("/proc/sys/vm/dirty_writeback_centisecs", "5");
        sysctl("/proc/sys/vm/dirty_expire_centisecs", "5");
    }
    sync();
    say("ext2cut: ready\n");
    if (hogmib > 0) {
        hogger = fork();
        require(hogger >= 0, "fork");
        if (hogger == 0)
            hog(hogmib);
    }
    for (p = 0; p < procs; p++) {
        pid = fork();
        require(pid >= 0, "fork");
        if (pid == 0)
            worker(seed, p, n);
    }
    for (p = 0; p < procs; p++) {
        pid = wait(&status);
        require(pid > 0, "wait");
        if (pid == hogger) {
            p--;
            continue;
        }
        require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "a process of the load");
    }
    if (hogger > 0)
        require(kill(hogger, SIGKILL) == 0 && waitpid(hogger, NULL, 0) == hogger, "end the hog");
    if (strstr(cmdline, "cut.coda") != NULL)
        coda(seed);
    say("ext2cut: ops done\n");
}
