# Interfaces, their configuration and copies without the big lock

What was left of 94-7 in [the plan](plan.md), parts 4 to 7 (#6935), after [sockets.md](sockets.md). Written on 24 December 2026 and read beside Linux 6.18.67. The code is on `later/net-devices`, 6e38c4c4a2 to e3c1040af5, over `later/proc-files` aff4213b9f. It has run in guests alone: not on the LENOVO, and nothing is installed.

* **An interface that a look-up found is held by a count, and its end waits for the count**, as Linux's `dev_hold` and `netdev_wait_allrefs`.
* **The interfaces, addresses, routes, neighbours, rules and settings change under one mutex**, as under Linux's `rtnl_mutex`. A netlink request, an interface ioctl and the end of a network namespace take it in place of the big lock.
* **`/sys/class/net`, `/proc/sys/net`, `/proc/net/dev`, `arp`, `stat/arp_cache` and `wireless` take no big lock**, to read or, for the settings, to write.
* **`sendfile` and `splice` take it only for an end whose own read or write would.** A pipe, a socket and an ordinary file need none.
* **The bridge was small**: it needed nothing past the mutex.
* **Three races were forced** in a guest. Each goes wrong without its protection, and none did with it.
* **A fault in the kernel's log was found and repaired**: it ran a kernel stack out.

## What guards what

| What | Linux | Ours |
|---|---|---|
| a change of an interface, address, route, neighbour, rule or setting | `rtnl_mutex` | `net_config_lock`, a mutex, and `net_lock` for the moment a packet could see it |
| what a request found by a name, an index or a process's namespace | `rtnl_mutex`, to its answer | the same mutex, to its answer |
| an interface that a reader found | RCU, or `dev_hold` | a bracket of `net_enter`, or `netdev_hold` |
| the end of an interface | `synchronize_net`, then `netdev_wait_allrefs` | the bracket that takes it off the list, then a wait until nobody holds it |
| a card's own counts | the driver's `ndo_get_stats64` | the driver's, asked by one reader at a time under a mutex |
| nftables' and conntrack's requests | `nfnl_lock` and a mutex for each namespace | `nfnl_lock`, one mutex |
| a family of generic netlink | `cb_lock` | a count of the requests in it, which its removal waits for |
| the bridge's ports, and what it has learned | `rtnl_mutex`; RCU and `hash_lock` | the configuration's mutex; `net_lock` |

Three rules follow from the mutex:

* **Nobody copies to or from user memory under it.** A fault may wait for a program that waits for the mutex. An ioctl copies its request first and its answer last.
* **Who holds an interface takes neither the mutex nor the wireless stations'**, since an end waits for the holder with both taken.
* **It comes before the stations' mutex** and never inside a bracket.

A list that netlink gives in several messages is read under the mutex a bracket at a time, so it finds the table as it left it. That is what the big lock was for there.

## Copies between descriptors

`splice` and `sendfile` took the big lock for a socket. They now ask of each end what `read` and `write` ask (`copy_lock`, `syscall_fs.c`). `/dev/fuse` still took it then, and so did `copy_file_range`; both have left it since ([copies.md](copies.md)).

A copy wrote to the number of its descriptor and looked that up anew for each piece. Beside a `dup2`, the rest of a copy could go to another file. It writes now to the descriptor the call began with, as Linux does.

## Which calls still hold it

`bkl/calls` charges each call's holds to its thread. Part `h` of [netdevs.c](net-devices/netdevs.c) does each of these twenty times: on x86-64 and i686 no call of the network held the big lock. Each count has one hold of an `open` and a `close`, those of the table itself, and two have one of a page fault.

* a pair of interfaces made, given an address, a route and a neighbour, listed three ways, and removed
* the ioctls of an interface
* the files above, read, and two settings written
* `sendfile` and the three kinds of `splice`, with a TCP and an AF_UNIX socket
* the kernel's ping
* a bridge made, given a port, and removed
* a netlink socket of routing, of netfilter and of generic netlink, bound and closed, and the first line, in a network namespace of its own too

The first run of that part found two holds that reading had missed, both repaired in e3c1040af5: the ping on x86-64, whose call has a number of its own there, and an open of a setting for writing.

By `files.c` of [proc-files.md](proc-files.md), of the 1,437 files and directories of a guest 97 take the lock, where 238 did. None of the 97 is the network's.

## The races, forced

[devices.py](net-devices/devices.py) puts a window of 300 us into each place, and a word that leaves the protection out. x86-64, four processors.

| Between | and what ends | Without, windows and ends in them | With |
|---|---|---|---|
| the look-up of an interface for a file, and the read of it | the interface | 4 of 1,037 | 0 of 5,507 |
| the look-up of an interface for a request about an address, and the change | the interface | 14 of 4,111 | 0 of 2,501 |
| the look-up of the namespace an interface goes to, and the move | the namespace, with its interfaces | 3 of 1,369 | 0 of 15,974 |

The rows count that the thing had ended before it was used. No guest fell over for it.

## Faults found

* **A write of the kernel's log could call itself without end.** What a processor logs without the big lock is kept, and a holder of the lock writes it out. When the queue had overflowed, the writer logged a line about it, and that line wrote the queue out again. Netlink's requests now log without the lock, so the other processors filled the queue faster than a serial port empties it, and a kernel stack ran out: a double fault. The writer now tells of the lost lines in its own loop, and ends with the lines that were kept when it began (6115047c84). Without the second half one processor wrote for ever.
* **The rest of a copy could go to another file** beside a `dup2`, as above (0744d4ff14).

## What was checked

In guests under KVM on the testing host, each with four processors, once, on three kernels: x86-64, i686 and the lock checker's on x86-64.

* **All three link** at e3c1040af5 without a warning.
* **The load `netdevs.c`** at e3c1040af5, 1 to 1.5 s a part on each: interfaces beside readers, requests beside an interface's end, namespaces that end with interfaces, copies whose bytes are compared, a bridge that goes under frames, and the ping beside pairs. No fault, no panic and no report of the lock checker.
* **The load `socks.c`** of [sockets.md](sockets.md), parts N, q, w, j, g, a, k, h, n and d, 300 ms each on the lock checker's kernel at 7e4f545208: no fault and no report.
* **The model of the radios** (`wlstress.c`, 8 s, the lock checker's kernel, e3c1040af5): radios came and went under scans, sends and the radio switch, and a new one still came up.
* **Host tests were linked, not run.** Of the 41 that name a changed file, 15 needed new stand-ins, and `synthfs` had its rows changed to the directories' numbers. Seven still lack stand-ins for what `later/proc-files` changed; `later/eighteenth` has changed each of the seven.

One earlier run ended with four faults, lines of `stat/arp_cache` where `/proc/net/dev` should have been. The load's readers shared eight buffers. Since each has its own, no run had one, though four runs of 20 s counted nine moments at which two readers would have had the same buffer. So the load is the likely cause; the fault was not brought back on purpose.

Not checked:

* **Nothing ran on the LENOVO.** Whether its wireless card joins a network and keeps its round trip is open. The driver is as it was, but the interface's way up and down, the scans' and the station's requests now run without the big lock.
* The mutex around a card's own counts was not forced: no card of these guests has any. Its wait was forced later, [below](#a-card-unbound-under-its-readers).
* No suite ran, and no time was measured.

## What still takes the big lock

* SO_ATTACH_BPF, for the program's reference.
* vhost-net's requests, and the refill of its pins.
* A card or a radio that a driver registers, and `/dev/wsim`: they are called under it still, by the drivers' start, and take the configuration's mutex inside.
* netconsole, whose lines the log's writer sends.
* `sendfile` and `splice` with `/dev/fuse`, and with a file whose own read or write takes it.

Under `net_lock`, with the stack to one processor, stands what [sockets.md](sockets.md#what-is-left) lists: a card's arrivals, ICMP, fragments, raw sockets, a veth's frames, and every change.

## In the eighteenth system

The join is 6e28cf054, over 8fabc7a4a. Seven files conflicted: `network/driver/netdev.c`, `proc/Readme.md`, `syscall.c` and the host tests `netdev`, `wlan_dev`, `wlan_join` and `wlan_join250`. Both sides stay in each.

One fault was of the join alone. The threads of the kernel sleep there until they are called, and `netdev_withdraw`, which ends a pair, a bridge, a TAP, a radio and a card of virtio, no longer goes through `netdev_unregister`, which calls kueventd. So the `remove` event of an interface waited for the next change of any device. `netdev_withdraw` calls it now. [uevents.c](net-devices/uevents.c) makes and removes a pair and a TAP three times and listens: without the call none of the nine `remove` events came within a second, and with it each came within 1 ms, on x86-64 and i686.

On the join `netdevs.c`, seven parts of 1.2 s each on x86-64, i686 and the lock checker's kernel, counts no fault, and part `h` no hold by a call of the network. `wlstress.c`, 8 s on x86-64 and the lock checker's kernel, ends with a radio that scans, and the checker reports nothing. The ten host tests `netdev`, `wlan_dev`, `wlan_join`, `wlan_join250`, `genetlink`, `synthfs`, `tap`, `nd6`, `netconf` and `virtio_net` pass.

## A card unbound under its readers

The second reading (#6967), of the whole removal in `network/`, `ipc/`, `io/` and `syscall_net.c`, found one fault that stops the kernel. It is of 3f5abbbb69, which took the big lock out of the files that show a card's counts.

`netdev_counters` looked whether the card's table of calls has a `counters`, waited for the mutex around the counts, and read the table again for the call. The end of a card first puts the table of an absent card there and then waits for its holders. That table has no `counters`, so a reader that had waited called address 0. Root's unbind of the card beside a read of `/proc/net/dev` or of `/sys/class/net/IF/statistics` is enough. On the LENOVO only the wired card, of rtl8168, has a `counters`. The eighteenth install and master 767e3375c have the fault; the release 5abdd7f231 does not.

The table is read once now (c24fe8b716). The reader's hold keeps the card itself until the call is back.

[cardrace.c](net-devices/cardrace.c) unbinds and binds the e1000 200 times beside three readers, and [cardhold.py](net-devices/cardhold.py) gives that card a `counters` of 2 ms. Four processors, KVM:

| Kernel | Without the repair | With it |
|---|---|---|
| x86-64 | stopped within 0.5 s, page fault at address 0 | 200 rounds, 0 wrong |
| i686 | stopped within 0.5 s, invalid opcode at address 3 | 200 rounds, 0 wrong |
| the lock checker's, x86-64 | stopped within 0.5 s, page fault at address 0 | 200 rounds, 0 wrong, no report |

* **The kernel's heap grows by 7 KB a round, and that is no leak.** The names of `/sys` that a change makes stale stay in the name cache: `namecache_entries` of `/proc/stat` rises by 8 a round. The cache has a limit, which this load did not reach.
* **Left for later:** a CONNECT of nl80211 whose request has just run, when its radio is removed before the caller wakes, frees its record twice, in `nl80211_detach` and in `nl_connect`. It was found by reading and not forced, and it is older than the removal of the lock. Only a software radio, which root opens through `/dev/wsim`, is removed like this.
* **Not run:** the unbind of rtl8168 on the LENOVO, and the host tests.

## Running the programs

`guest.py`, `build.sh` and `wlstress.c` are in [sockets/](sockets/). In a directory with `guest.py`, `KRFFS` naming the host's krffs and `MUSL` the musl of the architecture:

```
build.sh netdevs netdevs.c
run.sh KERNEL netdevs 1500 e u n c b g h
```

For a race, run `devices.py` at the top of a clean checkout, build the kernel, and take the edits out again with `git checkout rach2`:

```
run.sh KERNEL netdevs 1500 -w "race.held" e
run.sh KERNEL netdevs 1500 -w "race.held race.nohold" e
```

The other words are `race.request` with part `u` and `race.space` with part `n`, both without the protection by `race.noconfig`. `wlinit.c` is the radios' load as process 1 of a guest, `wl.s=N` on the kernel's line its seconds.

For the card's race, `build.sh` and `guest.sh` are those of [last-reads/](last-reads/). In a clean checkout of the kernel, with `W` a directory in memory and `TREE` a built tree:

```
D=$PWD/dev-log/94-big-lock
sh $D/last-reads/build.sh $PWD new $D/net-devices/cardhold.py
PROGS=$D/net-devices WORDS="only=counts rounds=200" LIMIT=50 \
    DEVICES="-netdev user,id=n0 -device e1000,netdev=n0,addr=0x4" \
    sh $D/last-reads/guest.sh cardrace new 64 32 dep
```
