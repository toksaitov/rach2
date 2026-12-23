"""windows.py: put the windows of ../sockets.md's races into a tree's kernel.

Run it at the top of a clean checkout of later/sockets (8d45f6d66), build the
x86-64 kernel, and take the edits out again with `git checkout rach2`. No branch
takes them. A word on the kernel's line opens a window, and a second one leaves
the protection there out:

    race.accept  race.noaccept   20 us inside the taking of a connection
    race.rx      race.nohold     30 us, the big lock given up, between a
                                 packet's search and the socket's lock
    race.recv    race.noowner    20 us while a reader empties its table of ends
    race.ns      race.nons       400 us between a socket's `ns` and its use
                 race.parts      a vector's parts sent in holds of their own
"""
def sub(p, pairs):
    s=open(p).read()
    for old,new in pairs:
        assert s.count(old)==1,(p,s.count(old),old[:90])
        s=s.replace(old,new)
    open(p,'w').write(s)
S='rach2/sys/network/socket/socket.c'; H='rach2/sys/network/socket/socket.h'; P='rach2/sys/network/tcp/tcp.c'
sub(H,[('#define SOCK_STREAM         1 /* TCP */','int race(const char *w);\nvoid race_open(void);\n#define SOCK_STREAM         1 /* TCP */')])
sub(S,[
('/** Take the oldest connection off the accept queue of','''#include "../../cmdline.h"
#include "../../lib/kirq.h"
#include "../../udelay.h"
#include "../../proc/smp.h"
#include "../ip/ip.h"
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
/* A window in work that holds the big lock with interrupts off: others run. */
void race_open(void)
{
    const struct netns *ns = ip_ns;
    int ifindex = ip_rx_ifindex, depth;
    uint32_t mark = ip_rx_mark, flags = kirq_save();

    depth = bkl_drop();
    k_udelay(30);
    bkl_take(depth);
    kirq_restore(flags);
    ip_ns = ns;
    ip_rx_ifindex = ifindex;
    ip_rx_mark = mark;
}

/** Take the oldest connection off the accept queue of'''),
('''    conn = sock->accept_queue[sock->accept_head];
    sock->accept_head = (sock->accept_head + 1)''','''    conn = sock->accept_queue[sock->accept_head];
    if (race("race.accept")) {
        k_udelay(20);
    }
    sock->accept_head = (sock->accept_head + 1)'''),
('''    uint32_t flags = spin_lock_irqsave(&listen_sock->accept_lock);
    struct socket *conn = listen_sock->listening ? accept_pop(listen_sock) : NULL;
''','''    uint32_t flags;
    struct socket *conn;

    if (race("race.noaccept")) {
        flags = kirq_save();
        conn = listen_sock->listening ? accept_pop(listen_sock) : NULL;
        kirq_restore(flags);
        return conn;
    }
    flags = spin_lock_irqsave(&listen_sock->accept_lock);
    conn = listen_sock->listening ? accept_pop(listen_sock) : NULL;
'''),
('''    if (tcb->recv_seg_count == 0 && tcb->recv_seg_heap) {
        kfree(tcb->recv_seg_heap);''','''    if (tcb->recv_seg_count == 0 && tcb->recv_seg_heap) {
        if (race("race.recv")) {
            k_udelay(20);
        }
        kfree(tcb->recv_seg_heap);'''),
])
sub(P,[('#include "../../bkltimer.h"\n','#include "../../bkltimer.h"\n#include "../../udelay.h"\n'),
('''    struct tcb *next = NULL;
    uint32_t flags = socket_lock_spin(tcb->sk);
    int gone = !tcb->in_use;

    if (!gone && sock_owned(&tcb->sk->lock)) {''','''    struct tcb *next = NULL;
    uint32_t flags;
    int gone;

    if (race("race.rx")) {
        race_open();
    }
    flags = socket_lock_spin(tcb->sk);
    gone = !tcb->in_use && !race("race.nohold");
    if (!gone && !race("race.noowner") && sock_owned(&tcb->sk->lock)) {'''),
('''        struct tcb *next = tcp_rx_block(tcb, seg);

        tcb_put(tcb);
        tcb = next;''','''        struct tcb *next;

        if (race("race.nohold")) {
            tcb_put(tcb);
        }
        next = tcp_rx_block(tcb, seg);
        if (!race("race.nohold")) {
            tcb_put(tcb);
        }
        tcb = next;'''),
('''    flags = net_enter();
    rc =
        net_addr_source_in(sock->ns, sock->mark, sock->local_ip, dst_ip, sock->bound_device, &from);''','''    {
        const struct netns *was = sock->ns;

        if (race("race.ns")) {
            k_udelay(400);
        }
        flags = net_enter();
        if (race("race.ns")) {
            static uint32_t asked, moved;

            asked++;
            moved += was != sock->ns;
            if (asked % 200 == 0) {
                klog(KLOG_WARN, "race", "ns: %u asked, %u moved in the window, now %p", (unsigned)asked, (unsigned)moved, (const void *)sock->ns);
            }
        }
        if (!race("race.nons")) {
            was = sock->ns;
        }
        rc = net_addr_source_in(was, sock->mark, sock->local_ip, dst_ip, sock->bound_device, &from);
    }'''),
])

sub('rach2/sys/syscall_net.c',[("""        total += rc;
        if (rc < len) {
            break;
        }
    }
    if (total == 0 && rc == 0) {""","""        total += rc;
        if (rc < len) {
            break;
        }
        if (race("race.parts")) {
            socket_unlock(sock);
            socket_lock(sock);
        }
    }
    if (total == 0 && rc == 0) {""")])
s=open('rach2/sys/proc/ns.c').read()
i=s.index('net_ns_gone((struct netns *)c);'); j=s.index('    kfree(c);\n',i)
s=s[:j]+"""    if (c->kind == NS_NET && race("race.ns")) {
        k_memset(c, 0xA5, sizeof(struct netns));
    }
"""+s[j:]
k=s.index('#include "ns.h"')
s=s[:k]+'int race(const char *w);\n'+s[k:]
open('rach2/sys/proc/ns.c','w').write(s)
