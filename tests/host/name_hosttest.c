/**
 * name_hosttest.c: capture a directory entry and reconstruct its path
 * across changes of names.
 *
 * host-deps: rach2/sys/fs/name.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/kheap_host.c tests/host/compat/spinlock_host.c
 * host-deps: tests/host/compat/kirq_none.c
 * host-deps: tests/host/compat/mutex_none.c tests/host/compat/rcu_none.c
 * host-deps: tests/host/compat/walkseq_host.c
 *
 * The open that the name cache finishes begins what its walk has read
 * (`walk_seen_begin`) and captures the record of the entry it found after
 * (`vfs_name_capture_at`); an unlink or a rename brackets its change
 * (`vfs_name_change_begin`, `vfs_name_change_end`). Rows check that a capture
 * with no change since the count succeeds and holds the parent and its mount;
 * that one while a change is under way, or after one began and ended since the
 * count, is refused with -EAGAIN, nothing kept and every hold given back, so
 * the open's walk goes again, as Linux's walk under RCU retries when
 * `rename_lock` moved (fs/namei.c:2071, 2501); that the count says a change is
 * under way until it ends; that the capture of a full walk
 * (`vfs_name_capture`) is not refused; that a change with a count of its own
 * refuses only the walk that has read that count; and that a type without
 * `hold` and `put` gets no record. Others keep a record in each of more
 * directories than the kernel has lists, and check that a rename, a
 * replacement, an exchange and an unlink change the records of
 * their own entries and no other; that an exchange keeps the two entries apart
 * when their directories share a list; and that every record of an entry open
 * many times moves, with one hold for each on its new directory and none left
 * on the old. A mount's record (`vfs_name_for_mount`) holds its directory and
 * no mount, follows a rename and an exchange, is no user of the file for an
 * unlink, and is told from the record of another name and of the same name made
 * again. The parents' holds and the mount's references are counted by models of
 * the VFS's calls. Every change of names stands for another thread's
 * (`walkseq_host_other`), since fs/walkseq.c hides a thread's own changes from
 * its own walks. The test returns the number of failed checks.
 */
#include "fs/name.h"
#include "fs/vfs.h"
#include "fs/walkseq.h"
#include "lib/kerrno.h"
#include "lib/kstring.h"

int printf(const char *format, ...);
void walkseq_host_other(int on);

static int fails;

/** Count a failure when `cond` is false. */
#define CHECK(cond)    \
    do {               \
        if (!(cond)) { \
            fails++;   \
        }              \
    } while (0)

/* The holds of the parent directory and the references of its mount that
 * the records keep, by the models below. */
static int holds, opens;

/* The directories of `list_rows`, more than name.c has lists, so that some
 * share one, and the holds on each. */
#define DIRS 3000
static char dirs[DIRS][16];
static int dir_holds[DIRS];

/** Count `delta` more holds, of `node` too when it is one of `dirs`. */
static void count_hold(const void *node, int delta)
{
    size_t at = (size_t)((const char *)node - dirs[0]);

    holds += delta;
    if ((const char *)node >= dirs[0] && at < sizeof(dirs)) {
        dir_holds[at / sizeof(dirs[0])] += delta;
    }
}

void vfs_ref_hold(const struct vfs_ref *r)
{
    count_hold(r->node, 1);
}

void vfs_ref_put(struct vfs_ref *r)
{
    count_hold(r->node, -1);
}

void vfs_desc_open(struct vfs_mount *mnt)
{
    (void)mnt;
    opens++;
}

/** The end of a record's hold, as vfs.c's: the parent's hold put and the
 * mount's reference dropped. */
void vfs_desc_close(struct vfs_mount *mnt, void *node, void *handle)
{
    (void)mnt;
    (void)handle;
    count_hold(node, -1);
    opens--;
}

const struct vfs_mount *vfs_mount_base(const struct vfs_mount *m)
{
    return m->bind_of ? m->bind_of : m;
}

/** No model mount is a file system that a program serves. */
int vfs_served(const struct vfs_mount *mnt)
{
    (void)mnt;
    return 0;
}

/* Each model inode has a single address. */
int vfs_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    (void)mnt;
    (void)node;
    (void)st;
    __builtin_trap();
}

/** No row's watch asks where a file is. */
int vfs_node_ino(struct vfs_mount *mnt, void *node, uint64_t *ino)
{
    (void)mnt;
    (void)node;
    (void)ino;
    __builtin_trap();
}

static int dir_node, file_node, root_node;
static const char *file_leaf;
static char parent_path[] = "/r/p/a";
static int scans;

/** Look up the one live name in directory a and hold its inode. */
static int model_lookup(struct vfs_mount *mnt, void *parent, const char *leaf, void **node)
{
    (void)mnt;
    if (parent != &dir_node || __builtin_strcmp(leaf, file_leaf) != 0) {
        return -ENOENT;
    }
    *node = &file_node;
    holds++;
    return 0;
}

/** While the first scan reads p, rename file to new in a, then r to s at
 * the root. A second scan must exclude changes through the base mount. */
int vfs_node_path(struct vfs_mount *mnt, void *node, char *out, uint32_t cap)
{
    struct vfs_mount *base = mnt->bind_of;

    CHECK(node == &dir_node);
    if (++scans == 1) {
        CHECK(base->name_walk.state == 0);
        vfs_name_lock_changes(base);
        CHECK(base->name_walk.state == 1);
        vfs_name_change_begin();
        file_leaf = "new";
        vfs_name_rename(base, &dir_node, "file", &dir_node, file_leaf);
        vfs_name_change_end();
        vfs_name_unlock_changes(base);
        vfs_name_lock_changes(base);
        vfs_name_change_begin();
        parent_path[1] = 's';
        vfs_name_rename(base, &root_node, "r", &root_node, "s");
        vfs_name_change_end();
        vfs_name_unlock_changes(base);
    } else {
        CHECK(base->name_walk.state == RWSEM_WRITER);
    }
    if (sizeof(parent_path) > cap) {
        return -ENAMETOOLONG;
    }
    k_memcpy(out, parent_path, sizeof(parent_path));
    return 0;
}

/** The model type's `hold` and `put`, which a record needs its type to have;
 * the holds are counted by `vfs_ref_hold` and `vfs_desc_close`. */
static void model_hold(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    (void)node;
}

/** The `put` that goes with `model_hold`. */
static void model_put(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    (void)node;
}

static struct vfs_ops held_ops, bare_ops;
static struct vfs_type held_type, bare_type;
static struct vfs_mount held_mnt, bare_mnt;

/** Read the selected entry through a bind while both renames use its base. */
static void rename_walk(void)
{
    struct vfs_mount bind = {0};
    struct vfs_ref parent;
    struct vfs_name *name;
    char path[32];
    int deleted, rc;

    bind.type = &held_type;
    bind.bind_of = &held_mnt;
    parent.mnt = &bind;
    parent.node = &dir_node;
    file_leaf = "file";
    rc = vfs_name_capture(&parent, file_leaf, &name);
    CHECK(rc == 0 && name);
    if (name) {
        rc = vfs_name_path(name, &file_node, path, sizeof(path), &deleted);
        CHECK(rc == 0 && !deleted && __builtin_strcmp(path, "/s/p/a/new") == 0);
        CHECK(scans == 2 && held_mnt.name_walk.state == 0);
        vfs_name_put(name);
        printf("name-hosttest: rename during walk: %s\n", rc ? "path lookup failed" : path);
    }
    CHECK(holds == 0 && opens == 0);
}

static struct vfs_name *kept[DIRS];

/** Whether the record's directory is `dir`, by the hold that asks. */
static int in_dir(const struct vfs_name *name, const void *dir)
{
    struct vfs_ref at;

    vfs_name_dir(name, &at);
    vfs_desc_close(at.mnt, at.node, 0);
    return at.node == dir;
}

/** How many records of `kept` but `a` and `b` changed: each has the entry
 * "f" of its own directory. */
static int others_changed(int a, int b)
{
    int i, n = 0;

    for (i = 0; i < DIRS; i++) {
        n += i != a && i != b && (vfs_name_deleted(kept[i]) || !in_dir(kept[i], dirs[i]));
    }
    return n;
}

/** Changes of names among records of many directories. */
static void list_rows(void)
{
    struct vfs_name *twin, *victim;
    struct vfs_ref parent;
    int i;

    parent.mnt = &held_mnt;
    for (i = 0; i < DIRS; i++) {
        parent.node = dirs[i];
        CHECK(vfs_name_capture(&parent, "f", &kept[i]) == 0 && kept[i]);
    }
    parent.node = dirs[7];
    CHECK(vfs_name_capture(&parent, "f", &twin) == 0 && twin);
    parent.node = dirs[2000];
    CHECK(vfs_name_capture(&parent, "g", &victim) == 0 && victim);

    /* Both records of an entry move, and the entry in their way is gone. */
    vfs_name_rename(&held_mnt, dirs[7], "f", dirs[2000], "g");
    CHECK(in_dir(kept[7], dirs[2000]) && in_dir(twin, dirs[2000]));
    CHECK(!vfs_name_deleted(kept[7]) && !vfs_name_deleted(twin) && vfs_name_deleted(victim));
    CHECK(others_changed(7, 7) == 0);
    CHECK(holds == DIRS + 2 && opens == DIRS + 2);
    vfs_name_rename(&held_mnt, dirs[9], "f", dirs[9], "f");
    CHECK(!vfs_name_deleted(kept[9]) && in_dir(kept[9], dirs[9]));

    /* An exchange swaps the two entries' records once each, and so does one
     * within a directory. */
    vfs_name_exchange(&held_mnt, dirs[2000], "g", dirs[9], "f");
    CHECK(in_dir(kept[7], dirs[9]) && in_dir(twin, dirs[9]) && in_dir(kept[9], dirs[2000]));
    vfs_name_exchange(&held_mnt, dirs[2000], "g", dirs[2000], "f");
    CHECK(in_dir(kept[9], dirs[2000]) && !vfs_name_deleted(kept[9]));
    CHECK(holds == DIRS + 2 && opens == DIRS + 2);
    vfs_name_unlink(&held_mnt, dirs[2000], "g");
    CHECK(vfs_name_deleted(kept[2000]) && !vfs_name_deleted(kept[9]));
    vfs_name_unlink(&held_mnt, dirs[2000], "f");
    CHECK(vfs_name_deleted(kept[9]) && !vfs_name_deleted(kept[7]) && !vfs_name_deleted(twin));

    vfs_name_unlink(&held_mnt, dirs[9], "f");
    CHECK(vfs_name_deleted(kept[7]) && vfs_name_deleted(twin));
    vfs_name_put(twin);
    vfs_name_put(victim);
    for (i = 0; i < DIRS; i++) {
        CHECK(i == 7 || i == 9 || i == 2000 ||
              (!vfs_name_deleted(kept[i]) && in_dir(kept[i], dirs[i])));
        vfs_name_put(kept[i]);
    }
    CHECK(holds == 0 && opens == 0);
}

/** How many directories do not have as many holds as `want` says, or one
 * each for NULL. */
static int holds_wrong(const int *want)
{
    int i, n = 0;

    for (i = 0; i < DIRS; i++) {
        n += dir_holds[i] != (want ? want[i] : 1);
    }
    return n;
}

/** Exchanges of one directory's entry with that of every other, some of
 * which are on its list, and changes of an entry with many records: each
 * record is where its entry went, and each directory has a hold for each
 * record in it and no other. */
static void many_rows(void)
{
    static int want[DIRS];
    struct vfs_ref parent;
    int i, lost = 0;

    /* The node that `list_rows` moved took its holds along. */
    k_memset(dir_holds, 0, sizeof(dir_holds));
    parent.mnt = &held_mnt;
    for (i = 0; i < DIRS; i++) {
        parent.node = dirs[i];
        CHECK(vfs_name_capture(&parent, "f", &kept[i]) == 0 && kept[i]);
    }
    /* Each exchange puts the entry of the directory before it in the next. */
    for (i = 1; i < DIRS; i++) {
        vfs_name_exchange(&held_mnt, dirs[0], "f", dirs[i], "f");
        lost += !in_dir(kept[i - 1], dirs[i]) || !in_dir(kept[i], dirs[0]);
    }
    for (i = 0; i < DIRS; i++) {
        lost += !in_dir(kept[i], dirs[(i + 1) % DIRS]) || vfs_name_deleted(kept[i]);
    }
    CHECK(lost == 0 && holds_wrong(NULL) == 0);
    for (i = 0; i < DIRS; i++) {
        vfs_name_put(kept[i]);
    }
    CHECK(holds == 0 && opens == 0);

    parent.node = dirs[1];
    for (i = 0; i < DIRS; i++) {
        CHECK(vfs_name_capture(&parent, i % 2 ? "f" : "g", &kept[i]) == 0 && kept[i]);
    }
    vfs_name_exchange(&held_mnt, dirs[1], "f", dirs[1], "g");
    want[1] = DIRS;
    CHECK(holds_wrong(want) == 0);
    vfs_name_rename(&held_mnt, dirs[1], "g", dirs[2], "h");
    want[1] = want[2] = DIRS / 2;
    CHECK(holds_wrong(want) == 0);
    vfs_name_rename(&held_mnt, dirs[2], "h", dirs[1], "f");
    want[1] = DIRS;
    want[2] = 0;
    CHECK(holds_wrong(want) == 0);
    for (i = lost = 0; i < DIRS; i++) {
        lost += !in_dir(kept[i], dirs[1]) || vfs_name_deleted(kept[i]) != !(i % 2);
        vfs_name_put(kept[i]);
    }
    CHECK(lost == 0 && holds == 0 && opens == 0);
}

/** The records of mounts on two names of a file, "f" and "g" of two
 * directories, through the changes an open file's record sees. */
static void mount_record_rows(void)
{
    struct vfs_name *open, *again, *f, *g;
    struct vfs_ref parent;

    parent.mnt = &held_mnt;
    parent.node = dirs[1];
    CHECK(vfs_name_capture(&parent, "f", &open) == 0 && open);
    CHECK(vfs_name_for_mount(open, &f) == 0 && f);
    parent.node = dirs[2];
    CHECK(vfs_name_capture(&parent, "g", &again) == 0 && again);
    CHECK(vfs_name_for_mount(again, &g) == 0 && g);
    vfs_name_put(again);
    CHECK(holds == 3 && opens == 1);
    CHECK(vfs_name_one(f, open) && vfs_name_one(f, NULL) && vfs_name_one(NULL, g));
    CHECK(!vfs_name_one(f, g) && !vfs_name_one(g, open));
    CHECK(vfs_name_mounted(&held_mnt, dirs[1], "f") && vfs_name_mounted(&held_mnt, dirs[2], "g"));
    CHECK(!vfs_name_mounted(&held_mnt, dirs[1], "g") && !vfs_name_mounted(&held_mnt, dirs[2], "f"));

    /* It follows the name, alone or with an open file's record. */
    CHECK(vfs_name_rename(&held_mnt, dirs[1], "f", dirs[3], "h") == 0);
    CHECK(in_dir(f, dirs[3]) && vfs_name_one(f, open) &&
          !vfs_name_mounted(&held_mnt, dirs[1], "f"));
    vfs_name_exchange(&held_mnt, dirs[3], "h", dirs[2], "g");
    CHECK(in_dir(f, dirs[2]) && in_dir(g, dirs[3]) && !vfs_name_one(f, g));
    CHECK(holds == 3 && opens == 1);

    /* A removal tells of the open file alone, and of none for a mount's. */
    CHECK(vfs_name_unlink(&held_mnt, dirs[2], "g") == 1);
    CHECK(vfs_name_deleted(f) && vfs_name_one(f, open) && !vfs_name_deleted(g));
    CHECK(vfs_name_unlink(&held_mnt, dirs[3], "h") == 0 && vfs_name_deleted(g));

    /* The name made again is another entry. */
    parent.node = dirs[2];
    CHECK(vfs_name_capture(&parent, "g", &again) == 0 && again);
    CHECK(!vfs_name_one(f, again) && !vfs_name_mounted(&held_mnt, dirs[2], "g"));
    vfs_name_put(again);
    vfs_name_put(open);
    vfs_name_put(g);
    CHECK(vfs_name_ref(f) == f);
    vfs_name_put(f);
    CHECK(holds == 1 && opens == 0);
    vfs_name_put(f);
    CHECK(holds == 0 && opens == 0);
}

/** Check at the directory `parent` that a change with a count of its own
 * refuses the walk that has read that count, under way and ended, and not one
 * that has not read it. */
static void counted_row(const struct vfs_ref *parent)
{
    struct walk_seen seen, now;
    struct walk_count own = {0, 0};
    struct vfs_name *name;

    CHECK(walk_seen_begin(&seen, NULL) == 1 && walk_seen_begin(&now, &own) == 1);
    vfs_seq_begin_as(WALK_COUNTED);
    walk_count_begin(&own);
    CHECK(vfs_name_capture_at(parent, "file", &seen, &name) == 0 && name != 0);
    vfs_name_put(name);
    CHECK(vfs_name_capture_at(parent, "file", &now, &name) == -EAGAIN && name == 0);
    walk_count_end(&own);
    vfs_seq_end_as(WALK_COUNTED);
    CHECK(vfs_name_capture_at(parent, "file", &now, &name) == -EAGAIN && name == 0);
    CHECK(holds == 0 && opens == 0);
}

/** Run the rows, or just the sleeping walk for --rename-walk-only. */
int main(int argc, char **argv)
{
    struct vfs_ref parent;
    struct vfs_name *name, *other;
    struct walk_seen seen, now;

    held_ops.hold = model_hold;
    held_ops.put = model_put;
    held_ops.lookup = model_lookup;
    held_type.ops = &held_ops;
    held_type.file_locked = 1;
    bare_type.ops = &bare_ops;
    held_mnt.type = &held_type;
    bare_mnt.type = &bare_type;
    walkseq_host_other(1);
    rename_walk();
    if (argc == 2 && __builtin_strcmp(argv[1], "--rename-walk-only") == 0) {
        return fails;
    }
    list_rows();
    many_rows();
    mount_record_rows();
    parent.mnt = &held_mnt;
    parent.node = &dir_node;

    /* No change since the count: the record is kept, with its holds. */
    CHECK(walk_seen_begin(&seen, NULL) == 1);
    CHECK(vfs_name_capture_at(&parent, "file", &seen, &name) == 0 && name != 0);
    CHECK(holds == 1 && opens == 1);
    vfs_name_put(name);
    CHECK(holds == 0 && opens == 0);

    /* A change under way: the count says so, and the capture is refused
     * with nothing kept. */
    CHECK(walk_seen_begin(&seen, NULL) == 1);
    vfs_name_change_begin();
    CHECK(walk_seen_begin(&now, NULL) == 0);
    name = (struct vfs_name *)&dir_node;
    CHECK(vfs_name_capture_at(&parent, "file", &seen, &name) == -EAGAIN && name == 0);
    CHECK(holds == 0 && opens == 0);
    CHECK(vfs_name_capture_at(&parent, "file", &now, &name) == -EAGAIN && name == 0);
    CHECK(holds == 0 && opens == 0);

    /* A full walk captures across the change. */
    CHECK(vfs_name_capture(&parent, "file", &other) == 0 && other != 0);
    CHECK(holds == 1 && opens == 1);

    /* A change that began and ended since the count: still refused. */
    vfs_name_change_end();
    CHECK(vfs_name_capture_at(&parent, "file", &seen, &name) == -EAGAIN && name == 0);
    CHECK(holds == 1 && opens == 1);

    /* Nested changes: refused until the last ends. */
    CHECK(walk_seen_begin(&seen, NULL) == 1);
    vfs_name_change_begin();
    vfs_name_change_begin();
    vfs_name_change_end();
    CHECK(walk_seen_begin(&now, NULL) == 0);
    CHECK(vfs_name_capture_at(&parent, "file", &now, &name) == -EAGAIN && name == 0);
    vfs_name_change_end();
    CHECK(vfs_name_capture_at(&parent, "file", &seen, &name) == -EAGAIN && name == 0);
    CHECK(holds == 1 && opens == 1);

    /* A count read after the change ends: the record is kept. */
    CHECK(walk_seen_begin(&seen, NULL) == 1);
    CHECK(vfs_name_capture_at(&parent, "file", &seen, &name) == 0 && name != 0);
    CHECK(holds == 2 && opens == 2);
    vfs_name_put(name);
    vfs_name_put(other);
    CHECK(holds == 0 && opens == 0);

    counted_row(&parent);

    /* A type with no `hold` and `put` keeps no record and is not refused. */
    parent.mnt = &bare_mnt;
    vfs_name_change_begin();
    CHECK(vfs_name_capture_at(&parent, "file", &seen, &name) == 0 && name == 0);
    vfs_name_change_end();
    CHECK(holds == 0 && opens == 0);
    return fails;
}
