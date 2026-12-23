# Sockets, TCP and packets: whose lock covers what

The network left the big lock and was then split, so that packets of several processors run beside each other: four threads that each talk on a connection of their own over `lo` get three times what one gets, where before they got less than one. Each design was written before its code, on 23 and 24 December 2026, read beside Linux 6.18.67 and corrected where the code came out otherwise. The work has four parts, and so has this page; each says what held when it was written, and a later one what changed since.

| Part of the page | Tasks of [plan.md](plan.md) | Branch | Commits | State |
|---|---|---|---|---|
| Sockets and TCP, down to "The races" | 94-7.1, 94-7.2 | `later/sockets`, over `later/timers` | aa503fbbd to 8d45f6d66 | in the ninth system |
| "Packets without the big lock" and what follows it | 94-7.3, the calls of 94-7.5, the wired cards and the timers of 94-7.8 | `later/net-paths`, over 8d45f6d66 joined with the seventh system | a51d59431 to 8c1716855 | in the ninth system |
| "Packets beside each other" | the reading of 94-7.4 and 94-7.5, and 94-7.7 | `later/net-split`, over the ninth system, f8c7f7197 | 8d5a2de71 to 6eb875237 | in `later/twelfth` |
| "The cards' threads, a socket's life and netlink" | the wireless card and vhost-net of 94-7.8, and what 94-7.5 and 94-7.6 left | `later/net-cards`, over `later/net-paths` | 5734bfd51 to 56f19c3de | in `later/twelfth` |
| the same, from "The making and the close of a socket" | the same | `later/net-join`, both branches over the eleventh system, 216144a3e | c139ce359 to 0f47e4500 | in `later/twelfth` |
| the same | the same | `later/net-join` | 3a7084bbd to 02a9a9cb4 | joined with nothing, not run on the LENOVO |

In the first part a line of ours is of f8966c15d, in `rach2/sys/network/` unless it says otherwise. It decides three things:

* **A call keeps its socket for its whole work, and no packet waits for it.** What arrives meanwhile is left to that call, which does it before it lets the socket go. This is Linux's `lock_sock`.
* **Only sockets and TCP leave the big lock here.** UDP, raw and packet sockets, routes, addresses, IPv6, netlink, the filters and the cards stay under it until the steps after it. Until then a call that sends takes it around the whole of what it can send at once (a `net_enter` of that time, not the bracket of the third part), and for a question to the routes, and a call that sends nothing does not take it, but for the close and the options that reach what stays under it (`option_needs_big`).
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
  * a segment is copied and queued (`sock_later`). The limit on the queue is Linux's: twice the receive buffer, half the send buffer and 64 KiB more (`net/ipv4/tcp_ipv4.c:2031`). Past it the segment is dropped, and its sender sends it again;
  * the timer leaves a bit (`tcp_put_off`), as Linux's `TCPF_WRITE_TIMER_DEFERRED`, and so does a change of the path's MTU. The call does it at its end (`net/ipv4/tcp_output.c:1302`).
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

Linux has a lock for each bucket of its hashes. One lock is enough while packets still come one at a time, first under the big lock and now under `net_lock`; the buckets' locks came with the splitting of that one, in the third part. The deadline of the timer is set from calls that do not have the big lock, so it is guarded by the table's lock, and the timer's function takes the big lock before any socket, as a packet does.

## The order

1. A call has a socket (it sleeps); a listener before its child.
2. The big lock, for a send or a question to the routes.
3. The spinlock in a socket; a listener's before its child's.
4. The lock of a queue of finished connections; `tcp_table_lock`; `sockets_lock`.
5. Wait queues, the heap.

A packet and the timer come with 2 held and go on to 3. A call has 1 and takes 2, never with 3 held. So nobody waits for the big lock with a socket's spinlock held.

## The steps

Each links both kernels and stands alone.

| Step | Commit | What changed |
|---|---|---|
| 1 | aa503fbbd | `sock_lock` itself |
| 2 | dcf34157e | holds and atomic counts, the tables under their locks |
| 3 | ee664f7c0 | a call takes its socket, a packet and the timer take the spinlock or leave their work; still under the big lock |
| 4 | 8acf239eb | the calls on streams leave the big lock, but for the close |

Three faults were met and repaired on the way.

* **A connect waited some three minutes in place of being refused** (b4933cf47, whose message says two), before this work too: its SYN went seven times more (`TCP_SYN_RETRIES`) before it gave up. The port it called had lost its listener, and the pair was still in TIME_WAIT there. The TIME_WAIT acknowledged the SYN with its own numbers, and a connection in SYN_SENT dropped that. Linux answers it with a reset, which ends the TIME_WAIT, and sends the SYN again two ticks later (`net/ipv4/tcp_input.c:6728-6745`). A listener that comes and goes under four callers hung on the kernels before the repair and ends in time after it.
* **A listener stopped by `shutdown` polled as if nothing had happened** (91f2cc5f0), a slip of step 3 that the lock checker's kernel found.
* **`readv` and `writev` looked their descriptor up twice**, once to choose the lock and once to work, so a `dup2` between the two gave a file of one kind the lock of another (8acf239eb).

## What the big lock still costs a stream

`bkl/calls` over the same load of 3.5 s, x86-64, 4 processors, before step 1 and after step 4. A hold is one take of the lock by the call.

| Call | Holds a call, before | after | us held a call, before | after |
|---|---:|---:|---:|---:|
| `accept`, `accept4` | 1.00 | 0 | 0.57, 0.70 | 0 |
| `setsockopt` | 1.00 | 0.15 | 0.49 | 0.07 |
| `readv` | 1.00 | 0.15 | 1.23 | 0.08 |
| `recvfrom` | 0.97 | 0.54 | 0.84 | 0.19 |
| `sendto` | 1.00 | 1.25 | 2.03 | 1.83 |
| `connect` | 1.00 | 1.00 | 4.51 | 4.18 |
| `close` | 1.00 | 1.00 | 1.95 | 2.16 |

Before, each sleep in a `recvfrom` or a `connect` took the lock once more at its end, 75,000 times in this load; after, none does. What a receive still holds is not its own: a segment that came while it had the socket, which it takes in at its end, and a datagram of the loopback device that its return delivers. Both went with the next step, below. The copies of a send and a receive are outside it now. A round trip of one byte takes 15.3 us and a stream runs at 754 MB/s, as before (15.3 and 767).

## The races

Each was forced once without its protection and once with it, by a throwaway kernel (`sockets/windows.py`) that opens a window at the place and, by a word on its line, leaves the protection out. The load is `sockets/socks.c`; each run lasts about a second.

| Race | Without | With |
|---|---|---|
| two `accept`s, and a child that joins the queue, 20 us inside the taking | general protection fault | 0 faults |
| a packet found its block and the block is closed or reset, 30 us in which others have the big lock | general protection fault | 0 faults |
| a packet for a socket whose reader is in the middle of a receive | wrong bytes in 12 streams within a second | 0 faults |
| two writers' vectors on one socket, each part a hold of its own | 15 of 2176 turns mixed | 0 of 2306 |
| a namespace that ends between the reading of a socket's `ns` and its use | 600 of 600 connects would use the freed record | read inside the bracket |

The last one breaks nothing that a program sees: for a loopback address the route question only compares the pointer. A receive onto the pages of a file on the disk while data arrives had no fault with the protection, and none without it in one run either, so it proves nothing by itself; the third row is the same race.

A card, its address and its link that go and come under connections through it, 161 times in a second, gave no fault. The card is a TUN whose reader gives each datagram back with its addresses exchanged.

All nine parts of the load ran once with 0 faults on the x86-64 kernel, on the i686 kernel and on the lock checker's kernel.

A sender whose peer closes with a reset may learn of it only by its own retransmission, 200 ms later: the reset carries the number the sender's last segment acknowledged and is dropped when more data has arrived before it. Linux 6.18.67 does the same, 21 times in 1.5 s of the same load.

The host tests that the change touches compile and link; of them only the two new rows were run, `test_send_owned` and the end of `test_syn_sent`.

## Packets without the big lock

`net_lock` was "interrupts off on this processor", and the big lock did the rest. Now it is a spinlock (cd7dc7fb6), taken once on a processor however its brackets nest, and one processor is in the stack at a time because of it.

* **An arrival takes no big lock.** This covers the threads and handlers of the RTL8168, the e1000, the RTL8139 and virtio, the timers of the network, and the loopback backlog, which `lo` and veth pairs send over. The wireless card's thread and vhost-net's keep the big lock for state of their own.
* **A call that sends on a stream takes none either.** It has its socket and enters a bracket.
* **What only calls change is changed under both locks**: interfaces, addresses, routes, rules. So a reader needs either, and a call that lists them under the big lock is as it was.
* **What a packet uses besides** has a lock of its own: the references of the control groups and what BPF programs run on (a51d59431).

The order is now the big lock, `net_lock`, the spinlock in a socket, a listener's before its child's, then the tables and the cards, then wait queues and the heap. Nobody waits for the big lock, sleeps or copies to or from the user inside a bracket.

### What a thread sends itself is there when the send returns

Linux's loopback runs the receive on the sender's own processor before the send returns (`drivers/net/loopback.c:69`, `kernel/softirq.c:402`), and so did ours. Under the big lock one processor drained the backlog and nobody else could look meanwhile. After cd7dc7fb6 a thread could return while another processor was still delivering what it had sent: in 11,200 tries of four threads, 4 datagrams, 25 connections and 674 bytes were not there for the receive or `accept` that followed.

Since 1864c6461 the return waits until the processor that drains has delivered all that was on the backlog when the thread came, and drains the rest itself if that one stops at its budget. The backlog counts what was put and what was delivered, so the wait ends as soon as it can. After it: 0 of 15,768 on x86-64, 0 of 16,230 on i686, 0 of 20,006 on the lock checker's kernel.

## Datagram, raw and packet sockets

The calls of UDP, raw and packet sockets, IPv4 and IPv6 alike, run under the socket's own lock and take no big lock (08cd9ecbe). Netlink stays under it.

* **A send copies the user's bytes first**, into a buffer with room for the header, and enters a bracket after that. Before, it copied into one buffer of UDP's inside the bracket, with interrupts off.
* **A receive takes the datagram off its queue inside a bracket and copies it outside.** Two readers of one socket take turns by its lock, so each gets a whole datagram and a peek sees one that stays.
* **A wait lets the socket go** and has one deadline, however often it wakes.

A fault that was there before: a receive or an `accept` with a time limit failed with EAGAIN after 0.1 ms when another reader took what had woken it. It now goes on waiting until its time (`socket_wait`).

## What both cost and give

Holds of the big lock for each call, by `bkl/calls`, the same load before and after, x86-64, 4 processors. A stream's are of cd7dc7fb6 and the kernel before it, a datagram's of 08cd9ecbe and cd7dc7fb6.

| Call | On a stream, before | after | On a datagram, before | after |
|---|---:|---:|---:|---:|
| `sendto` | 1.36 | 0 | 1.00 | 0 |
| `recvfrom` | 0.90 | 0 | 1.00 | 0 |
| `readv` | 0.22 | 0 | 1.00 | 0 |
| `writev` | 8.25 | 0 | 1.00 | 0 |
| `connect` | 1.00 | 0 | 1.00 | 0 |
| `shutdown` | 1.12 | 0 | 1.00 | 0 |
| `bind` | 2.00 | 0 | 1.00 | 0 |
| `close` | 1.00 | 1.00 | 1.00 | 1.00 |

The time spent waiting for the lock fell from 1735 to 76 ms in the load of streams and from 4345 to 1436 ms in that of datagrams, where the `close`s and the readers of `/proc` are left.

Times, in turn with the kernel before (4549e1b23) on a busy host, medians:

| | Before | After | Rounds |
|---|---:|---:|---:|
| Round trip of a byte, stream | 16.4 us | 16.6 us | 28 |
| Stream | 652 MB/s | 691 MB/s | 14 |
| Round trip of 1 byte, datagram | 15.8 us | 15.9 us | 6 |
| Round trip of 8000 bytes, datagram | 26.9 us | 26.1 us | 6 |

The quartiles of the first row are 16.0 and 16.9 before, 15.7 and 16.9 after: no difference that this host shows.

## What one lock for the stack costs

Threads that share nothing, each sending a byte to itself on a connection of its own, in bytes a millisecond for all of them together. Four processors, the middle of three rounds in turn.

| Threads | Before | After | Linux 6.18.67 |
|---:|---:|---:|---:|
| 1 | 421 | 427 | 171 |
| 2 | 346 | 449 | 342 |
| 4 | 301 | 297 | 674 |

One thread gets 2.5 times as much as on Linux. Four get less than one alone, where on Linux they get four times as much. So these steps took the stack off the big lock, where it held up everything else, and what is left to gain for the network itself is in splitting `net_lock`, which the third part does.

## The races of a packet

Each once with the lock and once without, a window of 30 us in the reader, by `sockets/ways.py`. With it nothing moved in any window, on x86-64, i686 and the lock checker's kernel, which reported nothing.

| What goes under a packet or a call | Windows with the lock, x86-64 | Without it, x86-64 | i686 |
|---|---:|---|---|
| a route | 16,384 | page fault | 1,134 of 4,096 moved |
| an added address | 4,096 | page fault | 45 of 4,096 moved |
| a card | 256 | page fault | page fault |
| a neighbour's address | 12,288 | 12,729 of some 16,384 moved | 5,681 of 12,288 moved |
| a datagram socket | 20,480 | 2,255 of 16,384 moved | page fault |
| a datagram that two readers take | 4,096 | 174 of 4,096 moved, wrong bytes, page fault | 502 of 8,192 moved, 15 wrong receives, page fault |

A buffer that another thread unmaps during a send or a receive gave no fault with the lock. It has no run without: on the kernel before, `munmap` and the call both held the big lock and could not meet.

The host tests that the changes touch compile and link. Only those with a new row were run, `socket_wake_hosttest`, `packet_hosttest` and `rtl8168_hosttest`, and pass.

## A look at the wired card that never slowed down

The timer of the RTL8168 ran 131 times a second on an idle machine. The look took any bit of the chip's status for a message that had been lost, and the chip sets one after every frame sent, "transmit descriptor unavailable", that the driver never asks a message for. So the next look came a millisecond later, until a frame arrived. Since 8c1716855 it goes by the sources that are enabled, as Linux's `rtl8169_interrupt` does. Proved on the driver's host model; the count on the LENOVO is still to be read.

`ath9k`'s look does not have this fault: on a card with messages it reads no status, only the rings.

## Packets beside each other

The design, written before its code on 24 December 2026, over the ninth system, f8c7f7197, which holds `later/net-paths`. The code is on `later/net-split`.

### Two brackets

`net_lock` stays what it is: in its bracket a processor has the stack to itself. Beside it comes a second one, `net_enter`, in which it has not.

* Each processor has a lock of its own, on a cache line of its own. `net_enter` takes that lock and no other. Nobody else wants it, so entering is one exchange on a line the processor already has.
* `net_lock` takes the locks of all processors in the order of their numbers, behind one lock for those who want them all. Whoever has them finds no packet under way anywhere.
* `net_unlock` ends either. Brackets nest on a processor as before.

A packet that enters so reads the interfaces, the addresses, the routes, the rules, the filters and the bound sockets, and takes nothing for it. A change has them to itself: it changes in place and frees at once.

Linux publishes a new copy of a route or an address, changes come one at a time under `rtnl_mutex` (`net/core/rtnetlink.c:76`), and the old copy is freed after a grace period of RCU. A bracket here has interrupts off from its start to its end, which is a read section of our RCU already. To take each processor's lock in turn is therefore that grace period, waited for before the change in place of after it. For the packet both are the same: it writes no line that another processor reads. The price is on the other side. A change stops every packet while it lasts, some microseconds, where Linux's stops none. For that the hundred or so places that change these records in place stay right as they are, and each kind of record can go over to copies later without a change in its readers. Linux has the same scheme where it changes in place: `percpu_down_write` (`kernel/locking/percpu-rwsem.c:227`), and the replacer of an iptables table, which waits on every processor's `xt_recseq` (`net/netfilter/x_tables.c:1455-1464`).

One thing must not be: a `net_lock` bracket inside a `net_enter` one. Two processors that did it at once would wait for each other for ever. So a path moves to `net_enter` only when all it can reach either reads, or has a lock of its own from the table below. Everything else stays in `net_lock` and is right without a change, since it still has the stack to itself. The lock checker's kernel stops at the first such nesting.

### What moves, and what stays

| Path | Bracket |
|---|---|
| a send and a receive of TCP and of UDP, TCP's timer | `net_enter` |
| a TCP segment or a UDP datagram that the loopback delivers | `net_enter` |
| any other delivery of the loopback: ICMP, fragments, a veth's frame | `net_lock` |
| the arrivals of a card, the timers of the other layers | `net_lock` |
| a change of an interface, an address, a route, a rule, a filter, a binding | `net_lock` |

Router advertisements, neighbour discovery and its timers change addresses and routes. They come by a card or a timer, so they have the stack to themselves.

### What a packet changes

| What | Guarded by | Linux 6.18.67 |
|---|---|---|
| the loopback backlog | one for each processor, with a lock | `softnet_data`, `backlog_lock_irq_save` (`net/core/dev.c:231`, `5381`) |
| `lo`'s counts, the stack's counts (`net_mib`) | one record for each processor, added up by who reads | `lstats` (`drivers/net/loopback.c:97`), `snmp_fold_field` (`net/ipv4/af_inet.c:1643`) |
| the segment TCP builds | a buffer for each processor; the checksum is taken where the bytes lie | the packet's own buffer |
| the search for a TCP block | a lock for each group of buckets | `inet_ehash_lockp` (`include/net/inet_hashtables.h:193`) |
| TCP's list, ports and deadlines | `tcp_table_lock`, as before | a lock for each bucket, timers of each socket |
| a datagram socket's queue and error | a lock in the socket | `sk_receive_queue.lock` (`net/ipv4/udp.c:1770`) |
| the bindings of UDP | nothing: changed under `net_lock` alone, found by port | `udp_hslot`, RCU (`include/net/udp.h:60`) |
| the identification of a datagram | with DF the processor's own count, without it one atomic count | `inet_id` (`include/net/ip.h:580`), `ip_idents_reserve` (`net/ipv4/route.c:470`) |
| a tracked connection | found under RCU; `ct_lock` for what enters and leaves the table, a lock in each flow for its state | `nf_conntrack_locks` (`net/netfilter/nf_conntrack_core.c:57`), `ct->lock` (`nf_conntrack_proto_tcp.c:1029`) |
| the counters of a filter's rule | a lock in each counter | one for each processor (`net/netfilter/nft_counter.c:46`) |
| the source port of a translated connection | free when chosen, and taken under `ct_lock`; the search begins at a random port, and the second of two packets that chose the same one is dropped and sent again | the same (`net/netfilter/nf_nat_core.c:649`) |
| all that is behind a card: neighbours, datagrams held for them, the frame, the driver | `net_link`, one lock, taken when a datagram leaves by a card | `HARD_TX_LOCK` (`net/core/dev.c:4885`), `neigh->lock` (`net/core/neighbour.c:1083`) |

Whoever is in a `net_lock` bracket needs none of these, since nobody else is in any bracket.

### The order

1. A call has a socket. It sleeps for it.
2. The big lock.
3. A bracket: the processor's own lock, or all of them.
4. The spinlock in a socket, a listener's before its child's.
5. `net_link`.
6. `tcp_table_lock`, then a bucket's lock or `sockets_lock`; `ct_lock`, then a flow's; a datagram queue's; a backlog's.
7. The cards' locks, wait queues, the heap.

Nobody waits for the big lock, sleeps or copies from or to the user inside a bracket, of either kind. Nobody holds a lock of row 6 while it gives a packet to a socket or to a card.

### Who frees when

| What | Goes |
|---|---|
| an interface, an address, a route, a rule, a set of filters, a binding | in a `net_lock` bracket, at once: no packet is under way, and none keeps a pointer from one bracket to the next |
| a socket, a TCP block | at the last hold, as before; a search takes its hold under the bucket's lock |
| a datagram on a backlog | with its delivery; one whose namespace or interface has ended is emptied where it lies and freed in its turn |
| a tracked connection | out of the table under `ct_lock`, and freed after a grace period, since a packet on another processor may have found it just before |

### What a thread sends itself

Each processor has a backlog, so a sender waits for no other processor's drain. What a thread puts there it still finds when its send returns: the thread keeps the number of the backlog it first put on in this call, puts the rest of the call there too, and drains that one on its return, on whatever processor it is by then. So the datagrams of one call stay in order. Only if the timer or an idle processor is in the middle of that same backlog does the return wait, as before.

### The steps

Each links both kernels and stands alone. The gain comes with the last, since a packet passes them all.

1. The two brackets, with every path still in `net_lock`; the functions that only read take `net_enter`.
2. What a packet writes: counts, buffers, identifications, the queue of a datagram socket, the buckets, `net_link`.
3. Connection tracking and the filters' counters.
4. A backlog for each processor.
5. TCP, UDP and their deliveries by the loopback go to `net_enter`.

| Step | Commit |
|---|---|
| 1 | 8d5a2de71 |
| 2 | 3bd780672 |
| 3 | 2ee6e5bff, and 152fda051 for the port of a translated connection |
| 4 | c9a045b46 |
| 5 | 6b8d2bae5 |
| the host tests | 381bbd540 |
| the comments, the Readmes and the manual pages | 6eb875237 |

### Its races, forced

Each once with its protection and once without, by `sockets/apart.py` and `sockets/races.sh`, with a window of 30 us at the place, or 300 for a card. The first count is of the windows, the second of those in which what the packet used changed. The first fourteen rows are of 6b8d2bae5, the last two of 152fda051.

| What meets a packet | Without, x86-64 | Without, i686 |
|---|---|---|
| a route that goes | 2 of 4, page fault | 14,021 of 24,576 |
| an address that goes | page fault | 257 of 12,288 |
| a card that goes | 80 of 256, a block freed twice | 91 of 256, a block freed twice |
| a neighbour that changes | 13,926 of 20,480 | 17,576 of 20,480 |
| a datagram socket that closes | 209 of 32,768 | 147 of 40,960 |
| another put on a datagram socket's queue | 63 of 256, heap broken | 131 of 2,048, heap broken |
| the end of the connection its segment is for | 9 of 1,024, a block freed twice | 4 of 1,024, a block freed twice |
| another frame in the same buffer | 27,131 of 40,960 | 28,821 of 40,960 |
| another flow on its way into conntrack's table | 2,270 of 4,096, page fault | 1,087 of 2,048, page fault |
| another packet of its flow | 389 of 40,960 | 449 of 40,960 |
| the end of the flow it found | 34 of 45,056 | 31 of 45,056 |
| another put on the backlog | the guest stands still | the guest stands still |
| another segment of its connection | 269 of 8,192, wrong bytes | 402 of 12,288, wrong bytes |
| a full accept queue, for which a packet ends its connection | 0 faults | 0 faults |
| another choice of the same port | 3 of 1,024, 3 connections a second late | 3 of 1,024, 3 connections a second late |
| another count by the same rule | 43,423 of 65,536, 21,286 datagrams counted of 67,986 | 43,707 of 65,536, 21,238 counted of 67,886 |

With the protection nothing changed in any window on x86-64, i686 and both lock checker's kernels, which reported nothing. The two exceptions are no faults. The accept queue moves by design, and its row is for the checker's kernels: without `socket_end`'s choice of bracket both stop with `net_lock inside net_enter`, and with it neither does. In the row of the port the window watches a bucket of the table, which another port may share: on the i686 checker's kernel it changed once in 2,048, and no connection was late.

The parts `e y o s c n q u` of the load ran on all four kernels of 6b8d2bae5 with 0 faults, `l` on the two checker's kernels, and `z`, connections that a rule translates and datagrams that one counts, on all four of 152fda051.

### What it gives

The measure of "What one lock for the stack costs", in a guest of four processors, on a host with a load of 62 on 32 threads. The middle of three rounds in turn; i686 had one.

| Threads | Before, f8c7f7197 | After, 6b8d2bae5 | Linux 6.18.67 | i686 before | i686 after |
|---:|---:|---:|---:|---:|---:|
| 1 | 285 | 333 | 152 | 269 | 209 |
| 2 | 288 | 585 | 305 | 170 | 372 |
| 4 | 199 | 1010 | 547 | 200 | 735 |

Four threads get three times what one gets, and in the three rounds 2.5 to 3.0 times. Linux gets 3.6 times from one that is half as fast.

### What was checked, and what it meets

* **Both kernels and the lock checker's two link** at 6eb875237. The two last commits change no code of the kernel, only its comments, so the runs above hold for them.
* **The host tests compile.** Of the 389 that are built for the machine they run on, 16 fail on the Mac, and the same 16 on f8c7f7197, for want of Linux's headers or an unpacked project; `vhost_net` and `virtio_console` are among them. Two have new rows and were run, and pass: `packet_hosttest`, a thread that changes its processor between two sends, and `conntrack_hosttest`, two packets that meet in the table and the choice of a port. No other was run.
* **The packet fuzzer links again.** It had not since the stack's timers left the tick, for want of their model. It was not run.
* **Not known:** its times and its answers on the LENOVO, and a card's traffic beside the loopback's on real hardware.
* **Joined since,** with `later/net-cards` over the eleventh system, as `later/net-join`. In the host tests' `bkltimer_host.c` a timer's work runs by `t->run()` for all three kinds, `bkl_timer_event`, `net_timer_event` and `net_timer_event_beside`, and the drain follows the last two. In `wlan_dev_hosttest.c` `ip_rx_ifindex` and `ip_rx_to_host` stay out, since both are now names for a processor's own record.
* **Code of another branch keeps its meaning,** since a `net_lock` bracket still has the stack to itself. What it must not do is take one inside `net_enter`, where the checker's kernel stops.

## The cards' threads, a socket's life and netlink

What still took the big lock after the packets had left it: the thread of the wireless card and that of vhost-net, the making and the close of a socket, three of its options, and netlink. The code is on `later/net-cards` and `later/net-join`.

### The wireless card

Two locks take the big lock's place, one for each half of the work.

* **The card's own, a spinlock.** It covers what a message's handler and a look share with the worker: the interrupts' enable, the rings and queues, the BlockAck sessions, the key cache and the counts. The table of what it covers is in the driver's Readme, beside ath9k's three. Two of those are one here, since a service of the rings needs both for all its work. The third, for the power state, has nothing to guard: only the worker wakes the chip or puts it to sleep, and only while its interrupts are off.
* **The stations', a mutex,** as cfg80211's `wiphy->mtx`. The worker holds it for each piece of work, and so does each request of nl80211, an interface's way up and down, a radio that comes or goes, and the suspend to idle. A holder may sleep, so it is taken before the big lock and never inside a bracket. A frame that arrives or leaves takes neither, only the queues' spinlocks and a bracket.

A frame sent as the station disconnects stayed in the queue for the next access point. It is kept out now.

### vhost-net

The device has three locks where it relied on one.

| Lock | Held | Linux's |
|---|---|---|
| `mutex` | across a request that changes the device, and across its last close | `dev->mutex` |
| `turn` | by the thread while it works on the device | the ring's `vq->mutex` |
| `lock`, a spinlock | for one frame's way through a ring | none: the ring's mutex covers it |

A request that takes the tap or the memory away changes the device under the spinlock, waits for the turn under way to end, and only then lets the thing go. A chain of more than 1024 descriptors is refused, as on Linux, since it is walked with interrupts off. Two faults around a tap whose network namespace ends were found by the readers and repaired after, in ee57b12e2 and b3afc4b7a, which `later/twelfth` has.

### The making and the close of a socket

A socket's last close waited for one thing: that no other processor was about to take a reference to it. A `fork`, a `dup` and a look from `/proc` find the socket in a table of descriptors, and since `later/file-ops` they take the reference under the lock of that table, or as holders of one. So the count cannot rise from nothing, and the last close needs nobody else.

The making of a socket took the lock for the control group of its process. It takes the group with a reference under `css_set_lock` now, so that the group's end waits.

SO_MARK and SO_PRIORITY ask for a right in the user namespace that owns the socket's network namespace, and SO_BINDTODEVICE reads a card's name. Each does it in a bracket, in which neither ends. `FIONBIO` left the lock with the descriptors, on `later/file-ops`.

### Netlink

A netlink socket has its lock like any other socket: its making, binding, name, options, receive, poll and close run under that and `net_lock`. A send does not take the socket, as Linux's `netlink_sendmsg` does not, so a thread that waits in a receive holds up no other's request.

The requests themselves stay under the big lock, where Linux has its RTNL. One that changes the configuration must come alone. One that lists a table reads it a bracket at a time, and must find it in the next bracket as it left it. A mutex of the configuration's own would do the same and is a step for later: the ioctls and `/proc` would have to take it too.

### Which runs still hold the lock

Each row of `bkl/tick` counts the runs of a timer, and it counted the network's too, which take no big lock. Nothing told the two apart. Since 0f47e4500 a fifth column, `held`, counts the runs that had it. A guest that is idle for ten seconds has 14 calls of `load`, 12 of them held. It has no card that is looked at, so `netdev` and `ath9k` have no call there; their count in an idle minute is to be read on the LENOVO.

### Its races, forced

A socket's, each once without its protection and once with it, by `sockets/closes.py` and `sockets/netlinks.py`, with a window of 30 us, or 300 for a card, on x86-64. The first count is of the windows, the second of those in which what is used after it changed.

| Between | and what ends or changes it | Without | With |
|---|---|---|---|
| the copy of a descriptor, and the reference to its socket | the last close | 5 of 2,048, in another run 18 | 0 of 2,048 |
| a socket's network namespace, and the user namespace that owns it | the namespace's end | general protection fault | 0 of 2,048 |
| a socket's card, and the card's name | the card's end | 65 of 512 | 0 of 1,024 |
| a process's control group, and the reference a socket takes | the group's removal | 731 of 4,096, then a processor stands still | 0 of 8,192 |
| a netlink socket's groups, and the first bind that keeps them | a join by another thread | 37 of 8,192, 40 joins lost | 0 of 8,192 |
| a uevent received, and its sender's port | another thread's receive on the socket | 24 of 16,384, 158 empty reads and wrong senders | 0 of 16,384 |
| two brackets of a list of the addresses | an address that comes or goes | 48 of 8,192, and 23 faults of the next row | 0 of 16,384 |
| the choice of a slot for the namespace a request acts in, and its taking | another request | 43 of 8,192, 13 answers from the wrong namespace | 0 of 8,192 |

The card's lock is proved on the driver's model, by `ath9k_smp_hosttest`: the worker on one processor and the messages or looks on the other, each stopped at register accesses in the middle of the other's work. With the lock 80 runs of 80 pass every check of the trial; without it the trial fails. The stations' mutex is proved by `sockets/wlstress.c`, radios that come and go under scans, sends and the radio switch: a kernel without the mutex panics, and with it all four kernels run 20 s and a new radio still works. vhost-net's locks have a host test, which fails for each of four kernels with one of them left out.

### What was checked

* **Both kernels and the lock checker's two link** at 02a9a9cb4.
* **All parts of the load `socks.c` ran on all four** with 0 faults and no report. Its parts `w`, `j` and `N` are new, for the rows above. `z` runs first or alone: it fills the table of 2,048 tracked connections, and a part after it that opens many waits for them to end, on the older kernels too.
* **Host tests:** at 7617cafe4 the 53 that either branch changed or that use the model of the timers, and at 02a9a9cb4 the 18 that its files touch. All pass.
* **By reading, for the join:** some 630 functions can run inside `net_enter`. None takes `net_lock`, sleeps, waits for the big lock or copies from or to the user, and each variable they write has a lock, is a processor's own, or is a count or flag that may be a little wrong.
* **Two faults found so and repaired.** `net_unlock` lowered its depth before it gave the locks back, so that an NMI in between whose record goes to netconsole would have given them back twice (f4e43798b, not forced). The close of a netlink socket took the stations' mutex inside a bracket (56f19c3de, reported by the lock checker).
* **Not checked:** the sixteen races of "Packets beside each other" again on the join, times, and 3a7084bbd to 02a9a9cb4 on the LENOVO.

## What is left

Under the big lock:

* A netlink request, for the reason above, and the close of a netlink socket that a family of generic netlink or a registered protocol follows, or that is in a network namespace other than the first.
* `sendfile`, and `splice` between a pipe and a socket.
* SO_ATTACH_BPF, for the program's reference, and the kernel's own ping.
* The changes of routes, addresses, interfaces and rules, beside `net_lock`.

Under `net_lock`, with the stack to one processor and every other packet waiting:

* What arrives by a card, and the timers of ARP, neighbour discovery and fragments. A card with one queue is polled by one processor at a time anyway, and its driver holds one bracket over a batch, so two cards wait for each other and a card's batch holds up the loopback.
* ICMP, fragments, raw sockets and a veth's frames.
* The binding, connecting and closing of a datagram socket, the close of a listener, and every change of an interface, an address, a route, a rule or a filter.
