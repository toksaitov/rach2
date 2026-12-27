/**
 * tmpfs_hosttest.c: tmpfs, rach2/sys/fs/tmpfs.c, and the memory file under
 * each of its files, rach2/sys/mm/shmem.c.
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: rach2/sys/fs/posixacl.c tests/host/compat/ids_root.c
 * host-deps: tests/host/compat/commit_none.c tests/host/compat/swap_none.c
 * host-deps: tests/host/compat/mutex_none.c tests/host/compat/shmem_swap_none.c
 * host-deps: tests/host/compat/atomic_host.c tests/host/compat/spinlock_host.c
 * host-deps: tests/host/compat/kirq_none.c tests/host/compat/rcu_none.c
 * host-deps: tests/host/compat/buffer_kernel.c
 * host-deps: rach2/sys/mm/kmap.c tests/host/compat/kmap_host.c
 *
 * The test includes both sources whole, with a pool of host pages for the
 * frames. A frame comes filled with 0xA5, as a real one comes with what its
 * last user left, so a page that reads as zeros was zeroed by the code under
 * test. The rows run in order on one mount, each on the names the earlier
 * rows left, and every frame must be back in the pool after the unmount.
 */

#include <setjmp.h>

#include "lib/kdef.h"
#include "lib/spinlock.h"

/* What another processor does wherever the code under test lets one in:
 * before each take of a spinlock, after each release, and at each barrier,
 * where the stores before it are made and those after it are not. */
static void (*between)(void);

/* Where a processor that finds a spinlock held by the code it was let into
 * goes back to, to wait until that code is done; NULL for none. */
static jmp_buf *held_up;

/** Run `between`, whose own takes and releases let nobody in. */
static void let_in(void)
{
    void (*other)(void) = between;

    if (other) {
        between = 0;
        other();
        between = other;
    }
}

/** `k_barrier`, with another processor let in after it. */
static void barrier_let_in(void)
{
    __asm__ __volatile__("" : : : "memory");
    let_in();
}

/** `spin_lock_irqsave`, with another processor let in first. */
static uint32_t lock_let_in(struct spinlock *lock)
{
    let_in();
    if (lock->locked && held_up) {
        longjmp(*held_up, 1);
    }
    return spin_lock_irqsave(lock);
}

/** `spin_unlock_irqrestore`, with another processor let in after it. */
static void unlock_let_in(struct spinlock *lock, uint32_t flags)
{
    spin_unlock_irqrestore(lock, flags);
    let_in();
}

#undef k_barrier
#define k_barrier              barrier_let_in
#define spin_lock_irqsave      lock_let_in
#define spin_unlock_irqrestore unlock_let_in

#include "fs/tmpfs.c"
#include "mm/shmem.c"

extern int printf(const char *format, ...);
extern void *malloc(unsigned long size);
extern void *calloc(unsigned long count, unsigned long size);
extern void free(void *ptr);

static int fails;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            printf("tmpfs-hosttest: fail: line %d: %s\n", __LINE__, #cond); \
            fails++;                                                        \
        }                                                                   \
    } while (0)

/* The umask is 0 but in the row of the ACLs, whose creations it masks. */
static struct fs_struct process_fs;
static struct cred process_cred;
static process_t process = {.fs = &process_fs, .cred = &process_cred};
struct percpu cpu_table[NR_CPUS] = {{.current = &process}};

static unsigned service_points;

/* Whether the mount has a watch, how many files were told gone, and the last
 * of them (`inotify_gone`). */
static int watched;
static unsigned told_gone;
static uint64_t last_gone;

/** Whether a watch is on a file of the mount: what the row says. */
int inotify_mount_watched(const struct vfs_mount *m)
{
    (void)m;
    return watched;
}

/** Note that the watches of the file `ino` end. */
void inotify_gone(struct vfs_mount *m, uint64_t ino)
{
    (void)m;
    told_gone++;
    last_gone = ino;
}

/** Nothing changes beside the reader here, so it never waits. */
void arch_relax(void)
{}

/** Count `pages` committed: nothing reads the count here. */
void vm_commit_add(long pages)
{
    (void)pages;
}

/** Let a policy of a file's pages go: no call here gives one. */
void vm_policy_put(struct vm_policy *p)
{
    (void)p;
}

/** The kernel's id of a user of the caller's namespace, which maps all. */
int64_t uid_named(uint32_t id)
{
    return id;
}

/** The kernel's id of a group, as `uid_named`. */
int64_t gid_named(uint32_t id)
{
    return id;
}

/** The caller's number of the kernel's user `kid`, the same. */
uint32_t uid_seen(uint32_t kid)
{
    return kid;
}

/** The caller's number of the kernel's group `kid`, the same. */
uint32_t gid_seen(uint32_t kid)
{
    return kid;
}

/** A sleeping lock that nobody holds. */
void sleep_lock_init(struct sleep_lock *l, struct sleep_lock_record *record, int flags)
{
    (void)record;
    (void)flags;
    l->state = SLEEP_LOCK_FREE;
}

/** Take a sleeping lock alone, which one thread must find free. */
void sleep_lock_take(struct sleep_lock *l)
{
    CHECK(l->state == SLEEP_LOCK_FREE);
    l->state = SLEEP_LOCK_HELD;
}

/** Let a sleeping lock go. */
void sleep_lock_give(struct sleep_lock *l)
{
    CHECK(l->state == SLEEP_LOCK_HELD);
    l->state = SLEEP_LOCK_FREE;
}

/** Share a sleeping lock, which nobody may hold alone. */
void sleep_lock_share(struct sleep_lock *l)
{
    CHECK(l->state != SLEEP_LOCK_HELD);
    l->state += SLEEP_LOCK_SHARE;
}

/** Give a share back. */
void sleep_lock_unshare(struct sleep_lock *l)
{
    CHECK(l->state >= SLEEP_LOCK_SHARE);
    l->state -= SLEEP_LOCK_SHARE;
}

/** Nothing: the VFS takes a directory's lock before a change there, and the
 * rows, which are one thread, call the type without it. */
void sleep_lock_assert(const struct sleep_lock *l, const char *message)
{
    (void)l;
    (void)message;
}

/** Nothing: no address space maps a file here. */
void paging_spaces_free(struct vm_spaces *s)
{
    (void)s;
}

/** Count the scheduling points of a sparse cache walk. */
void sched_service_point(void)
{
    service_points++;
}

/* The give-ways of the frees, and a check each runs while `at_give_way`
 * is set. */
static unsigned give_ways;
static void (*at_give_way)(void);

/** Count a give-way of a free and run the row's check there, if it set
 *  one. */
void sched_give_way(void)
{
    give_ways++;
    if (at_give_way) {
        at_give_way();
    }
}

/* When positive, the allocation that counts it down to zero fails. */
static int heap_fails_in;

/** Whether this allocation fails, as `heap_fails_in` counts. */
static int heap_refuses(void)
{
    return heap_fails_in > 0 && --heap_fails_in == 0;
}

/* The blocks out, and the most bytes one was asked to have. */
static int heap_blocks;
static size_t heap_most;

/** `p`, a block of `n` bytes, counted unless it is NULL. */
static void *heap_counted(void *p, size_t n)
{
    heap_blocks += p != NULL;
    heap_most = n > heap_most ? n : heap_most;
    return p;
}

/** The host's allocation, or NULL when `heap_refuses`. */
void *kmalloc(size_t n)
{
    return heap_counted(heap_refuses() ? NULL : malloc(n), n);
}

/** The host's zeroed allocation, or NULL when `heap_refuses`. */
void *kzalloc(size_t n)
{
    return heap_counted(heap_refuses() ? NULL : calloc(1, n), n);
}

/** Free what `kmalloc` or `kzalloc` gave. */
void kfree(void *p)
{
    heap_blocks -= p != NULL;
    free(p);
}

/* The batches of buffers the cache has to give back, and the times it was
 * asked for one. */
static uint32_t rooms, room_asks;

/** A batch of the cache's buffers, while `rooms` has one. */
uint32_t mem_heap_room(void)
{
    room_asks++;
    return rooms ? rooms-- : 0;
}

static int64_t clock_sec = 1000;

/** Read the time selected by the current row. */
void get_current_time(int64_t *seconds, int64_t *nanoseconds)
{
    *seconds = clock_sec;
    *nanoseconds = 0;
}

/* The RLIMIT_FSIZE the stub of `vfs_newsize_ok` judges by, all ones for
 * none, and the SIGXFSZ it has counted in place of sending. */
static uint64_t fsize_limit = ~(uint64_t)0;
static int fsize_signals;

/** `vfs_newsize_ok` against `fsize_limit`: -EFBIG, with a SIGXFSZ counted,
 * for an `end` past both the size and the limit, else 0. */
int32_t vfs_newsize_ok(uint64_t size, uint64_t end)
{
    if (end <= size || end <= fsize_limit) {
        return 0;
    }
    fsize_signals++;
    return -EFBIG;
}

/* The frames: page i of `pool` is the frame at physical address
 * (i + 1) * PAGE_SIZE, so that no frame is at 0, and `refs[i]` counts its
 * references, 0 for a free frame. */
#define POOL 128
static unsigned char pool[POOL][PAGE_SIZE];
static int refs[POOL];

/** The index in `pool` of the frame at `phys`. */
static int frame_index(uintptr_t phys)
{
    return (int)(phys / PAGE_SIZE) - 1;
}

/* The next frames that a group's limit refuses, and how often the group makes
 * room for one yet. */
static int frames_refused, limit_rooms;

/** Whether the group made room, which it does `limit_rooms` times. */
int mem_limit_room(void)
{
    if (limit_rooms == 0) {
        return 0;
    }
    limit_rooms--;
    return 1;
}

/** A free frame of the pool, filled with 0xA5 and with one reference.
 *  Returns its physical address, or 0 when it is refused or the pool has none
 *  free, with the system call marked as refused one. */
uintptr_t alloc_user_frame(void)
{
    int i;

    if (frames_refused > 0) {
        frames_refused--;
        process.call_refused = 1;
        return 0;
    }
    for (i = 0; i < POOL; i++) {
        if (refs[i] == 0) {
            refs[i] = 1;
            k_memset(pool[i], 0xA5, PAGE_SIZE);
            return (uintptr_t)(i + 1) * PAGE_SIZE;
        }
    }
    process.call_refused = 1;
    return 0;
}

/** A frame for a page read back from swap, as any other. */
uintptr_t alloc_swapin_frame(int group)
{
    (void)group;
    return alloc_user_frame();
}

/** Drop a reference to the frame at `phys`. */
void free_frame(uintptr_t phys)
{
    refs[frame_index(phys)]--;
}

/** Take a reference to the frame at `phys`. */
void frame_ref(uintptr_t phys)
{
    refs[frame_index(phys)]++;
}

/** `frame_ref` of each frame of `phys` that `which` names. */
void frame_ref_some(const uintptr_t *phys, uint32_t which, uint32_t refs_each)
{
    uint32_t n;

    for (; which != 0; which >>= 1, phys++) {
        for (n = 0; (which & 1u) && n < refs_each; n++) {
            frame_ref(*phys);
        }
    }
}

/** Drop a reference to the frame at `phys`. Returns the references left. */
uint32_t frame_unref(uintptr_t phys)
{
    return (uint32_t)--refs[frame_index(phys)];
}

/** The pool page of the frame at `phys`. */
void *kmap_temp(uintptr_t phys)
{
    return pool[frame_index(phys)];
}

/** End a map `kmap_temp` made, which has nothing to undo. */
void kunmap_temp(void *va)
{
    (void)va;
}

/** The pool page of the frame at `phys`, as `kmap_temp` gives it. */
void *kmap_cpu(uintptr_t phys, uint32_t *flags)
{
    *flags = 0;
    return pool[frame_index(phys)];
}

/** End a map `kmap_cpu` made, which has nothing to undo. */
void kunmap_cpu(void *va, uint32_t flags)
{
    (void)va;
    (void)flags;
}

/** Zero the frame at `phys`. Returns 0. */
int paging_zero_frame(uintptr_t phys)
{
    k_memset(pool[frame_index(phys)], 0, PAGE_SIZE);
    return 0;
}

/** The machine's frames, the pool's. */
size_t frame_total_count(void)
{
    return POOL;
}

/** The frames of the pool with no reference. */
size_t frame_free_count(void)
{
    size_t n = 0;
    int i;

    for (i = 0; i < POOL; i++) {
        n += refs[i] == 0;
    }
    return n;
}

/** The frames of the pool with a reference. */
static int frames_in_use(void)
{
    return POOL - (int)frame_free_count();
}

/* What `filemap_shmem_cut` saw: the cuts, the first page of the last, and
 * the frames a mapping maps by page, 0 for none. */
static int cuts;
static uint32_t cut_first;
static uintptr_t mapped[4];

/** The mapping side's part, which a truncation of mapped memory calls before
 *  it frees the pages: count the cut, record `first`, and let go every page
 *  of `mapped` from `first` on, as the regions' page tables would. */
void filemap_shmem_cut(struct shmem *sh, uint32_t first)
{
    int i;

    (void)sh;
    cuts++;
    cut_first = first;
    for (i = 0; i < 4; i++) {
        if (mapped[i] && (uint32_t)i >= first) {
            free_frame(mapped[i]);
            mapped[i] = 0;
        }
    }
}

static struct vfs_mount mnt;

/** Create `name` of `mode` in `dir`, NULL for the root, which must succeed.
 *  Returns the node, held, or NULL. */
static void *make(void *dir, const char *name, uint32_t mode)
{
    void *n = NULL;

    CHECK(tmpfs_create(&mnt, dir, name, mode, &n) == 0);
    return n;
}

/** The node `name` in `dir`, NULL for the root, held, or NULL when there is
 *  none. */
static void *look(void *dir, const char *name)
{
    void *n = NULL;

    return tmpfs_lookup(&mnt, dir, name, &n) == 0 ? n : NULL;
}

/** Compare `n` bytes as memcmp does; the kernel's string library has no
 *  compare. */
static int k_memcmp(const void *a, const void *b, uint32_t n)
{
    const unsigned char *x = (const unsigned char *)a;
    const unsigned char *y = (const unsigned char *)b;

    while (n-- > 0) {
        if (*x != *y) {
            return *x - *y;
        }
        x++;
        y++;
    }
    return 0;
}

/** Whether the strings `a` and `b` are equal. */
static int same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/**
 * A file's bytes, in the file "a". A write at 0 and one across the end of
 * page 1 take the frames of pages 0 and 1 and none for the hole between.
 * statfs counts those two in use, and not a frame held elsewhere, against
 * the mount's size, half the machine's frames by default. The bytes read
 * back with the hole as zeros, and a read at the end reads nothing. A
 * truncation to 3 bytes frees a page, and a growth to 10 reads zeros past
 * the 3.
 */
static void bytes(void)
{
    struct vfs_stat st;
    char buf[16];
    void *f = make(NULL, "a", 0644);

    CHECK(tmpfs_getattr(&mnt, f, &st) == 0 && st.mode == (T_IFREG | 0644u) && st.nlink == 1 &&
          st.size == 0);
    CHECK(tmpfs_write(&mnt, f, "hello", 5, 0) == 5);
    CHECK(tmpfs_write(&mnt, f, "xy", 2, 8190) == 2);
    CHECK(tmpfs_getattr(&mnt, f, &st) == 0 && st.size == 8192);
    CHECK(frames_in_use() == 2);
    {
        struct vfs_statfs sf;
        uintptr_t other = alloc_user_frame();

        CHECK(tmpfs_statfs(&mnt, &sf) == 0 && sf.blocks == POOL / 2 && sf.blocks - sf.bfree == 2);
        free_frame(other);
    }
    CHECK(tmpfs_read(&mnt, f, buf, 5, 0) == 5 && k_memcmp(buf, "hello", 5) == 0);
    CHECK(tmpfs_read(&mnt, f, buf, 4, 8188) == 4 && buf[0] == 0 && buf[1] == 0 && buf[2] == 'x');
    CHECK(tmpfs_read(&mnt, f, buf, 4, 8192) == 0);
    clock_sec++;
    CHECK(tmpfs_truncate(&mnt, f, SHMEM_MAX_SIZE + 1ULL, 1) == -EFBIG);
    CHECK(tmpfs_getattr(&mnt, f, &st) == 0 && st.size == 8192 && st.mtime_sec == clock_sec - 1 &&
          st.ctime_sec == clock_sec - 1);
    CHECK(st.btime_known && st.btime_sec == clock_sec - 1);
    CHECK(tmpfs_truncate(&mnt, f, 3, 1) == 0 && frames_in_use() == 1);
    CHECK(tmpfs_truncate(&mnt, f, 10, 1) == 0);
    CHECK(tmpfs_read(&mnt, f, buf, 10, 0) == 10 && k_memcmp(buf, "hel\0\0\0\0\0\0\0", 10) == 0);
    CHECK(tmpfs_getattr(&mnt, f, &st) == 0 && st.ctime_sec == clock_sec &&
          st.btime_sec == clock_sec - 1);
    tmpfs_put(&mnt, f);
}

/** Whether SEEK_DATA, or with `hole` SEEK_HOLE, from `from` in the file `f`
 *  finds `want`, or -ENXIO where that is `want`. */
static int seeks(void *f, int hole, uint64_t from, int64_t want)
{
    uint64_t at = 0;
    int rc = tmpfs_seek_extent(&mnt, f, hole, from, &at);

    return want < 0 ? rc == want : rc == 0 && at == (uint64_t)want;
}

/** Whether the `n` bytes at `p` are all zero. */
static int all_zero(const char *p, size_t n)
{
    while (n-- > 0) {
        if (*p++ != 0) {
            return 0;
        }
    }
    return 1;
}

/** A file whose first pages are a hole reads them as zeros into a buffer
 *  that held something else, and a write and a read across a page boundary
 *  move every byte: the write takes two frames, and the read returns the
 *  bytes of both pages and the hole's zeros after them. A seek for data and
 *  for a hole goes by the pages the file has, and in the largest file passes
 *  the hole's reach of the table without giving way. */
static void sparse(void)
{
    static char buf[PAGE_SIZE + 16];
    void *f = make(NULL, "s", 0644);
    int frames = frames_in_use();
    struct vfs_cachestat cs;

    CHECK(tmpfs_write(&mnt, f, "end", 3, 3 * PAGE_SIZE) == 3);
    CHECK(frames_in_use() == frames + 1);
    k_memset(buf, 0x5A, sizeof(buf));
    CHECK(tmpfs_read(&mnt, f, buf, PAGE_SIZE, PAGE_SIZE) == PAGE_SIZE && all_zero(buf, PAGE_SIZE));
    CHECK(tmpfs_write(&mnt, f, "abcdefgh", 8, 2 * PAGE_SIZE - 4) == 8);
    CHECK(frames_in_use() == frames + 3);
    k_memset(buf, 0x5A, sizeof(buf));
    CHECK(tmpfs_read(&mnt, f, buf, 16, 2 * PAGE_SIZE - 8) == 16 && all_zero(buf, 4) &&
          k_memcmp(buf + 4, "abcdefgh", 8) == 0 && all_zero(buf + 12, 4));
    k_memset(buf, 0x5A, sizeof(buf));
    CHECK(tmpfs_read(&mnt, f, buf, PAGE_SIZE + 16, 2 * PAGE_SIZE - 4) == PAGE_SIZE + 7 &&
          k_memcmp(buf, "abcdefgh", 8) == 0 && all_zero(buf + 8, PAGE_SIZE - 4) &&
          k_memcmp(buf + PAGE_SIZE + 4, "end", 3) == 0);
    CHECK(seeks(f, 0, 0, PAGE_SIZE) && seeks(f, 1, 5, 5));
    CHECK(seeks(f, 0, PAGE_SIZE + 9, PAGE_SIZE + 9) && seeks(f, 1, PAGE_SIZE, 3 * PAGE_SIZE + 3));
    CHECK(seeks(f, 0, 3 * PAGE_SIZE + 3, -ENXIO) && seeks(f, 1, 3 * PAGE_SIZE + 3, -ENXIO));
    CHECK(shmem_punch(&((struct tmpfs_node *)f)->data, 2 * PAGE_SIZE, PAGE_SIZE) == 0);
    CHECK(seeks(f, 1, PAGE_SIZE, 2 * PAGE_SIZE) && seeks(f, 0, 2 * PAGE_SIZE, 3 * PAGE_SIZE));
    CHECK(tmpfs_truncate(&mnt, f, 5 * PAGE_SIZE, 1) == 0);
    CHECK(seeks(f, 0, 4 * PAGE_SIZE, -ENXIO) && seeks(f, 1, 3 * PAGE_SIZE, 4 * PAGE_SIZE));
    CHECK(tmpfs_unlink(&mnt, NULL, "s") == 0);
    tmpfs_put(&mnt, f);
    CHECK(frames_in_use() == frames);
    f = make(NULL, "cache", 0644);
    CHECK(tmpfs_write(&mnt, f, "x", 1, 0) == 1);
    CHECK(tmpfs_truncate(&mnt, f, SHMEM_MAX_SIZE, 1) == 0);
    k_memset(&cs, 0, sizeof(cs));
    service_points = 0;
    tmpfs_cachestat(&mnt, f, 0, 0xFFFFFFFEu, &cs);
    CHECK(cs.cache == 1 && cs.dirty == 0 && service_points == 0);
    CHECK(seeks(f, 0, 1, 1) && seeks(f, 1, 0, PAGE_SIZE) && seeks(f, 0, PAGE_SIZE, -ENXIO));
    CHECK(seeks(f, 1, SHMEM_MAX_SIZE - 1, SHMEM_MAX_SIZE - 1) && service_points == 0);
    CHECK(tmpfs_unlink(&mnt, NULL, "cache") == 0);
    tmpfs_put(&mnt, f);
    CHECK(frames_in_use() == frames);
}

/**
 * Directories. A mkdir of a name that exists is EEXIST, and a directory
 * counts its subdirectories in its link count. An rmdir of a directory with
 * a name in it is ENOTEMPTY, an unlink of a directory EISDIR and an rmdir of
 * a file ENOTDIR. ".." of a subdirectory is the root, and an rmdir takes the
 * root's link count back to 2.
 */
static void directories(void)
{
    struct vfs_stat st;
    void *root = ((struct tmpfs_mount *)mnt.priv)->root;
    void *d, *f;

    CHECK(tmpfs_mkdir(&mnt, NULL, "d", 0755) == 0);
    CHECK(tmpfs_mkdir(&mnt, NULL, "d", 0755) == -EEXIST);
    CHECK(tmpfs_getattr(&mnt, root, &st) == 0 && st.nlink == 3);
    d = look(NULL, "d");
    f = make(d, "f", 0600);
    CHECK(tmpfs_rmdir(&mnt, NULL, "d") == -ENOTEMPTY);
    CHECK(tmpfs_unlink(&mnt, NULL, "d") == -EISDIR);
    CHECK(tmpfs_rmdir(&mnt, d, "f") == -ENOTDIR);
    CHECK(tmpfs_unlink(&mnt, d, "f") == 0);
    tmpfs_put(&mnt, f);
    CHECK(look(d, "..") == root);
    tmpfs_put(&mnt, root);
    tmpfs_put(&mnt, d);
    CHECK(tmpfs_rmdir(&mnt, NULL, "d") == 0);
    CHECK(tmpfs_getattr(&mnt, root, &st) == 0 && st.nlink == 2);
    CHECK(look(NULL, "d") == NULL);
}

/**
 * Hard links and rename. A hard link keeps the bytes of "a" after its first
 * name goes, and a rename moves the name to "c". A rename is EINVAL for a
 * directory moved under itself, EISDIR for a file over a directory, ENOTDIR
 * for a directory over a file and ENOTEMPTY for a directory over one that
 * is not empty. A directory's path is written back, and is ENAMETOOLONG in
 * a buffer too small for it; a regular file has no parent path and gives
 * ENOTDIR. A rename over "c" replaces it, and the
 * replaced node, still held, reads its bytes with a link count of 0.
 */
static void links_and_renames(void)
{
    struct vfs_stat st;
    char buf[8];
    void *a = look(NULL, "a");
    void *x, *y, *held;

    CHECK(a != NULL && tmpfs_link(&mnt, NULL, "b", a) == 0);
    CHECK(tmpfs_getattr(&mnt, a, &st) == 0 && st.nlink == 2);
    CHECK(tmpfs_unlink(&mnt, NULL, "a") == 0);
    CHECK(tmpfs_getattr(&mnt, a, &st) == 0 && st.nlink == 1);
    tmpfs_put(&mnt, a);
    CHECK(tmpfs_rename(&mnt, NULL, "b", NULL, "c") == 0);
    CHECK(look(NULL, "b") == NULL);
    held = look(NULL, "c");
    CHECK(held != NULL && tmpfs_read(&mnt, held, buf, 3, 0) == 3 && k_memcmp(buf, "hel", 3) == 0);

    CHECK(tmpfs_mkdir(&mnt, NULL, "x", 0755) == 0);
    x = look(NULL, "x");
    CHECK(tmpfs_mkdir(&mnt, x, "y", 0755) == 0);
    y = look(x, "y");
    CHECK(tmpfs_rename(&mnt, NULL, "x", y, "z") == -EINVAL);
    CHECK(tmpfs_rename(&mnt, NULL, "c", NULL, "x") == -EISDIR);
    CHECK(tmpfs_rename(&mnt, x, "y", NULL, "c") == -ENOTDIR);
    CHECK(tmpfs_mkdir(&mnt, NULL, "w", 0755) == 0);
    CHECK(tmpfs_rename(&mnt, NULL, "w", NULL, "x") == -ENOTEMPTY);
    {
        char path[32];

        CHECK(tmpfs_path(&mnt, y, path, sizeof(path)) == 0 && same(path, "/x/y"));
        CHECK(tmpfs_path(&mnt, y, path, 4) == -ENAMETOOLONG);
        CHECK(tmpfs_path(&mnt, held, path, sizeof(path)) == -ENOTDIR);
    }
    {
        void *r = make(NULL, "r", 0644);

        CHECK(tmpfs_write(&mnt, r, "new", 3, 0) == 3);
        tmpfs_put(&mnt, r);
        CHECK(tmpfs_rename(&mnt, NULL, "r", NULL, "c") == 0);
        CHECK(look(NULL, "r") == NULL);
    }
    CHECK(tmpfs_read(&mnt, held, buf, 3, 0) == 3 && k_memcmp(buf, "hel", 3) == 0);
    CHECK(tmpfs_getattr(&mnt, held, &st) == 0 && st.nlink == 0);
    tmpfs_put(&mnt, held);
    tmpfs_put(&mnt, y);
    tmpfs_put(&mnt, x);
}

/**
 * The other kinds of node. A symbolic link reads back its target and has
 * its length as its size; a FIFO keeps its type and has no device number; a
 * device node keeps its number, a second mknod of its name is EEXIST, and
 * an open of it is ENXIO. A create of a directory is EINVAL.
 */
static void kinds(void)
{
    struct vfs_stat st;
    char buf[8];
    void *handle;
    void *s, *p, *c;

    CHECK(tmpfs_symlink(&mnt, NULL, "s", "c") == 0);
    s = look(NULL, "s");
    CHECK(tmpfs_readlink(&mnt, s, buf, sizeof(buf)) == 1 && buf[0] == 'c');
    CHECK(tmpfs_getattr(&mnt, s, &st) == 0 && (st.mode & T_IFMT) == T_IFLNK && st.size == 1);
    CHECK(tmpfs_path(&mnt, s, buf, sizeof(buf)) == -ENOTDIR);
    p = make(NULL, "p", T_IFIFO | 0600);
    CHECK(tmpfs_getattr(&mnt, p, &st) == 0 && (st.mode & T_IFMT) == T_IFIFO && st.rdev == 0);
    c = NULL;
    CHECK(tmpfs_mknod(&mnt, NULL, "dev", T_IFCHR | 0600, (1u << 8) | 3u, &c) == 0);
    CHECK(tmpfs_getattr(&mnt, c, &st) == 0 && st.mode == (T_IFCHR | 0600u) &&
          st.rdev == ((1u << 8) | 3u));
    CHECK(tmpfs_mknod(&mnt, NULL, "dev", T_IFBLK | 0600, 0, &handle) == -EEXIST);
    CHECK(tmpfs_open(&mnt, c, 0, &handle) == -ENXIO);
    CHECK(tmpfs_create(&mnt, NULL, "dir", T_IFDIR | 0755, &handle) == -EINVAL);
    tmpfs_put(&mnt, s);
    tmpfs_put(&mnt, p);
    tmpfs_put(&mnt, c);
}

/** The root's listing: ".", "..", then the names in the order they were
 *  made or renamed, each with its type. */
static void listing(void)
{
    static const char *want[] = {".", "..", "x", "w", "c", "s", "p", "dev"};
    static const uint32_t types[] = {T_IFDIR, T_IFDIR, T_IFDIR, T_IFDIR,
                                     T_IFREG, T_IFLNK, T_IFIFO, T_IFCHR};
    struct vfs_dirent ent;
    void *root = ((struct tmpfs_mount *)mnt.priv)->root;
    uint32_t cursor = 0;
    unsigned i;

    for (i = 0; i < sizeof(want) / sizeof(want[0]); i++) {
        CHECK(tmpfs_readdir(&mnt, root, &cursor, &ent) == 1 && same(ent.name, want[i]) &&
              ent.type == (int)VFS_DT_OF(types[i]));
    }
    CHECK(tmpfs_readdir(&mnt, root, &cursor, &ent) == 0);
}

/**
 * A name removed during a listing moves no other: after ".", ".." and "a",
 * with "a" removed, the listing goes on with "b" and "c".
 */
static void listing_removal(void)
{
    static const char *names[] = {"a", "b", "c"};
    struct vfs_dirent ent;
    uint32_t cursor = 0;
    unsigned i;
    void *d;

    CHECK(tmpfs_mkdir(&mnt, NULL, "ls", 0755) == 0);
    d = look(NULL, "ls");
    for (i = 0; i < 3; i++) {
        void *f = make(d, names[i], 0644);

        if (f) {
            tmpfs_put(&mnt, f);
        }
    }
    for (i = 0; i < 3; i++) {
        CHECK(tmpfs_readdir(&mnt, d, &cursor, &ent) == 1);
    }
    CHECK(same(ent.name, "a") && tmpfs_unlink(&mnt, d, "a") == 0);
    CHECK(tmpfs_readdir(&mnt, d, &cursor, &ent) == 1 && same(ent.name, "b"));
    CHECK(tmpfs_readdir(&mnt, d, &cursor, &ent) == 1 && same(ent.name, "c"));
    CHECK(tmpfs_readdir(&mnt, d, &cursor, &ent) == 0);
    tmpfs_put(&mnt, d);
}

/**
 * The pages of a mapping. The root has no memory file. A shared mapping's
 * page takes a reference of its own. A page at or past the most a file may
 * have, 2^32 - 1 pages, is 0 and does not grow the table, and the last page
 * below it is given. A truncation to 0 drops the file's references and
 * leaves the mapping's.
 */
static void mapping(void)
{
    const uint32_t most = (uint32_t)(SHMEM_MAX_SIZE / PAGE_SIZE);
    void *f = look(NULL, "c");
    struct shmem *sh = tmpfs_shmem(f);
    uintptr_t phys, last;
    uint32_t npages;

    CHECK(sh != NULL && tmpfs_shmem(((struct tmpfs_mount *)mnt.priv)->root) == NULL);
    phys = shmem_map_page(sh, 0);
    CHECK(phys != 0 && refs[frame_index(phys)] == 2);
    npages = sh->npages;
    CHECK(shmem_map_page(sh, 0xFFFFFFFFu) == 0 && shmem_map_page(sh, most) == 0 &&
          sh->npages == npages);
    last = shmem_map_page(sh, most - 1u);
    CHECK(last != 0 && sh->npages == most && refs[frame_index(last)] == 2);
    CHECK(tmpfs_truncate(&mnt, f, 0, 1) == 0 && refs[frame_index(phys)] == 1 &&
          refs[frame_index(last)] == 1);
    free_frame(phys);
    free_frame(last);
    tmpfs_put(&mnt, f);
}

/** A truncation of a file in memory takes the pages it frees out of its
 *  mappings first, from the first page past the new end, so that after the
 *  file grows again a write and a mapping's next touch meet in one page. It
 *  asks the mapping side at every shrink, which finds the mappings by the
 *  file's own list of address spaces, and at no growth, since no fault maps
 *  a page past the size. A disk file's table may hold a page past the size
 *  it knows, which a read-around put there, so a mapped one is cut then too,
 *  and one no mapping maps is not. */
static void truncation(void)
{
    void *f = make(NULL, "t", 0644);
    struct shmem *sh = tmpfs_shmem(f);

    CHECK(sh != NULL && tmpfs_write(&mnt, f, "abcd", 4, 3 * PAGE_SIZE) == 4);
    sh->maps = 1;
    mapped[0] = shmem_map_page(sh, 0);
    mapped[3] = shmem_map_page(sh, 3);
    cuts = 0;
    CHECK(tmpfs_truncate(&mnt, f, 4 * PAGE_SIZE, 1) == 0 && cuts == 0 && mapped[3] != 0);
    CHECK(tmpfs_truncate(&mnt, f, PAGE_SIZE + 1, 1) == 0 && cuts == 1 && cut_first == 2);
    CHECK(mapped[0] != 0 && mapped[3] == 0 && refs[frame_index(mapped[0])] == 2);
    CHECK(tmpfs_truncate(&mnt, f, 0, 1) == 0 && cuts == 2 && cut_first == 0 && mapped[0] == 0);
    CHECK(tmpfs_write(&mnt, f, "x", 1, 3 * PAGE_SIZE) == 1);
    mapped[3] = shmem_map_page(sh, 3);
    CHECK(mapped[3] != 0 && pool[frame_index(mapped[3])][0] == 'x');
    free_frame(mapped[3]);
    mapped[3] = 0;
    sh->disk = 1;
    shmem_size_set(sh, 0);
    CHECK(shmem_truncate(sh, PAGE_SIZE) == 0 && cuts == 3 && cut_first == 1);
    CHECK(shmem_resident(sh, 3) == 0 && sh->held == 0);
    CHECK(shmem_truncate(sh, 2 * PAGE_SIZE) == 0 && cuts == 3);
    sh->maps = 0;
    mapped[3] = shmem_map_page(sh, 3);
    free_frame(mapped[3]);
    mapped[3] = 0;
    CHECK(shmem_truncate(sh, 3 * PAGE_SIZE) == 0 && cuts == 3 && sh->held == 0);
    sh->disk = 0;
    tmpfs_put(&mnt, f);
}

/**
 * A memfd's seals. A memfd has its name and no seals. F_SEAL_SHRINK makes a
 * shrink, by truncate or by setattr, EPERM and leaves a growth; F_SEAL_GROW
 * makes a write past the end and a growth EPERM and leaves a write inside;
 * F_SEAL_FUTURE_WRITE makes a write EPERM; an unknown seal is EINVAL; and
 * F_SEAL_SEAL makes another seal EPERM. A named file has no name of a memfd
 * and starts sealed against sealing. F_SEAL_EXEC on a file with execute
 * bits seals it against writing too, and makes a change of its execute bits
 * EPERM while a change of another bit is made.
 */
static void seals(void)
{
    struct vfs_stat st;
    char buf[8];
    void *f = NULL;

    CHECK(tmpfs_memfd(&mnt, "blob", 0777, 0, &f) == 0 && same(tmpfs_label(f), "blob") &&
          tmpfs_seals(f) == 0);
    CHECK(tmpfs_write(&mnt, f, "sealed", 6, 0) == 6);
    CHECK(tmpfs_add_seals(f, TMPFS_SEAL_SHRINK) == 0);
    CHECK(tmpfs_truncate(&mnt, f, 3, 1) == -EPERM && tmpfs_truncate(&mnt, f, 10, 1) == 0);
    st.size = 2;
    CHECK(tmpfs_setattr(&mnt, f, VFS_SET_SIZE, &st) == -EPERM);
    CHECK(tmpfs_add_seals(f, TMPFS_SEAL_GROW) == 0);
    CHECK(tmpfs_write(&mnt, f, "x", 1, 10) == -EPERM && tmpfs_write(&mnt, f, "S", 1, 0) == 1);
    CHECK(tmpfs_truncate(&mnt, f, 11, 1) == -EPERM);
    CHECK(tmpfs_add_seals(f, TMPFS_SEAL_FUTURE_WRITE) == 0 &&
          tmpfs_write(&mnt, f, "s", 1, 0) == -EPERM);
    CHECK(tmpfs_add_seals(f, 0x40) == -EINVAL);
    CHECK(tmpfs_add_seals(f, TMPFS_SEAL_SEAL) == 0 &&
          tmpfs_add_seals(f, TMPFS_SEAL_WRITE) == -EPERM);
    CHECK(tmpfs_read(&mnt, f, buf, 6, 0) == 6 && k_memcmp(buf, "Sealed", 6) == 0);
    tmpfs_put(&mnt, f);

    f = make(NULL, "named", 0644);
    CHECK(tmpfs_seals(f) == TMPFS_SEAL_SEAL && tmpfs_add_seals(f, TMPFS_SEAL_WRITE) == -EPERM &&
          tmpfs_label(f) == NULL);
    tmpfs_put(&mnt, f);
    CHECK(tmpfs_unlink(&mnt, NULL, "named") == 0);

    CHECK(tmpfs_memfd(&mnt, "exec", 0755, 0, &f) == 0 && tmpfs_add_seals(f, TMPFS_SEAL_EXEC) == 0 &&
          (tmpfs_seals(f) & TMPFS_SEAL_WRITE));
    st.mode = 0644;
    CHECK(tmpfs_setattr(&mnt, f, VFS_SET_MODE, &st) == -EPERM);
    st.mode = 0755 | 04000;
    CHECK(tmpfs_setattr(&mnt, f, VFS_SET_MODE, &st) == 0);
    tmpfs_put(&mnt, f);
}

/**
 * A removed directory that is still held keeps its removed parent: a listing
 * of it is ENOENT from any cursor, its ".." is walked to the parent, and both
 * go with the last hold.
 */
static void removed_parent(void)
{
    struct vfs_dirent ent;
    uint32_t cursor = 0;
    void *p, *c;

    CHECK(tmpfs_mkdir(&mnt, NULL, "rp", 0755) == 0);
    p = look(NULL, "rp");
    CHECK(tmpfs_mkdir(&mnt, p, "rc", 0755) == 0);
    c = look(p, "rc");
    tmpfs_put(&mnt, p);
    CHECK(tmpfs_readdir(&mnt, c, &cursor, &ent) == 1 && cursor == 1);
    CHECK(tmpfs_rmdir(&mnt, p, "rc") == 0 && tmpfs_rmdir(&mnt, NULL, "rp") == 0);
    CHECK(tmpfs_readdir(&mnt, c, &cursor, &ent) == -ENOENT && cursor == 1);
    cursor = 0;
    CHECK(tmpfs_readdir(&mnt, c, &cursor, &ent) == -ENOENT && cursor == 0);
    CHECK(look(c, "..") == p);
    tmpfs_put(&mnt, p);
    tmpfs_put(&mnt, c);
}

/**
 * A directory removed while it is held reports no links and takes no name:
 * a create, a mknod, a mkdir, a symbolic link, a hard link and a rename into
 * it are each ENOENT, and the file "rf" keeps its name in the root.
 */
static void removed_directory(void)
{
    struct vfs_stat st;
    void *d, *f, *again, *n = NULL;

    CHECK(tmpfs_mkdir(&mnt, NULL, "rd", 0755) == 0);
    d = look(NULL, "rd");
    f = make(NULL, "rf", 0644);
    CHECK(tmpfs_rmdir(&mnt, NULL, "rd") == 0);
    CHECK(tmpfs_getattr(&mnt, d, &st) == 0 && st.nlink == 0);
    CHECK(tmpfs_create(&mnt, d, "f", 0644, &n) == -ENOENT && n == NULL);
    CHECK(tmpfs_mknod(&mnt, d, "p", T_IFIFO | 0644, 0, &n) == -ENOENT && n == NULL);
    CHECK(tmpfs_mkdir(&mnt, d, "s", 0755) == -ENOENT);
    CHECK(tmpfs_symlink(&mnt, d, "l", "rf") == -ENOENT);
    CHECK(tmpfs_link(&mnt, d, "h", f) == -ENOENT);
    CHECK(tmpfs_rename(&mnt, NULL, "rf", d, "m") == -ENOENT);
    CHECK(look(d, "f") == NULL && look(d, "m") == NULL);
    again = look(NULL, "rf");
    CHECK(again == f);
    if (again) {
        tmpfs_put(&mnt, again);
    }
    CHECK(tmpfs_unlink(&mnt, NULL, "rf") == 0);
    tmpfs_put(&mnt, f);
    tmpfs_put(&mnt, d);
}

/**
 * The watches of a file whose last name goes end with its last hold, at the
 * removal when nobody has it, and only on a mount that has a watch.
 */
static void last_put_ends_watches(void)
{
    struct vfs_stat st = {0};
    void *f = make(NULL, "wf", 0644), *again;

    watched = 1;
    told_gone = 0;
    CHECK(tmpfs_getattr(&mnt, f, &st) == 0);
    again = look(NULL, "wf");
    CHECK(again == f);
    CHECK(tmpfs_unlink(&mnt, NULL, "wf") == 0 && told_gone == 0);
    tmpfs_put(&mnt, again);
    CHECK(told_gone == 0);
    tmpfs_put(&mnt, f);
    CHECK(told_gone == 1 && last_gone == st.ino);
    tmpfs_put(&mnt, make(NULL, "wf", 0644));
    CHECK(tmpfs_unlink(&mnt, NULL, "wf") == 0 && told_gone == 2);
    watched = 0;
    f = make(NULL, "wf", 0644);
    CHECK(tmpfs_unlink(&mnt, NULL, "wf") == 0);
    tmpfs_put(&mnt, f);
    CHECK(told_gone == 2);
}

/**
 * A rename the heap cannot serve is ENOMEM and changes nothing, whether the
 * allocation of its entry or of its name fails: a directory with a file in
 * it keeps its old name and the file, and the new name is not made.
 */
static void rename_refused(void)
{
    void *d, *f, *again;

    CHECK(tmpfs_mkdir(&mnt, NULL, "old", 0755) == 0);
    d = look(NULL, "old");
    f = make(d, "inside", 0644);
    heap_fails_in = 1;
    CHECK(tmpfs_rename(&mnt, NULL, "old", NULL, "a-longer-name") == -ENOMEM);
    heap_fails_in = 2;
    CHECK(tmpfs_rename(&mnt, NULL, "old", NULL, "a-longer-name") == -ENOMEM);
    heap_fails_in = 0;
    CHECK(look(NULL, "a-longer-name") == NULL);
    again = look(NULL, "old");
    CHECK(again == d);
    if (again) {
        tmpfs_put(&mnt, again);
    }
    again = look(d, "inside");
    CHECK(again == f);
    if (again) {
        tmpfs_put(&mnt, again);
    }
    tmpfs_put(&mnt, f);
    tmpfs_put(&mnt, d);
}

/**
 * A mount's size= is the most pages its files hold: a write the limit stops
 * is short and then ENOSPC, statfs gives the limit as the blocks, and a
 * truncation gives the pages back. A remount takes a new size= that the
 * files' pages fit in, and is EINVAL for a smaller one. size=0 is no limit,
 * a percentage is of the machine's frames, and a value that is no number
 * fails the mount with EINVAL. A file reaches past 1 GiB with a hole before
 * its one page, and stops a page short of 16 TiB.
 */
static void sizes(void)
{
    static char buf[3 * PAGE_SIZE];
    struct vfs_mount m2;
    struct vfs_statfs sf;
    void *f = NULL;

    k_memset(&m2, 0, sizeof(m2));
    CHECK(tmpfs_mount(&m2, NULL, 0, "size=8k") == 0);
    CHECK(tmpfs_create(&m2, NULL, "big", 0644, &f) == 0);
    CHECK(tmpfs_write(&m2, f, buf, sizeof(buf), 0) == 2 * PAGE_SIZE);
    CHECK(tmpfs_write(&m2, f, buf, 1, 2 * PAGE_SIZE) == -ENOSPC);
    CHECK(tmpfs_statfs(&m2, &sf) == 0 && sf.blocks == 2 && sf.bfree == 0);
    CHECK(tmpfs_remount(&m2, 0, "size=4k") == -EINVAL);
    CHECK(tmpfs_remount(&m2, 0, "mode=0700,size=12k") == 0 && tmpfs_statfs(&m2, &sf) == 0 &&
          sf.blocks == 3 && sf.bfree == 1);
    CHECK(tmpfs_write(&m2, f, buf, 1, 2 * PAGE_SIZE) == 1);
    CHECK(tmpfs_remount(&m2, 0, NULL) == 0 && tmpfs_remount(&m2, 0, "size=8k") == -EINVAL);
    CHECK(tmpfs_truncate(&m2, f, 0, 1) == 0 && tmpfs_remount(&m2, 0, "size=8k") == 0 &&
          tmpfs_statfs(&m2, &sf) == 0 && sf.bfree == 2);
    CHECK(tmpfs_write(&m2, f, "x", 1, 0x40000000ull + 5) == 1);
    CHECK(tmpfs_read(&m2, f, buf, 6, 0x40000000ull) == 6 && buf[5] == 'x' && buf[0] == 0);
    CHECK(tmpfs_statfs(&m2, &sf) == 0 && sf.bfree == 1);
    CHECK(tmpfs_write(&m2, f, "x", 1, SHMEM_MAX_SIZE) == -EFBIG);
    tmpfs_put(&m2, f);
    tmpfs_unmount(&m2);
    CHECK(tmpfs_mount(&m2, NULL, 0, "mode=0700,size=0") == 0 && tmpfs_statfs(&m2, &sf) == 0 &&
          sf.blocks == POOL);
    tmpfs_unmount(&m2);
    CHECK(tmpfs_mount(&m2, NULL, 0, "size=50%") == 0 && tmpfs_statfs(&m2, &sf) == 0 &&
          sf.blocks == POOL / 2);
    tmpfs_unmount(&m2);
    CHECK(tmpfs_mount(&m2, NULL, 0, "size=lots") == -EINVAL);
}

/** Run the attribute call `op` of `name` on `n` with `size` bytes of `buf`
 *  and `flags`, as the VFS passes it. Returns what the type answers. */
static int xattr(void *n, int op, const char *name, void *buf, uint32_t size, int flags)
{
    struct vfs_xattr a;

    a.op = op;
    a.name = name;
    a.value = buf;
    a.size = size;
    a.flags = flags;
    return tmpfs_xattr(&mnt, n, &a);
}

/**
 * The inode flags: a new file has none and no generation; it keeps the
 * immutable, append-only, no-dump and no-atime flags it is given, refuses
 * any other with EOPNOTSUPP and keeps what it had, and a read of a file
 * with no-atime leaves its access time. A directory passes no-dump and
 * no-atime, and not the other two, to a node made in it.
 */
static void flags(void)
{
    struct vfs_stat st;
    char buf[4];
    void *f = make(NULL, "fl", 0644);
    void *d = NULL, *g;

    CHECK(tmpfs_getattr(&mnt, f, &st) == 0 && st.flags_known && !st.generation_known &&
          st.flags == 0);
    st.flags = VFS_FL_IMMUTABLE | FL_NOATIME;
    CHECK(tmpfs_setattr(&mnt, f, VFS_SET_FLAGS, &st) == 0);
    st.flags = 0x1u;
    CHECK(tmpfs_setattr(&mnt, f, VFS_SET_FLAGS, &st) == -EOPNOTSUPP);
    CHECK(tmpfs_getattr(&mnt, f, &st) == 0 && st.flags == (VFS_FL_IMMUTABLE | FL_NOATIME));
    CHECK(tmpfs_write(&mnt, f, "ab", 2, 0) == 2);
    st.atime_sec = 7;
    st.atime_nsec = 0;
    CHECK(tmpfs_setattr(&mnt, f, VFS_SET_ATIME, &st) == 0);
    CHECK(tmpfs_read(&mnt, f, buf, 2, 0) == 2 && tmpfs_getattr(&mnt, f, &st) == 0 &&
          st.atime_sec == 7);
    st.flags = 0;
    CHECK(tmpfs_setattr(&mnt, f, VFS_SET_FLAGS, &st) == 0);
    CHECK(tmpfs_read(&mnt, f, buf, 2, 0) == 2 && tmpfs_getattr(&mnt, f, &st) == 0 &&
          st.atime_sec != 7);
    CHECK(tmpfs_mkdir(&mnt, NULL, "fd", 0755) == 0 && (d = look(NULL, "fd")) != NULL);
    st.flags = VFS_FL_IMMUTABLE | VFS_FL_APPEND | FL_NODUMP | FL_NOATIME;
    CHECK(tmpfs_setattr(&mnt, d, VFS_SET_FLAGS, &st) == 0);
    g = make(d, "in", 0644);
    CHECK(tmpfs_getattr(&mnt, g, &st) == 0 && st.flags == (FL_NODUMP | FL_NOATIME));
    tmpfs_put(&mnt, g);
    CHECK(tmpfs_unlink(&mnt, d, "in") == 0);
    tmpfs_put(&mnt, d);
    CHECK(tmpfs_rmdir(&mnt, NULL, "fd") == 0);
    tmpfs_put(&mnt, f);
    CHECK(tmpfs_unlink(&mnt, NULL, "fl") == 0);
}

/**
 * Extended attributes: a value set, read whole, its length asked with no
 * buffer, and ERANGE for a buffer too small; EEXIST with XATTR_CREATE and
 * ENODATA with XATTR_REPLACE or a removal of a missing one; an empty value
 * kept; EINVAL for a bare prefix and EOPNOTSUPP for another namespace; the
 * names listed in the order they were made, the trusted ones only to a
 * privileged caller, and ERANGE for a list too small; a replaced value
 * keeps its place; and the node's attributes go with it.
 */
static void attributes(void)
{
    char buf[64];
    void *f = make(NULL, "xa", 0644);

    CHECK(xattr(f, VFS_XATTR_SET, "user.a", "hello", 5, 0) == 0);
    CHECK(xattr(f, VFS_XATTR_GET, "user.a", buf, 0, 0) == 5);
    CHECK(xattr(f, VFS_XATTR_GET, "user.a", buf, sizeof(buf), 0) == 5 &&
          k_memcmp(buf, "hello", 5) == 0);
    CHECK(xattr(f, VFS_XATTR_GET, "user.a", buf, 2, 0) == -ERANGE);
    CHECK(xattr(f, VFS_XATTR_SET, "user.a", "x", 1, 1) == -EEXIST);
    CHECK(xattr(f, VFS_XATTR_SET, "user.b", "x", 1, 2) == -ENODATA);
    CHECK(xattr(f, VFS_XATTR_REMOVE, "user.b", NULL, 0, 0) == -ENODATA);
    CHECK(xattr(f, VFS_XATTR_GET, "user.b", buf, sizeof(buf), 0) == -ENODATA);
    CHECK(xattr(f, VFS_XATTR_SET, "user.", "x", 1, 0) == -EINVAL);
    CHECK(xattr(f, VFS_XATTR_SET, "system.x", "x", 1, 0) == -EOPNOTSUPP);
    CHECK(xattr(f, VFS_XATTR_GET, "other", buf, sizeof(buf), 0) == -EOPNOTSUPP);
    CHECK(xattr(f, VFS_XATTR_SET, "trusted.t", "tt", 2, 1) == 0);
    CHECK(xattr(f, VFS_XATTR_SET, "security.s", buf, 0, 0) == 0);
    CHECK(xattr(f, VFS_XATTR_GET, "security.s", buf, sizeof(buf), 0) == 0);
    CHECK(xattr(f, VFS_XATTR_LIST, NULL, buf, 0, 0) == 28);
    CHECK(xattr(f, VFS_XATTR_LIST, NULL, buf, sizeof(buf), 0) == 28 &&
          k_memcmp(buf, "user.a\0trusted.t\0security.s\0", 28) == 0);
    CHECK(xattr(f, VFS_XATTR_LIST, NULL, buf, 27, 0) == -ERANGE);
    process_cred.euid = 1000;
    CHECK(xattr(f, VFS_XATTR_LIST, NULL, buf, sizeof(buf), 0) == 18 &&
          k_memcmp(buf, "user.a\0security.s\0", 18) == 0);
    process_cred.euid = 0;
    CHECK(xattr(f, VFS_XATTR_SET, "user.a", "bye", 3, 2) == 0);
    CHECK(xattr(f, VFS_XATTR_LIST, NULL, buf, sizeof(buf), 0) == 28 &&
          k_memcmp(buf, "user.a\0", 7) == 0);
    CHECK(xattr(f, VFS_XATTR_GET, "user.a", buf, sizeof(buf), 0) == 3 &&
          k_memcmp(buf, "bye", 3) == 0);
    CHECK(xattr(f, VFS_XATTR_REMOVE, "trusted.t", NULL, 0, 0) == 0);
    CHECK(xattr(f, VFS_XATTR_LIST, NULL, buf, 0, 0) == 18);
    tmpfs_put(&mnt, f);
    CHECK(tmpfs_unlink(&mnt, NULL, "xa") == 0);
}

/**
 * nr_inodes's space, on the mount `m2` of `inodes` with the file `b` and
 * two inodes free: an attribute takes its 40 bytes, name and value of it,
 * and one that does not fit is ENOSPC. A remount below what is used is
 * EINVAL, one above it gives the difference, and nr_inodes=0 lifts the
 * limit for good, after which statfs, whose record the VFS zeroes, gives no
 * count. Puts `b` and unmounts `m2`.
 */
static void inode_space(struct vfs_mount *m2, void *b)
{
    static char big[1000];
    struct vfs_xattr set = {VFS_XATTR_SET, "user.x", big, 1000, 0};
    struct vfs_xattr drop = {VFS_XATTR_REMOVE, "user.x", NULL, 0, 0};
    struct vfs_statfs sf;

    CHECK(tmpfs_xattr(m2, b, &set) == 0);
    CHECK(tmpfs_statfs(m2, &sf) == 0 && sf.ffree == 0);
    set.name = "user.y";
    CHECK(tmpfs_xattr(m2, b, &set) == -ENOSPC);
    CHECK(tmpfs_remount(m2, 0, "nr_inodes=2") == -EINVAL);
    CHECK(tmpfs_remount(m2, 0, "nr_inodes=8") == 0 && tmpfs_statfs(m2, &sf) == 0 && sf.files == 8 &&
          sf.ffree == (8u * 1024u - 2u * 1024u - 1046u) / 1024u);
    CHECK(tmpfs_xattr(m2, b, &drop) == 0);
    CHECK(tmpfs_statfs(m2, &sf) == 0 && sf.ffree == 6);
    k_memset(&sf, 0, sizeof(sf));
    CHECK(tmpfs_remount(m2, 0, "nr_inodes=0") == 0 && tmpfs_statfs(m2, &sf) == 0 && sf.files == 0 &&
          sf.ffree == 0);
    CHECK(tmpfs_remount(m2, 0, "nr_inodes=8") == -EINVAL);
    tmpfs_put(m2, b);
    CHECK(tmpfs_unlink(m2, NULL, "a2") == 0);
    tmpfs_unmount(m2);
}

/**
 * nr_inodes: the root takes one inode of four, each node one more, and a
 * second name of a file one, so a fifth is ENOSPC for a file, a directory,
 * a link and a hard link, and a removal, by unlink or by a rename over a
 * name, gives one back. Then `inode_space`.
 */
static void inodes(void)
{
    struct vfs_mount m2;
    struct vfs_statfs sf;
    void *a = NULL, *b = NULL, *c = NULL, *d = NULL;

    k_memset(&m2, 0, sizeof(m2));
    CHECK(tmpfs_mount(&m2, NULL, 0, "nr_inodes=4") == 0);
    CHECK(tmpfs_statfs(&m2, &sf) == 0 && sf.files == 4 && sf.ffree == 3);
    CHECK(tmpfs_create(&m2, NULL, "a", 0644, &a) == 0);
    CHECK(tmpfs_create(&m2, NULL, "b", 0644, &b) == 0);
    CHECK(tmpfs_create(&m2, NULL, "c", 0644, &c) == 0);
    CHECK(tmpfs_statfs(&m2, &sf) == 0 && sf.ffree == 0);
    CHECK(tmpfs_create(&m2, NULL, "d", 0644, &d) == -ENOSPC);
    CHECK(tmpfs_mkdir(&m2, NULL, "e", 0755) == -ENOSPC);
    CHECK(tmpfs_symlink(&m2, NULL, "f", "a") == -ENOSPC);
    CHECK(tmpfs_link(&m2, NULL, "a2", a) == -ENOSPC);
    tmpfs_put(&m2, c);
    CHECK(tmpfs_unlink(&m2, NULL, "c") == 0 && tmpfs_statfs(&m2, &sf) == 0 && sf.ffree == 1);
    CHECK(tmpfs_link(&m2, NULL, "a2", a) == 0 && tmpfs_statfs(&m2, &sf) == 0 && sf.ffree == 0);
    CHECK(tmpfs_unlink(&m2, NULL, "a") == 0 && tmpfs_statfs(&m2, &sf) == 0 && sf.ffree == 1);
    CHECK(tmpfs_rename(&m2, NULL, "b", NULL, "a2") == 0 && tmpfs_statfs(&m2, &sf) == 0 &&
          sf.ffree == 1);
    tmpfs_put(&m2, a);
    CHECK(tmpfs_statfs(&m2, &sf) == 0 && sf.ffree == 2);
    inode_space(&m2, b);
}

/**
 * The options of the limits: nr_inodes= takes a suffix of a power of 1024,
 * defaults to half the machine's pages, and is EINVAL when it is no number
 * or too large; size= sets no limit on a mount that has none.
 */
static void limit_options(void)
{
    struct vfs_mount m2;
    struct vfs_statfs sf;

    k_memset(&m2, 0, sizeof(m2));
    CHECK(tmpfs_mount(&m2, NULL, 0, "nr_inodes=1k") == 0 && tmpfs_statfs(&m2, &sf) == 0 &&
          sf.files == 1024);
    tmpfs_unmount(&m2);
    CHECK(tmpfs_mount(&m2, NULL, 0, "size=0") == 0 && tmpfs_statfs(&m2, &sf) == 0 &&
          sf.files == POOL / 2);
    CHECK(tmpfs_remount(&m2, 0, "size=8k") == -EINVAL);
    tmpfs_unmount(&m2);
    CHECK(tmpfs_mount(&m2, NULL, 0, "nr_inodes=lots") == -EINVAL);
    CHECK(tmpfs_mount(&m2, NULL, 0, "nr_inodes=4q") == -EINVAL);
    CHECK(tmpfs_mount(&m2, NULL, 0, "nr_inodes=99999999999999999999") == -EINVAL);
}

/**
 * fallocate: the range's pages made and the size grown to its end, or kept
 * with FALLOC_FL_KEEP_SIZE; a punched hole reads as zeros, frees the pages
 * it covers whole and keeps the size; a growth the grow seal forbids is
 * -EPERM, with the size kept or not, and a mode tmpfs does not take
 * -EOPNOTSUPP. Under RLIMIT_FSIZE an allocation past the size and the
 * limit is -EFBIG with SIGXFSZ, with the size kept or not, and allocates
 * nothing; a hole is punched past the limit, and a mode tmpfs does not
 * take is -EOPNOTSUPP with no signal.
 */
static void allocation(void)
{
    char buf[8];
    void *f = make(NULL, "fa", 0644);
    struct tmpfs_node *n = (struct tmpfs_node *)f;
    int frames = frames_in_use();

    CHECK(tmpfs_fallocate(&mnt, f, 0, 100, 2 * PAGE_SIZE) == 0 &&
          n->data.size == 100 + 2 * PAGE_SIZE);
    CHECK(frames_in_use() == frames + 3);
    CHECK(tmpfs_fallocate(&mnt, f, 0x01, 0, 5 * PAGE_SIZE) == 0 &&
          n->data.size == 100 + 2 * PAGE_SIZE && frames_in_use() == frames + 5);
    CHECK(tmpfs_write(&mnt, f, "abcdefgh", 8, PAGE_SIZE - 4) == 8);
    CHECK(tmpfs_fallocate(&mnt, f, 0x03, PAGE_SIZE - 2, PAGE_SIZE + 2) == 0);
    CHECK(tmpfs_read(&mnt, f, buf, 8, PAGE_SIZE - 4) == 8 && buf[0] == 'a' && buf[1] == 'b' &&
          buf[2] == 0 && buf[7] == 0);
    CHECK(frames_in_use() == frames + 4 && n->data.size == 100 + 2 * PAGE_SIZE);
    CHECK(tmpfs_fallocate(&mnt, f, 0x02, 0, PAGE_SIZE) == -EOPNOTSUPP);
    n->seals |= TMPFS_SEAL_GROW;
    CHECK(tmpfs_fallocate(&mnt, f, 0, 0, 9 * PAGE_SIZE) == -EPERM);
    CHECK(tmpfs_fallocate(&mnt, f, 0x01, 0, 9 * PAGE_SIZE) == -EPERM);
    n->seals &= ~TMPFS_SEAL_GROW;
    CHECK(tmpfs_unlink(&mnt, NULL, "fa") == 0);
    tmpfs_put(&mnt, f);
    CHECK(frames_in_use() == frames);

    f = make(NULL, "fl", 0644);
    n = (struct tmpfs_node *)f;
    fsize_limit = PAGE_SIZE;
    CHECK(tmpfs_fallocate(&mnt, f, 0x01, 0, 2 * PAGE_SIZE) == -EFBIG && fsize_signals == 1 &&
          frames_in_use() == frames);
    CHECK(tmpfs_fallocate(&mnt, f, 0, 0, 2 * PAGE_SIZE) == -EFBIG && fsize_signals == 2 &&
          n->data.size == 0 && frames_in_use() == frames);
    CHECK(tmpfs_fallocate(&mnt, f, 0x08, 0, 2 * PAGE_SIZE) == -EOPNOTSUPP && fsize_signals == 2);
    CHECK(tmpfs_fallocate(&mnt, f, 0x03, 0, 2 * PAGE_SIZE) == 0 && fsize_signals == 2);
    CHECK(tmpfs_fallocate(&mnt, f, 0, 0, PAGE_SIZE) == 0 && n->data.size == PAGE_SIZE &&
          frames_in_use() == frames + 1);
    fsize_limit = ~(uint64_t)0;
    CHECK(tmpfs_unlink(&mnt, NULL, "fl") == 0);
    tmpfs_put(&mnt, f);
    CHECK(frames_in_use() == frames);
}

/**
 * The pages that fallocate sets aside. They are the file's, by its frames and
 * by cachestat, but a hole to a seek and not in memory for mincore, as on
 * Linux: until each is written, stored into through a mapping or taken by a
 * driver. A read, a fallocate beside it, a hole punched into a part of one or
 * into a mapped file, and a truncation inside one leave it a hole. A read of a
 * mapping is lent no such page beside its own, and the frame of one is whole
 * wherever it is given out.
 */
static void set_aside(void)
{
    char buf[8];
    void *f = make(NULL, "aside", 0644);
    struct shmem *sh = tmpfs_shmem(f);
    int frames = frames_in_use();
    struct vfs_cachestat cs = {0};
    uintptr_t phys[4], one = 0;

    CHECK(tmpfs_fallocate(&mnt, f, 0, 0, 4 * PAGE_SIZE) == 0 && frames_in_use() == frames + 4);
    CHECK(seeks(f, 0, 0, -ENXIO) && seeks(f, 1, 7, 7) && !shmem_incore(sh, 0));
    tmpfs_cachestat(&mnt, f, 0, 3, &cs);
    CHECK(cs.cache == 4 && shmem_resident(sh, 1) != 0 && shmem_resident(sh, 1) % PAGE_SIZE == 0);
    k_memset(buf, 0x5A, sizeof(buf));
    CHECK(tmpfs_read(&mnt, f, buf, 8, PAGE_SIZE - 4) == 8 && all_zero(buf, 8));
    CHECK(tmpfs_fallocate(&mnt, f, 0, 4 * PAGE_SIZE, PAGE_SIZE) == 0 &&
          frames_in_use() == frames + 5);
    CHECK(seeks(f, 0, 0, -ENXIO));
    CHECK(tmpfs_write(&mnt, f, "x", 1, PAGE_SIZE) == 1 && frames_in_use() == frames + 5);
    CHECK(seeks(f, 0, 0, PAGE_SIZE) && seeks(f, 1, PAGE_SIZE, 2 * PAGE_SIZE));
    CHECK(shmem_incore(sh, 1) && !shmem_incore(sh, 2));
    CHECK(shmem_lend_run(sh, 0, 4, 1, phys) == 2u && phys[1] == shmem_resident(sh, 1));
    free_frame(phys[1]);
    CHECK(shmem_get_page(sh, 2, 1, &one) == 0 && one != 0 && one == shmem_resident(sh, 2));
    free_frame(one);
    CHECK(seeks(f, 1, PAGE_SIZE, 3 * PAGE_SIZE) && seeks(f, 0, 3 * PAGE_SIZE, -ENXIO));
    CHECK(tmpfs_fallocate(&mnt, f, 0x03, 3 * PAGE_SIZE + 8, 8) == 0);
    CHECK(tmpfs_truncate(&mnt, f, 3 * PAGE_SIZE + 100, 1) == 0 && frames_in_use() == frames + 4);
    CHECK(tmpfs_truncate(&mnt, f, 4 * PAGE_SIZE, 1) == 0 && seeks(f, 0, 3 * PAGE_SIZE, -ENXIO));
    sh->maps++;
    CHECK(tmpfs_fallocate(&mnt, f, 0x03, 0, PAGE_SIZE) == 0 && frames_in_use() == frames + 4);
    sh->maps--;
    CHECK(seeks(f, 0, 0, PAGE_SIZE) && tmpfs_fallocate(&mnt, f, 0x03, 0, PAGE_SIZE) == 0);
    CHECK(frames_in_use() == frames + 3 && tmpfs_unlink(&mnt, NULL, "aside") == 0);
    tmpfs_put(&mnt, f);
    CHECK(frames_in_use() == frames);
}

/**
 * A second fallocate makes the pages that the first set aside data, and those
 * it makes itself a hole, as on Linux. One that fails leaves the pages it made
 * a hole, for the call that asks again as for its caller, those it met data;
 * the call after the one that succeeds is then their second. A failure at the
 * first page of another range forgets nothing.
 */
static void set_aside_again(void)
{
    void *f = make(NULL, "again", 0644);
    struct shmem *sh = tmpfs_shmem(f);
    int frames = frames_in_use();
    size_t most = sh->quota->limit;

    CHECK(tmpfs_fallocate(&mnt, f, 0, 0, 2 * PAGE_SIZE) == 0 && seeks(f, 0, 0, -ENXIO));
    CHECK(tmpfs_fallocate(&mnt, f, 0, PAGE_SIZE, 2 * PAGE_SIZE) == 0);
    CHECK(seeks(f, 0, 0, PAGE_SIZE) && seeks(f, 1, PAGE_SIZE, 2 * PAGE_SIZE));
    CHECK(seeks(f, 0, 2 * PAGE_SIZE, -ENXIO) && shmem_incore(sh, 1) && !shmem_incore(sh, 0));

    CHECK(tmpfs_truncate(&mnt, f, 0, 1) == 0 && tmpfs_truncate(&mnt, f, 8 * PAGE_SIZE, 1) == 0);
    CHECK(tmpfs_fallocate(&mnt, f, 0, PAGE_SIZE, PAGE_SIZE) == 0);
    sh->quota->limit = sh->quota->used + 3;
    CHECK(tmpfs_fallocate(&mnt, f, 0, 0, 6 * PAGE_SIZE) == -ENOSPC &&
          frames_in_use() == frames + 4);
    CHECK(seeks(f, 0, 0, PAGE_SIZE) && seeks(f, 0, 2 * PAGE_SIZE, -ENXIO));
    CHECK(tmpfs_fallocate(&mnt, f, 0, 7 * PAGE_SIZE, PAGE_SIZE) == -ENOSPC);
    sh->quota->limit = most;
    CHECK(tmpfs_fallocate(&mnt, f, 0, 0, 6 * PAGE_SIZE) == 0 && frames_in_use() == frames + 6);
    CHECK(seeks(f, 0, 0, PAGE_SIZE) && seeks(f, 0, 2 * PAGE_SIZE, -ENXIO));
    CHECK(tmpfs_fallocate(&mnt, f, 0, 0, 6 * PAGE_SIZE) == 0);
    CHECK(seeks(f, 0, 0, 0) && seeks(f, 1, 0, 6 * PAGE_SIZE));
    CHECK(tmpfs_unlink(&mnt, NULL, "again") == 0);
    tmpfs_put(&mnt, f);
    CHECK(frames_in_use() == frames);
}

/* The slot every entry names and the frame the swap cache has for it
 * (swap_none.c). */
extern swap_slot_t host_swap_slot;
extern uintptr_t host_swap_frame;

/** Put page `i` of `sh`, which is in a frame, in swap, as `shmem_reclaim`
 * does: its entry names a slot in the frame's place. The frame it had. */
static uintptr_t swapped_out(struct shmem *sh, uint32_t i)
{
    uintptr_t *e = slot(sh, i), phys = *e;

    *e = (uintptr_t)PTE_SWAPMARK;
    sh->held--;
    sh->swapped++;
    _swapped++;
    disown(sh, phys);
    free_frame(phys);
    return phys;
}

/**
 * A page in swap is in memory for mincore while the swap cache has it, and
 * not in swap alone. One that cannot be read back, as every entry is here,
 * since swap_none.c names no slot: a truncation that would zero its part past a
 * smaller end, and a hole that ends inside it, fail with EIO and leave the
 * page and the size as they were, so that no growth later reads its old
 * bytes past the end. A growth and a hole that covers the page whole read
 * nothing; once the hole has taken the slot, the truncation is made.
 */
static void unreadable_tail(void)
{
    char buf[8];
    void *f = make(NULL, "sw", 0644);
    struct shmem *sh = tmpfs_shmem(f);
    int frames = frames_in_use();
    uintptr_t *e, phys;

    CHECK(sh != NULL && tmpfs_write(&mnt, f, "abcdefgh", 8, PAGE_SIZE + 100) == 8);
    e = slot(sh, 1);
    CHECK(e != NULL && *e != 0 && !IS_SWAP(*e) && frames_in_use() == frames + 1);
    CHECK(shmem_incore(sh, 1) && !shmem_incore(sh, 0));
    phys = swapped_out(sh, 1);
    CHECK(!shmem_incore(sh, 1));
    host_swap_slot = 1;
    CHECK(!shmem_incore(sh, 1));
    host_swap_frame = phys;
    CHECK(shmem_incore(sh, 1) && !shmem_resident(sh, 1));
    host_swap_slot = 0;
    host_swap_frame = 0;
    CHECK(tmpfs_truncate(&mnt, f, PAGE_SIZE + 102, 1) == -EIO && sh->size == PAGE_SIZE + 108 &&
          IS_SWAP(*slot(sh, 1)));
    CHECK(tmpfs_fallocate(&mnt, f, 0x03, PAGE_SIZE + 102, 2) == -EIO && IS_SWAP(*slot(sh, 1)));
    CHECK(tmpfs_truncate(&mnt, f, PAGE_SIZE + 200, 1) == 0 && sh->size == PAGE_SIZE + 200 &&
          IS_SWAP(*slot(sh, 1)));
    CHECK(tmpfs_fallocate(&mnt, f, 0x03, PAGE_SIZE, PAGE_SIZE) == 0 && slot(sh, 1) == NULL &&
          sh->swapped == 0);
    CHECK(tmpfs_truncate(&mnt, f, PAGE_SIZE + 102, 1) == 0 && sh->size == PAGE_SIZE + 102);
    k_memset(buf, 0x5A, sizeof(buf));
    CHECK(tmpfs_read(&mnt, f, buf, 8, PAGE_SIZE + 98) == 4 && all_zero(buf, 4));
    CHECK(frames_in_use() == frames);
    CHECK(tmpfs_unlink(&mnt, NULL, "sw") == 0);
    tmpfs_put(&mnt, f);
    CHECK(frames_in_use() == frames);
}

/* The leaves a walk looks at before it gives way. */
#define WALK_LEAVES (SHMEM_WALK / SHMEM_LEAF)

/** Make the file `name` in the root with one page in each leaf of four walks'
 *  worth of them. Returns it, held. */
static void *four_walks(const char *name)
{
    void *f = make(NULL, name, 0644);
    uint32_t leaf;

    for (leaf = 0; leaf < 4u * WALK_LEAVES; leaf++) {
        CHECK(tmpfs_write(&mnt, f, "x", 1, (uint64_t)leaf * SHMEM_LEAF * PAGE_SIZE) == 1);
    }
    return f;
}

/* The node a rename moves, and the give-ways that found it by its new
 * name. */
static void *moved;
static unsigned moved_found;

/** At a give-way of the replaced file's free: whether the moved node has
 *  its new name, "dst", already. */
static void find_moved(void)
{
    void *n = look(NULL, "dst");

    moved_found += n != NULL && n == moved;
    if (n) {
        tmpfs_put(&mnt, n);
    }
}

/**
 * The give-ways of a file's free. A file with a page in each leaf of four
 * walks' worth, whose count gives way four times too, gives no way at an
 * unlink while a hold remains, and four, one
 * after every SHMEM_WALK entries, at its last put. A rename over such a file
 * gives way four times as it frees it, and at each the moved file is found by
 * its new name.
 */
static void give_way_per_walk(void)
{
    int frames = frames_in_use();
    void *f = four_walks("big");

    CHECK(frames_in_use() == frames + 4 * (int)WALK_LEAVES);
    service_points = 0;
    CHECK(shmem_count(tmpfs_shmem(f), 0, 0xFFFFFFFFu) == 4u * WALK_LEAVES && service_points == 4);
    give_ways = 0;
    CHECK(tmpfs_unlink(&mnt, NULL, "big") == 0 && give_ways == 0);
    tmpfs_put(&mnt, f);
    CHECK(give_ways == 4 && frames_in_use() == frames);

    tmpfs_put(&mnt, four_walks("dst"));
    moved = make(NULL, "src", 0644);
    tmpfs_put(&mnt, moved);
    give_ways = 0;
    moved_found = 0;
    at_give_way = find_moved;
    CHECK(tmpfs_rename(&mnt, NULL, "src", NULL, "dst") == 0);
    at_give_way = NULL;
    CHECK(give_ways == 4 && moved_found == 4 && frames_in_use() == frames);
    CHECK(look(NULL, "src") == NULL);
    CHECK(tmpfs_unlink(&mnt, NULL, "dst") == 0);
}

/** Put `n` when it is not NULL, and say whether it was `want`. */
static int put_is(void *n, void *want)
{
    if (n) {
        tmpfs_put(&mnt, n);
    }
    return n == want;
}

/**
 * renameat2's RENAME_EXCHANGE. A file "f" in "ex1" and a directory "s" in
 * "ex2" swap: each name keeps its place in its listing, the directory's
 * parent and both directories' links follow it, and its path is the new
 * one. A swap that would put "ex1" below itself is EINVAL, one with a name
 * missing is ENOENT, and one of two names of one file changes nothing.
 */
static void rename_exchange(void)
{
    struct vfs_dirent ent;
    struct vfs_stat st;
    char path[32];
    uint32_t cursor = 2;
    void *d1, *d2, *f, *sub;

    CHECK(tmpfs_mkdir(&mnt, NULL, "ex1", 0755) == 0);
    CHECK(tmpfs_mkdir(&mnt, NULL, "ex2", 0755) == 0);
    d1 = look(NULL, "ex1");
    d2 = look(NULL, "ex2");
    f = make(d1, "f", 0644);
    CHECK(tmpfs_mkdir(&mnt, d1, "g", 0755) == 0);
    CHECK(tmpfs_mkdir(&mnt, d2, "s", 0755) == 0);
    sub = look(d2, "s");
    CHECK(tmpfs_rename_flags(&mnt, d1, "f", d2, "s", VFS_RENAME_EXCHANGE) == 0);
    CHECK(put_is(look(d1, "f"), sub) && put_is(look(d2, "s"), f));
    CHECK(tmpfs_getattr(&mnt, d1, &st) == 0 && st.nlink == 4);
    CHECK(tmpfs_getattr(&mnt, d2, &st) == 0 && st.nlink == 2);
    CHECK(tmpfs_path(&mnt, sub, path, sizeof(path)) == 0 && same(path, "/ex1/f"));
    CHECK(tmpfs_readdir(&mnt, d1, &cursor, &ent) == 1 && same(ent.name, "f") && ent.is_dir);
    CHECK(tmpfs_readdir(&mnt, d1, &cursor, &ent) == 1 && same(ent.name, "g"));
    CHECK(tmpfs_rename_flags(&mnt, NULL, "ex1", d1, "f", VFS_RENAME_EXCHANGE) == -EINVAL);
    CHECK(tmpfs_rename_flags(&mnt, d1, "f", NULL, "ex1", VFS_RENAME_EXCHANGE) == -EINVAL);
    CHECK(tmpfs_rename_flags(&mnt, d1, "none", d2, "s", VFS_RENAME_EXCHANGE) == -ENOENT);
    CHECK(tmpfs_rename_flags(&mnt, d1, "f", d2, "none", VFS_RENAME_EXCHANGE) == -ENOENT);
    CHECK(tmpfs_link(&mnt, d2, "h", f) == 0);
    CHECK(tmpfs_rename_flags(&mnt, d2, "s", d2, "h", VFS_RENAME_EXCHANGE) == 0);
    CHECK(put_is(look(d2, "s"), f) && put_is(look(d2, "h"), f));
    CHECK(tmpfs_rename_flags(&mnt, d1, "f", d2, "s", VFS_RENAME_EXCHANGE | VFS_RENAME_NOREPLACE) ==
          -EINVAL);
    tmpfs_put(&mnt, sub);
    tmpfs_put(&mnt, f);
    tmpfs_put(&mnt, d2);
    tmpfs_put(&mnt, d1);
}

/**
 * renameat2's RENAME_WHITEOUT. "wf" moves to "wg", and "wf" is then a
 * character device 0:0 of mode 0 with one link. A rename the heap cannot
 * serve is ENOSPC at the whiteout's node, the first of its allocations, and
 * ENOMEM at each of the four for the two entries, with both names as they
 * were. A rename of a file over a directory is EISDIR, and of a directory
 * over one that is not empty ENOTEMPTY, each with no whiteout made.
 */
static void rename_whiteout(void)
{
    struct vfs_stat st;
    void *d, *w, *white, *full;
    int n;

    CHECK(tmpfs_mkdir(&mnt, NULL, "wo", 0755) == 0);
    d = look(NULL, "wo");
    w = make(d, "wf", 0640);
    CHECK(tmpfs_rename_flags(&mnt, d, "wf", d, "wg", VFS_RENAME_WHITEOUT) == 0);
    CHECK(put_is(look(d, "wg"), w));
    white = look(d, "wf");
    CHECK(white != NULL && tmpfs_getattr(&mnt, white, &st) == 0 && st.mode == T_IFCHR &&
          st.rdev == 0 && st.nlink == 1);
    for (n = 1; n <= 5; n++) {
        heap_fails_in = n;
        CHECK(tmpfs_rename_flags(&mnt, d, "wg", d, "wh", VFS_RENAME_WHITEOUT) ==
              (n == 1 ? -ENOSPC : -ENOMEM));
        heap_fails_in = 0;
        CHECK(put_is(look(d, "wg"), w) && put_is(look(d, "wh"), NULL));
    }
    CHECK(tmpfs_mkdir(&mnt, d, "full", 0755) == 0);
    full = look(d, "full");
    CHECK(tmpfs_mkdir(&mnt, full, "in", 0755) == 0);
    CHECK(tmpfs_rename_flags(&mnt, d, "wg", d, "full",
                             VFS_RENAME_WHITEOUT | VFS_RENAME_NOREPLACE) == -EISDIR);
    CHECK(tmpfs_mkdir(&mnt, d, "other", 0755) == 0);
    CHECK(tmpfs_rename_flags(&mnt, d, "other", d, "full", VFS_RENAME_WHITEOUT) == -ENOTEMPTY);
    CHECK(put_is(look(d, "wg"), w) && put_is(look(d, "wf"), white));
    tmpfs_put(&mnt, full);
    tmpfs_put(&mnt, white);
    tmpfs_put(&mnt, w);
    tmpfs_put(&mnt, d);
}

/** Whether the number of the held `node`, which has no name, finds it. */
static int held_by_number(void *node)
{
    char leaf[VFS_NAME_MAX + 1];
    struct vfs_stat st;
    void *n = NULL, *dir = NULL;
    int found;

    if (tmpfs_getattr(&mnt, node, &st) != 0 ||
        tmpfs_by_number(&mnt, st.ino, 0, &n, &dir, leaf) != 0) {
        return 0;
    }
    found = n == node && !dir;
    tmpfs_put(&mnt, n);
    if (dir) {
        tmpfs_put(&mnt, dir);
    }
    return found;
}

/**
 * Hard links to files with no name. A file whose last name went takes no
 * new one, ENOENT, as on Linux. An O_TMPFILE file has no name and no link
 * from the start; one made linkable takes one link, and after that link is
 * removed it takes no other; one made without is ENOENT at once. A removed
 * directory makes one too. By its number each is found while it is held, from
 * the list of such nodes, which is empty at the end.
 */
static void unnamed_links(void)
{
    const struct tmpfs_mount *tm = (const struct tmpfs_mount *)mnt.priv;
    struct vfs_stat st;
    void *d, *q, *t = NULL, *u = NULL;

    CHECK(tmpfs_mkdir(&mnt, NULL, "tf", 0755) == 0);
    d = look(NULL, "tf");
    q = make(d, "q", 0644);
    CHECK(tmpfs_unlink(&mnt, d, "q") == 0);
    CHECK(tmpfs_link(&mnt, d, "q2", q) == -ENOENT);
    CHECK(tmpfs_tmpfile(&mnt, d, 0600, 1, &t) == 0);
    CHECK(held_by_number(q) && held_by_number(t));
    CHECK(tmpfs_getattr(&mnt, q, &st) == 0);
    tmpfs_put(&mnt, q);
    CHECK(tmpfs_by_number(&mnt, st.ino, 0, &q, &u, (char[VFS_NAME_MAX + 1]){0}) == -ESTALE);
    CHECK(tmpfs_getattr(&mnt, t, &st) == 0 && st.mode == (T_IFREG | 0600u) && st.nlink == 0);
    CHECK(tmpfs_link(&mnt, d, "t", t) == 0);
    CHECK(tmpfs_getattr(&mnt, t, &st) == 0 && st.nlink == 1 && !tm->unnamed);
    CHECK(tmpfs_unlink(&mnt, d, "t") == 0);
    CHECK(held_by_number(t));
    CHECK(tmpfs_link(&mnt, d, "t2", t) == -ENOENT);
    tmpfs_put(&mnt, t);
    CHECK(tmpfs_tmpfile(&mnt, d, 0600, 0, &t) == 0);
    CHECK(tmpfs_link(&mnt, d, "t3", t) == -ENOENT);
    tmpfs_put(&mnt, t);
    CHECK(tmpfs_rmdir(&mnt, NULL, "tf") == 0);
    CHECK(tmpfs_tmpfile(&mnt, d, 0600, 1, &t) == 0);
    CHECK(held_by_number(d) && held_by_number(t));
    CHECK(tmpfs_link(&mnt, NULL, "t4", t) == 0 && tmpfs_unlink(&mnt, NULL, "t4") == 0);
    tmpfs_put(&mnt, d);
    CHECK(held_by_number(t));
    tmpfs_put(&mnt, t);
    CHECK(!tm->unnamed);
}

/** Write the access ACL user::rw-,user:200:P,group::r--,mask::M,other::---
 * in setfacl's form into `v`; its length. */
static uint32_t acl_of(unsigned char *v, unsigned p, unsigned m)
{
    static const unsigned char tags[] = {0x01, 0x02, 0x04, 0x10, 0x20};
    unsigned i;

    k_memset(v, 0, 44);
    v[0] = 2;
    for (i = 0; i < 5; i++) {
        unsigned char *e = v + 4 + i * 8;

        e[0] = tags[i];
        e[2] = (unsigned char)(i == 0 ? 6 : i == 1 ? p : i == 2 ? 4 : i == 3 ? m : 0);
        k_memset(e + 4, i == 1 ? 0 : 0xFF, 4);
        if (i == 1) {
            e[4] = 200;
        }
    }
    return 44;
}

/**
 * POSIX ACLs, as Linux's tmpfs keeps them: an access ACL read back, listed
 * before the attributes, its mask in the mode's group bits, judged for the
 * named user and another, changed by chmod and taken away; refused to one who
 * does not own the file, on a link, and as a default one on a file; a
 * directory's default ACL given to what is made in it in place of the umask,
 * which masks the rest.
 */
static void acls(void)
{
    static const char list[] = "system.posix_acl_access\0user.a";
    unsigned char v[44], got[64];
    struct vfs_stat st;
    void *d, *n, *f = make(NULL, "acl", 0600);

    CHECK(tmpfs_check_acl(&mnt, f, 4, 0) == -EAGAIN);
    CHECK(xattr(f, VFS_XATTR_GET, POSIX_ACL_ACCESS_NAME, got, sizeof(got), 0) == -ENODATA);
    CHECK(xattr(f, VFS_XATTR_SET, "user.a", "x", 1, 0) == 0);
    CHECK(xattr(f, VFS_XATTR_SET, POSIX_ACL_ACCESS_NAME, v, acl_of(v, 6, 4), 0) == 0);
    CHECK(xattr(f, VFS_XATTR_GET, POSIX_ACL_ACCESS_NAME, got, 0, 0) == 44);
    CHECK(xattr(f, VFS_XATTR_GET, POSIX_ACL_ACCESS_NAME, got, sizeof(got), 0) == 44 &&
          k_memcmp(got, v, 44) == 0);
    CHECK(xattr(f, VFS_XATTR_LIST, NULL, got, sizeof(got), 0) == (int)sizeof(list) &&
          k_memcmp(got, list, sizeof(list)) == 0);
    CHECK(tmpfs_getattr(&mnt, f, &st) == 0 && st.mode == (T_IFREG | 0640u));
    process_cred.euid = process_cred.egid = 200;
    CHECK(tmpfs_check_acl(&mnt, f, 4, 0) == 0 && tmpfs_check_acl(&mnt, f, 2, 0) == -EACCES);
    CHECK(xattr(f, VFS_XATTR_SET, POSIX_ACL_ACCESS_NAME, v, 44, 0) == -EPERM);
    process_cred.euid = process_cred.egid = 300;
    CHECK(tmpfs_check_acl(&mnt, f, 4, 0) == -EACCES);
    process_cred.euid = process_cred.egid = 0;
    st.mode = 0660;
    CHECK(tmpfs_setattr(&mnt, f, VFS_SET_MODE, &st) == 0);
    process_cred.euid = process_cred.egid = 200;
    CHECK(tmpfs_check_acl(&mnt, f, 2, 0) == 0);
    process_cred.euid = process_cred.egid = 0;
    CHECK(xattr(f, VFS_XATTR_SET, POSIX_ACL_DEFAULT_NAME, v, 44, 0) == -EACCES);
    CHECK(xattr(f, VFS_XATTR_REMOVE, POSIX_ACL_ACCESS_NAME, NULL, 0, 0) == 0);
    CHECK(tmpfs_check_acl(&mnt, f, 4, 0) == -EAGAIN);
    tmpfs_put(&mnt, f);
    CHECK(tmpfs_unlink(&mnt, NULL, "acl") == 0);
    CHECK(tmpfs_symlink(&mnt, NULL, "acll", "x") == 0);
    CHECK(tmpfs_lookup(&mnt, NULL, "acll", &n) == 0);
    CHECK(xattr(n, VFS_XATTR_SET, POSIX_ACL_ACCESS_NAME, v, 44, 0) == -EOPNOTSUPP);
    tmpfs_put(&mnt, n);
    CHECK(tmpfs_unlink(&mnt, NULL, "acll") == 0);

    process_fs.umask = 077;
    CHECK(tmpfs_mkdir(&mnt, NULL, "acld", 0755) == 0);
    CHECK(tmpfs_lookup(&mnt, NULL, "acld", &d) == 0);
    CHECK(tmpfs_getattr(&mnt, d, &st) == 0 && st.mode == (T_IFDIR | 0700u));
    CHECK(xattr(d, VFS_XATTR_SET, POSIX_ACL_DEFAULT_NAME, v, acl_of(v, 6, 6), 0) == 0);
    n = make(d, "f", 0666);
    CHECK(tmpfs_getattr(&mnt, n, &st) == 0 && st.mode == (T_IFREG | 0660u));
    CHECK(xattr(n, VFS_XATTR_GET, POSIX_ACL_ACCESS_NAME, got, sizeof(got), 0) == 44 &&
          k_memcmp(got, v, 44) == 0);
    tmpfs_put(&mnt, n);
    CHECK(tmpfs_mkdir(&mnt, d, "s", 0777) == 0);
    CHECK(tmpfs_lookup(&mnt, d, "s", &n) == 0);
    CHECK(xattr(n, VFS_XATTR_GET, POSIX_ACL_DEFAULT_NAME, got, sizeof(got), 0) == 44);
    tmpfs_put(&mnt, n);
    CHECK(tmpfs_rmdir(&mnt, d, "s") == 0 && tmpfs_unlink(&mnt, d, "f") == 0);
    tmpfs_put(&mnt, d);
    CHECK(tmpfs_rmdir(&mnt, NULL, "acld") == 0);
    process_fs.umask = 0;
}

/* The ways a name is made, of a new node but for the link. */
enum { BY_CREATE, BY_MKNOD, BY_MKDIR, BY_SYMLINK, BY_LINK, MAKERS };

/** Make the name "made" in `d` in the way `how`, a link to `f`. */
static int make_by(int how, void *d, void *f)
{
    void *n = NULL;
    int rc;

    switch (how) {
    case BY_MKDIR:
        return tmpfs_mkdir(&mnt, d, "made", 0755);
    case BY_SYMLINK:
        return tmpfs_symlink(&mnt, d, "made", "target");
    case BY_LINK:
        return tmpfs_link(&mnt, d, "made", f);
    case BY_MKNOD:
        rc = tmpfs_mknod(&mnt, d, "made", T_IFIFO | 0644u, 0, &n);
        break;
    default:
        rc = tmpfs_create(&mnt, d, "made", 0644, &n);
        break;
    }
    if (rc == 0) {
        tmpfs_put(&mnt, n);
    }
    return rc;
}

/**
 * A name the heap cannot serve, each allocation of each way to make one failed
 * in turn, in a directory whose default ACL the new nodes take: ENOSPC when it
 * was the node, as Linux's shmem_get_inode answers, and ENOMEM when it was the
 * ACLs, a link's text, the entry or its name. Nothing is left behind. In a call
 * that the refusal marked, the node's too is ENOMEM, by which the call waits
 * and runs again, with ENOSPC kept in the mark for its end.
 */
static void names_refused(void)
{
    static const int most[MAKERS] = {5, 5, 5, 4, 2};
    unsigned char v[44];
    void *d, *f;
    int how, n, rc, blocks;

    CHECK(tmpfs_mkdir(&mnt, NULL, "nr", 0755) == 0);
    d = look(NULL, "nr");
    f = make(d, "f", 0644);
    CHECK(xattr(d, VFS_XATTR_SET, POSIX_ACL_DEFAULT_NAME, v, acl_of(v, 6, 6), 0) == 0);
    for (how = 0; how < MAKERS; how++) {
        blocks = heap_blocks;
        for (n = 1; n < 10; n++) {
            heap_fails_in = n;
            rc = make_by(how, d, f);
            if (heap_fails_in != 0) {
                break;
            }
            CHECK(rc == (n == 1 && how != BY_LINK ? -ENOSPC : -ENOMEM));
            CHECK(heap_blocks == blocks && look(d, "made") == NULL);
            process.call_refused = CALL_NO_FRAME;
            heap_fails_in = n;
            CHECK(make_by(how, d, f) == -ENOMEM);
            CHECK(process.call_refused >> CALL_ERRNO_SHIFT ==
                  (n == 1 && how != BY_LINK ? ENOSPC : 0u));
            CHECK((process.call_refused & CALL_KIND) == CALL_NO_FRAME);
            CHECK(heap_blocks == blocks && look(d, "made") == NULL);
            process.call_refused = 0;
        }
        heap_fails_in = 0;
        CHECK(rc == 0 && n - 1 == most[how]);
        CHECK((how == BY_MKDIR ? tmpfs_rmdir : tmpfs_unlink)(&mnt, d, "made") == 0);
        CHECK(heap_blocks == blocks);
    }
    CHECK(tmpfs_unlink(&mnt, d, "f") == 0);
    tmpfs_put(&mnt, f);
    tmpfs_put(&mnt, d);
    CHECK(tmpfs_rmdir(&mnt, NULL, "nr") == 0);
}

/** A name as a cached walk takes it: `tmpfs_lookup_rcu`, then
 * a hold on the node it found, unless that is going (-EAGAIN). */
static int found_held(struct vfs_mount *m, void *dir, const char *name, void **node)
{
    int rc = tmpfs_lookup_rcu(m, dir, name, node);

    return rc == 0 && !tmpfs_hold_unless_gone(m, *node) ? -EAGAIN : rc;
}

/**
 * What a cached walk calls: a name found, held, and one that is
 * absent; a node that is no directory, left to `tmpfs_lookup`; the attributes
 * `getattr` gives; a link's target, and neither one that does not fit nor a
 * file's; a last hold given back while the node has a name, but refused with
 * nothing changed once it has none, when a node with no hold either takes
 * none; and each of a directory's thousand names, found there alone.
 */
static void walk_operations(void)
{
    struct tmpfs_node *d, *f, *s;
    struct vfs_stat st, at;
    char name[8], buf[4];
    void *n = NULL;
    unsigned i;

    CHECK(tmpfs_mkdir(&mnt, NULL, "walk", 0751) == 0);
    d = look(NULL, "walk");
    f = make(d, "f", 0640);
    CHECK(d->refs == 1 && f->refs == 1);
    CHECK(found_held(&mnt, d, "f", &n) == 0 && n == f && f->refs == 2);
    CHECK(tmpfs_put_unless_last(&mnt, f) == 1 && f->refs == 1);
    CHECK(found_held(&mnt, d, "g", &n) == -ENOENT);
    CHECK(found_held(&mnt, f, "g", &n) == -EAGAIN);

    CHECK(tmpfs_getattr(&mnt, f, &st) == 0);
    tmpfs_walk_attrs(f, &at);
    CHECK(at.mode == st.mode && at.uid == st.uid && at.gid == st.gid);

    CHECK(tmpfs_symlink(&mnt, d, "s", "abc") == 0);
    s = look(d, "s");
    CHECK(tmpfs_readlink_cached(&mnt, s, buf, 4) == 3 && k_memcmp(buf, "abc", 4) == 0);
    CHECK(tmpfs_readlink_cached(&mnt, s, buf, 3) == -1);
    CHECK(tmpfs_readlink_cached(&mnt, f, buf, 4) == -1);
    tmpfs_put(&mnt, s);

    CHECK(tmpfs_put_unless_last(&mnt, f) == 1 && f->refs == 0);
    CHECK(found_held(&mnt, d, "f", &n) == 0 && f->refs == 1);
    CHECK(tmpfs_unlink(&mnt, d, "f") == 0);
    CHECK(found_held(&mnt, d, "f", &n) == -ENOENT);
    CHECK(tmpfs_put_unless_last(&mnt, f) == 0 && f->refs == 1);
    CHECK(tmpfs_hold_unless_gone(&mnt, f) == 1 && f->refs == 2);
    f->refs = 0;
    CHECK(tmpfs_hold_unless_gone(&mnt, f) == 0 && f->refs == 0);
    f->refs = 1;
    tmpfs_put(&mnt, f);

    for (i = 0; i < 1000; i++) {
        name[0] = 'n';
        name[1] = (char)('0' + i / 100);
        name[2] = (char)('0' + i / 10 % 10);
        name[3] = (char)('0' + i % 10);
        name[4] = '\0';
        tmpfs_put(&mnt, make(d, name, 0600));
        CHECK(found_held(&mnt, d, name, &n) == 0 && tmpfs_put_unless_last(&mnt, n) == 1);
        CHECK(found_held(&mnt, d->parent, name, &n) == -ENOENT);
    }
    CHECK(d->nentries == 1001 && found_held(&mnt, d, "s", &n) == 0);
    CHECK(tmpfs_put_unless_last(&mnt, n) == 1);
    while (i-- > 0) {
        name[1] = (char)('0' + i / 100);
        name[2] = (char)('0' + i / 10 % 10);
        name[3] = (char)('0' + i % 10);
        CHECK(tmpfs_unlink(&mnt, d, name) == 0);
    }
    CHECK(tmpfs_unlink(&mnt, d, "s") == 0);
    tmpfs_put(&mnt, d);
    CHECK(tmpfs_rmdir(&mnt, NULL, "walk") == 0);
}

static struct tmpfs_node *judged; /* the node of `walk_permission` */
static unsigned changes, let;     /* the lists `change_list` set, the callers `judge` let in */
static unsigned waited;           /* the callers `judge` found waiting for a change to end */

/** As the owner, give `judged` the list whose mask lets the group write while
 * the group's own entry does not, and the three entries of mode 0640, in
 * turn. */
static void change_list(void)
{
    unsigned char v[44];
    uint32_t caller = process_cred.euid, size = acl_of(v, 6, 6);

    if (changes++ % 2) {
        k_memcpy(v + 12, v + 20, 8);
        k_memcpy(v + 20, v + 36, 8);
        size = 28;
    }
    process_cred.euid = 0;
    CHECK(xattr(judged, VFS_XATTR_SET, POSIX_ACL_ACCESS_NAME, v, size, 0) == 0);
    process_cred.euid = caller;
}

/** Count in `let` whether a member of group 0 may write `judged`, or in
 * `waited` that the judgement waits for the change it was let into. */
static void judge(void)
{
    jmp_buf back;

    process_cred.euid = 300;
    held_up = &back;
    if (setjmp(back) == 0) {
        let += tmpfs_permission(&mnt, judged, 2, 0) == 0;
    } else {
        waited++;
    }
    held_up = NULL;
    process_cred.euid = 0;
}

/** A change of `judged` in the middle, where the list is gone and the mode's
 * group bits are still its mask: a judgement waits for the end. */
static void half_a_change(void)
{
    uint32_t mode = judged->mode, flags = attrs_begin(judged);

    CHECK(judged->acl.access.count == 0);
    judged->mode = mode | 0020u;
    waited = 0;
    judge();
    CHECK(waited == 1);
    judged->mode = mode;
    attrs_end(judged, flags);
    judge();
    CHECK(waited == 1);
}

/**
 * A caller judged while another processor changes what
 * the judgement reads: a member of the file's group, whom no state of the
 * file lets write, is refused with the access ACL set or replaced by the mode
 * alone at each place the judgement lets the change in, and at each place
 * such a change, or one of the mode and the group together, lets the
 * judgement in; and waits when it comes into the middle of a change, both at
 * its first store and at its last, of the change itself and of the one that
 * then sets the change time.
 */
static void walk_permission(void)
{
    struct vfs_stat st;
    unsigned i;

    judged = make(NULL, "judged", 0640);
    process_cred.euid = 300;
    CHECK(tmpfs_permission(&mnt, judged, 4, 0) == 0);
    for (i = 0; i < 8; i++) {
        change_list(); /* so that each judgement begins at the other state */
        between = change_list;
        CHECK(tmpfs_permission(&mnt, judged, 2, 0) == -EACCES);
        between = 0;
    }
    CHECK(changes > 8);
    process_cred.euid = 0;
    between = judge;
    for (i = 0; i < 4; i++) {
        waited = 0;
        change_list();
        CHECK(waited == 4);
    }
    between = 0;
    half_a_change();
    CHECK(tmpfs_getattr(&mnt, judged, &st) == 0 && st.mode == (T_IFREG | 0640u));
    st.mode = 0600;
    CHECK(tmpfs_setattr(&mnt, judged, VFS_SET_MODE, &st) == 0);
    st.mode = 0660;
    st.gid = 7;
    waited = 0;
    between = judge;
    CHECK(tmpfs_setattr(&mnt, judged, VFS_SET_MODE | VFS_SET_GID, &st) == 0);
    between = 0;
    CHECK(waited == 4);
    CHECK(let == 0);
    tmpfs_put(&mnt, judged);
    CHECK(tmpfs_unlink(&mnt, NULL, "judged") == 0);
}

/**
 * A run of frames joins the memory's pages (`shmem_adopt_run`) across the
 * end of a leaf: each page named keeps the caller's two references, the
 * table's and a mapping's; a page the memory has already is given in place
 * of the caller's frame, which goes back; a page past the last one a file in
 * memory may have is 0, its frame given back; and a page not named is left
 * alone. A loan of the run (`shmem_lend_run`) finds the same pages, each with
 * one reference more, and none in a leaf the table does not have or, when the
 * size is asked for, past the size.
 */
static void adopted_run(void)
{
    struct shmem sh;
    uintptr_t phys[4], had, frame[4], seen[6];
    uint32_t i, first = SHMEM_LEAF - 2u;

    k_memset(&sh, 0, sizeof(sh));
    shmem_init(&sh);
    had = alloc_user_frame();
    CHECK(shmem_adopt(&sh, first + 1u, had) == had && refs[frame_index(had)] == 2);
    free_frame(had);
    for (i = 0; i < 4; i++) {
        phys[i] = frame[i] = alloc_user_frame();
    }
    frame_ref_some(phys, 0xBu, 1);
    CHECK(shmem_adopt_run(&sh, first, 0xBu, phys) == 0xBu && sh.held == 3);
    CHECK(phys[0] == frame[0] && phys[1] == had && phys[3] == frame[3]);
    CHECK(refs[frame_index(frame[0])] == 2 && refs[frame_index(frame[3])] == 2);
    CHECK(refs[frame_index(had)] == 2 && refs[frame_index(frame[1])] == 0);
    CHECK(refs[frame_index(frame[2])] == 1 && shmem_resident(&sh, first + 2u) == 0);
    CHECK(shmem_resident(&sh, first + 3u) == frame[3]);
    CHECK(shmem_lend_run(&sh, first - 1u, 6, 0, seen) == 0x16u && seen[0] == 0);
    CHECK(seen[1] == frame[0] && seen[2] == had && seen[3] == 0 && seen[4] == frame[3]);
    CHECK(refs[frame_index(frame[0])] == 3 && refs[frame_index(had)] == 3);
    free_frame(frame[0]);
    free_frame(had);
    free_frame(frame[3]);
    shmem_size_set(&sh, (uint64_t)(first + 1u) * PAGE_SIZE);
    CHECK(shmem_lend_run(&sh, first - 1u, 6, 1, seen) == 0x2u && seen[2] == 0);
    free_frame(frame[0]);
    CHECK(shmem_lend_run(&sh, 2u * SHMEM_LEAF - 1u, 2, 0, seen) == 0 && seen[1] == 0);
    phys[0] = alloc_user_frame();
    phys[1] = frame[2];
    frame_ref_some(phys, 2u, 1);
    CHECK(shmem_adopt_run(&sh, SHMEM_MAX_PAGES - 1u, 2u, phys) == 0 && phys[1] == 0);
    CHECK(refs[frame_index(frame[2])] == 0);
    free_frame(phys[0]);
    free_frame(frame[0]);
    free_frame(had);
    free_frame(frame[3]);
    shmem_free(&sh);
    CHECK(frames_in_use() == 0);
}

/**
 * The walk of the pages a table holds (`shmem_next`) finds each with a frame,
 * passes the leaves missing between two with one look, stops at the page it
 * goes on from when it has no look left, and answers 0 with looks left at the
 * table's end.
 */
static void next_frame(void)
{
    struct shmem sh;
    uintptr_t near = alloc_user_frame(), far = alloc_user_frame();
    uint32_t at = 0, looks = 4, last = 3u * SHMEM_LEAF + 1u;

    k_memset(&sh, 0, sizeof(sh));
    shmem_init(&sh);
    CHECK(shmem_next(&sh, &at, &looks) == 0 && at == 0 && looks == 4);
    CHECK(shmem_adopt(&sh, 2, near) == near && shmem_adopt(&sh, last, far) == far);
    CHECK(shmem_next(&sh, &at, &looks) == near && at == 2 && looks == 1);
    at++;
    CHECK(shmem_next(&sh, &at, &looks) == 0 && at == 4 && looks == 0);
    looks = 2u * SHMEM_LEAF;
    CHECK(shmem_next(&sh, &at, &looks) == far && at == last);
    CHECK(looks == 2u * SHMEM_LEAF - (SHMEM_LEAF - 4u) - 1u - 2u);
    at++;
    CHECK(shmem_next(&sh, &at, &looks) == 0 && at == sh.npages && looks != 0);
    free_frame(near);
    free_frame(far);
    shmem_free(&sh);
    CHECK(frames_in_use() == 0);
}

/** Whether page `i` of `sh` can be had, whose mapping's reference goes back. */
static int page_made(struct shmem *sh, uint32_t i)
{
    uintptr_t phys = shmem_map_page(sh, i);

    if (phys) {
        free_frame(phys);
    }
    return phys != 0;
}

/* The spinlocks held (spinlock_host.c). */
extern int host_spin_held;

/* What `take_may` answers, and how often it was asked. */
static int may_says = 1, may_asked;

/** The condition of a take, asked with the table's lock held. */
static int take_may(void *arg, uint32_t pgoff, uintptr_t phys)
{
    (void)pgoff;
    (void)phys;
    may_asked++;
    CHECK(host_spin_held == 1 && (!arg || ((struct shmem *)arg)->lock.locked));
    return may_says;
}

/** A page leaves its table only when it is the frame named and the condition
 * says so, which is asked of such a page alone; and a look at a run of pages
 * finds those with a frame on either side of a leaf's end. */
static void table_take(void)
{
    const uint32_t first = SHMEM_LEAF - 2u;
    struct shmem sh;
    uintptr_t phys;

    k_memset(&sh, 0, sizeof(sh));
    shmem_init(&sh);
    CHECK(shmem_resident_run(&sh, first, 32) == 0);
    CHECK(page_made(&sh, first) && page_made(&sh, SHMEM_LEAF) && page_made(&sh, first + 31u));
    CHECK(shmem_resident_run(&sh, first, 32) == (1u | 1u << 2 | 1u << 31));
    CHECK(shmem_resident_run(&sh, first + 1u, 1) == 0 && shmem_resident_run(&sh, first, 1) == 1u);
    phys = shmem_resident(&sh, first);
    may_asked = may_says = 0;
    CHECK(!shmem_take(&sh, first, phys, take_may, &sh) && may_asked == 1);
    CHECK(shmem_resident(&sh, first) == phys && host_spin_held == 0);
    may_says = 1;
    CHECK(!shmem_take(&sh, first, phys + PAGE_SIZE, take_may, &sh) && may_asked == 1);
    CHECK(!shmem_take(&sh, first + 1u, phys, take_may, &sh) && may_asked == 1);
    CHECK(shmem_take(&sh, first, phys, take_may, &sh) && may_asked == 2);
    CHECK(shmem_resident(&sh, first) == 0 && host_spin_held == 0);
    free_frame(phys);
    shmem_free(&sh);
}

/**
 * The nodes of a table. Pages far apart, one at the first page past the reach
 * of each number of levels and one at the last a file may have, are each found
 * again, by a look, a count, a walk with one look for each page and each gap,
 * and a seek for data and for the hole behind it, and no request of the heap is
 * for more than a node. The nodes go with the pages, whichever way each goes:
 * punched, taken, cut by a truncation or freed with the table, and a table with
 * no page has none.
 */
static void table_nodes(void)
{
    static const uint32_t far[] = {
        3, SHMEM_LEAF, 1u << 12, 1u << 18, (1u << 24) + 5u, 1u << 30, SHMEM_MAX_PAGES - 1u};
    const uint32_t n = sizeof(far) / sizeof(far[0]);
    int blocks = heap_blocks, had;
    struct shmem sh;
    uintptr_t phys;
    uint32_t i, at = 3, looks = 2u * n;

    k_memset(&sh, 0, sizeof(sh));
    shmem_init(&sh);
    heap_most = 0;
    for (i = n; i-- > 0;) {
        CHECK(page_made(&sh, far[i]) && shmem_resident(&sh, far[i]) != 0);
    }
    CHECK(heap_most == SHMEM_LEAF * sizeof(uintptr_t));
    CHECK(shmem_count(&sh, 0, 0xFFFFFFFFu) == n && sh.held == n);
    CHECK(shmem_count(&sh, 4, far[n - 1u] - 1u) == n - 2u);
    CHECK(shmem_next_leaf(&sh, SHMEM_LEAF * 2u) == 1u << 12);
    CHECK(shmem_next_leaf(&sh, far[n - 1u]) == far[n - 1u]);
    for (i = 0; i < n; i++) {
        phys = shmem_next(&sh, &at, &looks);
        CHECK(phys != 0 && at == far[i] && phys == shmem_resident(&sh, far[i]));
        looks += SHMEM_LEAF; /* for the entries of a leaf the walk goes over */
        at = i + 1u < n ? far[i + 1u] & ~(SHMEM_LEAF - 1u) : at;
    }
    CHECK(shmem_truncate(&sh, SHMEM_MAX_SIZE) == 0);
    for (i = 0; i < n; i++) {
        uint64_t from = i ? (uint64_t)(far[i - 1u] + 1u) * PAGE_SIZE : 0, got = 0;

        CHECK(shmem_seek(&sh, 0, from, &got) == 0 && got == (uint64_t)far[i] * PAGE_SIZE);
        CHECK(shmem_seek(&sh, 1, got, &got) == 0 && got == (uint64_t)(far[i] + 1u) * PAGE_SIZE);
    }
    had = heap_blocks;
    CHECK(shmem_punch(&sh, (uint64_t)far[4] * PAGE_SIZE, PAGE_SIZE) == 0);
    CHECK(shmem_resident(&sh, far[4]) == 0 && heap_blocks < had);
    had = heap_blocks;
    phys = shmem_resident(&sh, far[3]);
    CHECK(shmem_take(&sh, far[3], phys, take_may, NULL) == 1 && heap_blocks < had);
    free_frame(phys);
    had = heap_blocks;
    CHECK(shmem_truncate(&sh, (uint64_t)far[2] * PAGE_SIZE) == 0 && heap_blocks < had);
    CHECK(shmem_count(&sh, 0, 0xFFFFFFFFu) == 2 && shmem_resident(&sh, far[1]) != 0);
    CHECK(shmem_punch(&sh, 0, (uint64_t)far[2] * PAGE_SIZE) == 0);
    CHECK(heap_blocks == blocks && sh.root == NULL && sh.npages == 0 && sh.held == 0);
    CHECK(page_made(&sh, far[n - 1u]) && page_made(&sh, 0) && heap_blocks > blocks);
    shmem_free(&sh);
    CHECK(heap_blocks == blocks && frames_in_use() == 0);
}

/**
 * A heap that refuses a node of the table. Each of the six a page at the end of
 * the largest file needs is refused in turn, in a table with none and in one
 * that has its first page, whose refused levels stay on top of it: the page is
 * not had, no other node is left behind, and the page the table has stays. A
 * page the quota refuses leaves no node either. A refused node is asked for
 * again as long as the cache gives buffers back for it (`mem_heap_room`), and
 * had then.
 */
static void nodes_refused(void)
{
    const uint32_t last = SHMEM_MAX_PAGES - 1u;
    int blocks = heap_blocks, had, first, n;
    struct shmem_quota full = {1, 1, NULL};
    struct shmem sh;

    for (first = 0; first < 2; first++) {
        k_memset(&sh, 0, sizeof(sh));
        shmem_init(&sh);
        CHECK(!first || page_made(&sh, 0));
        had = heap_blocks;
        for (n = 1; n <= 6 - first; n++) {
            heap_fails_in = n;
            CHECK(!page_made(&sh, last) && heap_fails_in == 0);
            CHECK(heap_blocks >= had && heap_blocks <= had + 5 * first);
            CHECK(sh.held == (uint32_t)first && (shmem_resident(&sh, 0) != 0) == first);
            CHECK(shmem_punch(&sh, PAGE_SIZE, SHMEM_MAX_SIZE - PAGE_SIZE) == 0);
        }
        shmem_free(&sh);
        CHECK(heap_blocks == blocks && frames_in_use() == 0);
    }
    k_memset(&sh, 0, sizeof(sh));
    shmem_init(&sh);
    sh.quota = &full;
    CHECK(!page_made(&sh, last) && !page_made(&sh, 0) && heap_blocks == blocks && !sh.root);
    sh.quota = NULL;
    rooms = 1;
    room_asks = 0;
    heap_fails_in = 2;
    CHECK(page_made(&sh, last) && rooms == 0 && room_asks == 1);
    shmem_free(&sh);
    CHECK(heap_blocks == blocks && frames_in_use() == 0);
}

/** Leave `n` frames of the pool free: the frames taken for it are put in
 * `taken`, and their number is returned. */
static int take_all_but(int n, uintptr_t *taken)
{
    int count = 0;

    while ((int)frame_free_count() > n) {
        taken[count++] = alloc_user_frame();
    }
    return count;
}

/** The answers of a write of a page, of `shmem_allocate` for it and of a fault
 * on it are `err` for page 8 of `sh`, which has none, with a system call marked
 * for a wait when `waits`. */
static void refused_with(struct shmem *sh, int err, uint32_t waits)
{
    const uint64_t at = 8 * PAGE_SIZE;
    int blocks = heap_blocks, frames = frames_in_use(), way, rc;
    uintptr_t phys = 0;

    for (way = 0; way < 3; way++) {
        process.call_refused = 0;
        rc = way == 0   ? shmem_write(sh, "abcdefg", 8, at)
             : way == 1 ? shmem_allocate(sh, at, PAGE_SIZE)
                        : shmem_get_page(sh, 8, 0, &phys);
        CHECK(rc == err && phys == 0 && process.call_refused == waits);
        CHECK(heap_blocks == blocks && frames_in_use() == frames);
    }
    process.call_refused = 0;
}

/**
 * What a page that cannot be had answers. With no frame it is ENOMEM, and the
 * call is marked, whoever refused the frame, so that the dispatcher waits for
 * reclaim and runs it again; with no room in the heap it is ENOMEM too; with
 * the quota full ENOSPC; and past the largest file EFBIG. An allocation that
 * ran out keeps the pages it got, and the next goes on behind them and reads
 * none that is in swap back: page 1's slot could not be read here.
 */
static void memory_refused(void)
{
    struct shmem_quota full = {1, 1, NULL};
    uintptr_t taken[POOL], phys;
    struct shmem sh;
    int n;

    k_memset(&sh, 0, sizeof(sh));
    shmem_init(&sh);
    n = take_all_but(0, taken);
    refused_with(&sh, -ENOMEM, 1);
    sh.quota = &full;
    refused_with(&sh, -ENOSPC, 0);
    sh.quota = NULL;
    while (n) {
        free_frame(taken[--n]);
    }
    heap_fails_in = 1;
    CHECK(shmem_write(&sh, "abcdefg", 8, 0) == -ENOMEM && heap_fails_in == 0);
    heap_fails_in = 1;
    CHECK(shmem_allocate(&sh, 0, PAGE_SIZE) == -ENOMEM && heap_fails_in == 0);
    CHECK(shmem_get_page(&sh, SHMEM_MAX_PAGES, 0, &phys) == -EFBIG);

    n = take_all_but(3, taken);
    CHECK(shmem_allocate(&sh, 0, 5 * PAGE_SIZE) == -ENOMEM && process.call_refused == 1);
    CHECK(shmem_count(&sh, 0, 8) == 3 && shmem_resident(&sh, 2) != 0);
    phys = swapped_out(&sh, 1);
    CHECK(phys != 0 && shmem_allocate(&sh, 0, 5 * PAGE_SIZE) == -ENOMEM);
    CHECK(shmem_resident(&sh, 3) != 0 && IS_SWAP(*slot(&sh, 1)));
    free_frame(taken[--n]);
    CHECK(shmem_allocate(&sh, 0, 5 * PAGE_SIZE) == 0);
    CHECK(shmem_resident(&sh, 4) != 0 && IS_SWAP(*slot(&sh, 1)) && sh.swapped == 1);
    while (n) {
        free_frame(taken[--n]);
    }
    process.call_refused = 0;
    shmem_free(&sh);
    CHECK(frames_in_use() == 0);
}

/** A page that a group's limit refuses a write is asked for again as long as
 * the group makes room, and had then, so that the write does not end short of
 * it; with no room it does, or fails when it got none. */
static void pages_refused(void)
{
    static char two[2 * PAGE_SIZE];
    struct shmem sh;

    k_memset(&sh, 0, sizeof(sh));
    shmem_init(&sh);
    frames_refused = limit_rooms = 2;
    CHECK(shmem_write(&sh, two, sizeof(two), 0) == (int32_t)sizeof(two));
    CHECK(frames_refused == 0 && limit_rooms == 0 && frames_in_use() == 2);
    frames_refused = 2;
    limit_rooms = 1;
    CHECK(shmem_write(&sh, two, 1, 2 * PAGE_SIZE) == -ENOMEM && limit_rooms == 0);
    CHECK(frames_in_use() == 2);
    process.call_refused = 0;
    shmem_free(&sh);
    CHECK(frames_in_use() == 0);
}

/** The frames that the tables of disk files hold, as reclaim asks for them. */
static size_t disk_frames(void)
{
    struct shmem_counts c;

    shmem_counts(&c);
    return c.disk;
}

/**
 * The count of the frames that disk files' tables hold follows each way a page
 * joins or leaves one, a run, a page alone, reclaim, a punch, a truncation and
 * the table's end, and another table's pages are not in it.
 */
static void disk_count(void)
{
    struct shmem file, other;
    uintptr_t phys[4], more = alloc_user_frame(), apart = alloc_user_frame();
    uint32_t i;

    k_memset(&file, 0, sizeof(file));
    k_memset(&other, 0, sizeof(other));
    shmem_init(&file);
    shmem_init(&other);
    file.disk = 1;
    for (i = 0; i < 4; i++) {
        phys[i] = alloc_user_frame();
    }
    frame_ref_some(phys, 0xFu, 1);
    CHECK(shmem_adopt_run(&file, 0, 0xFu, phys) == 0xFu && disk_frames() == 4);
    CHECK(shmem_adopt(&file, 0, more) == phys[0] && disk_frames() == 4);
    free_frame(phys[0]); /* the reference that the page there was given with */
    more = alloc_user_frame();
    CHECK(shmem_adopt(&file, 9, more) == more && disk_frames() == 5);
    CHECK(shmem_adopt(&other, 0, apart) == apart && disk_frames() == 5);
    CHECK(shmem_take(&file, 1, phys[1], take_may, NULL) && disk_frames() == 4);
    CHECK(!shmem_take(&file, 1, phys[1], take_may, NULL) && disk_frames() == 4);
    shmem_size_set(&file, 10 * PAGE_SIZE);
    CHECK(shmem_punch(&file, 2 * PAGE_SIZE, PAGE_SIZE) == 0 && disk_frames() == 3);
    CHECK(shmem_truncate(&file, PAGE_SIZE) == 0 && disk_frames() == 1);
    shmem_free(&file);
    CHECK(disk_frames() == 0);
    shmem_free(&other);
    for (i = 0; i < 4; i++) {
        free_frame(phys[i]);
    }
    free_frame(phys[1]); /* the table's, which `shmem_take` gave the caller */
    free_frame(more);
    free_frame(apart);
    CHECK(frames_in_use() == 0);
}

/**
 * Mount with mode= and size= and check the root's mode and links, mount
 * again with no options, whose root is 01777, and run the rows on that
 * mount, but for the last, whose names need a mount of more inodes. Returns
 * the count of failed checks, at most 100.
 */
int main(void)
{
    struct vfs_stat st;

    adopted_run();
    next_frame();
    table_take();
    table_nodes();
    nodes_refused();
    memory_refused();
    pages_refused();
    disk_count();
    CHECK(tmpfs_mount(&mnt, NULL, 0, "size=1m,mode=0755") == 0);
    CHECK(tmpfs_getattr(&mnt, mnt.root, &st) == 0 && st.mode == (T_IFDIR | 0755u) && st.nlink == 2);
    tmpfs_unmount(&mnt);
    CHECK(tmpfs_mount(&mnt, NULL, 0, "") == 0);
    CHECK(tmpfs_getattr(&mnt, mnt.root, &st) == 0 && st.mode == (T_IFDIR | 01777u));
    bytes();
    sparse();
    directories();
    links_and_renames();
    kinds();
    listing();
    listing_removal();
    mapping();
    truncation();
    seals();
    removed_parent();
    removed_directory();
    last_put_ends_watches();
    rename_refused();
    sizes();
    flags();
    attributes();
    acls();
    names_refused();
    walk_permission();
    inodes();
    limit_options();
    allocation();
    set_aside();
    set_aside_again();
    unreadable_tail();
    give_way_per_walk();
    rename_exchange();
    rename_whiteout();
    unnamed_links();
    tmpfs_unmount(&mnt);
    CHECK(tmpfs_mount(&mnt, NULL, 0, "nr_inodes=2000") == 0);
    walk_operations();
    tmpfs_unmount(&mnt);
    CHECK(frames_in_use() == 0);
    return fails > 100 ? 100 : fails;
}
