"""windows.py: put the windows of ../mounts.md's races into a tree's kernel.

Run it at the top of a clean checkout of later/mounts, build the x86-64 kernel,
and take the edits out again with `git checkout rach2`. No branch takes them. A
word on the kernel's line opens a window, and a second one leaves the protection
there out:

    race.walk  race.nowalk   between a walk's finding a tmpfs and its entry, at
               race.nograb   the two places where a walk enters a mount:
                             `covering_enter` and `walk_grab`; race.nograb
                             leaves the check out at the second alone
    race.two   race.notwo    between a mount's look for another at its place and
                             its record, and again before it is made active;
                             without the tree lock and the directory's
    race.end   race.noend    between the reading of another process's namespace
                             and the reference to it
    race.decide              between the moment an unmount lets nobody enter and
                             its look whether the last operation has ended; for
                             undecided.c, before e05b1320c or after

The first window waits for the unmount itself, 2 ms at most: until it has begun
at `walk_grab`, and until the tmpfs has ended at `covering_enter`. The others
are 300 us long. The log has the first times that a window mattered, and for the
walks their counts after each 500 unmounts.
"""
def sub(p, pairs):
    s = open(p).read()
    for old, new in pairs:
        assert s.count(old) == 1, (p, s.count(old), old[:90])
        s = s.replace(old, new)
    open(p, 'w').write(s)

sub('rach2/sys/fs/walkseq.h', [('void walk_gate(int event);', 'void walk_gate(int event);\nint race(const char *w);\nvoid race_window(const char *w);\nvoid race_hit(const char *what, int n);')])
sub('rach2/sys/fs/walkseq.c', [('int walk_gate_armed(void)\n', '''int race_dummy;
#include "../cmdline.h"
#include "../udelay.h"
int race(const char *w)
{
    static const char *seen[16];
    static int has[16];
    int i;

    for (i = 0; i < 16 && seen[i]; i++) {
        if (seen[i] == w) {
            return has[i];
        }
    }
    if (i < 16) {
        has[i] = kcmdline_has(w);
        seen[i] = w;
    }
    return kcmdline_has(w);
}
void race_window(const char *w)
{
    if (race(w)) {
        k_udelay(300);
    }
}
void race_hit(const char *what, int n)
{
    static int hits;

    if (hits++ < 6) {
        klog(KLOG_WARN, "race", "%s (%d)", what, n);
    }
}
int walk_gate_armed(void)
''')])
V = 'rach2/sys/fs/vfs.c'
# From 5c358cd65 on, an unmount decides in `unmount_shut` and a walk looks twice.
later = 'vfs_copies_shut' in open(V).read()
sub(V, [
('#include "walkseq.h"\n', '#include "walkseq.h"\n#include "../udelay.h"\n'),
('''    on = spread ? vfs_copies_shut(m) : NULL;
''', '''    on = spread ? vfs_copies_shut(m) : NULL;
    race_window("race.decide");
''') if later else
('''        arch_atomic_xchg(draining, 0);
        if (drained(m)) {
''', '''        arch_atomic_xchg(draining, 0);
        race_window("race.decide");
        if (drained(m)) {
'''),
('''    *m = mount_covering(mnt, node);
    rc = *m ? vfs_enter(*m) : 0;
''', '''    *m = mount_covering(mnt, node);
    rc = *m ? race_enter(*m, 0) : 0;
'''),
('/** The mount covering `node` of `mnt` (`mount_covering`), entered, into `*m`,', '''/* The walks that came to an entry in `covering_enter` and in `walk_grab`, those
 * for which the unmount had begun by then, those of them that were refused, and
 * those that went on. */
static struct { unsigned came, late, refused, on; } race_at[2];

/** Whether the calling walk's entry goes without its check at `grab`. */
static int race_bare(int grab)
{
    return race("race.nowalk") || (grab && race("race.nograb"));
}

/** `vfs_enter` with the window before it, for the reader processes alone. */
static int race_enter(struct vfs_mount *m, int grab)
{
    int i, late, rc = 0;

    if (!race("race.walk") || m->type != &vfs_tmpfs_type || !m->parent || current_proc->pid == 1) {
        return vfs_enter(m);
    }
    for (i = 0; i < 2000 && (grab ? m->state == VFS_ACTIVE : m->root != NULL); i++) {
        k_udelay(1);
        k_barrier();
    }
    late = m->state != VFS_ACTIVE;
    if (race_bare(grab)) {
        mount_visit(m);
    } else {
        rc = vfs_enter(m);
    }
    race_at[grab].came++;
    race_at[grab].late += late != 0;
    race_at[grab].refused += rc != 0;
    race_at[grab].on += late && rc == 0;
    if (late && race_bare(grab)) {
        race_hit(grab ? "walk_grab goes on into a mount that ends, state"
                      : "covering_enter goes on into a mount that ends, state", m->state);
        current_proc->race_late = grab;
    }
    return rc;
}

/** The mount covering `node` of `mnt` (`mount_covering`), entered, into `*m`,'''),
('    if (vfs_enter(at->mnt) != 0) {\n        return 0;',
 '    if (race_enter(at->mnt, 1) != 0) {\n        return 0;'),
('''    rcu_read_unlock();
    w->mode = WALK_KEEPS;
    if (all && (!check''', '''    rcu_read_unlock();
    if (current_proc->race_late) {
        current_proc->race_late = 0;
        synchronize_rcu(); /* what the unmount freed is gone now */
    }
    w->mode = WALK_KEEPS;
    if (all && (!check'''),
('''static void mount_remove(struct vfs_mount *m)
{
    struct vfs_mount *parent;
    void *covered;
''', '''static void mount_remove(struct vfs_mount *m)
{
    static unsigned ended;
    struct vfs_mount *parent;
    void *covered;
    int i;

    ended += race("race.walk") != 0;
    for (i = 0; ended != 0 && ended % 500 == 0 && i < 2; i++) {
        klog(KLOG_WARN, "race", "%u unmounts, %s: %u walks, %u late, %u refused, %u late and went on",
             ended, i ? "walk_grab" : "covering_enter", race_at[i].came, race_at[i].late,
             race_at[i].refused, race_at[i].on);
    }
'''),
('''        rc = covered_already(tref, nameless, ask->canon, st, &ask->making);
    }
    if (rc == 0) {
''', '''        rc = covered_already(tref, nameless, ask->canon, st, &ask->making);
    }
    if (rc == 0) {
        if (race("race.notwo")) {
            vfs_tree_unlock();
        }
        race_window("race.two");
        if (race("race.notwo")) {
            vfs_tree_lock();
            if (covered_already(tref, nameless, ask->canon, st, &ask->making)) {
                race_hit("another mount took the place meanwhile, being made", ask->making != 0);
                ask->making = 0;
            }
        }
'''),
('''    rc = vfs_cover_lock(&tref);
    if (rc == 0 || nameless) {
        rc = mount_begin(ask, &tref, nameless, &st, &m);
    }
    vfs_node_unlock(&tref);
''', '''    rc = vfs_cover_lock(&tref);
    if (race("race.notwo")) {
        vfs_node_unlock(&tref);
    }
    if (rc == 0 || nameless) {
        rc = mount_begin(ask, &tref, nameless, &st, &m);
    }
    if (!race("race.notwo")) {
        vfs_node_unlock(&tref);
    }
'''),
])
sub('rach2/sys/proc/process.h', [('    uint32_t pid;           /* Thread ID', '    int race_late; /* it entered a mount whose unmount had begun */\n    uint32_t pid;           /* Thread ID')])
sub('rach2/sys/proc/ns.c', [
('''    struct ns_common *c = NULL;
    uint32_t flags = task_lock(p);

    rcu_read_lock();
    switch (p->ns_left''', '''    struct ns_common *c = NULL;
    int bare = race("race.noend");
    uint32_t flags = bare ? 0 : task_lock(p);

    rcu_read_lock();
    switch (p->ns_left'''),
('''    if (c) {
        ns_get(c);
    }
    rcu_read_unlock();
    task_unlock(p, flags);''', '''    if (c) {
        if (kind == NS_MNT) {
            race_window("race.end");
            if (p->ns_left) {
                race_hit("the process has left the namespace that is taken, references", (int)*(volatile uint32_t *)&c->refs);
            }
        }
        ns_get(c);
    }
    rcu_read_unlock();
    if (!bare) {
        task_unlock(p, flags);
    }'''),
])
sub('rach2/sys/fs/vfs_prop.c', [
('/** Make the trees from `top` on, linked through `trees`, active. A mount', '''static struct vfs_mount *race_place(const struct vfs_mount *t)
{
    struct vfs_mount *c = same_place(t);
    int bare = race("race.notwo");

    if (bare) {
        vfs_seq_end();
        vfs_tree_unlock();
    }
    race_window("race.two");
    if (bare) {
        vfs_tree_lock();
        vfs_seq_begin();
        if (c != same_place(t)) {
            race_hit("another mount was made at the place meanwhile", 0);
        }
    }
    return c;
}

/** Make the trees from `top` on, linked through `trees`, active. A mount'''),
('        over = same_place(t);', '        over = race_place(t);'),
])
