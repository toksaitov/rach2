# The last places of processes, /proc, sockets and the drivers without the big lock

Task #6943, the places of [plan.md](plan.md) that no other card of the big lock has. Written on 24 December 2026 and read beside Linux 6.18. The code is in `later/lock-out` up to 0bad72d9e4, and its last part, FUSE's ring and io_uring's pins (52d2c079f0), up to 493ed6c2d1, with [the pins of #6942](virtual-machines.md) that it needs. Nothing of it is installed, nothing has run on the LENOVO, no suite has run, and no second reader has read it.

* **Seven groups of places have left the lock:** the processor-time clocks and the small calls, the files of `/proc` and `/sys` and what a write of them sets, `execve`, the Unix sockets with eventfds and FIFOs, the control groups with `ptrace`, the binds and the hot plug of PCI functions with virtiofs, and `reboot`.
* **In a desktop's start they took the lock some 22,000 times, and now some 300 times,** all for filters (#6951) or by a thread that slept in another card's place. With the other cards' work the whole start takes it 8,535 times in place of 66,558.
* **51 protections were forced**, each with it and without it, on x86-64, i686, i386 programs on x86-64 and the lock checker's kernel. With all of them nothing went wrong and the checker reported nothing. Without any one, the same program goes wrong; the exceptions are [named below](#the-races).
* **Ten faults were found and repaired**, seven of them in the installed system too ([below](#faults)). Two let a program go wrong for good: two threads that wait for children could leave one asleep for ever, and a user could run a set-id program that its mode had just closed to them.
* **What is written to a disk, and in which order, has not changed.** `reboot` writes the same volumes in the same order; it now holds each one while it does.

## The counts

Holds of the big lock, by [sites.py](last-reads/sites.py) and [app.sh](last-reads/app.sh), in one start of the installed desktop in a guest up to the login, and in one start of a program after it. Before is cb4c4828be, now is 8ee8b3caa1; both have what the other loops had put on the branch by then.

| | Holds, before | now | Held, before | now |
|---|---:|---:|---:|---:|
| The desktop's start | 66,558 | 8,535 | 1,319 ms | 700 ms |
| VS Code | 14,507 | 1,251 | 61 ms | 6 ms |
| Chromium | 14,785 | 1,589 | 52 ms | 9 ms |

By group, this card's alone, before:

| Group | The desktop's start | VS Code |
|---|---:|---:|
| Processor-time clocks | 10,343 | 4,032 |
| The names of USB devices in `/sys` | 2,360 | 1,098 |
| Small calls | 3,300 | 1,100 |
| `execve` | 1,401 | 273 |
| Texts of `/proc` | 1,000 | 270 |
| Unix sockets, epoll, eventfds | 230 | 45 |
| Threads, control groups, the tick | 1,500 | 410 |

Of these, `schedule_tail` is left with 189 and 73 holds: a thread that slept with the lock takes it again as it wakes, so they go with those that sleep. `do_fork` has 88 and 10, for the group that a service begins in, and `prctl` 22 and 6, for a filter; both are #6951's. Of the 700 ms, some 670 were one place at the last reading before this, `bcache_sync_owned`, which is #6947's.

**26 system calls still enter with the lock**, read from the kernel's own table in a guest. All have a card. `creat` was the last without one: it is now the open that it is on Linux, by the same call.

## The locks

| Data | Lock | Linux 6.18 |
|---|---|---|
| a thread found by its number, for its clock | RCU; the sum over a process under the list's lock, the time of its ended threads in one hold | `posix_cpu_clock_get`, `sighand->siglock` |
| a POSIX timer | found in the hold that changes it | `lock_timer` |
| the names of the machine | `uts_lock`, a spinlock | `uts_sem` |
| an address space's LDT | `ldt_lock` of the space, a mutex | `ldt_usr_sem` |
| the real-time bandwidth, the watchdog's settings, `oom_score_adj` | a mutex each | the one in `sched_rt_handler`, `watchdog_mutex`, `oom_adj_mutex` |
| the numbers of uevents | `uevent_mutex` | `uevent_sock_mutex` |
| a suspend, a hibernation and the end by `reboot` | `system_transition_mutex` | `system_transition_mutex` |
| the program's file at an `execve`, its mode and owner | the lock of the inode, for the second judgement | `inode_lock` in `bprm_fill_uid` |
| the directories that threads share, and their count | one hold | `fs->lock` |
| a leader's ids, exchanged | the lock of the list of processes | `tasklist_lock` |
| a process's list of pidfds | a spinlock | `pid->lock` |
| the counts of a pipe's ends | the pipe's lock, a sleeping one | `pipe->mutex` |
| the control groups | `cgroup_mutex`, and `shares_mutex` for a weight | `cgroup_mutex`, `shares_mutex` |
| a tracer's link | the lock of the list of processes, looked at again under it | `tasklist_lock` |
| a bind, an unbind and a hot plug of a PCI function | `pci_rescan_lock` | `pci_lock_rescan_remove` |
| the list of virtiofs's shares | a mutex, with one more for each share | `virtio_fs_mutex` |
| the nodes of `/sys` and what a store runs under | a lock of the nodes; a store's own lock, which a removal waits for | kernfs's `kernfs_rwsem` and `of->mutex` |
| the vGPU's shared region | `state_lock` over the copies of its blocks, a reference for each user | none; the transport is Rach2's |
| the entries of all FUSE rings | `entries_lock`, a spinlock; an entry is dropped under its connection's lock | `queue->lock` for each queue |

* **Nothing that sleeps runs under a spinlock of these.** A search of the PCI list copies what it finds. A question about a USB device copies its row.
* **A second look replaces a long hold.** `execve`, `ptrace`, FUSE's ring and a device's bind each judge a thing, let go of the lock to sleep, and judge it again under the lock that keeps it.
* **The shutdown enters a volume before it writes it** (`vfs_enter_sync`), and never leaves it. An unmount then finds it in use, so the record stays while the shutdown writes. Its choice of the next volume walks the mounts under RCU.
* **A thread that waits marks itself asleep before it joins a queue** whose wake takes records off. In the other order a wake for another thread takes the record of one that still runs, and nothing wakes it afterwards.
* The order of all locks is in [the processes' Readme](../../rach2/sys/proc/Readme.md#locking).

## Faults

In the installed system too, all repaired on `later/lock-out`:

1. **A thread that waits for a child could sleep for ever** when another thread of its process waited too, by the order above. A guest stood in one run of five; with the repair 56 runs did not. 06d8873ce1.
2. **A user could run a set-id program with its rights although a `chmod` had just kept that user out.** The right to run it was judged on one reading of the mode and the bits taken from another.
3. **A set-id program ran without its rights** when another thread left the shared directories at the same moment.
4. **`timer_settime` could write to a timer already deleted.** It looked the timer up and then read the program's memory. This is by the code; it was forced only without the big lock.
5. **A process's CPU clock went back** by 4 to 12 ms when its leader was reaped beside a reader.
6. **`/proc/PID/fdinfo/N` could show another file's lines**, since it looked the descriptor up twice.
7. **An unmount could free the volume that the shutdown was about to write.** The shutdown held nothing on it while it waited for the volume's writers. This too is by the code, and was forced only without the big lock.

Of the change alone, found before they could show:

8. An attach by `ptrace` was overwritten by a `PTRACE_TRACEME` at the same moment.
9. Two devices bound at once could take one interrupt slot, and a card taken out beside its bind could stay in the list.
10. A clone of `/dev/fuse` beside a command of a ring took a reference on one connection and gave it back on another, since a clone needs no big lock any more (#6939). 0bad72d9e4, forced on the shared branch by itself: 0 of 300 with it, and without it a CPU exception, a page fault, or on i686 a guest that stands.

Beside them, host tests of the graphics and of the message queues did not link on the shared branch, for want of a stand-in or with one given twice, and do now. None was run.

## The races

Each program is the init of a guest of [guest.sh](last-reads/guest.sh). A kernel made by the script beside it leaves out one protection by a word on its line, `off=BITS`, and holds the windows open. `off=1024` holds them open and leaves nothing out: 0 wrong in the last run of each.

| Program | Protections | What happens without one |
|---|---:|---|
| [callrace.c](last-places/callrace.c), [calloff.py](last-places/calloff.py) | 11 | a freed timer is written; torn names; a clock that goes back |
| [filerace.c](last-places/filerace.c), [fileoff.py](last-places/fileoff.py) | 6 | another file's `fdinfo`; two uevents with one number; a page fault |
| [execrace.c](last-places/execrace.c), [execoff.py](last-places/execoff.py) | 4 | 270 to 377 runs with rights the mode refuses; 919 to 953 without theirs; a page fault |
| [sockrace.c](last-places/sockrace.c), [sockoff.py](last-places/sockoff.py) | 5 | a page fault; a reader that never sees the end of a FIFO; 220 pipes left |
| [grouprace.c](last-places/grouprace.c), [groupoff.py](last-places/groupoff.py) | 7 | a page fault; 426 to 437 wrong moves; a wait that never ends |
| [driverrace.c](last-places/driverrace.c), [driveroff.py](last-places/driveroff.py) | 7 | a page fault; a guest that stands; a share mounted three times |
| [stoprace.c](last-places/stoprace.c), [stopoff.py](last-places/stopoff.py), by [stoprace.sh](last-places/stoprace.sh) | 2 | a page fault, or on i686 a guest that stands; the firmware's method for the power off run four times |
| [shmrace.c](last-places/shmrace.c), [shmoff.py](last-places/shmoff.py) | 3 | 93 to 188 torn reports; a guest that stands; a freed card used |
| [nsrace.c](last-places/nsrace.c), [nsoff.py](last-places/nsoff.py) | 2 | a page fault; 212 to 268 files sealed against writing that a buffer could still write |
| [uringrace.c](last-reads/uringrace.c), [uringoff.py](last-reads/uringoff.py), `entries` and `clone` | 4 | a page fault, or a guest that stands |

`driverrace.c` has a card put in and taken out beside it, by [plug.py](last-places/plug.py) and [hotplug.py](last-places/hotplug.py). `shmrace.c` is itself the device at the other end of the region. Its device answers the driver, rings it, fails and comes back.

**Where a protection left out did not show on every kernel:**

* `modify_ldt`'s lock has no i686 form, since that kernel lacks the call, and the irqfd's hangup none either, since the i686 guest has no `/dev/kvm`.
* `PTRACE_TRACEME` without its second look went wrong on i686 in one run of two.
* The handover of a function to vfio did not go wrong without the mutex of the binds when it was run, since vfio's files still held the big lock beneath it.

**Not forced:**

* the barrier for `membarrier` in the switch from an idle processor, and the lock of the copy of the time to the CMOS clock;
* the mutexes of `/proc/audio` and of a write to an ELD, since the guest has no sound card;
* `watchdog_mutex` and the lock of the memory's watermarks, whose loss shows nothing a program can read;
* the wait of a removal for a store in `/sys`: no file that can go has such a store yet;
* a map of a virtual machine's pages through the shared region, which needs KVM and the bed's machine; [#6942](virtual-machines.md) forced the end of such a map by the test's own call;
* the thread that a work queue makes, which lost no protection.

## What is left

For the last card, #6944, place by place, in [a comment there](https://github.com/toksaitov/rach2/issues/6944#issuecomment-8028400299). In short:

* **Types of file system without the marks,** KRFFS above all (#6945): the program's file, a mapped file's last close, the paths and directories of another process, the last close of a description, a file under a loop device or FUSE.
* **Tables of operations without a mark:** sound, the clock, the radio switch, the framebuffer and other small devices (#6953), the programs and maps of eBPF (#6951), the files of i915 in debugfs (#6941).
* **The nodes of disks and loop devices need more than a mark.** Their count of opens, the writer's reservation and `BLKRRPART` have the big lock alone. They belong with the mounts of disks, on #6934.
* **The entry's own code**, the first switch of a processor and the end of a thread, and the end of the shutdown from the old page cache on.

A difference from Linux for the later list: a clone of `/dev/fuse` is refused with EINVAL while a command of a ring holds the description's first connection. Linux takes no such reference. No program does both at once.
