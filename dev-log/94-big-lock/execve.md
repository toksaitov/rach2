# execve

94-5.2 of [plan.md](plan.md): `execve` without the big lock. Written on 23 December 2026 on `later/execve`, 23663a4f2, three commits over `later/address-spaces` 93fa60430, and not installed. The work is begun, not done. The program is `address-spaces/execs.c`.

* **The call ran whole under the big lock,** some 18 us for a small static program and 270 for one with 128 KiB of arguments, and was let go only where it slept.
* **It now holds the lock 13 us,** by the count of `bkl/calls` for one program after another. A call beside starts with 128 KiB of arguments waits 0.2 us on average in place of 1.6.
* **Two of the costs had nothing to do with the lock:** the ends of the strings were looked for a byte at a time, and each call ran `cpuid`, which leaves a guest for its hypervisor.
* **Nothing here touches what is written to a disk, or when.**

## What it costs

A guest with 4 processors. The time runs from the call to the new program's `main`, so the first page faults are in it; the text is in the page cache. Before is 93fa60430, and the two kernels ran one directly after the other.

| | Before | 23663a4f2 | Linux 6.18.67 |
|---|---:|---:|---:|
| A small program, us | 32 | 28 | 26 |
| 2 at once | 45 | 39 | 28 |
| 4 at once | 78 | 82 | 31 |
| 128 KiB of arguments, us | 281 | 89 | 57 |
| A call beside it, us | 1.58 | 0.20 | 0.07 |
| Calls that waited over 50 us | 1,556 of 311,000 | 134 of 2,207,000 | 2 of 5,375,000 |

**Four at once are no faster yet.** They start 12,200 programs in half a second in place of 10,900, but each of the short pieces that now go without the lock must take it again, and waits behind the other three. That ends only when the pieces join. The lock's time of one round, a `vfork`, the `execve`, the exit and the wait, was 33 us and is 28: 13 for the `execve`, 5 for the wait, 4 for the exit and 3 for the `vfork`; the last three are 94-5.3.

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
| 4 | The build of the new space (`exec_build`) without it, with the space's regions' lock held to write: `map_user_frame` and `elf_fill` write the page tables on the strength of the big lock, and a page of the new stack is known to reclaim from its first mapping on. The random bytes of the stack come from a generator without a lock (`lib/krandom.c`), which needs one first | next |
| 5 | One wake of the grace-period thread a tick at most, in place of one for each record freed: `call_rcu` wakes it only while it sleeps for callbacks, and after a grace period it rests until the next tick. `cowregrant` reads a tick of dead records as a leak, which is why 449aa2d66 made a grace period end at once, so the test must first wait for `rcu_callbacks_pending`, as `ofdprobe` does since ab1a226fc | open |
| 6 | The commit: the credentials, the signals' actions, the files closed at the call and the change of space, each under its own lock, with a lock in the part of `exec_update_lock` for the readers of `/proc` and `ptrace` | with 94-5.3, since the process table and `exec_one_thread` are there |
| 7 | The path and the file | with 94-3 and 94-4 |

A word at a time would also serve `arch_user_strlen`, which tests the caller's string a byte at a time in `usercopy.s` of both architectures; that is most of the 31 us that 128 KiB of strings still take.

## What proves it

* **`execs.c`,** once on each kernel, the table above.
* **The host tests** `kstring_hosttest`, with a new row for the search by words (a NUL at each place of up to 32 bytes from each alignment, among bytes that a wrong test takes for a NUL's), and `uimage_hosttest`, each run alone: pass.
* **The lock checker** under `execs.c`: no report.
* **Both kernels** link.

**Not checked:** the suites; the LENOVO; a program with a dynamic linker or a script, which the program does not start; a forced case for step 3, for the reason in its row.
