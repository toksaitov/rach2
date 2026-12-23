"""names-holds.py: what names-unmount.c needs in the name cache of a kernel.

For a throwaway kernel, run at the top of a tree; git checkout undoes it. The
cache keeps 64 names, and the first put of an entry of /v waits half a second.
Then the console says whether the entry's mount is still there; if it is not,
the put is left out, since it would write into freed memory.
"""
import sys


def edit(path, pairs):
    text = open(path).read()
    for old, new in pairs:
        if text.count(old) != 1:
            sys.exit('%s: %d matches of:\n%s' % (path, text.count(old), old))
        text = text.replace(old, new)
    open(path, 'w').write(text)


edit('rach2/sys/fs/dcache.c', [
('static uint32_t limit = DCACHE_LEAST;            /* the most entries kept */', 'static uint32_t limit = 64;'),
('    limit = most;\n', ''),
('''/** `release` each entry of the list `out`, out of the cache. May sleep. */
static void release_list(struct dentry *out)
{
    struct dentry *e, *next;

    for (e = out; e; e = next) {
        next = e->out;
        release(e);
''', '''extern uint32_t timer_now_us(void);
extern void klog(int level, const char *subsystem, const char *format, ...);

static int race_hold(struct dentry *e)
{
    static int held;
    struct vfs_mount *mnt = e->mnt;
    uint32_t from;
    int there;

    if (held || !mnt->covered_path || mnt->covered_path[0] != '/' || mnt->covered_path[1] != 'v' || mnt->covered_path[2] != 0) {
        return 0;
    }
    held = 1;
    from = timer_now_us();
    while (timer_now_us() - from < 500000u) {
        __asm__ __volatile__("pause" : : : "memory");
    }
    there = vfs_mount_index(mnt) >= 0;
    klog(3, "race", "the put of an entry of /v, name \\"%s\\": its mount is %s", e->name,
         there ? "there" : "freed");
    return !there;
}

static void release_list(struct dentry *out)
{
    struct dentry *e, *next;

    for (e = out; e; e = next) {
        next = e->out;
        if (race_hold(e)) {
            continue;
        }
        release(e);
'''),
])
