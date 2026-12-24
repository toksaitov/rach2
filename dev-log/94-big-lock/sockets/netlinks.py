"""netlinks.py: put the windows of ../sockets.md's races of a netlink socket into
a tree's kernel.

Run it at the top of a clean checkout of later/net-join, build the kernel, and
take the edits out again with `git checkout rach2`. No branch takes them. A word
on the kernel's line opens a window of 30 us and counts how often what is used
after it changed meanwhile, and a second one leaves the protection out:

    race.groups  race.noone   between a socket's groups and the first bind, which
                              keeps them
    race.sender  race.nosock  between a receive's copy of a uevent and its
                              sender's port
    race.table   race.nobig   between two brackets of a dump of the addresses
    race.lend    race.nobig   between the choice of a slot for a namespace lent
                              and its taking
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

/* Wait 30 us with `n` bytes at `at` in use, and count whether they changed. */
void race_window(const char *w, const volatile void *at, unsigned n)
{
    static volatile unsigned int asked, moved;
    uint8_t was[16];
    const volatile uint8_t *now = (const volatile uint8_t *)at;
    unsigned i, k;

    if (!kcmdline_has(w)) {
        return;
    }
    for (i = 0; i < n; i++) {
        was[i] = now[i];
    }
    k_udelay(30);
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
sub('rach2/sys/network/socket/netlink.c', [
('''    uint32_t flags = net_lock();

    if (!st->bound) {
        (void)netlink_bind(sock, 0, st->groups);
    }
    net_unlock(flags);
''', '''    uint32_t flags = net_lock(), groups;

    if (!st->bound) {
        groups = st->groups;
        if (race_has("race.noone")) {
            net_unlock(flags);
        }
        race_window("race.groups", &st->groups, sizeof(st->groups));
        (void)netlink_bind(sock, 0, groups);
        if (race_has("race.noone")) {
            flags = net_lock();
        }
    }
    net_unlock(flags);
'''),
('''    k_memcpy(cred, st->last_cred, sizeof(st->last_cred));
    return st->last_portid;
''', '''    race_window("race.sender", &st->last_portid, sizeof(st->last_portid));
    k_memcpy(cred, st->last_cred, sizeof(st->last_cred));
    return st->last_portid;
'''),
('''        if (more)
            read_addr4(nd, i, &a);
        net_unlock(flags);
''', '''        if (more)
            read_addr4(nd, i, &a);
        net_unlock(flags);
        if (more && i >= 0)
            race_window("race.table", &nd->naddr2, sizeof(nd->naddr2));
'''),
('''    bkl_enter();
    lent = net_ns_lend(st->ns);
''', '''    if (!race_has("race.nobig")) {
        bkl_enter();
    }
    lent = net_ns_lend(st->ns);
'''),
('''        net_ns_return();
    }
    bkl_exit();
''', '''        net_ns_return();
    }
    if (!race_has("race.nobig")) {
        bkl_exit();
    }
'''),
])
sub('rach2/sys/network/socket/socket.c', [
('''void socket_lock(struct socket *sock)
{
''', '''void socket_lock(struct socket *sock)
{
    if (sock->family == AF_NETLINK && race_has("race.nosock")) {
        return;
    }
'''),
('''    sock_unlock(&sock->lock);
}

uint32_t socket_lock_spin(''', '''    if (sock->family == AF_NETLINK && race_has("race.nosock")) {
        return;
    }
    sock_unlock(&sock->lock);
}

uint32_t socket_lock_spin('''),
])
sub('rach2/sys/network/netif.c', [
('''    ns_lent[i].ns = ns;
    ns_lent[i].p = current_proc;
''', '''    race_window("race.lend", &ns_lent[i].p, sizeof(ns_lent[i].p));
    ns_lent[i].ns = ns;
    ns_lent[i].p = current_proc;
'''),
])
