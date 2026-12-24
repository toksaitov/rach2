# The futexes with priority inheritance without the big lock

Task #6952, group 10 of the table of #6943: the calls `FUTEX_LOCK_PI`, `FUTEX_UNLOCK_PI` and the condition's wait and requeue, what a thread's end does for the mutexes it owns, and a change of priority while a mutex passes it on. The code is in `later/lock-out`, bb062b66bc, and not installed. It has not run on the LENOVO, no suite has run on it, and nobody else has read it. The base of the counts is 1cd9eb576d. Linux's lines are 6.18.67's.

* **No call on such a futex takes the big lock**, nor does a thread's end or a change of priority for its sake. On the base each call took it once.
* **The locks are Linux's:** the bucket's, one in the mutex (`wait_lock`) and one in the thread (`pi_lock`). The mutex has a file of its own, `proc/pi_mutex.c`, as Linux's is `rtmutex.c`.
* **Twelve races were forced** on x86-64, i686 and the lock checker's kernel. Without its protection each went wrong, and with it none did. The checker reported nothing.
* **A sleeper on a futex in shared memory could miss its wake for good** once the word's page had been to swap. The futex was named by the page's frame. It is named by the file's pages and the place in them now, as in Linux.
* Nothing here writes to a disk.

## The count

[holds.c](futexes/holds.c) makes each call a hundred times in an idle guest of four processors and reads `bkl/calls`. The count itself makes 12 holds, which are taken off here. x86-64 and i686 agree:

| A hundred of | Base | Now |
|---|---:|---:|
| a lock and an unlock in the kernel | 200 | 0 |
| a lock whose time is up | 100 | 0 |
| a change of priority while any such mutex is waited for | 100 | 0 |
| an owner's end with a waiter | 693 to 700 | 200 |

The 200 that are left are not the futexes': the program forks twice for each end.

## What each lock guards

| What | Linux | Ours |
|---|---|---|
| which waiter is on which futex, and the state it leads to | the bucket's lock (`attach_to_pi_state`, kernel/futex/pi.c:255) | the same (`futex_hb`). There is no table of the states: a taker finds one through a waiter on the bucket |
| how long a state lives | its `refcount` (`put_pi_state`, pi.c:78) | an atomic count, `refs`: each waiter has a reference until its call returns. An owner's end takes one only if the count is not 0 |
| the mutex's owner and its waiters | `wait_lock` (kernel/locking/rtmutex.c) | `wait_lock`, over the owner, the tree of waiters and the mark of an owner's death |
| the word beside the state | the bucket's lock and `wait_lock` (pi.c:287, 875, 1251) | the same: the word is judged against the state, or handed over with it, under `wait_lock` |
| the mutexes a thread owns | the owner's `pi_lock` (`pi_state_update_owner`, pi.c:46) | the owner's `pi_lock` (`pi_held`) |
| what they give it: the first waiter of each | the owner's `pi_lock` (`pi_waiters`, include/linux/sched.h:1238) | the same (`pi_waiters`) |
| the mutex a thread waits for | the waiter's `pi_lock` (`pi_blocked_on`, sched.h:1242) | the same (`pi_blocked`) |
| whether a thread is ending | `futex_state` under `pi_lock` (kernel/futex/core.c:1475) | a mark under `pi_lock` (`proc_thread_gone`) |
| the priority that was given | `pi_lock` and the run queue's lock (`rt_mutex_adjust_prio`, rtmutex.c:527) | `pi_lock` and `sched_lock` (`sched_set_inherited`) |
| a waiter that is moved to the mutex | its `requeue_state` (kernel/futex/requeue.c:26) | the two buckets' locks: a waiter whose sleep has ended looks at its move under its bucket's |

The order is `mmap_lock`, the buckets, one mutex's `wait_lock`, one thread's `pi_lock`, `sched_lock`.

**The walk along a chain** (`pi_chain`, Linux's `rt_mutex_adjust_prio_chain`, rtmutex.c:678) has one mutex's lock and one thread's at most and lets both go after each step. It comes from the thread to the mutex, against the order, so it only tries the mutex's lock there and begins the step again when it is taken, as Linux does (rtmutex.c:845). A step goes on only while the thread still waits for the mutex that the last step saw.

**One difference is kept.** An unlock gives the mutex to its first waiter before that waiter runs. Linux leaves it free until the waiter or another thread takes it. So a mutex with waiters always has an owner here, and a waiter whose time is up looks once more whether the mutex has come to it.

## The races

[races.c](futexes/races.c) runs on a kernel with the holds of [hold.py](futexes/hold.py). One side stops at the spot until the other has come, and the row says what came out. Each is forced without its protection and with it, on the three kernels.

| Race | Without | With |
|---|---|---|
| a taker makes a state while the owner ends | the taker sleeps until its deadline | it has the mutex |
| the owner is gone when it is looked up, and has changed the word | `ESRCH`, which the base answered | it has the mutex |
| the word changes while a state is found for it | `EINVAL` | it has the mutex |
| an unlock comes between a taker's bucket and its mutex | the taker sleeps until its deadline | it has the mutex |
| an unlock meets a waiter whose time is up | the next lock is `EINVAL` | 0 |
| a mutex comes with the deadline | `ETIMEDOUT`, and the word names the waiter | 0 |
| a waiter's priority changes as it begins to wait | the owner stays at 20 | -51, as the waiter |
| one donation comes while another goes | the owner keeps -21 | -11 |
| a thread leaves its wait under the walk | the walk goes on with a mutex the thread has left | the walk ends |
| a condition's waiter gives up as it is moved | the kernel stops | the move or the deadline |
| an owner ends as the last reference goes | the kernel stops, or the heap reports a block freed twice | freed once |
| two owners take each other's mutex | both sleep until their deadlines | one is `EDEADLK` |

* **A load of all the calls at once** for eight seconds, with ends, deadlines, circles and changes of priority: 1,241,502 rounds on x86-64, 955,158 on i686 and 1,034,130 on the checker's. No two threads were in one mutex, no answer was out of place, and every mutex was free at the end.
* A priority that goes along a chain of three threads, changes there and goes back is right on each kernel.

## Faults met on the way

1. **A sleeper missed its wake once its page had been to swap.** [name.c](futexes/name.c) has a process sleep on a word that two share, pushes the page out, and has the other store and wake. On the base the wake answers 0 and the sleeper stays until its deadline, for a file on a tmpfs and for shared anonymous memory, on the three kernels. Now it answers 1. A table of shared pages has a number that is never used again (`shmem.c`), as Linux's `i_sequence` (`get_futex_key`, core.c:518), and the name is that number and the byte's place in the file. A shared mapping of no file's pages, such as a device's, is `EFAULT`.
2. **A lock could answer `ESRCH` for an owner that ended properly.** The owner had changed the word before its end, and the taker had read it before. The word is read again now, as `handle_exit_race` does (pi.c:373).
3. **A word that kept changing was tried again in the kernel, with interrupts off,** for as long as it changed. The call lets its locks go and starts again now.
4. **The host test `paging` failed in 3 rows** on `later/lock-out`, and the test was wrong. A store's fault holds the page's frame before it marks the page since 1f8db60020. The model's frame had no count, so it could not be held, and the first row saw no mark. The other two count that row's walk. The frame is counted now, and the rows check that the hold is given back.

## The trial of the whole

* `tests/musl/pifutexmusl.c`, the program of the suites for these calls, passes on the three kernels, and as an i386 program on x86-64.
* The test disks with GNU's programs start on x86-64 and i686, and glibc's mutexes with priority inheritance and Python's `multiprocessing` work there.
* The installed desktop starts on bb062b66bc in QEMU. An account logs in, its session is stopped, the login window comes back, and no unit has failed.
* The host tests `futex`, `futex_pi`, `futex_pi64` and `paging` pass on bb062b66bc, each alone.
* Not run: the LENOVO, a suite, and a comparison of speed.

## Running it

[build.sh](futexes/build.sh) builds the three kernels of a tree, with the holds or without. [guest.sh](futexes/guest.sh) runs one of the programs in a guest on each, side by side, and [races.sh](futexes/races.sh) runs the races with their protection and then each without. `GUEST` is a clean tree of the kernels, and `TREE` a tree with both architectures built, for its musl and its KRFFS tools:

```
cd dev-log/94-big-lock/futexes; export TREE
sh build.sh "$GUEST" X; sh build.sh "$GUEST" Xh hold.py
sh guest.sh holds x X; sh guest.sh name m X; sh guest.sh name a X
sh guest.sh races s X; sh guest.sh races n Xh
sh races.sh Xh
```
