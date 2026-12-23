# Sockets and TCP: whose lock covers what

The design of tasks 94-7.1 and 94-7.2 of [plan.md](plan.md), written before the code on 23 December 2026 and read beside Linux 6.18.67. The code is on `later/sockets`, over `later/timers`. A line of ours is of f8966c15d, in `rach2/sys/network/` unless it says otherwise.

* **A call keeps its socket for its whole work, and no packet waits for it.** What arrives meanwhile is left to that call, which does it before it lets the socket go. This is Linux's `lock_sock`.
* **Only sockets and TCP leave the big lock here.** UDP, raw and packet sockets, routes, addresses, IPv6, netlink, the filters and the cards stay under it until 94-7.3 to 94-7.8. So a call that sends takes it for each segment it sends and for each question to the routes, and a call that sends nothing takes it not at all.
* **Nothing here touches a disk.**

## What is there now

Every call on a socket holds the big lock from its start to its end, but for a receive that finds nothing (`../syscall_net.c:6336`). Every packet and TCP's one timer hold it too (`../bkltimer.c:44`). With it held, `net_lock` only turns interrupts off on the own processor (`core/net.h`), and that pair is all that guards a socket. A receive of 64 KiB copies them under the big lock, and may read a page of the user's from the disk before each part.

Three faults of design follow from it, and each needs its own cure.

| Fault | Ours | Linux 6.18 |
|---|---|---|
| A socket has no lock | the big lock | `lock_sock` for a call, `bh_lock_sock` for a packet, and `sk_backlog` between them (`net/core/sock.c:3729`, `3743`; `include/net/sock.h:1692`, `1134`) |
| A socket's life is a plain count of descriptors, and a TCP block has none | a block is freed where its state ends, and whoever found it relies on the big lock | `sk_refcnt`, taken by `refcount_inc_not_zero` in a lookup (`net/ipv4/inet_hashtables.c:550`) and given back at the end of the packet (`net/ipv4/tcp_ipv4.c:2398`) |
| TCP's tables are guarded with the blocks in them | one list, one hash, one tree of deadlines, two tables of ports, all under the big lock | a lock for each bucket, and timers of each socket's own |

## What a socket's lock guards

`struct sock_lock` (`socket/socklock.h`) is in each socket. It guards the socket's fields and all of its TCP block: state, sequence numbers, both rings, options, timers' times, the error a call is to report.

* **A call** takes it by `sock_lock`, which sleeps while another call has the socket, and lets it go by `sock_unlock`. In between it may sleep on a page of the user's. A call that waits for data or for room lets the socket go for the wait and looks again after it, as Linux's `sk_wait_event` does.
* **A packet or the timer** takes only the spinlock in it, `sock_lock_spin`. If no call has the socket, the work is done there, under the spinlock. Otherwise:
  * a segment is copied and queued (`sock_later`). The limit on the queue is Linux's: the receive buffer, half the send buffer and 64 KiB more (`net/ipv4/tcp_ipv4.c:2031`). Past it the segment is dropped, and its sender sends it again;
  * the timer leaves a bit (`sock_put_off`), as Linux's `TCPF_WRITE_TIMER_DEFERRED`, and so does a change of the path's MTU. The call does it at its end (`net/ipv4/tcp_output.c:1302`).
* **The queue of finished connections** has a lock of its own, as Linux's `rskq_lock` (`net/ipv4/inet_connection_sock.c:1437`), since a child puts itself there while an `accept` may have the listener. A child that finds the listener closed is ended by whoever brought it.
* **`poll` takes nothing.** It reads the one word that the last change of the socket stored (`socket_publish`), as today.

## Who holds a socket, and when it goes

| What | Counted by | Goes when |
|---|---|---|
| `refcount`: descriptors, the accept queue | `socket_ref`, `socket_unref`, now atomic | at 0 the connection is closed; the thread that closed the last one does it, with the socket taken |
| `holds`: the memory of a socket | one for all of `refcount`, one for each TCP block of it, one for each half-open child of a listener, one for each lookup | at 0 the memory is freed |
| `holds` of a TCP block | one for being in the tables, one for each lookup | at 0 the memory is freed; the block's own hold on its socket goes with it |

A block lives longer than the descriptor: after a close it sends what is queued and waits out TIME_WAIT. So it points to the socket whose lock guards it for as long as it lives (`sk`), apart from the pointer that says whether a program still has it (`sock`, empty after the close). Linux keeps the whole socket for that (`sock_orphan`, `net/ipv4/tcp.c:3224`), and so do we now.

A lookup takes the table's lock, finds the block, takes a hold, lets the table go, takes the socket, and **looks again whether the block is still in the tables and in the state it wanted**. A block that ended meanwhile is `gone`, and the packet is judged as if it had not been found.

## The tables

One spinlock, `tcp_table_lock`, covers the list of blocks, the hash, the run of blocks in TIME_WAIT, the ports in use, the tree of deadlines and the list of what is owed at the end of a batch. A second, `sockets_lock`, covers the list of all sockets. Both are held for a search or a link and never across a send.

Linux has a lock for each bucket of its hashes. One lock is enough while packets still come one at a time under the big lock; 94-7.8 ends that, and the buckets' locks belong there. The deadline of the timer is set from calls that do not have the big lock, so it is guarded by the table's lock, and the timer's function takes the big lock before any socket, as a packet does.

## The order

1. A call has a socket (it sleeps); a listener before its child.
2. The big lock, for a send or a question to the routes.
3. The spinlock in a socket; a listener's before its child's.
4. The lock of a queue of finished connections; `tcp_table_lock`; `sockets_lock`.
5. Wait queues, the heap.

A packet and the timer come with 2 held and go on to 3. A call has 1 and takes 2, never with 3 held. So nobody waits for the big lock with a socket's spinlock held.

## The steps

Each links both kernels and stands alone.

| Step | What changes | What shows that it worked |
|---|---|---|
| 1 | `sock_lock` itself; nobody uses it | done, aa503fbbd |
| 2 | Holds and atomic counts, the tables under their locks | close beside a packet and beside `/proc/net/tcp` |
| 3 | A call takes its socket, a packet and the timer take the spinlock or leave their work; still under the big lock | the same, and a receive whose page comes from the disk while data arrives |
| 4 | The calls on streams leave the big lock | connect, accept, close and reset beside each other; `bkl/calls` counts nothing for a receive, an accept, an option |

Then the proofs of the plan's row for 94-7 that concern these two parts, each forced once without the repair and once with it, and one short load under the lock checker.
