# The filters of seccomp and eBPF without the big lock

Task #6951, the last of the places of step 94-9.13 of [the plan](plan.md) that [last-places.md](last-places.md) left to a card of its own. Written on 24 December 2026 and read beside Linux 6.18. The code is in `later/lock-out`, 198527260a, and not installed. Nothing of it has run on the LENOVO, no suite has run on it, and nobody else has read it. The base of the counts is 90c19c7b45, the same branch without this step.

* **`seccomp(2)`, `prctl(2)`, `bpf(2)`, `SO_ATTACH_BPF`, what a filter decides and a clone into a group run without the big lock.** In a start of the desktop they took it 1,272 times, and take it 0 times now.
* **The locks are Linux's**, but for one that is wider: all eBPF maps share a spinlock, under which every program runs ([below](#the-locks)).
* **Thirteen races were forced**, on x86-64, i686, an i386 program on x86-64 and the lock checker's kernel. Without its protection each went wrong on all four, and with it none did.
* **Three faults went with it** ([below](#faults)), one of them outside the filters: a path walk in `/sys` could sleep in its read section.
* Nothing here writes to a disk.

## The count

One start of the desktop system in a guest of four processors, to the panel of the account, from debugfs's `bkl/calls`:

| Call | Calls | Holds, before | now |
|---|---:|---:|---:|
| `bpf` | 774 | 774 | 0 |
| `seccomp` | 318 | 318 | 0 |
| `clone3` | 255 | 83 | 0 |
| `prctl` | 13,346 | 18 | 0 |
| `close`, of programs and maps | 99,278 | 79 of 473 | 0 of 394 |

They had the lock for some 2 ms in all, 1.6 of it in `bpf`. The 394 holds of `close` that are left are of other files. The number of holds in a whole start changes from run to run by more than this step takes away, 7,117 and 15,092 in two on the base, so no total is given.

[holds.c](filters/holds.c) makes each call 8 times or more and counts its own holds. On the base each of these took the lock once a call, on x86-64 and i686, and none takes it now, there and from an i386 program: a load, an update, a look-up and a deletion in a map, an attachment, a query and a detachment, the close of a program or a map, `SO_ATTACH_BPF`, `CLONE_INTO_CGROUP`, both ways to install a filter, and a call that a filter traps or would trace. A call that a filter allows or fails took none before either.

## The locks

| What | Linux 6.18 | Ours |
|---|---|---|
| a thread's mode and chain of filters | `siglock`; its owner reads them under no lock | the signal state's lock, which is one for all processes; the same |
| the filters' references | `refcount_t` | an atomic count |
| the threads of a TSYNC beside an `execve` | `cred_guard_mutex` | the same |
| the group a child begins in | `cgroup_mutex`, from the look to the fork's end | the same |
| the loaded programs by id | `prog_idr_lock` | `progs_lock`, with the same rule for an id whose program is going: a reference only while the count is not 0 |
| the references of programs, maps and shared socket filters | `atomic64_t`, `refcount_t` | atomic counts |
| a program whose last reference goes in an interrupt | a work | a work |
| a group's programs and flags | `cgroup_mutex` | the same; the links change under the maps' lock too, for the runs |
| a map's keys and values | a lock for each bucket of a hash and for each trie | **one spinlock for all maps** |
| a run of a program | a read section, on every processor at once | **under that spinlock** |

* **The chain of a filter needs no lock to be read by its own thread.** What another thread gives it, by a TSYNC, holds the chain that it had.
* **The spinlock of the maps is older than this step.** It is held with interrupts off for one run or one look at one map. A lock for each map would need the programs to run in a read section first, and the hash to be read beside a change, which its move of the last entry into the gap does not allow. The systems here load some ten programs, none on the path of every packet; it is a task for the day that changes.
* **A change of a map and the look it rests on are one hold now.** The look had been the big lock's and the change the spinlock's. An update of a trie makes its two nodes before it takes the lock, as Linux does, so without memory it is ENOMEM where it could have been EEXIST.
* **An attachment, a detachment and a query find the group, judge it and change or read it in one hold of `cgroup_mutex`.** The answer of a query is copied out after it.

## The races

[races.c](filters/races.c) holds one thread between a look and the change that rests on it, and has another make the call that would come between. [hold.py](filters/hold.py) puts the holds into a kernel and leaves out one protection for one run. 26 meetings on each of the four kinds, none missed:

| Left out | What happens |
|---|---|
| the signal state's lock in an install | a thread's own filter is gone after another's TSYNC, though its install answered 0: its call goes through |
| the lock of the list of programs | one of two programs loaded at once has an id that opens nothing |
| the look at the count in an open by id | a descriptor of a program that is being freed |
| the maps' lock in an update of a hash | a new key put twice by two calls with BPF_NOEXIST; it is still there after its deletion |
| the same in a deletion | two calls delete one key, and another key is gone |
| the same in an update of a trie | two prefixes where there is room for one |
| `cgroup_mutex` in an attachment | a program that must be alone attached beside another |
| the same in a detachment | a link used after it was freed |
| the same in a query | the same |
| the atomic count of a map | 2 references counted where 3 are held |
| that of a program | the same |
| that of a filter's shares | 1 share counted where 2 sockets have the filter |
| `cgroup_mutex` in a clone | a child in a group that `rmdir` has removed |

* **With each protection back, the second call waits for the first or goes on beside it, and both answers are right.**
* **Without the first, a kernel stopped once with a page fault**: the TSYNC had freed the filter that the other thread was running. The race now keeps that thread out of the kernel until the first has ended.
* The end of a program's last socket in an arrival is made by itself: the listener gives its filter up, and the client of a half-open connection resets it. The program is off the list, and a work has freed it.
* **Not forced:** the read section in which an open of a device asks for the caller's group. The spinlock around the same lines keeps interrupts off, and a grace period waits for that, so its absence shows nothing.

## Faults

1. **A program whose last socket ended in an interrupt stayed loaded until the next `bpf(2)` call or attachment**, which could be never. It had been left for a caller with the big lock. A work frees it now.
2. **A query of a group's programs counted them, copied to the caller and then walked the list by that count.** The copy may sleep, and the big lock is let go in a sleep, so a detachment there would have left the walk at the end of the list with a program still to read. Found in the code and not forced on the base. In one hold now.
3. **A path walk in `/sys` asked for a USB device by the device's mutex, in a read section.** While a pass had that device, the walk would have slept, and what it held by the section could have been freed. The lock checker reported it at each start, on the base too. The key of a running device is a word that needs no lock now (`usb_core_key`, 198527260a), and the checker reports nothing in a start of the desktop. `/sys/bus/usb/devices` lists the same four devices, files and `uevent`s before and after.

## Not checked

* **No run on the LENOVO** and no suite.
* The two checks that exist for this code, `seccompmusl` and the guest of `machine.devbpf`, ran as the init of a guest ([seccompt.c](filters/seccompt.c), [devbpft.c](filters/devbpft.c)) and pass on all four kinds. The desktop reaches its panel on the base's kernel, this one's and the lock checker's, with no unit failed.
* The ten host tests that compile a changed file link. None was run.
* No comparison of speed. No container was started, and no browser with its sandbox.

## Running it

With `GUEST` a clean tree of the kernels, `TREE` a built tree and `W` a directory in memory, in `dev-log/94-big-lock`:

```
sh virtual-machines/build.sh "$GUEST" new
sh virtual-machines/build.sh "$GUEST" hold ../filters/hold.py
export W TREE SRC="$GUEST" PROGS="$PWD/filters"
sh last-reads/guest.sh races hold
sh last-reads/guest.sh holds new
sh last-reads/guest.sh seccompt new
sh last-reads/guest.sh devbpft new
```

One after another, since two runs of one program build the same root image.
