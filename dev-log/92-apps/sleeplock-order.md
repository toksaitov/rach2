# The order of the sleeping lock's handover

Task 6775 proves that the sleeping lock (`rach2/sys/fs/sleeplock.c`), as task 6762 changed it, starves no waiter and stays sound when a waiter is killed. Since 5749f8241 a give lets the lock go and wakes the first waiter, whoever runs first takes it, and a first waiter that has waited 4 ms asks for the next give to hand it over, as in Linux's rwsem.

## A fault in 5749f8241

The first waiter almost never asked. It asked in `sleep_turn`, which a sleeping waiter reaches only when `wq_wait` returns, and `wq_wait` sleeps on while its condition is false, as it is whenever another thread has taken the freed lock first. So nothing bounded the wait. The lock's host test passed because its stand-in for the wait returned after one wake. 608de6616 makes the condition true for a first waiter past its 4 ms, and the stand-in loops as the kernel does. Every figure below for the repaired lock is with it.

Both tests of this task fail on 5749f8241: `sleeporder_hosttest` at the first seed of every row, and `lockwaitprobe order` on four processors on both architectures, where the kernel counted 5 to 12 wakes of one waiter past its 4 ms with the lock not asked for.

## What bounds a wait

The kernel counts the waits while `kernel.lock_stat` is on, and `/proc/fs/lockwait` shows the counts (proc(5)).

* LATE, the most wakes of one first waiter past its 4 ms before it asked, is at most 2: the wake that finds it past them, and one that may fall between its filing itself on its queue again and its look at the clock.
* AFTER, the most takes by others between a waiter's asking and its own take, is at most 1: that of a thread that had the lock already and had not yet counted itself.
* The most takes by others in one whole wait has no fixed number, since 4 ms hold thousands of short holds. In Linux it is the same.

## The model

`tests/host/sleeporder_hosttest.c` runs the lock and the wait queue as they are, with threads as fibers on a seeded model of one and of four processors that changes threads at each atomic operation, spinlock, spin and sleep. After every step it checks the list, the state, the holder and that a free lock has an awake first waiter. In 80 runs the kills fell as follows.

| Killed waiter | Kills |
|---|---|
| first, not yet asked | 783 |
| first, asked, before the give | 118 |
| handed the lock, not yet run | 80 |
| in the middle | 976 |
| last | 1226 |

The lock was free and its list empty after each run. Six faults put into the lock on purpose each failed the test: a killed waiter that does not pass on a free lock, one that drops a lock handed to it, one that leaves the state queued, a give that ignores the request, a give that wakes nobody, and a waiter behind the first that asks. The model does not hold back a processor's stores, so the barriers are proved by reading alone.

## The kernel

`lockwaitprobe order` puts eight processes on one file of an ext2 volume beside one that asks for its lock, then kills writers in the line for the mount's batch. The figures are of `lockwaitprobe order 6` with the repaired lock at 2a4c7c97c, in QEMU with KVM: 1800 rounds of the one, 120 at nice 19, and 2400 kills.

| Kernel | Processors | Waits | Asked | Killed in line | LATE | AFTER |
|---|---|---|---|---|---|---|
| i686 | 1 | 10273 | 422 | 557 | 1 | 0 |
| i686 | 4 | 7622062 | 9208 | 1962 | 2 | 1 |
| x86-64 | 1 | 10226 | 398 | 564 | 1 | 0 |
| x86-64 | 4 | 9227681 | 3384 | 1969 | 2 | 1 |

Every file took a write after the kills, and the volume synced and unmounted. On one processor a writer beside readers seldom waits, 3 or 4 times in 1800 rounds, since no tick takes the processor from a thread in a system call; the other rows and the kills do wait there. The rows but the faults and the kills last under 2 s each with KVM.

The cases `machine.ext2.order` and `machine.ext2.order4`, which run `lockwaitprobe order` on one and on four processors, pass under etude with TCG on both architectures, with LATE at 1 and 2 and AFTER at 0 and 1. There the rows of faults last 12 to 32 s and those of the kills 12 to 26 s.

## Beside the old lock

The old lock, 53c73b2b6 with the same counts and no other change, hands itself on at every give. It keeps the bounds too, with at most 8 takes by others in a wait, and pays for them in sleeps. The table is of `lockwaitprobe order` on four processors: the sleeps of the process that faults on the mapped file 300 times beside four readers and four writers, and the waits that ended in the row of 400 kills, which lasts 2 s with either lock. The repaired lock's are of the first run, at the same length.

| Kernel | Sleeps in 300 rounds of faults, old | Repaired | Waits in the kill row, old | Repaired |
|---|---|---|---|---|
| i686 | 22336 | 478 | 48262 | 1302611 |
| x86-64 | 18809 | 342 | 51087 | 1551482 |

## Against Linux 6.12

`kernel/locking/rwsem.c` and `kernel/locking/mutex.c`, read for the same cases. No difference found can lose a wake or leave the handoff asked for.

* The request is kept in the waiter's record alone. Linux's rwsem also keeps it as a bit of the lock's word, which the next writer to take the lock or the last waiter to leave clears (`rwsem_try_write_lock`, `rwsem_del_waiter`). Here it goes with the record, so none can be left behind.
* A killed waiter that finds the lock free leaves and wakes the next one. Linux's takes it before it looks for the signal (`rwsem_down_write_slowpath`, `__mutex_lock_common`). Both leave the lock to somebody awake.
* A killed first waiter wakes the next only when the lock is free. Linux wakes the next whenever the first leaves (`rwsem_del_wake_waiter`). Here the lock is held otherwise, and its holder's give wakes the next.
* After the request the give hands the lock over, as `__mutex_handoff` does. Linux's rwsem leaves it free for the first waiter alone.
* A real-time thread asks at its first look in Linux's rwsem. Here it waits 4 ms like any other. That is a delay and not a fault.
* The lock has one holder and no readers' share, so a reader waits behind readers.
