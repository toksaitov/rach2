# Poll and an empty receive of a TCP socket without the big lock

Task 6856 carries out the plan of [start-faults.md](start-faults.md), "Cost of the socket calls". A poll of a TCP socket and a receive that finds it empty each took the big lock once per call. Both now read one word of the socket and take no lock. The code is on `later/tcp-ready`, four commits from 58310f9c65: 03130e1d3 the poll, 20faca0df the receive, 63da9c8a9 and 8e3ee75d8 the race test. It is in no install. A second reader has read it ("The second reading", below). Its own changes apply to `later/volume-study` without a conflict.

## The word

`ready` in `struct socket` holds the whole poll answer of a stream, POLLIN, POLLRDHUP, POLLOUT, POLLHUP and POLLERR, and SOCK_READY_EMPTY, set where a receive would find nothing and wait. `stream_ready` computes it from the socket and its control block by the rules `socket_poll` had, and `socket_publish` alone stores it, with the big lock and `net_lock` held. A reader loads it once. It stays valid when the control block goes, since it is the socket's own.

The plan asked for a record with a lock of its own. One aligned 32-bit word needs none: a reader sees the answer before a change or the one after it, never parts of both. So there is no new lock to order against the queue's or epoll's.

Two rules keep it right:

* A change of anything the word is made of and its publish are in one `net_lock` bracket, so that the receive path, which runs with interrupts off, cannot publish between them and be overwritten by an older answer.
* The publish comes before the wake.

A wake is not lost, because each side stores and then looks. The waker stores the word, then takes the wait queue's lock, a locked instruction. A poller puts its record on the queue, makes a full barrier (`wq_poll_add`, `wq_entry_add`), then loads the word. Either the poller sees the new word or the wake finds its record. Linux pairs `sock_poll_wait` with `skwq_has_sleeper` for the same reason (`include/net/sock.h`).

The descriptor's hold (`fd_get`) keeps the socket for the call, and `fd_release_objects` takes a file out of every epoll set before it closes the socket. A socket's type is fixed when it is made.

## Who publishes

All of these hold the big lock and `net_lock`. The last column is what Linux 6.12's `tcp_poll` reads for the same change (`net/ipv4/tcp.c`).

| Change | Published by | Wake that follows | `tcp_poll` reads |
| --- | --- | --- | --- |
| A socket is made | `socket_alloc` | none; nobody has it yet | `sk_state` TCP_CLOSE |
| listen(2) | `tcp_listen`, then `do_listen` once `listening` is set | none | `inet_csk_listen_poll` |
| A SYN makes a half-open connection | `tcp_rx_addr` | none; no descriptor yet | the request socket is not polled |
| A connection is queued on its listener | `socket_tcp_accept`, the connection and then the listener | all waiters of the listener | the accept queue |
| accept(2) takes it | `do_accept`, the listener; the connection's own word does not change | none; less is ready | the accept queue |
| A listener stops or drops its queue | `tcp_shutdown`, `socket_tcp_forget_queue`, `tcp_forget_queued` | the caller's | `sk_state` |
| connect(2) begins | `tcp_connect` | none | `sk_state` TCP_SYN_SENT |
| The handshake ends | `socket_tcp_connected` | all waiters | `sk_state`, write space |
| Bytes arrive in order | `socket_tcp_deliver` | WQ_DATA | `tcp_stream_is_readable` |
| A hole is filled | `socket_tcp_release` | WQ_DATA | the same |
| A receive takes bytes | `recv_ring_drop` | none; less is ready | the same |
| A send fills the ring | `tcp_send` | none; less is ready | `__sk_stream_is_writeable` |
| An acknowledgement frees it | `socket_tcp_writable` | WQ_ROOM | the same |
| SO_SNDBUF changes the room | `sock_value_set` | all waiters, as before | the same |
| The peer's FIN | `socket_tcp_fin` | all waiters | `sk_shutdown` RCV_SHUTDOWN |
| A reset, a time-out, an ICMP error | the closing path, through `socket_tcp_connected` or `socket_tcp_fin` | all waiters | `sk_err`, `sk_shutdown`, `sk_state` |
| shutdown(2) | `tcp_shutdown`, or `tcp_disconnect` in SYN_SENT | the caller's | `sk_shutdown` |
| An error is given to a caller | `tcp_dead_error`, `socket_dgram_error`, `connect_wait`, SO_ERROR in `sock_int_get` | none; less is ready | `sk_err` |

The other state changes, FIN_WAIT_1 to FIN_WAIT_2 or CLOSING and SYN_SENT to SYN_RCVD, leave the word as it is. A close has no poller left.

The audit found one window in the old code. listen(2) set `listening` after `tcp_listen` had already let connections in, outside the bracket, so that a connection could be queued before the socket counted as a listener; both are in one now.

Linux reads its fields one by one, so a poll there may see a reset's POLLERR before its POLLHUP. On Rach2 the answer comes whole. What the answers are has not changed, the send room that gives POLLOUT among them: any free byte here, about a third of the buffer on Linux.

## What stays under the lock

* `recv`, `recvfrom` without an address and `read` take the short way, when MSG_DONTWAIT or O_NONBLOCK is set, the socket is empty, and the length and the buffer's range pass the checks the full call makes. The answer is EAGAIN.
* `recvmsg`, `recvmmsg`, `readv` and `recvfrom` with an address go the old way, and so does every receive that finds bytes, an end or an error, or that may wait.
* Datagram, raw, packet, netlink and Unix sockets are as they were.

## The race test

[tcpreadymusl](../../tests/Readme.md) is on the code's branch. Two pairs of threads on four processors play rounds in which one change ends one wait, with delays that move the change across the wait. A lost wake is a round that never ends. It passes on Linux 6.18.58, on the host itself.

Each guest had four processors and 512 MiB under KVM in the testing host's WSL, and a root of the one program.

| Kernel | i686 | x86-64 |
| --- | --- | --- |
| 58310f9c65, before | passed | passed |
| `later/tcp-ready` | passed, 8 times the rounds | passed, 8 times the rounds |
| The same with the lock checker | passed, 8 times the rounds | passed, 8 times the rounds |
| Data's wake before its publish | hung in `poll` | hung in `poll` |
| The listener's wake before its publish | not run | hung in `conn` |
| The FIN's wake before its publish | not run | hung in `conn` |
| The send room's wake before its publish | not run | passed |

In the first row that hung, the byte was queued, a new poll of the socket said POLLIN, and the waiter slept: the lost wake itself. The last row is the test's limit. One read brings several acknowledgements, each with a wake, so the next one covers a wake lost before it. The order there rests on the reading above.

The lock-checking kernel also compares the word of every stream with its state on each tick of the TCP timer and panics when they differ (`socket_ready_check`). It never did.

## The price

[socket-calls.c](start-faults/socket-calls.c), the program of the plan, 300000 iterations a run. The two kernels took turns, five each, three runs a turn, in guests as above, from 06:04 to 06:05 UTC+6 on December 23, one guest of each architecture at a time. The host's one-minute load was 23 at the end, from other accounts. The figures are medians of 15 runs in microseconds an iteration; a pair is two calls. [price.tsv](tcp-ready/price.tsv) has every run.

| Architecture | Other threads | Iteration | Elapsed before | Elapsed after | System before | System after |
| --- | ---: | --- | ---: | ---: | ---: | ---: |
| x86-64 | 0 | poll | 0.459 | 0.388 | 0.440 | 0.347 |
| x86-64 | 0 | recvfrom | 0.174 | 0.065 | 0.147 | 0.040 |
| x86-64 | 0 | pair | 0.661 | 0.437 | 0.613 | 0.387 |
| x86-64 | 3 | poll | 1.753 | 0.487 | 1.693 | 0.440 |
| x86-64 | 3 | recvfrom | 1.469 | 0.104 | 1.453 | 0.067 |
| x86-64 | 3 | pair | 3.478 | 0.575 | 3.387 | 0.507 |
| i686 | 0 | poll | 0.858 | 0.750 | 0.773 | 0.680 |
| i686 | 0 | recvfrom | 0.316 | 0.166 | 0.213 | 0.093 |
| i686 | 0 | pair | 1.197 | 0.907 | 1.067 | 0.773 |
| i686 | 3 | poll | 2.578 | 0.933 | 2.440 | 0.840 |
| i686 | 3 | recvfrom | 1.947 | 0.219 | 1.840 | 0.147 |
| i686 | 3 | pair | 4.362 | 1.129 | 4.147 | 0.947 |

Beside three threads that make other calls, a pair costs a sixth of what it did on x86-64 and a quarter on i686. The old kernel's figure is twice the plan's 1.634, since the host was busier; the plan's Linux row, 1.049 elapsed and 0.697 system, is from that quieter hour and is no comparison with these.

`bkl/calls` over one more run of 300000 pairs, with `rach2.cycleaccount`:

| Architecture | Other threads | Call | Holds before | Wait before, us a call | Holds after |
| --- | ---: | --- | ---: | ---: | ---: |
| x86-64 | 0 | poll | 300000 | 0.001 | 0 |
| x86-64 | 0 | recvfrom | 300000 | 0.000 | 0 |
| x86-64 | 3 | poll | 300000 | 1.670 | 0 |
| x86-64 | 3 | recvfrom | 300000 | 1.296 | 0 |
| i686 | 0 | poll | 300000 | 0.001 | 0 |
| i686 | 0 | recvfrom | 300000 | 0.000 | 0 |
| i686 | 3 | poll | 300000 | 1.838 | 0 |
| i686 | 3 | recvfrom | 300000 | 1.761 | 0 |

## What was checked

All of it on the testing host, in WSL, on December 23.

* Both kernels and both lock-checking kernels link.
* `tests/run`, under KVM, on i686 and x86-64: the cases `sockettest`, `pollprobe`, `sockoptmusl`, `sockflagmusl`, `epollmusl`, `pselectmusl`, `unixmusl`, `splicesockmusl`, `tcpreadymusl`, `netnsmusl`, `vpnmusl`, `pidfdmusl`, `timerfdmusl` and `threadmusl` of `default`, and `udptest` and `tcptest` of `socket`. All passed. After the test's last change `tcpreadymusl` and `epollmusl` passed again.
* The lock-checking kernels, i686 and x86-64: `tcpreadymusl`, `pollmusl`, `sockflagmusl`, `sockoptmusl`, `pselectmusl`, `splicesockmusl`, `unixmusl`, `epollmusl` and `wakemusl`; and `tcpwholemusl`, which checks every byte of eight streams with blocking, polled and edge-triggered ends, once with signals, forks and buffers of random size and once with a backlog of 8 datagrams, so that the loopback drops some. All passed, and the checker reported nothing.
* Nine host tests of the network, epoll and the system calls.

Not checked: the LENOVO, a real network card, IPv6 streams but for what the named cases do, a one-shot epoll interest in a race, a connect(2) that races its SO_ERROR, and a start of Firefox, whose share of these calls the plan gives. No full suite and no review ran.

## The second reading

Task 6868 read the whole kernel diff on December 23, on the testing host, and found nothing in the code to change. It corrected two cells of the table above, accept(2)'s and SO_SNDBUF's.

* Every store to what `stream_ready` reads was looked up in the network stack and the system calls. Each is followed by a publish before its bracket ends, or leaves the word as it is, or belongs to a socket no descriptor names.
* A reader touches the socket and never the control block, so a reset, a disconnect or a TIME_WAIT that ends frees nothing under it. The last close of a socket waits for the descriptor's hold, and takes the big lock, which the waker has until its wake is done: a poller that sees the new word early cannot free the queue the wake is about to take.
* An EPOLL_CTL_MOD that arms a one-shot registration again needs no barrier of its own. It writes the events under the set's lock, which a wake takes after the word is stored, so either the wake finds the new events or the look after the lock finds the new word.
* Two answers differ from before, and both are Linux's. A look may see the word before its wake comes, so an edge-triggered set may report one arrival twice. A set that holds a TCP socket is now asked when it is polled itself, where one on its ready list used to count as ready unasked.

`later/tcp-ready`, `later/start-speed` (0fd8793af) and `later/open-locks` (fb3e62e48) merge without a conflict. `syscall_fs.c` is the one kernel file two of them change, in different functions, and no lock or word is shared. The merge was pushed nowhere. Its two kernels and its two lock-checking kernels link, and each ran in one guest of four processors and 512 MiB under KVM:

* A program put a TCP socket in 47 states and asked poll, select, epoll (level, edge, one-shot and nested), io_uring's POLL_ADD and ten receives in each. The 107 lines it prints are the same from 58310f9c65 and from the merge, on i686 and x86-64, and from the lock-checking kernels.
* `tcpreadymusl` passed, 4 times the rounds on the two kernels and twice on the lock-checking ones, which reported nothing.

Not checked: the LENOVO, a real network card, IPv6, the host tests of the merge, and any suite.
