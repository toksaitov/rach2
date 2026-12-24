"""ways.py: put the windows of ../sockets.md's races on a packet's way into a
tree's kernel.

Run it at the top of a clean checkout of later/net-paths, build the kernels, and
take the edits out again with `git checkout rach2`. No branch takes them. A word
on the kernel's line opens a window of 30 us in what an arrival or a stream's
call reads, and counts how often that changed meanwhile:

    race.route   between the look at a route and the use of its card
    race.addr    between the look at a card's added address and its use
    race.card    between the choice of a card and the frame's way out
    race.neigh   between a neighbour's match and the copy of its address
    race.dgram   between the choice of a datagram's socket and its delivery
    race.read    between the wait of a receive and its taking of the datagram,
                 and between a peek's look at the oldest one and its copy
    race.user    between a call's look at its buffer and the copy; its count
                 stays 0, and only a kernel from before the copies left the
                 bracket has anything to show

With race.nolock a holder of the big lock, so whoever changes any of them, only
turns interrupts off for its bracket, as `net_lock` did before. With race.nosock
the calls on a datagram, raw or packet socket do not take it.
"""
import sys
sys.dont_write_bytecode = True
def sub(p, pairs):
    s = open(p).read()
    for old, new in pairs:
        assert s.count(old) == 1, (p, s.count(old), old[:90])
        s = s.replace(old, new)
    open(p, 'w').write(s)
N = 'rach2/sys/network/'
sub(N + 'net.h', [('uint32_t net_lock(void);', 'uint32_t net_lock(void);\nint race_window(const char *w, const void *at, unsigned n);\nint race_has(const char *w);\nvoid race_wait(const char *w);')])
sub(N + 'core/net_core.c', [
('uint32_t net_lock(void)\n{\n    uint32_t flags = kirq_save();\n\n    if (this_cpu()->net_depth++ == 0 && !k_panicking()) {\n        spin_lock(&net_stack);\n    }',
'''int race_has(const char *w)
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
        return has[i];
    }
    return kcmdline_has(w);
}

/* Wait 30 us with `n` bytes at `at` in use, and count whether they changed.
 * Always 1. */
int race_window(const char *w, const void *at, unsigned n)
{
    static uint32_t asked, moved;
    uint8_t was[96];
    const uint8_t volatile *now = (const uint8_t volatile *)at;
    unsigned i;

    if (!race_has(w) || bkl_held()) {
        return 1;
    }
    if (n > sizeof(was)) {
        n = sizeof(was);
    }
    k_memcpy(was, at, n);
    k_udelay(30);
    for (i = 0; i < n && now[i] == was[i]; i++) {
    }
    moved += i < n;
    asked++;
    if ((asked & (asked - 1)) == 0 || asked % 4096 == 0) {
        klog(KLOG_WARN, "race", "%s: %u windows, %u moved", w, (unsigned)asked, (unsigned)moved);
    }
    return 1;
}

/* Wait 30 us in a kernel with the word `w`. */
void race_wait(const char *w)
{
    if (race_has(w)) {
        k_udelay(30);
    }
}

static uint8_t race_skipped[256];

uint32_t net_lock(void)
{
    uint32_t flags = kirq_save();

    if (this_cpu()->net_depth++ == 0 && !k_panicking()) {
        race_skipped[arch_cpu_id()] = race_has("race.nolock") && bkl_held();
        if (!race_skipped[arch_cpu_id()]) {
            spin_lock(&net_stack);
        }
    }'''),
('''    if (--this_cpu()->net_depth == 0 && !k_panicking()) {
        spin_unlock(&net_stack);''', '''    if (--this_cpu()->net_depth == 0 && !k_panicking() && !race_skipped[arch_cpu_id()]) {
        spin_unlock(&net_stack);'''),
('''        kirq_restore(*flags);
        return 0;
    }
    this_cpu()->net_depth++;''', '''        kirq_restore(*flags);
        return 0;
    }
    if (this_cpu()->net_depth == 0) {
        race_skipped[arch_cpu_id()] = 0;
    }
    this_cpu()->net_depth++;'''),
('#include "../../klog.h"\n', '#include "../../klog.h"\n#include "../../cmdline.h"\n#include "../../udelay.h"\n#include "../../lib/kstring.h"\n'),
])
sub(N + 'route.c', [('            if (added[i].nd && added[i].nd->ns == ns && added[i].row.table == table) {',
'            if (added[i].nd && race_window("race.route", &added[i], sizeof(added[i])) &&\n                added[i].nd->ns == ns && added[i].row.table == table) {')])
sub(N + 'driver/netdev.c', [("""            if (netdev_addr_local(nd, a, ADDR4_LOCAL) == ip)
                return 1;""", """            if ((a < 0 || race_window("race.addr", &nd->ip2, sizeof(nd->ip2))) &&
                netdev_addr_local(nd, a, ADDR4_LOCAL) == ip)
                return 1;""")])
sub(N + 'ethernet/ethernet.c', [('    k_memcpy(eth_tx_frame, dst_mac, 6);\n    k_memcpy(eth_tx_frame + 6, out->mac, 6);', '    (void)race_window("race.card", out, 96);\n    k_memcpy(eth_tx_frame, dst_mac, 6);\n    k_memcpy(eth_tx_frame + 6, out->mac, 6);')])
sub(N + 'arp/arp.c', [('            k_memcpy(mac_out, arp_cache[i].mac, 6);\n            arp_cache[i].used', '            (void)race_window("race.neigh", &arp_cache[i], sizeof(arp_cache[i]));\n            k_memcpy(mac_out, arp_cache[i].mac, 6);\n            arp_cache[i].used')])
sub(N + 'udp/udp.c', [('        if (net_group_refuses_rx(listener->group, src_ip,', '        (void)race_window("race.dgram", &listener->in_use, sizeof(listener->in_use));\n        if (net_group_refuses_rx(listener->group, src_ip,')])

user = open(N + 'udp/udp.c').read()
if 'udp_tx_buf' in user: # before the copies left the bracket
    sub(N + 'udp/udp.c', [('    k_memcpy(buf + UDP_HDR_SIZE, payload, plen);', '    race_wait("race.user");\n    k_memcpy(buf + UDP_HDR_SIZE, payload, plen);')])
    sub(N + 'socket/socket.c', [('    flags = net_lock();\n    copy_len = sock_dgq_peek(&sock->rq, offset, buf, len);', '    flags = net_lock();\n    race_wait("race.user");\n    copy_len = sock_dgq_peek(&sock->rq, offset, buf, len);')])
else:
    sub('rach2/sys/syscall_net.c', [('    r = msg_copy(m, 0, &msg);', '    race_wait("race.user");\n    r = msg_copy(m, 0, &msg);'),
        ('    rc = msg_copy(m, UDP_HDR_SIZE, &dgram);\n    if (rc == 0) {', '    rc = msg_copy(m, UDP_HDR_SIZE, &dgram);\n    race_wait("race.user");\n    if (rc == 0) {')])
    sub('rach2/sys/syscall_fs.c', [('    d = socket_dgram_take(sock, peek);\n', '    (void)race_window("race.read", &sock->rq.head, sizeof(sock->rq.head));\n    d = socket_dgram_take(sock, peek);\n    if (peek && d) {\n        (void)race_window("race.read", &sock->rq.head, sizeof(sock->rq.head));\n    }\n'),
        ('    rc = dgram_spread(iov, iovcnt, SOCK_DGRAM_DATA(d), d->len);', '    race_wait("race.user");\n    rc = dgram_spread(iov, iovcnt, SOCK_DGRAM_DATA(d), d->len);')])
    sub(N + 'socket/socket.c', [('void socket_lock(struct socket *sock)\n{\n    if (sock->family != AF_NETLINK) {', 'void socket_lock(struct socket *sock)\n{\n    if (sock->family != AF_NETLINK && (sock->type == SOCK_STREAM || !race_has("race.nosock"))) {'),
        ('    if (sock->family != AF_NETLINK) {\n        sock_unlock(&sock->lock);', '    if (sock->family != AF_NETLINK && (sock->type == SOCK_STREAM || !race_has("race.nosock"))) {\n        sock_unlock(&sock->lock);')])
