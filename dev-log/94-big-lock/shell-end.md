# The end of an init under the kernel's own shell

Task #6960. Written on 24 December 2026 and read beside Linux 6.18. The code is in `later/lock-out` up to 5a085fb78e. Nothing of it is installed, nothing has run on the LENOVO, and no suite has run.

With `rach2.rescue` the kernel's own shell runs each program as init and takes the machine back at its end. When that init had a second thread, the machine hung or panicked at one of its first ends. The task of [last-uses.md](last-uses.md) met it, and 4c218605cc has it too.

* **The cause of the hang is a thread that had ended and stayed on its run queue.** A processor selected it later and waited, with interrupts off, for a switch away that never came.
* **Four more faults lay on the same way,** each repaired: two uses of one stack, a stack given back while it was in use, processes left behind, and on i686 a program that entered the kernel on another thread's stack.
* **No process ends this way without that shell,** and the two guests of #6923 did not run under it.

## The stopped guest

A guest of the kernel before the repair, read before it was ended. The shell had come back from one init and started the next, thread 27:

| Processor | Current thread | What it did | Interrupts |
|---:|---|---|---|
| 0 | the idle task, on its way to thread 27 | waited for 27 to leave processor 2 | off |
| 2 | 27, init's first thread, in a write to the console | waited for thread 26 to leave its processor | off |
| 1, 3 | their idle tasks | halted | on |

Thread 26 was the second thread of the init before. It was on no list of processes, its record was freed, and it was still on processor 2's fair queue with `on_cpu` set. In a second guest the shell on processor 3 and init's first thread on processor 2 both ran on the boot stack.

## The faults

A thread that ends makes one last switch (`proc_task_dead`). The switch takes it off its queue, clears its `on_cpu` and drops its processor's reference. The last thread of an init under the shell makes none: process 0 takes the processor over where it stands (`sched_adopt`), and the shell starts again at the top of the boot stack.

| `off` | What was wrong | What it does now |
|---:|---|---|
| 1 | `sched_adopt` put the ended thread back on its fair queue. An init with one thread was spared, since its record is released after that and leaves the queue then. A thread that is not init's first is released before. | `sched_adopt` takes the ended thread off |
| 2 | Init's first thread runs on the boot stack. When another thread was the last, the shell started on that stack while the first could still be on it. With the scheduler off by then, it could not leave. | the last thread waits until the first is a zombie and has left its processor (`proc_end_others`) |
| 4 | `exit_current` let interrupts in before the scheduler was off. A tick could switch process 0 away on the ended thread's stack, which goes with its record. | interrupts stay off until the shell's stack is loaded |
| 8 | Init's other processes were ended only when its last thread called `exit` and was known as the last before its end. After a signal, or when two threads ended at once, they stayed. | `proc_exit_cleanup` ends them, where the last thread leaves the count |
| 16 | On i686 `arch_enter_user` did not load the program's kernel stack, as x86-64's does. The TSS still named that of the last thread switched to there, the one that had ended. The next init slept in a call on it and woke on a stack given back. | `arch_enter_user` loads it |

The wait of the second row alone could not end while the first fault was there, since init's first thread was itself waiting for the thread left on the queue. This is why it did not help when it was tried in #6959.

## Forced

[endoff.py](last-uses/endoff.py) leaves out one repair by a bit and holds the windows open. [endkinds.c](last-uses/endkinds.c) ends an init in seven ways: alone, with a second thread asleep, with its first thread ended first, by a signal, with many threads and children, after an `execve` of another thread, and with a real-time thread. The figures say at which end the shell was lost.

| `off` | The end | x86-64 | i686 | i386 program | checker |
|---:|---|---|---|---|---|
| 1 | a second thread asleep | 3rd | 2nd | 2nd, 2nd, 3rd; in one run none of 4 | 3rd |
| 2 | a second thread asleep | 1st | 1st | 1st | 1st |
| 4 | the first thread ended first | 1st | 2nd | 1st | 1st |
| 8 | by a signal | 6 processes left behind | 6 | 6 | 6 |
| 16 | by a signal | none of 4 | 2nd | none of 4 | none of 4 |
| 1024, nothing left out | all seven | none | none | none | none |

With one processor nothing was lost in the same seven ends. The plain kernels at c4b12f55c0, whose code is that of 5a085fb78e, came back from 21 ends on each of the five guests, with nothing left behind and no report of the checker. Bit 16 can fail on i686 alone, since x86-64 had the load already.

## Whether other processes can meet it

By reading, no. A processor selects a thread and puts its outgoing one back on a queue in one hold of the run queues' lock. So whoever finds an outgoing thread there finds it after its processor has selected, and that processor goes on to the switch, which clears `on_cpu`. Each wait is for a selection made earlier, and a ring of waits would need one made before itself. The waiting processor holds no spinlock, so the tail of the other's switch can take those it needs. An ended thread is taken off its queue in the same hold and never put back. `sched_adopt` alone queued a thread with no switch to follow, and only the two returns to the shell call it (`exit_current` and `terminate_current_process`).

Forced once, with every switch held for up to 40 us before the wait and again after it, by [endpairs.c](last-uses/endpairs.c) for 8 seconds: two processes whose threads end at one moment, an `execve` beside an `exit_group`, a kill of a group of processes with threads, and threads that wake each other in a process that is killed.

| | x86-64 | i686 | i386 programs | checker |
|---|---:|---:|---:|---:|
| Ended | 9,766 | 7,647 | 9,057 | 8,702 |
| Waits for a switch away | 136 | 119 | 101 | 120 |
| Waits of more than 2 s | 0 | 0 | 0 | 0 |
| Wrong statuses | 0 | 0 | 0 | 0 |

The guests that stopped on 23 December at 19:20 and at 21:47 ran their programs as the system's init, without the shell. This explains neither, and #6923 stays open.

## To run it again

In a built tree, with W a directory in memory and SRC the tree of the kernel, as [last-uses.md](last-uses.md) has it. The tree must have no edits:

```
L=dev-log/94-big-lock/last-uses
sh dev-log/94-big-lock/last-reads/build.sh TREE new
sh $L/endkinds.sh new
sh dev-log/94-big-lock/last-reads/build.sh TREE off "$PWD/$L/endoff.py"
WORDS=off=1024 sh $L/endkinds.sh off 1
KINDS=second WORDS=off=1 sh $L/endkinds.sh off 4
PROGS=$PWD/$L WORDS="secs=8 panic=-1 switchhold" sh dev-log/94-big-lock/last-reads/guest.sh endpairs off
```
