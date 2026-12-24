# Unix sockets: whose lock covers what

The part of 94-7 of [plan.md](plan.md) that is `rach2/sys/ipc/unix.c` (#6913), written on 23 December 2026 and read beside Linux 6.18.67. The code is on `later/unix-sockets`, d96456a39: nine commits over 12771561b up to f417373b1, then joined with the seventh system, `later/seventh` 39723e030. It is not installed. Where no file is named, a line of Linux is of `net/unix/af_unix.c` and a line of ours of `unix.c` at that commit.

* **Little of the big lock was left here.** A client's connection, with a descriptor sent over it, took the lock four times, for 0.9 us in all. It takes it three times now and for as long, since the walk of the path is most of it. What is left goes with branches that are already written.
* **The same fault stood in its place, smaller:** one lock over one list of all sockets of the machine, which every new socket, bind, connect and received datagram walked. Beside 1000 idle sockets a datagram and its receive take 0.53 us in place of 6.6, and a connection by name 1.8 in place of 13.9.
* **Four faults came up on the way and are repaired:** a name refused although a new socket had it, sockets that nobody could reach and nothing freed, a close that returned too early, and the record of a descriptor read after its end.
* **Nothing here touches a disk.** A bind to a path makes its file as before.

## The count

Holds of the big lock for one call and the time held, by [unixcount.c](unix-sockets/unixcount.c), 1000 calls of each, before at 12771561b and after at 9141a44c0. The task's later commits change no row.

| Call | Before | After | What takes it still |
|---|---:|---:|---|
| `socket` | 1, 39 ns | 1, 44 ns | the inode number |
| `socketpair` | 2, 82 ns | 2, 93 ns | the same, twice |
| `connect` to an abstract name | 1, 49 ns | 1, 43 ns | the inode number of the new end |
| `connect` to a path | 2, 415 ns | 2, 479 ns | the same, and the walk |
| `bind` to a path | 3, 2129 ns | 3, 2211 ns | the walk and the new file |
| `bind` to an abstract name, `accept`, `poll`, `SO_PEERCRED` | 0 | 0 | |
| `sendmsg` and `recvmsg` of bytes, all three types | 0 | 0 | |
| `recvmsg` of a file, a memfd, a device or a TCP socket | 1, 81 ns | 0 | |
| `recvmsg` of one of the first three without room for it, which closes it | 1, 75 ns | 0 | |
| `close` with one of the first three on the queue | 1, 40 ns | 0 | |
| `sendmsg` of a TCP socket, and its close in flight | 1, 33 ns | 1, 35 ns | that socket's count |
| a send to a peer that has closed, with its SIGPIPE | 1, 45 ns | 0 | |
| `close` of a socket bound to a path | 1, 73 ns | 1, 67 ns | the release of the file |
| a receive that a signal ends | 1, 250 ns | 1, 240 ns | the question whether a signal waits |

A pipe, an eventfd or another Unix socket travelled without the big lock before.

The seventh system takes more away. At d96456a39 a `bind` to a path takes the lock twice, for 894 ns, and the `close` of a socket bound to one not at all. The other rows keep their number of holds.

## What each lock guards

| What | Linux | Ours |
|---|---|---|
| state, peer, options and name of a socket | `unix_state_lock` | `state_lock` |
| its queue | `sk_receive_queue.lock` | `queue_lock` |
| one receive at a time, across the copy to the user | `iolock` (2617) | `iolock` |
| one bind at a time, across the walk | `bindlock` (1415) | `bindlock` |
| the tables of sockets | a lock for each bucket (210, 215) | the same |
| descriptors in flight | `unix_gc_lock` (`garbage.c:203`) | `flight_lock` |

Ours are taken in this order: `bindlock` or `iolock`, one bucket, `state_lock`, `queue_lock`, `flight_lock`, a wait queue's. `lock_sock` and our `sock_lock` ([sockets.md](sockets.md)) have no part in it, there or here.

**Two peers.** Two sockets are locked in the order of their addresses (`unix_state_double_lock`, 1512; `state_pair`, 413). The new end of a connection comes third, since nobody else can reach it yet. A socket has a count of its peer, so the record of a peer outlives its end.

**A name can lead to a socket that ends before its lock is taken.** Linux finds it marked dead and searches again (1573, 1713, 2227). Ours refused the call, though another socket had the name by then. Now a socket leaves the tables before it is marked closed (`unix_release`, 1383; Linux 673), and a connect or a datagram that finds it closed searches again, which cannot find the same one.

**A writer that waits for room at a datagram socket** sleeps on a queue of the receiver's, and a poll that found no room leaves a record there (`full_join`, 1255), as on Linux's `peer_wait` (499 to 571). Before, each datagram received walked all sockets of the machine to find the writers.

## The names

Linux has a table in each network namespace, by the hash of an abstract name, of a socket file's inode, or of the socket's own address while it has no name (199 to 226), and one for the whole machine of those bound to a path (116, 407). A bind moves a socket from one bucket to another and takes both locks (228).

Ours are two tables of 256 buckets. `sock_table` has every socket by its own inode number, against which a new number is checked. `name_table` has the bound ones, by the hash of an abstract name and its type, or by the inode number of the socket file. So a bind takes the lock of one bucket, and looks for the name and enters it in one hold (`bind_abstract`, 1883). No call has two buckets.

A path is walked like any other. The hold on its file is kept until the bucket has been searched (`lookup`, 1826; Linux 1212 to 1280), since the inode number may be another file's afterwards.

## Descriptors in flight

* **Each is on one list, `flights`, from the send that takes it to the table that gets it.** Linux needs no such list, since a file counts its holders. Ours is asked by the KRFFS root, which moves a file that grows in memory and frees a removed one with its last holder. A descriptor of that root is the only one that still moves under the big lock (`flight_moving`, 861).
* **A receive fills the slot in one hold of the table's lock** (`put_rights`, 3681). Before, it let the description go that had reserved the slot and then filled it, and a walk of the tables in between could read the one let go. This was found by reading and not forced.
* **A close leads to closes,** since a queue may have the last descriptor of another socket, and that one's queue of a third. The outermost call of a thread closes them in a loop (`reap`, 1069), as Linux's `fput` leaves each to the end of the thread's call. Before, one thread closed those of all, and the others returned with the descriptors on their own queues still open.
* A user may have any number in flight, where Linux refuses one without privilege more than RLIMIT_NOFILE (1960 to 1972). That is as before.

## How a circle is found

Two sockets that were sent over each other and then closed have their only descriptors on each other's queues. No call can receive them. Ours stayed for good, with every file sent beside them.

**Linux keeps a graph.** Each socket in flight is a vertex, with an edge to the socket whose queue has it (`unix_add_edge`, `garbage.c:154`), or to the listener while that one waits for its accept (113). A search finds the parts whose sockets all lead to each other, by Tarjan's algorithm (451). A part is dead when no edge leaves it and no file in it has more holders than edges (339). The end of any socket starts the search while a socket is in flight (747), and so does a send past 16,000 of them (`garbage.c:649`). It runs in a work queue, and not at all while the graph is known to have no cycle (614).

**Ours asks what is alive** (`circles`, 991). A socket is, when its description has more holders than there are copies of it on queues, and so is every socket that the queue of a live one carries. The rest is dead, and its messages are freed. That needs a count for each socket and a list of those that carry one, and no graph. The search starts where Linux's does, but in the call itself, so that the circle is gone when the close returns.

**What it costs.** One hold of `flight_lock` with interrupts off, some 9 ns for each socket on a queue: 28 us beside 3,036 of them, so 0.15 ms at Linux's 16,000, by calculation. It is made only while a socket that carries one is itself on queues alone. Otherwise a close beside those 3,036 takes the 0.3 us it takes beside none ([unixsearch.c](unix-sockets/unixsearch.c)).

## The races

Each was forced once, by [unixrace.c](unix-sockets/unixrace.c) on a kernel in which a thread stops for 60 ms at the place it is named for ([holds.py](unix-sockets/holds.py)), while the other end closes.

| Race | Without the repair | With it |
|---|---|---|
| a listener ends beside a connect, and another socket takes its name | refused | connected to the other |
| a receiver ends beside a datagram, and another takes its name | refused | received by the other |
| a peer ends beside a send, beside a receive, and while a send has a descriptor; a sender ends while a receive has one | right | right |
| two sockets sent over each other and closed; one on its own queue; a listener on the queue of its own connection | stay for good | gone at the next end of a socket |
| the first of these circles, while a third socket's queue leads to it | whole | whole, and gone after that |
| 20,000 circles without the end of a socket | not run | at most 16,002 sockets at a time |
| a search beside a peek, and beside an accept | no search | right |
| a close beside another thread's slow one, at 8046383c9 | returned with the pipe on its queue open | the pipe has ended |
| a search beside the end of a circle that another search found, at 0fabaa675 | a live socket lost its message, and the guest hung | right |
| eight threads that make, bind, connect, send, receive and close, 1.5 s | not run | no socket left |

The last but one was a fault of this branch and never of master. The one above it is master's way of closing, forced on this branch.

* The lock checker's kernel ran the races at 0a70dfc2f, and the count and [the full receivers](unix-sockets/unixfull.c) at 8046383c9: no report.
* The i686 kernel ran the three once at 0a70dfc2f. The races come out the same, and each call takes the big lock as often as on x86-64.
* Joined with the seventh system, at d96456a39, the races came out right once more on x86-64, on i686 and in the lock checker's kernel, which ran the count too and had no report.
* **No suite was run, by the task's rules.** The host test of `unix.c` follows the change and compiles, and was not run either.

## The times

Nanoseconds, before at 12771561b and after at 9141a44c0, one run of each within the same minute, in a guest with 8 processors.

| | Before | After | Before, 1000 idle | After, 1000 idle |
|---|---:|---:|---:|---:|
| a datagram and its receive | 471 | 445 | 6638 | 530 |
| the same on a stream | 473 | 458 | 551 | 535 |
| `socket` and `close` | 601 | 598 | 6561 | 618 |
| the same with a `bind` to an abstract name | 861 | 783 | 12714 | 873 |
| `connect` and `accept` by an abstract name, and the closes | 1698 | 1579 | 13916 | 1751 |
| the same by a path | 2134 | 2049 | 14652 | 2239 |
| eight threads, each a datagram and its receive | 5012 | 2746 | 68835 | 2526 |
| eight processes, each `socket` and `close` | 3898 | 2237 | | |

* Four writers that poll one full receiver bring it 80,000 datagrams in 316 ms in place of 619.
* **Eight threads of one process that make and close sockets show nothing.** A round took them 6.5 to 10.8 us before and 6.5 to 13.2 after, from run to run. Four of five samples of the kernel's profile wait there for the lock of the descriptor table that they share, before and after. That lock is 94-6.1's.

[unixpairs.c](unix-sockets/unixpairs.c), [unixnames.c](unix-sockets/unixnames.c) and [unixmake.c](unix-sockets/unixmake.c) make the table again: `build.sh OUT SOURCE` links a program, and `guest.sh KERNEL PROGRAM LOG` runs it in a guest that powers off.

## The wake for room

Added on 24 December (#6926), after a restart of the LENOVO on the thirteenth install took 175 s in place of 2.

**c47c26293 took an edge away that programs wait for.** With it a receive woke the senders only when it found the queue full, which spares a wake for each message. But after a message with a descriptor `dbus-broker` 37 sends nothing more until its edge-triggered epoll says EPOLLOUT and SIOCOUTQ is 0 (`socket_dispatch_write`). Linux says it whenever a message has been received whole and at most a quarter of the sender's buffer is still in use (`unix_write_space`, 597). Without it the bus stood still with its queue empty, at a power-off and at a sign-in.

**The repair, 953806c09 on `later/unix-room-edge`, tells the two apart** (`wake_writers`). A thread asleep in a send is woken only when the queue was full. An epoll is told of each message received whole (`wq_wake_pollers` in `wait_queue.c`). It is meant for the fifteenth system; the fourteenth takes c47c26293 back.

Whether the epoll says EPOLLOUT once the peer has received the one message on the queue, by [unixedge.c](unix-sockets/unixedge.c):

| | Stream | Packets | Datagrams |
|---|---|---|---|
| Linux 6.18 | yes | yes | yes |
| the twelfth, 728ef883d329 | yes | yes | no |
| the thirteenth, 0838f347a7b2 | no | no | no |
| the repair, on x86-64, on i686 and in the lock checker's kernel | yes | yes | no |

* The datagrams' "no" came with efa469d3a, in the ninth system. The seventh still said it to a sender that is connected.
* The guest that stood still over 120 s at its power-off takes 1.4 s with the repair, and 1.3 s with c47c26293 taken back (loop s, each once).
* The lock checker had no report. The host test of `unix.c` has a row for the edge, which fails on c47c26293.

A request of 100 bytes and its answer on a stream, client and server each on a processor of its own, by [unixtrips.c](unix-sockets/unixtrips.c). The median of 8 rounds of 60,000, in two guests of each kernel, the kernels in turn:

| | The server sleeps in an epoll | The server sleeps in the receive |
|---|---:|---:|
| the twelfth | 12.3 us | 12.2 us |
| the thirteenth | 12.8 us | 12.8 us |
| the repair | 12.5 us | 12.7 us |

The client sleeps once a trip on all three. So neither c47c26293 nor the repair makes such a trip shorter. A first run gave the twelfth 16.3 and 13.7 us, on a busier host, and did not repeat.

### The other wakes, beside Linux

[wakes.c](unix-sockets/wakes.c) asks an edge-triggered epoll, and a poll that sleeps, 73 questions of pipes, eventfd, epoll, timerfd, signalfd, inotify, pseudo-terminals, Unix datagrams, UDP, TCP, netlink and pidfds. It ran on Linux 6.18, on the seventh system, 39723e030, and on the fourteenth, 6f41557f5, on 24 December 2026, each once. Where the fourteenth's answer differs:

| Question | Linux | the seventh | the fourteenth |
|---|---|---|---|
| a datagram is received, the queue was never full, the sender is connected | EPOLLOUT | EPOLLOUT | nothing |
| all datagrams are received after a send by name failed with EAGAIN | EPOLLOUT | nothing | nothing |
| a pipe that was not full is read | nothing | EPOLLOUT | EPOLLOUT |
| the slave of a pseudo-terminal closes, the master's epoll | EPOLLOUT, EPOLLHUP | EPOLLIN too | EPOLLIN too |

The first cannot stop a program that waits as `dbus-broker` does, since SIOCOUTQ of a datagram socket is 0 here. The second can: a program that sends by name, gets EAGAIN and waits at an edge-triggered epoll for room is never told of it. The seventh also left out the edge when a signalfd's mask takes in a signal that waits already, which 4ba274ce5 repaired.

**bdbba0e64 on `later/dgram-edge` repairs both datagram rows, for the fifteenth.** Linux charges a datagram to its sender's buffer and tells the sender's pollers whenever the message is freed (`sock_wfree`, `unix_write_space`). Here the message now holds its sender by a reference and does the same (`sender_put`), so nothing is searched for. Also as on Linux:

* A send that a queue full of others' messages refuses gives the sender by name its edge at once, since its own message is freed there.
* A sender with more than a quarter of its buffer on queues is not told. Without that rule one that filled a queue itself had each refusal for an edge, and would have sent again and again until the queue drained.
* A thread asleep in a receive on the sender's socket sleeps on.

[dgedge.c](unix-sockets/dgedge.c) asks 26 questions about it, thirteen of a connected sender and thirteen of one by name. The fourteenth differs from Linux 6.18 in twelve of them. The repair differs in one, on x86-64, on i686 and in the lock checker's kernel, which had no report: a connected sender that filled the queue is told at the first receive, where Linux waits until a quarter is left.

A datagram and its receive beside 1000 idle sockets take 0.54 us before and 0.53 after, without the idle ones 0.44 and 0.42: the medians of four rounds of [unixpairs.c](unix-sockets/unixpairs.c), the two kernels in turn, on a busy host.

## What is left under the big lock

| What | Where | Goes with |
|---|---|---|
| the inode number of a new socket, and the count of a TCP socket in flight | `unix_alloc`, 701; `flight_hold`, 824 | `later/sockets`, ee664f7c0: both have locks of their own there |
| the walk of a path | `lookup`, 1826; `bind_name`, 1990 | `later/one-walk`, 19f17a950 |
| credentials outside the first namespaces | `cred_seen`, 785; `get_cred`, 2858 | `later/held-counts`, 9c1f8bf21 |
| a pidfd for the peer | 2645 to 2658 | `later/file-ops`, f1be2759d |
| the question whether a signal waits | `unix_signal_pending`, 1459 | 94-9.1 |
| a descriptor of the KRFFS root in flight | `flight_moving`, 861 | 94-9.9 |

## Where to go on

The code is whole as it stands, and a second loop has not read it. When the branches are joined:

1. With `later/sockets` and `later/one-walk`, the pairs of `bkl_enter` and `bkl_exit` around the first two rows go. Git reports no conflict there, so they have to be looked for.
2. With `later/process-list`, `broken_pipe` conflicts. Take the `cred->ruid` of that branch and leave its `bkl_enter` out: the `bkl_exit` that ended it is gone here, so the big lock would stay taken.
3. Row 10 of the order of locks in `proc/Readme.md` conflicts with `later/sockets`, `later/held-counts`, `later/file-ops` and `later/process-list`, as it does for the seventh system without this branch, since each changes a part of that one line.
