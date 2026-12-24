"""closes.py: put the windows of ../sockets.md's races of a socket's close and
of its options into a tree's kernel.

Run it at the top of a clean checkout of later/net-join, build the kernel, and
take the edits out again with `git checkout rach2`. No branch takes them. A word
on the kernel's line opens a window of 30 us, or 300 for a card, and counts how
often what is used after it changed meanwhile, and a second one leaves the
protection out:

    race.share  race.nolock     between the copy of a descriptor, by a fork or by
                                a look of another process, and the reference to
                                its socket
    race.owner  race.nobracket  between a socket's namespace and the user
                                namespace that owns it, for SO_MARK
    race.name   race.nocard     between a socket's card and the card's name, for
                                SO_BINDTODEVICE
    race.group  race.nocss      between a process's control group and the
                                reference a new socket takes to it
"""
import sys
sys.dont_write_bytecode = True
def sub(p, pairs):
    s = open(p).read()
    for old, new in pairs:
        assert s.count(old) == 1, (p, s.count(old), old[:90])
        s = s.replace(old, new)
    open(p, 'w').write(s)
D = 'int race_has(const char *w);\nvoid race_window(const char *w, const volatile void *at, unsigned n);\n'
sub('rach2/sys/network/net.h', [('uint32_t net_lock(void);', D + 'uint32_t net_lock(void);')])
sub('rach2/sys/network/core/net_core.c', [
('uint32_t net_lock(void)\n{', '''int race_has(const char *w)
{
    return kcmdline_has(w);
}

/* Wait 30 us, or 300 for a card, with `n` bytes at `at` in use, and count whether they changed. */
void race_window(const char *w, const volatile void *at, unsigned n)
{
    static volatile unsigned int asked, moved;
    uint8_t was[96];
    const volatile uint8_t *now = (const volatile uint8_t *)at;
    unsigned i, k;

    if (!kcmdline_has(w)) {
        return;
    }
    for (i = 0; i < n; i++) {
        was[i] = now[i];
    }
    k_udelay(kcmdline_has("race.name") ? 300 : 30);
    for (i = 0; i < n && now[i] == was[i]; i++) {
    }
    if (i < n) {
        (void)ref_add(&moved, 1);
    }
    k = ref_add(&asked, 1) + 1;
    if ((k & (k - 1)) == 0) {
        klog(KLOG_WARN, "race", "%s: %u windows, %u moved", w, k, (unsigned)moved);
    }
}

uint32_t net_lock(void)
{'''),
('#include "../../klog.h"\n', '#include "../../klog.h"\n#include "../../cmdline.h"\n#include "../../udelay.h"\n#include "../../lib/refcount.h"\n'),
])
sub('rach2/sys/fs/fd.c', [
('#include "../network/socket/socket.h"\n', '#include "../network/socket/socket.h"\n' + D),
('''            fd_ofd_ref(d->ofd);
            if (d->type == FD_TYPE_SOCKET) {''', '''            if (d->type == FD_TYPE_SOCKET) {
                if (race_has("race.nolock")) {
                    fd_table_unlock(src, flags);
                }
                race_window("race.share", &d->sock->in_use, sizeof(d->sock->in_use));
                if (race_has("race.nolock")) {
                    flags = fd_table_lock(src);
                }
            }
            fd_ofd_ref(d->ofd);
            if (d->type == FD_TYPE_SOCKET) {'''),
('''            if (ref == FD_PEEK_REF) {
''', '''            if (ref == FD_PEEK_REF) {
                if (out->type == FD_TYPE_SOCKET) {
                    if (race_has("race.nolock")) {
                        fd_table_unlock(table, flags);
                    }
                    race_window("race.share", &out->sock->in_use, sizeof(out->sock->in_use));
                    if (race_has("race.nolock")) {
                        flags = fd_table_lock(table);
                    }
                }
'''),
])
sub('rach2/sys/syscall_net.c', [
('''    owner = ns ? ns->c.owner : NULL;
    able =''', '''    if (race_has("race.nobracket")) {
        net_unlock(flags);
    }
    if (ns) {
        race_window("race.owner", &ns->c.owner, sizeof(ns->c.owner));
    }
    owner = ns ? ns->c.owner : NULL;
    if (race_has("race.nobracket")) {
        flags = net_enter();
    }
    able ='''),
('''        if (nd) {
            k_strncpy(name, nd->name, sizeof(name) - 1);
        }
        net_unlock(flags);''', '''        if (race_has("race.nocard")) {
            net_unlock(flags);
        }
        if (nd) {
            race_window("race.name", &nd->up, sizeof(nd->up));
            k_strncpy(name, nd->name, sizeof(name) - 1);
        }
        if (race_has("race.nocard")) {
            flags = net_enter();
        }
        net_unlock(flags);'''),
])
sub('rach2/sys/proc/cgroup/cgroup.c', [
('struct cgroup *cgroup_member_get(const struct process *thread)\n{\n    uint32_t flags = css_set_lock_take();\n    struct cgroup *group = cgroup_member(thread);\n',
 D + 'struct cgroup *cgroup_member_get(const struct process *thread)\n{\n    uint32_t flags = css_set_lock_take();\n    struct cgroup *group = cgroup_member(thread);\n\n    if (race_has("race.nocss")) {\n        css_set_lock_give(flags);\n    }\n    if (group != &root) {\n        race_window("race.group", &group->removed, sizeof(group->removed));\n    }\n    if (race_has("race.nocss")) {\n        flags = css_set_lock_take();\n    }\n'),
])
# The heap leaves the bytes of a freed namespace as they were; here they are
# overwritten, so that a use after the free shows.
sub('rach2/sys/proc/ns.c', [('    ns_put(&c->owner->c);\n    kfree(c);\n}', """    ns_put(&c->owner->c);
    if (c->kind == NS_NET) {
        k_memset(c, 0x6b, sizeof(struct netns));
    }
    kfree(c);
}""")])
