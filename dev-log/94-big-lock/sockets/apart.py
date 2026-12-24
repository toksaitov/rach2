"""apart.py: put the windows of ../sockets.md's races between packets on two
processors into a tree's kernel.

Run it at the top of a clean checkout of later/net-split, build the kernels, and
take the edits out again with `git checkout rach2`. No branch takes them. A word
on the kernel's line opens a window of 30 us, or 300 for a card, and counts how
often what the packet uses changed meanwhile, and a second one leaves the
protection out:

    race.route race.addr race.card race.neigh race.dgram
                  race.nowait    what a packet reads, as in ways.py; whoever
                                 changes it, a holder of the big lock or for a
                                 card anybody, takes its own processor's lock
                                 alone and waits for no other's packet
    race.queue    race.norx      in the middle of a put on the queue of a
                                 datagram socket
    race.bucket   race.nobucket  between a segment's match in its bucket and the
                                 hold on the block
    race.frame    race.nolink    between the building of a frame and its way to
                                 the card
    race.table    race.noct      in the middle of a flow's way into conntrack's
                                 table
    race.flow     race.noflow    before the step of a flow, under its lock
    race.found    race.norcu     between a packet's search for a flow and its use,
                                 where flows end after a tick
    race.port     race.first     between the choice of a port for a translation
                                 and its flow's way into the table; with the
                                 second word every search begins at the first of
                                 the range
    race.counter  race.nocounter in the middle of a rule's count of a packet
    race.backlog  race.noqueue   in the middle of a put on a backlog, where every
                                 processor puts on the first one's
    race.segment  race.nosock    before a segment's step of its block
    race.accept   race.noend     before a connection joins the accept queue, so
                                 that some find it full and a packet ends them;
                                 without, the end asks for the stack alone, which
                                 the lock checker's kernel answers with a panic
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
sub(N + 'net.h', [('uint32_t net_lock(void);', '''uint32_t net_lock(void);
struct spinlock;
int race_has(const char *w);
int race_window(const char *w, const void *at, unsigned n);
void race_lock(struct spinlock *l, const char *w);
void race_unlock(struct spinlock *l, const char *w);''')])
sub(N + 'core/net_core.c', [
('uint32_t net_lock(void)\n{', '''int race_has(const char *w)
{
    static const char *seen[32];
    static int has[32];
    int i;

    for (i = 0; i < 32 && seen[i]; i++) {
        if (seen[i] == w) {
            return has[i];
        }
    }
    if (i < 32) {
        has[i] = kcmdline_has(w);
        seen[i] = w;
    }
    return kcmdline_has(w);
}

/* Wait 30 us, or 300 for a card, which goes seldom, with `n` bytes at `at` in
 * use, and count whether they changed. Always 1. */
int race_window(const char *w, const void *at, unsigned n)
{
    static volatile unsigned int asked, moved;
    uint8_t was[96];
    const uint8_t volatile *now = (const uint8_t volatile *)at;
    unsigned i, k;

    if (!race_has(w) || this_cpu()->net_alone) {
        return 1;
    }
    if (n > sizeof(was)) {
        n = sizeof(was);
    }
    k_memcpy(was, at, n);
    k_udelay(race_has("race.card") ? 300 : 30);
    for (i = 0; i < n && now[i] == was[i]; i++) {
    }
    if (i < n) {
        (void)ref_add(&moved, 1);
    }
    k = ref_add(&asked, 1) + 1;
    if ((k & (k - 1)) == 0 || k % 4096 == 0) {
        klog(KLOG_WARN, "race", "%s: %u windows, %u moved", w, k, (unsigned)moved);
    }
    return 1;
}

void race_lock(struct spinlock *l, const char *w)
{
    if (!race_has(w)) {
        spin_lock(l);
    }
}

void race_unlock(struct spinlock *l, const char *w)
{
    if (!race_has(w)) {
        spin_unlock(l);
    }
}

static uint8_t race_own[NR_CPUS];

uint32_t net_lock(void)
{'''),
('''        (void)net_take_all(0);
        me->net_alone = 1;''', '''        race_own[arch_cpu_id()] =
            race_has("race.nowait") && (bkl_held() || race_has("race.card"));
        if (race_own[arch_cpu_id()]) {
            net_take_own();
        } else {
            (void)net_take_all(0);
        }
        me->net_alone = 1;'''),
('''            me->net_alone = 0;
            net_give_all(net_cpu_end);''', '''            me->net_alone = 0;
            if (race_own[arch_cpu_id()]) {
                race_own[arch_cpu_id()] = 0;
                raw_spin_unlock(&net_cpus[arch_cpu_id()].own.lock);
            } else {
                net_give_all(net_cpu_end);
            }'''),
('        spin_lock(&net_link);', '        race_lock(&net_link, "race.nolink");'),
('        spin_unlock(&net_link);', '        race_unlock(&net_link, "race.nolink");'),
('#include "../../klog.h"\n', '#include "../../klog.h"\n#include "../../cmdline.h"\n#include "../../udelay.h"\n#include "../../lib/kstring.h"\n#include "../../lib/refcount.h"\n#include "../../proc/smp.h"\n'),
])

# what a packet reads of the configuration
sub(N + 'route.c', [('            if (added[i].nd && added[i].nd->ns == ns && added[i].row.table == table) {',
'            if (added[i].nd && race_window("race.route", &added[i], sizeof(added[i])) &&\n                added[i].nd->ns == ns && added[i].row.table == table) {')])
sub(N + 'driver/netdev.c', [("""            if (netdev_addr_local(nd, a, ADDR4_LOCAL) == ip)
                return 1;""", """            if ((a < 0 || race_window("race.addr", &nd->ip2, sizeof(nd->ip2))) &&
                netdev_addr_local(nd, a, ADDR4_LOCAL) == ip)
                return 1;""")])
sub(N + 'ethernet/ethernet.c', [
('    k_memcpy(eth_tx_frame, dst_mac, 6);\n', '    (void)race_window("race.card", (const void *)&out->up, sizeof(out->up));\n    k_memcpy(eth_tx_frame, dst_mac, 6);\n'),
('    k_memcpy(eth_tx_frame + ETH_HDR_SIZE, payload, plen);\n', '    k_memcpy(eth_tx_frame + ETH_HDR_SIZE, payload, plen);\n    (void)race_window("race.frame", eth_tx_frame, ETH_HDR_SIZE + plen);\n')])
sub(N + 'arp/arp.c', [('            k_memcpy(mac_out, arp_cache[i].mac, 6);\n            arp_cache[i].used', '            (void)race_window("race.neigh", &arp_cache[i], sizeof(arp_cache[i]));\n            k_memcpy(mac_out, arp_cache[i].mac, 6);\n            arp_cache[i].used')])
sub(N + 'udp/udp.c', [('        if (net_group_refuses_rx(listener->group, src_ip,', '        (void)race_window("race.dgram", &listener->in_use, sizeof(listener->in_use));\n        if (net_group_refuses_rx(listener->group, src_ip,')])

# a datagram socket's queue
sub(N + 'socket/dgq.c', [('    q->tail = d;\n    q->count++;', '    (void)race_window("race.queue", &q->tail, sizeof(q->tail));\n    q->tail = d;\n    q->count++;')])
if '"../net.h"' not in open(N + 'socket/dgq.c').read():
    sub(N + 'socket/dgq.c', [('struct sock_dgram *sock_dgq_put(', 'int race_window(const char *w, const void *at, unsigned n);\nstruct sock_dgram *sock_dgq_put(')])
sub(N + 'socket/socket.c', [
('''    spin_lock(&sock->rx_lock);
    meta.info.drops = sock->drops;''', '''    race_lock(&sock->rx_lock, "race.norx");
    meta.info.drops = sock->drops;'''),
('''    sock->drops += !kept;
    spin_unlock(&sock->rx_lock);''', '''    sock->drops += !kept;
    race_unlock(&sock->rx_lock, "race.norx");'''),
('''    spin_lock(&sock->rx_lock);
    d = peek ? sock->rq.head : sock_dgq_pop(&sock->rq);
    spin_unlock(&sock->rx_lock);''', '''    race_lock(&sock->rx_lock, "race.norx");
    d = peek ? sock->rq.head : sock_dgq_pop(&sock->rq);
    race_unlock(&sock->rx_lock, "race.norx");'''),
('    socket_publish(conn_sock);\n    flags = spin_lock_irqsave(&listen_sock->accept_lock);', '    (void)race_window("race.accept", (const void *)&listen_sock->accept_tail, 4);\n    socket_publish(conn_sock);\n    flags = spin_lock_irqsave(&listen_sock->accept_lock);'),
('    int beside = sock->type == SOCK_STREAM &&', '    int beside = !race_has("race.noend") && sock->type == SOCK_STREAM &&'),
])

# a segment's search and its step
sub(N + 'tcp/tcp.c', [
('#include "tcp.h"\n', '#include "tcp.h"\n#include "../../lib/kirq.h"\n'),
('''    uint32_t flags = spin_lock_irqsave(TCP_BUCKET_LOCK(i));
    struct tcb *t = tcp_find_conn(local_ip, local_port, remote_ip, remote_port);

    if (t) {
        tcb_hold(t);
    }
    spin_unlock_irqrestore(TCP_BUCKET_LOCK(i), flags);''', '''    uint32_t flags = kirq_save();
    struct tcb *t;

    race_lock(TCP_BUCKET_LOCK(i), "race.nobucket");
    t = tcp_find_conn(local_ip, local_port, remote_ip, remote_port);
    if (t) {
        (void)race_window("race.bucket", (const void *)(uintptr_t)&t->in_use, sizeof(t->in_use));
        tcb_hold(t);
    }
    race_unlock(TCP_BUCKET_LOCK(i), "race.nobucket");
    kirq_restore(flags);'''),
('''    uint32_t flags = socket_lock_spin(tcb->sk);
    int gone = !tcb->in_use;

    if (!gone && sock_owned(&tcb->sk->lock)) {
        tcp_rx_leave(tcb, seg);
    } else if (!gone) {
        next = tcp_rx_tcb(tcb, seg);
    }
    socket_unlock_spin(tcb->sk, flags);''', '''    int bare = race_has("race.nosock") && tcb->state == (int)TCP_ESTABLISHED;
    uint32_t flags = bare ? (uint32_t)kirq_save() : socket_lock_spin(tcb->sk);
    int gone = !tcb->in_use;

    if (!gone && sock_owned(&tcb->sk->lock)) {
        if (!bare) {
            tcp_rx_leave(tcb, seg);
        }
    } else if (!gone) {
        (void)race_window("race.segment", (const void *)&tcb->rcv_nxt, sizeof(tcb->rcv_nxt));
        next = tcp_rx_tcb(tcb, seg);
    }
    if (bare) {
        kirq_restore(flags);
    } else {
        socket_unlock_spin(tcb->sk, flags);
    }'''),
])

# connection tracking
p = N + 'conntrack/conntrack.c'
s = open(p).read()
assert s.count('spin_lock(&ct_lock)') == s.count('spin_unlock(&ct_lock)') == 5, s.count('spin_lock(&ct_lock)')
s = s.replace('spin_lock(&ct_lock)', 'race_lock(&ct_lock, "race.noct")').replace('spin_unlock(&ct_lock)', 'race_unlock(&ct_lock, "race.noct")')
open(p, 'w').write(s)
sub(p, [
('    f->prev = &d->flows;\n', '    f->prev = &d->flows;\n    (void)race_window("race.table", (const void *)&d->flows, sizeof(d->flows));\n'),
('    call_rcu(&f->rcu, ct_free);', '    if (race_has("race.norcu")) {\n        ct_free(&f->rcu);\n    } else {\n        call_rcu(&f->rcu, ct_free);\n    }'),
('    key = ct_find(f->ns, &f->dir[0].tuple, now);\n    if (!key && nat) {', '    if (race_has("race.found")) {\n        ct_reap(CT_BUCKETS, now);\n    }\n    key = ct_find(f->ns, &f->dir[0].tuple, now);\n    if (!key && nat) {'),
('''    dir = key == &f->dir[1];
    spin_lock(&f->lock);
    f->seen_reply |= dir;''', '''    dir = key == &f->dir[1];
    (void)race_window("race.found", &f->dir[0].tuple, sizeof(f->dir[0].tuple));
    race_lock(&f->lock, "race.noflow");
    (void)race_window("race.flow", f->syn_end, (unsigned)((char *)(&f->reset + 1) - (char *)f->syn_end));
    f->seen_reply |= dir;'''),
('''    f->expires = (uint32_t)now + seconds * TICK_HZ;
    spin_unlock(&f->lock);''', '''    f->expires = (uint32_t)now + (race_has("race.found") ? 1 : seconds * TICK_HZ);
    race_unlock(&f->lock, "race.noflow");'''),
('    start = source || !ports ?', '    start = (source || !ports) && !race_has("race.first") ?'),
('''    rc = nat_rewrite(pkt, &p, &to);
    if (rc) {
        return rc;
    }
    if (!ct->nat) {''', '''    ct_tuple_reverse(&reply, &to);
    (void)race_window("race.port", (const void *)&buckets[ct_bucket(pkt->ns, &reply)], sizeof(buckets[0]));
    rc = nat_rewrite(pkt, &p, &to);
    if (rc) {
        return rc;
    }
    if (!ct->nat) {'''),
('    unsigned flag = source ? CT_NAT_SRC : CT_NAT_DST;\n    int rc;', '    unsigned flag = source ? CT_NAT_SRC : CT_NAT_DST;\n    struct ct_tuple reply;\n    int rc;'),
])
sub(N + 'filter/nfexpr.c', [('''            spin_lock(&e->arg.counter.lock);
            e->arg.counter.packets++;''', '''            race_lock(&e->arg.counter.lock, "race.nocounter");
            {
                uint64_t n = e->arg.counter.packets;

                (void)race_window("race.counter", &e->arg.counter.packets, 8);
                e->arg.counter.packets = n + 1;
            }'''),
('            spin_unlock(&e->arg.counter.lock);', '            race_unlock(&e->arg.counter.lock, "race.nocounter");'),
])

# a backlog
sub(N + 'ip/ip.c', [
('        q = loop_queue_of(current_proc);\n    }\n', '        q = loop_queue_of(current_proc);\n    }\n    if (!q && race_has("race.backlog")) {\n        q = &loop_queues[0].q;\n    }\n'),
('''    d->next = 0;
    spin_lock(&q->lock);''', '''    d->next = 0;
    race_lock(&q->lock, "race.noqueue");'''),
('''    q->last = d;
    q->in++;''', '''    (void)race_window("race.backlog", (const void *)&q->last, sizeof(q->last));
    q->last = d;
    q->in++;'''),
('''        q->peak = q->in - q->out;
    }
    spin_unlock(&q->lock);''', '''        q->peak = q->in - q->out;
    }
    race_unlock(&q->lock, "race.noqueue");'''),
('''    if (!q->taken) {
        spin_lock(&q->lock);''', '''    if (!q->taken) {
        race_lock(&q->lock, "race.noqueue");'''),
('''        q->qlen = 0;
        spin_unlock(&q->lock);''', '''        q->qlen = 0;
        race_unlock(&q->lock, "race.noqueue");'''),
])
