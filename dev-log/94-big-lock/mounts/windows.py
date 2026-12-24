"""windows.py: put the windows of ../mounts.md's races into a tree's kernel.

Run it at the top of a clean checkout of later/mounts, build the x86-64 kernel,
and take the edits out again with `git checkout rach2`. No branch takes them. A
word on the kernel's line opens a window of 300 us, and a second one leaves the
protection there out:

    race.walk  race.nowalk   between a walk's finding a mount and its entry
    race.two   race.notwo    between a mount's look for another at its place and
                             its record, and again before it is made active;
                             without the tree lock and the directory's
    race.end   race.noend    between the reading of another process's namespace
                             and the reference to it

The log has the first times that a window mattered.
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
sub(V, [
('''    *m = mount_covering(mnt, node);
    rc = *m ? vfs_enter(*m) : 0;
    rcu_read_unlock();''', '''    *m = mount_covering(mnt, node);
    rc = *m ? race_enter(*m) : 0;
    rcu_read_unlock();'''),
('/** The mount covering `node` of `mnt` (`mount_covering`), entered, into `*m`,', '''static int race_enter(struct vfs_mount *m)
{
    int rc = 0;

    race_window("race.walk");
    if (race("race.nowalk")) {
        mount_visit(m);
        if (m->state != VFS_ACTIVE) {
            race_hit("a walk goes on into a mount that has ended, state", m->state);
        }
        return 0;
    }
    rc = vfs_enter(m);
    if (rc && race("race.walk")) {
        race_hit("a walk is refused a mount that ends, state", m->state);
    }
    return rc;
}

/** The mount covering `node` of `mnt` (`mount_covering`), entered, into `*m`,'''),
('''    const struct vfs_ops *ops = at->mnt->type->ops;

    if (vfs_enter(at->mnt) != 0) {''', '''    const struct vfs_ops *ops = at->mnt->type->ops;

    if (race_enter(at->mnt) != 0) {'''),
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
