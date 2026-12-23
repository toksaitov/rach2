# execve

94-5.2 of [plan.md](plan.md): `execve` without the big lock. Written on 23 December 2026 on `later/execve`, 9ad6742ae, over `later/address-spaces` f3b6918a8, and not installed. Steps 1 to 6 of nine are done. The programs are `execs.c`, `exec-swap.c`, `exec-kinds.c` and `exec-tsync.c` in `address-spaces/`.

* **The call ran whole under the big lock,** some 18 us for a small static program and 270 for one with 128 KiB of arguments, and was let go only where it slept.
* **It now holds the lock 11 us, in two holds,** by the count of `bkl/calls` for one program after another: the path and the file before the build, the commit after it. A call beside starts with 128 KiB of arguments waits 0.2 us on average in place of 1.6.
* **Two of the costs had nothing to do with the lock:** the ends of the strings were looked for a byte at a time, and each call ran `cpuid`, which leaves a guest for its hypervisor.
* **A security fault came up on the way,** in the installed system too, and is repaired: a set-user-ID program could be started as root under a filter that its caller chose (below).
* **Nothing here touches what is written to a disk, or when.**

## What it costs

A guest with 4 processors, at 23663a4f2; the two commits after it take some 2 us more off a call and off the time the lock is held. The time runs from the call to the new program's `main`, so the first page faults are in it; the text is in the page cache. Before is 93fa60430, and the two kernels ran one directly after the other.

| | Before | 23663a4f2 | Linux 6.18.67 |
|---|---:|---:|---:|
| A small program, us | 32 | 28 | 26 |
| 2 at once | 45 | 39 | 28 |
| 4 at once | 78 | 82 | 31 |
| 128 KiB of arguments, us | 281 | 89 | 57 |
| A call beside it, us | 1.58 | 0.20 | 0.07 |
| Calls that waited over 50 us | 1,556 of 311,000 | 134 of 2,207,000 | 2 of 5,375,000 |

**Four at once** gained nothing from steps 3 to 5, since each piece that went without the lock had to take it again, behind the other three. Step 6 joins the pieces. Three pairs of runs, 97f0a188d and then 41ef3d5b5 or the commit after it, one directly after the other on a busy host, and the counts of `bkl/calls` from a fourth:

| | 97f0a188d | with step 6 |
|---|---:|---:|
| A small program, us | 30.8, 31.0, 29.8 | 31.4, 31.1, 28.5 |
| 4 at once | 81, 88, 89 | 70, 72, 74 |
| Holds of the big lock by a call | 4 | 2 |
| Held by a call, alone and of 4 at once, us | 11.6, 18.0 | 11.2, 15.1 |
| Waited for it, of 4 at once, us | 19.3 | 9.2 |

What four at once still wait for is the rest of the lock's time, in the `execve` and in the `vfork`, the exit and the wait beside it; the last three are 94-5.3.

**Step 7 measured, alone.** e1cebfa91 (the seventh system, #6899) made every `call_rcu` begin its grace period at the next tick and wake the thread once for it, in place of once for each callback by an interrupt to another processor. An `execve` frees the old credentials with `cred_put`, which `call_rcu`s their record, so each call woke the thread. 9ad6742ae, and then that commit cherry-picked onto it, two pairs of runs on a busy host, us from the call to the new program's main:

| | 9ad6742ae | with e1cebfa91 |
|---|---:|---:|
| A small program, first of a run | 30.7, 29.6 | 24.1, 24.9 |
| the same, warm | 27.2, 26.9 | 21.6, 21.9 |
| 4 at once | 65, 65 | 60, 62 |

So a call is some 5 us shorter, which is the wake of the grace-period thread gone, near the 4.6 us the step table gives it. The free itself stays `call_rcu`, since a credential is small and no sleeper waits for it.

**Where the 18 us went,** by a kernel with a clock at each step, thrown away after:

| Step | us | What it is |
|---|---:|---|
| The new stack | 5.9 | `cpuid` for AT_HWCAP, nearly all; 1.1 now |
| The new credentials | 4.6 | the free of the old ones wakes the grace-period thread on another processor |
| The path and the file (`exec_open`) | 1.9 | the walk, the checks, the file kept |
| The load (`elf_load_image_at`) | 1.5 | the headers read, the last page of the data copied |
| The regions | 0.7 | |
| The strings | 0.8 | 31 with 128 KiB of arguments |
| The wake of `vfork`'s parent | 0.6 | |
| The signals' actions | 0.4 | |
| The rest | 2 | each 0.3 or less |

The two large ones are an exit of the guest and an interrupt of another processor, both dear in a guest inside another. Neither was measured on the LENOVO, where `cpuid` leaves no guest.

## How Linux does it

* **`do_execveat_common`** (`fs/exec.c:1810`) makes the new space, with a stack of its own, before it opens the file (`alloc_bprm`, 1430). `copy_strings` (449) writes the arguments into that stack's pages.
* **`load_elf_binary`** (`fs/binfmt_elf.c:832`) reads the headers, then passes the point of no return (`begin_new_exec`, called at 1010) and maps the program into the new space, which is the thread's own by then. We build the whole space first and change to it last, so that every failure still has a caller. That stays.
* **Its locks:** `cred_guard_mutex` from the credentials to the end, against `ptrace` and a second thread's `execve`; `exec_update_lock` around the change of space and ids (`exec_mmap`, 846, to `setup_new_exec`), for those that read another process's memory by its ids; `mmap_lock` of the new space; `sighand->siglock` for the signals; `task_lock` for the space's pointer.
* **The free of the old credentials** goes to `call_rcu`, which only queues it (`call_rcu_core`, `kernel/rcu/tree.c:3001`); the next tick wakes the grace-period thread.

## The steps

Each one stands alone.

| | What | State |
|---|---|---|
| 1 | The ends of the strings a word at a time | d91062815 |
| 2 | The word of AT_HWCAP read once | 02298c47a |
| 3 | The strings copied and the stack written without the big lock. Until they are mapped, the stack's frames are known to the call alone, and every copy from the caller's memory could sleep before, so nothing new can come in between | 23663a4f2 |
| 4 | The regions of the new space and its stack (`exec_space`) without it, in one piece with the writing of the stack, with the space's regions' lock held to write | e4b6b5c02 |
| 5 | The load of the program and of its dynamic linker (`exec_load`) without it. Its page tables are the call's alone, and reclaim leaves a page without a region alone, so the regions must go on coming after the load. The reader takes the big lock itself for a file of the KRFFS root and of a type whose reads need it; ext2's do not | 322558039 |
| 6 | The pieces joined (`exec_prepare`), so that a call takes the lock back once and not four times. The random generator (`lib/krandom.c`) has a lock of its own, so that the layout draws without the big one | 97f0a188d, 41ef3d5b5 |
| 7 | One wake of the grace-period thread a tick at most, in place of one for each record freed. Done by e1cebfa91 on the seventh system, which batches every `call_rcu`, `cred_put`'s free of the old credentials among them, to one wake a tick, and keeps `call_rcu_hurry` for a dead process's record, which `cowregrant` reads as a leak until its grace period ends. It is not in `later/execve`'s base and comes in on the rebase onto the seventh | e1cebfa91 |
| 8 | The commit: the credentials, the signals' actions, the files closed at the call and the change of space, each under its own lock, with a lock in the part of `exec_update_lock` for the readers of `/proc` and `ptrace` | done, e5e9f426a; [processes.md](processes.md#the-commit-of-an-execve) has it |
| 9 | The path and the file | with 94-3 and 94-4 |

**How step 6 went.** The plan was to move the ids before the strings, since `exec_ids` needs the lock. It does so only for a program that gains rights, whose tracer and whose sharers of the directories must be judged, and CLONE_FS held off, in one hold; every other program's ids come from the caller's own credentials, which nobody else changes. So the order of the steps stays, and with it the order of the errors, and `exec_gain` takes the lock itself. So do the change from a script to its interpreter and from the program to its dynamic linker, until 94-3 and 94-4 free the walk and the open: a dynamic program takes the lock once more than a static one, and each script once more. The file read last stays open until the lock is back.

A word at a time would also serve `arch_user_strlen`, which tests the caller's string a byte at a time in `usercopy.s` of both architectures; that is most of the 31 us that 128 KiB of strings still take.

## A filter that another thread gives during an exec

**The fault.** A thread calls `execve` of a set-user-ID program. While the program is loaded, another thread of the process sets no_new_privs for itself and calls `seccomp` with SECCOMP_FILTER_FLAG_TSYNC, which gives every thread of the process its filter and no_new_privs. The exec had judged its rights before that, so the program then ran as root under the caller's filter. Such a filter can answer a call such as `setuid` with success and not make it, which is why no_new_privs must come first.

**How sure it is.** `exec-tsync.c`, 20 rounds on kernels that wait 60 ms before the commit of such an exec: 20 of 20 programs had both root's rights and the filter, on the installed system (0158471fe) as on 41ef3d5b5. Without the wait 20 of 20 ran as root alone, since the load of a small program from memory is over before the other thread acts; a program read from a disk gives more time.

**Linux** holds `cred_guard_mutex` from the credentials to the end of an exec (`fs/exec.c:1387` to `1365`), and a seccomp with that flag takes it first (`kernel/seccomp.c:2016`), so that it waits, and the exec ends its thread.

**The repair** (9ad6742ae; alone on the seventh system's head as 006d62ad6, `later/exec-filter`): once the other threads have ended, an exec that was to gain rights and finds no_new_privs set fails with EAGAIN (`exec_gain_lost`). It found none set when it judged, so another thread set it. 20 of 20 are refused on the forced kernel. The process has lost its other threads by then, as after any exec that gives up there.

## What proves it

* **`execs.c`,** once on each kernel, the table above.
* **The host tests** `kstring_hosttest`, with a new row for the search by words (a NUL at each place of up to 32 bytes from each alignment, among bytes that a wrong test takes for a NUL's), and `uimage_hosttest`, each run alone: pass. So does `krandom_hosttest`, with a new row that each draw is one hold of the generator's lock.
* **Reclaim beside step 4,** `exec-swap.c`, once each way. The call names the page of data that the loader filled and waits 40 ms after the regions are in; another process's reclaim tries that frame first. With the regions' lock held all 401 tries find the space busy. Without it all 498 take the page away in the middle of the call. Before the page has a region, while the load waits 40 ms without the big lock, all 348 tries leave it alone. Every program found its data right in all three.
* **The kinds of programs,** 200 starts of each on the kernel before and on this one, with the same answers: a dynamic program of glibc and a script, each from ext2 and from the KRFFS root, a program cut short (ENOEXEC) and one that is not there.
* **The lock checker** under all of these: no report, and 63,996 programs started beside reclaim, none with wrong data. With the generator's lock (97f0a188d) `execs.c` once more: no report, and the same times as step 5 within the noise.
* **Both kernels** link.

* **`exec-kinds.c`,** 34 cases with the same answers on 97f0a188d, on 9ad6742ae, on its lock checker's kernel and on the seventh system with the repair: set-user-ID, set-group-ID and capabilities, each also with no_new_privs, a tracer, shared directories or a capability withheld; one to seven scripts, by path and by descriptor; the errors of a bad argument, a long one, a text, a lost interpreter and a small RLIMIT_AS; and the unmount after them, which a file left open would prevent.
* **Step 6** under the lock checker: these, the kinds of programs above and 60,311 programs beside reclaim, none with wrong data, no report.

**Not checked:** the suites; the LENOVO; an i386 program; a forced case for step 3, for the reason in its row.
