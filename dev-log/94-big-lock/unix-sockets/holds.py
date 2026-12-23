"""holds.py SRC DST: write to DST the unix.c at SRC, of 12771561b or of any
commit of later/unix-sockets, with a hold at each place a race is forced: a
thread named for the place spins there for 60 ms, with interrupts on and no
lock held. The kernel built from DST is for a test and goes into no branch."""
import sys
src, dst = sys.argv[1:3]
t = open(src).read()
def put(old, new, n=1):
    global t
    c = t.count(old)
    if c != n:
        sys.exit(f"hold: {c} matches: {old[:80]!r}")
    t = t.replace(old, new)
put("""void unix_init(void)
{""", """/** The test's hold: `ms` milliseconds for the thread named `who`. */
static void race_hold(const char *who, uint32_t ms)
{
    uint64_t end = tick_count() + (uint64_t)ms * TICK_HZ / 1000u + 1u;
    int i;

    for (i = 0; who[i] && current_proc->comm[i] == who[i]; i++) {
    }
    if (!who[i] && !current_proc->comm[i]) {
        while (tick_count() < end) {
            __asm__ volatile("pause");
        }
    }
}

void unix_init(void)
{""")
# a connect that has found its listener
put("""        target = lookup(&n, s->type, &rc);
        if (!target) {
            break;
        }
""", """        target = lookup(&n, s->type, &rc);
        if (!target) {
            break;
        }
        race_hold("hconnect", 60);
""")
# a send that has its peer
put("""    p = peer_get(s);
    for (;;) {
        int full = 0""", """    p = peer_get(s);
    race_hold("hsend", 60);
    for (;;) {
        int full = 0""")
# a receive that has its message, before it consumes it
put("""        copied += chunk;
        had_fds = take_fds(m, in, l.peek);
""", """        copied += chunk;
        race_hold("hreceive", 60);
        had_fds = take_fds(m, in, l.peek);
""")
# a datagram that has found its receiver
if "t = dgram_target(to, &rc);\n        if (!t) {\n            msg_free(m);\n            return rc;\n        }\n    }\n    for (;;) {" in t:
    put("t = dgram_target(to, &rc);\n        if (!t) {\n            msg_free(m);\n            return rc;\n        }\n    }\n    for (;;) {",
        "t = dgram_target(to, &rc);\n        if (!t) {\n            msg_free(m);\n            return rc;\n        }\n    }\n    race_hold(\"hdatagram\", 60);\n    for (;;) {")
else:
    put("""        return -EPROTOTYPE;
    }
    for (;;) {
        flags = state_pair(s, t);
""", """        return -EPROTOTYPE;
    }
    race_hold("hdatagram", 60);
    for (;;) {
        flags = state_pair(s, t);
""")
# a receive that has the descriptors of a message, before it installs them
put("""    if (in->flight.nfds == 0) {
        return used;
    }
    given = put_rights(""", """    if (in->flight.nfds == 0) {
        return used;
    }
    race_hold("htravel", 60);
    given = put_rights(""")
# a send that has taken its descriptors, before they are queued
put("""    if (rc == 0) {
        rc = send_core(e, iov, (uint32_t)hdr.msg_iovlen, total, named ? &to : NULL, &out, flags);
""", """    race_hold("hrights", 60);
    if (rc == 0) {
        rc = send_core(e, iov, (uint32_t)hdr.msg_iovlen, total, named ? &to : NULL, &out, flags);
""")
# a peek that has counted its copies, before the lock that shows them
put("""            fds[i] = m->flight.fds[i];
            flight_hold(&fds[i]);
        }
""", """            fds[i] = m->flight.fds[i];
            flight_hold(&fds[i]);
        }
        race_hold("hpeek", 60);
""")
# an accept that has taken its connection off the listener's queue
if "embryo_taken(c);" in t:
    put("""    embryo_taken(c);
    wq_wake(&s->wq, 0);
""", """    race_hold("haccept", 60);
    embryo_taken(c);
    wq_wake(&s->wq, 0);
""")
else:
    put("""            fd_free(table(), fd);
            return rc;
        }
    }
    wq_wake(&s->wq, 0);
""", """            fd_free(table(), fd);
            return rc;
        }
    }
    race_hold("haccept", 60);
    wq_wake(&s->wq, 0);
""")
# the close of a descriptor in flight
put("""    flight_sync(&e);
    fd_release_backing(&e);
""", """    flight_sync(&e);
    race_hold("hclose", 60);
    fd_release_backing(&e);
""")
# the end of a circle, between two of its sockets
if "circles(void)" in t:
    put("""                purge(s);
                unix_put(s);
""", """                purge(s);
                race_hold("hcircle", 60);
                unix_put(s);
""")
open(dst, "w").write(t)
print("ok", dst)
