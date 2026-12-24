# The kernel without the big lock

Task #6944, the last of step 94-10, with #6958 ([last-calls.md](last-calls.md)), #6959 ([last-uses.md](last-uses.md)) and #6956, which took the lock out of the tests, the tools and the documents. Written on 24 December 2026 and read beside Linux 6.18. The code is `later/lock-out` 334f344b5f. It is not installed, nothing of it has run on the LENOVO, and no suite has run.

* **The lock is gone:** its word, claim and loan, the thread's and the processor's depth of it, the frame records of the entries, its counters and timers, `bkl/*` in debugfs, every mark of what ran without it, its row in the order of locks and the lock checker's rule for it.
* **It guarded little by then.** The installed desktop's start took it 6 times in the boot and 191 times in calls, 0.11 ms together, and nobody waited for it.
* **Two protections went with it and have their own now:** the identity of a region's anonymous pages, and the answers of a processor that waits for a vector's handlers. Each was forced once with the new protection and once without.
* **The lock checker has no report** from one pass over the whole kernel on x86-64 and one on i686.
* **No request to a disk and no order of requests is changed by the code.** The requests were not recorded and compared.

## The holds before

Counted by `bkl/*` at d2eb39ca87, the last kernel that had the counts, on the installed desktop in a guest with 4 processors:

| Entry | Up to the login window | After a login |
|---|---:|---:|
| the boot | 6, the longest 650 ms | 6 |
| `mount` | 129 | 147 |
| `ioctl` | 36 | 40 |
| `openat` | 18 | 22 |
| `move_mount` | 8 | 9 |
| `read` | 0 | 4 |
| `fsconfig` | 0 | 1 |

There is no count after: nothing is left to take. The code of the x86-64 kernel is 50 KB smaller than at d2eb39ca87.

## What each place guarded

| Place | What the big lock kept apart | What does so now |
|---|---|---|
| a region's anonymous identity (`mm_note_anon`) | two threads that hold the regions' lock to read and both find the region without one | one hold of the page-table lock over the look and the store |
| faults and releases of a mapped file, the end of a space, a fork's copy | nothing: every type with files to map had the marks | the file's lock, the regions' lock, the page-table lock |
| the calls on sockets, a Unix socket's reads and writes | nothing | the socket's own lock |
| the wait for an AHCI port's command | nothing: the lock was lent to an interrupt that wanted it, and none does | the claim of the port, under the disk's lock |
| paths, holds and descriptors in `/proc` | nothing: only a type with no such node took it | `mount_table_lock`, the table of files |
| a vector's chain of handlers | nothing: every handler had its mark | the chain is read with no lock, and a handler taken out is freed only after `isr_vector_sync`, as Linux's `synchronize_irq` |
| `isr_vector_sync`, with interrupts off | a processor that waited for the lock answered the others meanwhile | it answers them itself (`smp_service`) |
| a record of the log made with interrupts off | the writers of the console, from each other | the log's owner writes it later; at once only in a panic or on a lone processor |
| a switch, a halt, a service point, a spin for a mutex | nothing: each only let the lock go | |

## The races

[races.py](the-lock/races.py) changes the tree so that both sides meet in the window, and with a name that ends in `bad` it leaves the protection out. One run each:

| Race | Protection | What goes wrong without it | x86-64 | i686 | checker |
|---|---|---|---:|---:|---:|
| `anon` | the page-table lock | pairs among 100 regions that share an identity, so that pages of one can be taken for the other's | 43 | 46 | 43 |
| `vec` | the answers in `isr_vector_sync` | a handler asks the processor that waits for it, and neither goes on | no answer | no answer | hung to the limit of 20 s |

With the protection no two regions share an identity, and each question is answered, on all three.

## The shutdown

`kernel_shutdown` ran under the big lock from start to end. What it touches is guarded so:

* **`shutdown_mount`:** ext2 closes itself to writers and waits for those inside. Every other type keeps the mount's namespace lock for good (`vfs_ns_keep`).
* **From `pc_sync` on:** the USB thread, the virtio disks and the virtio console are parked first. The page cache, the USB stack, netconsole, the cards and the virtio devices have locks of their own.
* **The stop of the other processors** comes by the interrupt, or by the NMI after a second. A wait for the big lock took it as well. No other wait with interrupts off relied on that: `smp_service` takes a stop only in a panic. Two waits can meet a processor that is stopped already, that of the log once it is kept for the end and that of `mm/notify.c` for a call. Both end by the NMI, as on Linux.

## The pass under the lock checker

| | x86-64, the installed desktop | i686, the small system |
|---|---|---|
| what ran | the start, a login at the window, a terminal, Thunar, Mousepad, Firefox, mpv, the settings, a namespace, a unit with a memory limit, `strace`, a logout, a power off | a login on the console and over SSH, TinyCC, about 30 programs, a loop device, a power off |
| file systems, each mounted, written where it can be, and unmounted | ext2, vfat, exfat, KRFFS, tmpfs, proc, sysfs, debugfs, devtmpfs, devpts, mqueue, pstore, cgroup2, fusectl, overlay | the same |
| virtual machines | `kvmmusl`, `kvmslotmusl` and `kvmipimusl`, with 20,000 interrupts between two vCPUs | none: this kernel has no `/dev/kvm` |
| classes, orders | 334, 1384 | 237, 715 |
| reports | 0 | 0 |
| time | 50 s | 9 s |

`losetup` refuses a file of the installed root with `ELOOP` there. The root is itself a file under a loop device, and the kernel allows one such layer (`BLOCK_MAX_DEPTH`).

## Found on the way

* **os-real's images did not build.** The sources and pages of the branch had left them 442,028 bytes short on i686 and 290,872 on x86-64. They have 46 and 48 MiB now (55555fae2e).
* **The checker reported a mount on a loop device** whose file is on the RAM root as one lock taken twice, since both mounts' namespace locks were of one class. The order is safe: a write goes from the upper mount to the lower, never back. Each layer of devices has a class of its own now (957c801370), as ext2's locks had.
* **A thread that ended under the kernel's own shell** stayed on its queue ([shell-end.md](shell-end.md), #6960).

## What is left

`sched_lock`, one lock for the run queues of all processors, is step 94-11.

## To run it again

In a built tree T, with W a directory in memory, and `kvmmusl`, `kvmipimusl` and `kvmslotmusl` of `tests/musl` built static in `W/kvm`:

```
make ARCH=x86_64 COMPONENT=rach2-dep KEXTRA=-DRACH2_LOCKDEP rach2
make ARCH=i686 COMPONENT=rach2-dep KEXTRA=-DRACH2_LOCKDEP rach2
make ARCH=i686 os-real-image
L=dev-log/94-big-lock/the-lock
sh $L/disks.sh T W/vols
python3 $L/pass32.py T T/build/rach2-dep/kernel W
sh $L/pass64.sh T T/build/x86_64/rach2-dep/kernel W
```

`pass64.sh` needs the disk of `make ARCH=x86_64 nix-desktop`. For a race, run `races.py NAME` in a tree with no edits, NAME one of `anon`, `anonbad`, `vec` and `vecbad`, build the kernel and boot it: it prints a line that begins with `mut:`.
