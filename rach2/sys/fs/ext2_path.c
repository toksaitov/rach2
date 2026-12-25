/*
 * ext2_path.c: the path of an ext2 node, by the `..` entries and the names its
 * parents give it. A walk takes the lock of one directory at a time and lets it
 * go before the next one's, and no handle of the journal is open here, since
 * nothing on the volume changes.
 */

#include "ext2_internal.h"
#include "dcache.h"

/* One directory of the bounded walk for a regular file's current name. */
struct ext2_path_level {
    struct ext2_path_level *up; /* the one above, or NULL */
    struct ext2_node *d;        /* held, so that its count of changes goes on */
    uint64_t version;           /* that count when `cursor` was left */
    uint32_t cursor;            /* the byte of its next entry */
    uint32_t length;            /* the bytes of the path down to it */
};

/**
 * The entry of directory `d`, whose lock the caller holds, that names inode
 * `ino` by a name other than `.` and `..`, into `sc`: 1, 0 when it has none, or
 * -EIO. The directory lock protects the scan, which copies each directory block
 * once.
 */
static int dir_name_of(struct ext2_mount *em, const struct ext2_node *d, uint32_t ino,
                       struct ext2_scan *sc)
{
    struct ext2_window w;
    uint32_t cursor = 0;
    int got;

    ext2_window_open(&w, WINDOW_SHARE | WINDOW_COPY);
    while ((got = ext2_dir_scan_in(em, d, &w, &cursor, sc, ino)) > 0) {
        if (sc->ino == ino && !ext2_names_equal(sc->name, ".") &&
            !ext2_names_equal(sc->name, "..")) {
            break;
        }
    }
    ext2_window_close(&w);
    return got;
}

/**
 * The name of directory `child` in `d`, a live directory whose lock the
 * caller holds, on `mnt`, its mount's base, into `sc`: from the name cache
 * when it has the name, which is a current one, and otherwise from `d`'s
 * entries. 1, 0 when `d` has none naming it, or -EIO. The cache spares a
 * read of every entry of a large parent, which a walk to the root of each
 * directory of a Nix sandbox's chroot would read at every `*at` call.
 */
static int dir_name_in(struct vfs_mount *mnt, struct ext2_mount *em, const struct ext2_node *d,
                       const struct ext2_node *child, struct ext2_scan *sc)
{
    int len = dcache_name_of(mnt, d, child, sc->name, sizeof(sc->name));

    if (len < 0) {
        return dir_name_of(em, d, child->ino, sc);
    }
    sc->ino = child->ino;
    sc->name_len = (uint32_t)len;
    return 1;
}

/** Whether node `d`, whose lock the caller holds, is a directory with a
 * name, whose entries may be read: one freed and given to another file
 * after a walk read its number is not. */
static int dir_live(const struct ext2_node *d)
{
    return (d->mode & S_IFMT_) == S_IFDIR_ && !d->unlinked;
}

/** Go down to directory inode `ino`, whose path has `length` bytes: 1; 0 for
 * one freed since its number was read, which has no entries; or -errno. */
static int path_down(struct ext2_mount *em, struct ext2_path_level **at, uint32_t ino,
                     uint32_t length)
{
    struct ext2_path_level *l = kzalloc(sizeof(*l));
    int rc;

    if (!l) {
        return -ENOMEM;
    }
    l->d = ext2_node_for(em, ino, &rc);
    if (!l->d) {
        kfree(l);
        return rc == -ESTALE ? 0 : rc;
    }
    l->length = length;
    l->up = *at;
    *at = l;
    return 1;
}

/** Leave the lowest directory of the walk for the one above. */
static void path_up(struct ext2_mount *em, struct ext2_path_level **at)
{
    struct ext2_path_level *l = *at;

    *at = l->up;
    ext2_put(em->mnt, l->d);
    kfree(l);
}

/**
 * One step of the walk for a file's name: the next entry of the directory of
 * `at`, into `sc`, read under the directory's lock, and whether the inode it
 * names is a directory, into `*is_dir`. 1, 0 at the directory's end, or -errno.
 * The lock is let go before the next step, so the walk has one at a time, and a
 * change of the directory in between may leave the cursor inside a name: it
 * goes on to the next record then, as a listing's does (`ext2_dir_realign`). A
 * directory removed meanwhile has no entries (`dir_live`).
 */
static int path_step(struct ext2_mount *em, struct ext2_path_level *at, struct ext2_scan *sc,
                     int *is_dir)
{
    struct ext2_node *d = at->d;
    int got = 0, rc = 0, unread;

    *is_dir = 0;
    ext2_node_lock(d);
    if (dir_live(d)) {
        if (at->version != d->dir_version) {
            rc = ext2_dir_realign(em, d, &at->cursor, &unread);
            at->version = d->dir_version;
        }
        got = rc == 0 ? ext2_dir_scan(em, d, &at->cursor, sc) : rc;
    }
    if (got > 0 && sc->ino != 0) {
        if (em->incompat & EXT2_INCOMPAT_FILETYPE) {
            *is_dir = sc->type == EXT2_FT_DIR;
        } else {
            struct ext2_node child;

            got = ext2_inode_load(em, sc->ino, &child);
            got = got == -ESTALE ? ext2_stale(em, sc->ino) : got != 0 ? got : 1;
            *is_dir = got == 1 && (child.mode & S_IFMT_) == S_IFDIR_;
        }
    }
    ext2_node_unlock(d);
    return got;
}

/** Find one live name of `wanted` below the root. Directories have no hard
 * links except . and .., which are not descended. The levels are on the heap,
 * bounded by the path capacity, and no recursive kernel stack is used; the
 * walk holds one directory's lock at a time (`path_step`). */
static int ext2_file_path(struct ext2_mount *em, uint32_t wanted, char *buf, uint32_t cap)
{
    struct ext2_path_level *at = 0;
    struct ext2_scan sc;
    uint32_t depth = 0, limit = cap / 2;
    int rc, clipped = 0;

    if (limit == 0) {
        return -ENAMETOOLONG;
    }
    if (limit > PATH_DEPTH) {
        limit = PATH_DEPTH;
    }
    buf[0] = '\0';
    rc = path_down(em, &at, EXT2_ROOT_INO, 0);
    if (rc != 1) {
        return rc < 0 ? rc : -ENOENT;
    }
    for (;;) {
        uint32_t length = at->length;
        int got, is_dir;

        got = path_step(em, at, &sc, &is_dir);
        if (got < 0) {
            rc = got;
            break;
        }
        if (got == 0) {
            if (depth == 0) {
                rc = clipped ? -ENAMETOOLONG : -ENOENT;
                break;
            }
            path_up(em, &at);
            depth--;
            continue;
        }
        if (sc.ino == 0 || ext2_names_equal(sc.name, ".") || ext2_names_equal(sc.name, "..")) {
            continue;
        }
        if (sc.ino == wanted) {
            if (length + sc.name_len + 1 >= cap) {
                rc = -ENAMETOOLONG;
                break;
            }
            buf[length] = '/';
            k_memcpy(buf + length + 1, sc.name, sc.name_len);
            buf[length + sc.name_len + 1] = '\0';
            rc = 0;
            break;
        }
        if (!is_dir) {
            continue;
        }
        if (length + sc.name_len + 1 >= cap || depth + 1 == limit) {
            clipped = 1;
            continue;
        }
        buf[length] = '/';
        k_memcpy(buf + length + 1, sc.name, sc.name_len);
        buf[length + sc.name_len + 1] = '\0';
        got = path_down(em, &at, sc.ino, length + sc.name_len + 1);
        if (got < 0) {
            rc = got;
            break;
        }
        depth += (uint32_t)got;
    }
    while (at) {
        path_up(em, &at);
    }
    return rc;
}

/**
 * The parent of directory `cur`, held, into `*parent`, by its `..` entry,
 * read under `cur`'s lock; the node is had with the lock let go, as a
 * lookup has it, and the caller checks under the parent's own lock that it
 * is a directory still. 0, -ENOENT for a removed directory or one whose
 * parent was freed after the entry was read, -EIO for a live directory
 * without `..`, which is damage (`ext2_dir_damaged`), or -errno.
 */
static int dir_parent(struct ext2_mount *em, struct ext2_node *cur, struct ext2_node **parent)
{
    struct ext2_scan sc;
    uint32_t cursor = 0;
    int rc = 0, gone;

    ext2_node_lock(cur);
    while (!cur->unlinked) {
        rc = ext2_dir_scan(em, cur, &cursor, &sc);
        if (rc <= 0 || (sc.ino != 0 && ext2_names_equal(sc.name, ".."))) {
            break;
        }
    }
    gone = cur->unlinked;
    ext2_node_unlock(cur);
    if (rc == 0 && !gone) {
        return ext2_dir_damaged(em, cur->ino, "it has no '..'");
    }
    if (rc == 1) {
        *parent = ext2_node_for(em, sc.ino, &rc);
        if (rc == -ESTALE) {
            rc = -ENOENT;
        }
    } else if (rc == 0) {
        rc = -ENOENT;
    }
    return rc;
}

/**
 * The path of file `n`, not a directory, by the directory that last named
 * it (`parent_hint`): that directory's path and the name it has for the
 * file now, under its lock, as Linux gives the name an open was made by.
 * -ENOENT when there is no hint or the directory no longer names the file,
 * which the caller answers with the walk of the volume (`ext2_file_path`);
 * else as `ext2_path`.
 */
static int file_path_hinted(struct vfs_mount *mnt, const struct ext2_node *n, char *buf,
                            uint32_t cap)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    uint32_t dir = n->parent_hint;
    struct ext2_node *d;
    struct ext2_scan sc;
    uint32_t len;
    int rc;

    if (dir == 0) {
        return -ENOENT;
    }
    d = ext2_node_for(em, dir, &rc);
    if (!d) {
        return rc == -ESTALE ? -ENOENT : rc;
    }
    ext2_node_lock(d);
    rc = dir_live(d) ? dir_name_of(em, d, n->ino, &sc) : 0;
    ext2_node_unlock(d);
    if (rc == 1) {
        rc = ext2_path(mnt, d, buf, cap);
    } else if (rc == 0) {
        rc = -ENOENT;
    }
    ext2_put(mnt, d);
    if (rc != 0) {
        return rc;
    }
    len = buf[1] == '\0' ? 0 : (uint32_t)k_strlen(buf); /* the root is "/" */
    if (len + sc.name_len + 1 >= cap) {
        return -ENAMETOOLONG;
    }
    buf[len] = '/';
    k_memcpy(buf + len + 1, sc.name, sc.name_len);
    buf[len + sc.name_len + 1] = '\0';
    return 0;
}

/* The longest path a directory's node keeps, with its zero. */
#define PATH_KEPT  512u
/* Whose kept path a walk ended at (`dir_path_walk`). */
#define PATH_ABOVE 1
#define PATH_OWN   2

/* A walk from a directory to the root for its path (`dir_path_walk`). */
struct path_walk {
    uint64_t moves; /* the count of the directories' moves when it began */
    uint32_t epoch; /* the check's epoch then */
    int kept;       /* whether a kept path may end it; after it, whose did, or 0 */
    char *buf;      /* the path of the part walked, `len` bytes and a zero */
    uint32_t cap, len;
};

/** The renames of directories begun and ended on the mount. */
static uint64_t dir_moves(struct ext2_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);
    uint64_t moves = em->dir_moves;

    spin_unlock_irqrestore(&em->newdir_lock, flags);
    return moves;
}

/** Count the beginning or the end of a rename of a directory, whose locks
 * the caller holds, so that no path kept before either is used after it. */
void ext2_dir_moved(struct ext2_mount *em)
{
    uint32_t flags = spin_lock_irqsave(&em->newdir_lock);

    em->dir_moves++;
    spin_unlock_irqrestore(&em->newdir_lock, flags);
}

/** Put the path that directory `d` keeps in front of what the walk `w` has,
 * when it was found at the walk's count of moves and epoch: 1, or 0 when `d`
 * keeps none or has lost its name, or the whole would pass `w->cap`. */
static int path_recall(struct ext2_node *d, struct path_walk *w)
{
    int kept;

    ext2_node_lock(d);
    kept = d->path && d->path_moves == w->moves && d->path_epoch == w->epoch && !d->unlinked;
    if (kept) {
        uint32_t front = (uint32_t)k_strlen(d->path);

        kept = w->len + front < w->cap;
        if (kept) {
            k_memmove(w->buf + front, w->buf, w->len + 1);
            k_memcpy(w->buf, d->path, front);
            w->len += front;
        }
    }
    ext2_node_unlock(d);
    return kept;
}

/** Have directory `d` keep the path that the walk `w` found for it; nothing
 * for one that PATH_KEPT does not hold, or when the heap has no room. */
static void path_keep(struct ext2_node *d, const struct path_walk *w)
{
    char *path = w->len < PATH_KEPT ? kmalloc(w->len + 1) : 0;

    if (!path) {
        return;
    }
    k_memcpy(path, w->buf, w->len + 1);
    ext2_node_lock(d);
    kfree(d->path);
    d->path = path;
    d->path_moves = w->moves;
    d->path_epoch = w->epoch;
    ext2_node_unlock(d);
}

/**
 * The path of directory `n` for `ext2_path`, by its `..` entry and the
 * parent's entry that names it, up to the root, or, when `w->kept` is set, up
 * to the first directory whose kept path holds for `w`. `w->kept` then says
 * whose it was: 0, PATH_ABOVE or, for `n` itself, PATH_OWN. 0 with the path
 * in `w`, empty for the root, or as `ext2_path`.
 */
static int dir_path_walk(struct vfs_mount *mnt, struct ext2_node *n, struct path_walk *w)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *cur = n;
    int recall = w->kept;
    int depth, rc = 0;

    w->kept = 0;
    w->len = 0;
    w->buf[0] = '\0';
    for (depth = 0; cur->ino != EXT2_ROOT_INO && depth < PATH_DEPTH; depth++) {
        struct ext2_node *parent = 0;
        struct ext2_scan sc;

        if (recall && path_recall(cur, w)) {
            w->kept = cur == n ? PATH_OWN : PATH_ABOVE;
            break;
        }
        rc = dir_parent(em, cur, &parent);
        if (rc == 0) {
            ext2_node_lock(parent);
            rc = dir_live(parent) ? dir_name_in(mnt, em, parent, cur, &sc) : 0;
            ext2_node_unlock(parent);
        }
        if (cur != n) {
            ext2_put(mnt, cur);
        }
        cur = parent;
        if (rc <= 0) {
            rc = rc < 0 ? rc : -ENOENT;
            break;
        }
        rc = 0;
        if (w->len + sc.name_len + 1 >= w->cap) {
            rc = -ENAMETOOLONG;
            break;
        }
        k_memmove(w->buf + sc.name_len + 1, w->buf, w->len + 1);
        w->buf[0] = '/';
        k_memcpy(w->buf + 1, sc.name, sc.name_len);
        w->len += sc.name_len + 1;
    }
    if (cur && cur != n) {
        ext2_put(mnt, cur);
    }
    return rc == 0 && depth == PATH_DEPTH ? -ENAMETOOLONG : rc;
}

/**
 * The `path` of `vfs_ops`: a regular file is found in the directory that
 * last named it, and otherwise by the bounded directory walk above. A
 * directory finds the parent by its `..` entry and the name by the parent's
 * entry that names the child's inode, up to the root, with one directory's
 * lock held at a time and each node on the way held (`dir_path_walk`).
 *
 * Every call that names a file by a directory's descriptor asks for that
 * directory's path, so the directory keeps the answer, and a walk stops at
 * the first directory on its way that has one. Only a rename of a directory
 * changes the path of a live one, and each counts its beginning and its end
 * (`ext2_dir_moved`): a path is kept only when the count stood still during its
 * walk, and used only while the count is the same. A walk that used one while
 * the count moved is made again without, since the names it read below could
 * be newer than those above. 0; -ENAMETOOLONG past `cap` or PATH_DEPTH
 * levels; -ENOENT without a live name; -ENOMEM for the walk's stack; or the
 * directory reader's error.
 */
int ext2_path(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    struct ext2_mount *em = ext2_em_of(mnt);
    struct ext2_node *n = node;
    struct path_walk w;
    int rc;

    if ((n->mode & S_IFMT_) != S_IFDIR_) {
        if (!n->nlink) {
            return -ENOENT;
        }
        rc = file_path_hinted(mnt, n, buf, cap);
        return rc == -ENOENT ? ext2_file_path(em, n->ino, buf, cap) : rc;
    }
    w.moves = dir_moves(em);
    w.epoch = em->dir_check_epoch;
    w.kept = !(w.epoch & 1u);
    w.buf = buf;
    w.cap = cap;
    rc = dir_path_walk(mnt, n, &w);
    if (w.moves != dir_moves(em) || w.epoch != em->dir_check_epoch) {
        if (w.kept) {
            w.kept = 0;
            rc = dir_path_walk(mnt, n, &w);
        }
    } else if (rc == 0 && w.len != 0 && w.kept != PATH_OWN && !(w.epoch & 1u)) {
        path_keep(n, &w);
    }
    if (rc == 0 && w.len == 0) {
        buf[0] = '/';
        buf[1] = '\0';
    }
    return rc;
}
