# execve

94-5.2 of [plan.md](plan.md): `execve` without the big lock. Written on 23 December 2026 on `later/execve`, 322558039, five commits over `later/address-spaces` 93fa60430, and not installed. The work is begun, not done. The programs are `address-spaces/execs.c` and `address-spaces/exec-swap.c`.

* **The call ran whole under the big lock,** some 18 us for a small static program and 270 for one with 128 KiB of arguments, and was let go only where it slept.
* **It now holds the lock 11 us,** by the count of `bkl/calls` for one program after another. A call beside starts with 128 KiB of arguments waits 0.2 us on average in place of 1.6.
* **Two of the costs had nothing to do with the lock:** the ends of the strings were looked for a byte at a time, and each call ran `cpuid`, which leaves a guest for its hypervisor.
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

**Four at once are no faster yet.** They start 12,200 programs in half a second in place of 10,900, but each of the short pieces that now go without the lock must take it again, and waits behind the other three. That ends only when the pieces join. The lock's time of one round, a `vfork`, the `execve`, the exit and the wait, was 33 us and is 26: 11 for the `execve`, 5 for the wait, 4 for the exit and 3 for the `vfork`; the last three are 94-5.3.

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
| 6 | The pieces joined, so that a call takes the lock back once and not four times. Between them stand the walk of the dynamic linker's path (`exec_interp`), the ids (`exec_ids`) and the layout with its random numbers. The random generator (`lib/krandom.c`) has a lock of its own since 97f0a188d, so a draw no longer needs the big one | begun, 97f0a188d |
| 7 | One wake of the grace-period thread a tick at most, in place of one for each record freed: `call_rcu` wakes it only while it sleeps for callbacks, and after a grace period it rests until the next tick. `cowregrant` reads a tick of dead records as a leak, which is why 449aa2d66 made a grace period end at once, so the test must first wait for `rcu_callbacks_pending`, as `ofdprobe` does since ab1a226fc | open |
| 8 | The commit: the credentials, the signals' actions, the files closed at the call and the change of space, each under its own lock, with a lock in the part of `exec_update_lock` for the readers of `/proc` and `ptrace` | with 94-5.3, since the process table and `exec_one_thread` are there |
| 9 | The path and the file | with 94-3 and 94-4 |

The random bytes of the stack are still drawn before the lock goes, which step 6 may change now that the generator has a lock.

**How step 6 may go,** from reading `exec_run` and `exec_build`; none of it is tried.

* The static program needs one piece only: the strings, the class of the program (`exec_classify`), the layout, the load and the regions, in that order, without the lock from the first to the last.
* Of what stands between them, `exec_ids` needs the lock, for the tracer and for the directories shared with another process (`exec_gain`). It reads the file's owner and capabilities, not its headers, so it can come before the strings once a script has been told from a program. That needs the first bytes of the file read before the strings, and the errors must keep their order: a bad argument pointer is EFAULT before a bad program is ENOEXEC.
* `exec_file_close` after the load gives back the handle and the mount of a file that is not on the root, under the lock. The file can stay open until the lock is back, but the interpreter then needs an `exec_file` of its own, since both use `s->prog` now.
* The dynamic program needs the lock once in the middle, for `canonicalize_named` and `exec_open` of its interpreter, until 94-3 and 94-4 free them.
* `exec_commit_check` reads `users` of the caller's address space and stays behind the last piece.

A word at a time would also serve `arch_user_strlen`, which tests the caller's string a byte at a time in `usercopy.s` of both architectures; that is most of the 31 us that 128 KiB of strings still take.

## What proves it

* **`execs.c`,** once on each kernel, the table above.
* **The host tests** `kstring_hosttest`, with a new row for the search by words (a NUL at each place of up to 32 bytes from each alignment, among bytes that a wrong test takes for a NUL's), and `uimage_hosttest`, each run alone: pass. So does `krandom_hosttest`, with a new row that each draw is one hold of the generator's lock.
* **Reclaim beside step 4,** `exec-swap.c`, once each way. The call names the page of data that the loader filled and waits 40 ms after the regions are in; another process's reclaim tries that frame first. With the regions' lock held all 401 tries find the space busy. Without it all 498 take the page away in the middle of the call. Before the page has a region, while the load waits 40 ms without the big lock, all 348 tries leave it alone. Every program found its data right in all three.
* **The kinds of programs,** 200 starts of each on the kernel before and on this one, with the same answers: a dynamic program of glibc and a script, each from ext2 and from the KRFFS root, a program cut short (ENOEXEC) and one that is not there.
* **The lock checker** under all of these: no report, and 63,996 programs started beside reclaim, none with wrong data. With the generator's lock (97f0a188d) `execs.c` once more: no report, and the same times as step 5 within the noise.
* **Both kernels** link.

**Not checked:** the suites; the LENOVO; an i386 program; a forced case for step 3, for the reason in its row.
