# The calls, epoll, sysfs, the loop devices and the sticks without the big lock

Task #6959, a third of the removal of #6944. Written on 24 December 2026 and read beside Linux 6.18. The code is in `later/lock-out` up to 1dd52f2d6c. Nothing of it is installed, nothing has run on the LENOVO, and no suite has run.

* **No call takes the big lock at its entry, and the marks of the calls are gone.** Read in a guest at its boot, no row of the tables was without one: 348 on i686, 322 native and 404 for i386 programs on x86-64. With them went 1,096 lines.
* **The marks of the attributes of `/sys` are gone** from some 28 drivers. Every attribute had them.
* **A call on `/dev/cpu/N/msr` takes no big lock.** One time that it kept has a spinlock now.
* **Two protections were forced,** each left out and each in place, on x86-64, i686, with an i386 program on x86-64, and on the lock checker's kernel.
* **No request to a disk and no order is changed by the code.** The requests were not recorded and compared.

## What each place guarded

| Place | What the big lock kept apart | What does so now |
|---|---|---|
| a wait on an epoll set, for a member whose poll wanted the lock | nothing: every table with a poll had the mark | the set's `mtx` and the lock of the member's object |
| a loop device's reads, writes, syncs, attach and detach | nothing: only `/proc` and `/sys` were without a mark, and a loop device refuses their files with `EBADF` | the locks of the file's own file system, and `loop_lock` |
| a program's file, from its look-up to its close | nothing: every type that runs a program had the marks | the locks of its file system |
| the kernel's own shell after the end of an init that exits | nothing: no other thread runs beside the shell | |
| the pass over the USB sticks | the counts of what holds a pulled stick, from each other's change | the order in which they are read, below |
| the time of the last warning of a write to `/dev/cpu/N/msr` | two writers that both find a warning due, and on i686 the two halves of the time | `warn_lock`, as Linux's `___ratelimit` has a lock |
| `FS_IOC_SETFLAGS`, from the reading of the flags to their store | root's change of the flags from an owner's, unless one of the steps slept | one hold of the file's lock, as Linux's `vfs_fileattr_set` holds the inode's |
| an ioctl on its way to its object | nothing: every object had the mark | the locks of the object |

A pulled stick's holders are counted as a virtio disk's are ([virtio-locks.md](virtio-locks.md)): the opens and claims, the mounts, the buffers, the requests. Each kind is read only once what could begin it anew was seen to have ended. No fault is known in the old order, in which the requests came first, since a stick that has gone takes no new request.

## The races

`off` is the bit of [lastoff.py](last-uses/lastoff.py) that leaves the protection out. The figures are the wrong answers in 120 rounds.

| `off` | Protection | What goes wrong without it | x86-64 | i686 | i386 program | checker |
|---:|---|---|---:|---:|---:|---:|
| 1 | the file's lock over its flags | an owner without `CAP_LINUX_IMMUTABLE` takes the immutable flag off again, which root has just set | 977 | 610 | 1,037 | 859 |
| 2 | `warn_lock` | two or three warnings of one moment | 28 | 24 | 28 | 27 |
| 1024 | none is left out, and the windows are held open | | 0 | 0 | 0 | 0 |

The kernel before this work, 4c218605cc, lost no immutable flag in 6,000 tries on each of x86-64, i686 and an i386 program. That a sleep between its steps would have opened the window there is read from the code and was not seen.

The third family of [lastuse.c](last-uses/lastuse.c), `sets`, has an epoll set inside another whose members come and go beside a wait. In every second round only a count that another thread raises can end the wait. Of 600 such waits on each kind of guest, 382 to 568 had begun before the count rose. All were woken, and none ended too soon. The family has no protection of its own to leave out.

Not forced:

* **The order of a stick's counts.** Neither order was seen to fail.
* **The two halves of the time on i686.** The row counts warnings and would not tell a torn time from a late one.
* **A removal in `/sys` beside a call.** The attributes had their marks before, so nothing opens there.

## What else was looked at

* **The answers of ioctl(2).** [asks.c](last-uses/asks.c) makes 45 requests on each of 59 kinds of descriptor, 57 on i686, and attaches a loop device to each. The kernels before and after give the same answers.
* **Sticks pulled under load:** 15 times with one stick on x86-64 and 8 times with two on the checker's kernel. Each was given back, within 0.15 s, and no read or file had wrong data. The checker's one report there is its own test at the start, `lockdep_inject_a`.
* **The end of init under the kernel's own shell:** five of five came back on x86-64, i686 and the checker's kernel.

## A fault that was there before

**With `rach2.rescue`, an init with a second thread that ends under the kernel's own shell leaves the machine hung or in a panic,** at the first or second such end. 4c218605cc does the same. In one stopped guest processors waited for each other's threads to leave (`sched_wait_off_cpu`), and process 0 was current on a processor other than the first. The cause is not known. Two repairs did not help and were taken out: a wait for init's first thread to leave its processor, and init's threads bound to processor 0. #6960 has it, and [endsthread.c](last-uses/endsthread.c) brings it back in seconds.

## To run it again

In a built tree, with W a directory in memory and SRC the tree of the kernel:

```
sh dev-log/94-big-lock/last-reads/build.sh TREE new
WORDS="rounds=300 panic=-1" PROGS=$PWD/dev-log/94-big-lock/last-uses sh dev-log/94-big-lock/last-reads/guest.sh lastuse new
sh dev-log/94-big-lock/last-uses/asks.sh old new
sh dev-log/94-big-lock/last-uses/ends.sh new
PROG=endsthread sh dev-log/94-big-lock/last-uses/ends.sh new 3
```

`old` is the tag of a kernel to compare with. For the protections, in a tree with no edits:

```
sh dev-log/94-big-lock/last-reads/build.sh TREE off "$PWD/dev-log/94-big-lock/last-uses/lastoff.py"
BITS="1:flags 2:msr 1024" ROUNDS=120 LIMIT=40 MORE="panic=-1" PROGS=$PWD/dev-log/94-big-lock/last-uses sh dev-log/94-big-lock/last-reads/offs.sh lastuse off 64 32 mix dep
```

The sticks are pulled by [usbguest.py](usb/usbguest.py).

## What is left

* **`syscall_entry_locked`** only answers whether there is no thread, for the two calls of `isr.c`. It goes with loop a's 30085ba55d (#6944).
* **The marks of `struct file_ops` and the columns of `struct vfs_type`** go with loop v's part (#6958). No file of this part reads one.
