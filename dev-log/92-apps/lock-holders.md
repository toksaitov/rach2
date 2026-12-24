# Who holds the big lock while Steam starts

[Issue #6883](https://github.com/toksaitov/rach2/issues/6883) asked which calls hold the kernel's big lock while Steam starts on the Lenovo and other threads wait for it, and to take the largest of them off it. The changes are on `later/lock-holders`, from 95ec8b117, and in the join `later/steam-start`, whole from 08c12a851 on.

## Result

* The lock is held 9.1 to 9.3 s of a warm start and waited for 3.4 to 3.6 s. The largest holder is the full walk of a path, which `later/tmpfs-walk` takes off the lock. The changes here are to what was left beside it.
* One inotify watch anywhere on a file system made every open, read and close of every file there take the lock, and every open walk its path a second time. A desktop always has such a watch. The lock is now taken only when a watch asks for that event of that file or its directory.
* A thread's own ids in a container, `fstat` of a socket, a file of /proc or a built-in device, `statx`, and the close of a descriptor that others share take no lock. A listing of /proc or /sys no longer searches the mounts for /dev at each name.
* What stays on the lock is named under Limits, with the reason for each.

## The holders

The figures are of loop m1's six warm starts of the kernel 7c9b91bc9 on the Lenovo, from debugfs's `bkl/calls` once a second. The records do not say who held the lock at a wait. [share.py](lock-holders/share.py) shares each second's waits by the time each entry held the lock in that second, which is a model and not a count. 2.07 s of the waits fall after second 9.5, when other threads work.

| Entry | Its share of the late waits, ms | Holds | us a hold |
|---|---:|---:|---:|
| `openat` | 716 | 362,988 | 8.5 |
| `readlink` | 213 | 94,176 | 10.3 |
| `access`, `stat` | 205 | 66,267 | 9 |
| `getdents64` | 151 | 4,548 | 47.3 |
| `read` | 148 | 107,931 | 4.5 |
| timer tick | 95 | 7,365 | 35.9 |
| `close` | 52 | 71,178 | 1.9 |
| `newfstatat` | 44 | 13,118 | 19.1 |

A third of the samples of `read` is the measurement's own reading of `bkl/calls`.

## The changes

| Commit | What takes the lock no more |
|---|---|
| 58a9c12a7 | An open, read, write or close of which no watch wants to hear. `file_wants` keeps, for each chain of the table of watches, the events its watches ask for, and `inotify_desc_wanted` reads it without a lock. The directory comes from the open file's name record in place of a second walk |
| 973d80de6 | `gettid`, `getpid` and the calls for the user and group ids in a namespace below the first. The numbers are in the caller's own record and its leader's |
| 67c9160c1 | Nothing, but a listing of /proc or /sys holds it for less: only a listing of /dev searches the mounts for it |
| 9ba9b4cb7, 2a58d307d | `fstat` of a socket, a file of /proc and a device of the kernel's own table, and `statx` by such a descriptor or by a path the name cache finishes |
| 503343215 | The close of a descriptor whose open file others share. A last close that runs without the lock clears the slot before the open file ends, so that a count of a file's holders reads no freed one |

An open through a symbolic link now reaches the watches of the file's directory, as on Linux. Before, the directory heard nothing of it.

## The measurements

[holders.c](lock-holders/holders.c) is the init of a guest with four processors. It counts one thread's holds of the lock for each call while three others hold it about half of the time. The container has a user, a PID and a mount namespace and a tmpfs for its root with the ext2 volume bound below, as `bwrap` lays it out. [guest.sh](lock-holders/guest.sh) boots it.

Holds of the lock a call, x86-64, the same in both rounds:

| With a watch elsewhere on the volume | Container: 95ec8b117 | the join | No container: 95ec8b117 | the join |
|---|---:|---:|---:|---:|
| gettid | 1 | 0 | 0 | 0 |
| getpid | 1 | 0 | 0 | 0 |
| getuid | 1 | 0 | 0 | 0 |
| getppid | 1 | 1 | 0 | 0 |
| read, ext2 | 1 | 0 | 1 | 0 |
| open and close, ext2 | 2 | 0 | 2 | 0 |
| openat and close, ext2 | 2 | 1 | 2 | 1 |
| open and close, a directory | 2 | 1 | 2 | 1 |
| fstat, ext2 | 0 | 0 | 0 | 0 |
| fstat, /proc | 1 | 0 | 1 | 0 |
| fstat, a socket | 1 | 0 | 1 | 0 |
| fstat, /dev/null | 1 | 0 | 1 | 0 |
| fstat, a pipe | 0 | 0 | 0 | 0 |
| fstat, tmpfs | 1 | 1 | 1 | 1 |
| statx by path, ext2 | 1 | 0 | 1 | 0 |
| statx by descriptor, ext2 | 1 | 0 | 1 | 0 |
| read, /proc | 1 | 1 | 1 | 1 |
| open, read and close, /proc | 3 | 3 | 3 | 3 |
| open and close, /dev/null | 2 | 2 | 2 | 2 |
| open and close, tmpfs | 2 | 2 | 2 | 2 |
| list /proc/self | 4 | 4 | 4 | 4 |
| list /sys/class | 4 | 4 | 4 | 4 |
| duplicate and close, /dev/null | 1 | 0 | 1 | 0 |

The join is 5cc322b7f and has the walk through a tmpfs of `later/tmpfs-walk` as well, which takes the holds of a walk in the container. The times of these calls are not given: the testing host ran so many guests that calls without any lock differed twofold between the two kernels.

## Two faults found on the way

* **A close that returned while the file was still open.** An open that began without the lock and had to begin again gave its descriptor's number back but kept the mark that it held it. Another thread that got the number returned from its `close` at once, and the open file ended with the first thread's call. [races.c](lock-holders/races.c) met it as a close event that came late, 17 times in 16,000 on ext2 and 113 on a tmpfs. Loop s had found it shortly before by an `execve` that failed with ETXTBSY, and repaired it in 50a89b518.
* **`statx` of a bound device.** 9ba9b4cb7 as first written never marked a file of /proc or a device as the root of its mount when asked by a descriptor, though `bwrap` binds `/dev/null` in just that way. Codex found it by reading. 2a58d307d repairs it, and [roots.c](lock-holders/roots.c) forces it.

A read of debugfs's `lockdep/inject`, which only the lock checker's kernel has, never ended. 6ecd4dd4d repairs that.

## What was checked

All of it in QEMU on the testing host. Nothing ran on the Lenovo.

* [races.c](lock-holders/races.c): four threads open, write, rename and close 16,000 files, each with a watch of its own that comes and goes, while a fifth adds and removes watches. No event was lost or doubled on ext2 or a tmpfs, on 95ec8b117, 58a9c12a7 and the join, nor on Linux.
* [watches.c](lock-holders/watches.c): the events by a name, a link, a linked directory and a changed mask, against Linux. The one difference is older than the change: the directory's event comes after the file's.
* [answers.c](lock-holders/answers.c): 1,335 lines of ids and attributes in and out of containers, the same as on 95ec8b117. [roots.c](lock-holders/roots.c): 28 files, by path and by descriptor, the same as on 95ec8b117 and on Linux.
* [closers.c](lock-holders/closers.c): eleven kinds of descriptors closed by six processes and two threads at once while another lists them. Each open file ended once.
* The suites of the changed calls, 70 cases of `default`, `authority`, `fdlock`, `containers` and `ext2`, on 08c12a851, the join: they pass on i686 and x86-64, on the ordinary kernels and on the lock checker's, which reports nothing. `renlockmusl` has 3,000 rounds that wait for unmounts and ran past the runner's 150 s on the busy host, so it ran by itself to its end: it passes on the join, 151 s beside 149 s on 95ec8b117 at the same moment, and with the checker on both architectures, 184 s on x86-64, with no report.
* A last close and a sleeper, by reading: a close that is not the last woke nobody before either, and a last one wakes the sleepers of its object before its number is free, as before. So the close without the lock leaves no `epoll_wait`, `recvmsg` or `accept` asleep that would have woken.

## Limits

* **The timer's tick** holds the lock 7,569 times and 273 ms a start on the first processor, for the services that still need it (`timer_locked_work`). Which of them costs is told by debugfs's `bkl/tick` on the Lenovo alone, since a guest has other drivers.
* **Page faults** hold it 54,837 times and 64 ms a start and wait 211 ms. This work did not look into them.
* **`read` and the last `close` of a file of /proc, and `getppid`, `getpgid` and `getsid`,** stay on the lock. Each reads another process's record, whose end only the lock holds off.
* **`fstat` of a tmpfs, a pty, a directory of /proc and a registered device** stays on it. Their attributes are words that change under the lock.
* **A watch hears an open file's events under the name it was opened by,** also after a rename, and a file opened before the first watch tells its directory nothing. Linux gives the present name. This is older than the change. A repair by the file's name record is written, d048f598e of `later/open-cost`, and is left for the next release, since it changes what a watch hears.
