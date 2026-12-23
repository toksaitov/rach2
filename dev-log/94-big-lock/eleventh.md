# How the eleventh system is put together

The eleventh system is a kernel alone, over the tenth, 3fb7b9877 ([tenth.md](tenth.md)). It is `later/eleventh`, closed at 03:33 at 216144a3e, kernel `b914ef089133`. A branch went in when a second reader had said yes to it. Written on 24 December 2026; times are UTC+6.

| Its parts, in the order of the merges | The reader's yes |
|---|---|
| `later/mounts-in-order` 6bd7deec4: `/proc/mounts` in the order of the mounts, with no sort of the whole table | 03:01 |
| `later/read-copied` efa65a6f3: a direct read whose buffer is taken away again and again goes by a kernel page | 02:52 |
| One sentence in ext2's Readme on the bytes of a shared mapping, a5b434102 | |
| `later/exec-commit` 801a3cabe: Linux's `exec_update_lock` and `cred_guard_mutex` | 03:22, with the repair below |
| `later/unix-calls` d3ed887d2: a poll wakes only for the kinds of change it asks for | 03:22 |
| `later/first-repairs` a30f05c8a: `setgroups` waits for the group map, and `kill` finds a process beside another thread's `execve` | 03:33, with the second repair below |
| One sentence in `nix/Readme.md`, 24a580b5a, which gives the system a path of its own | |

The one walk ([one-walk.md](one-walk.md)) is in the version after ([twelfth.md](twelfth.md)).

## A holder of `exec_update_lock` waits for nothing

`later/exec-commit` has whoever judges its rights over another process hold that process's `exec_update_lock` to read until it has what they allow, so that no set-id program comes between ([processes.md](processes.md)). A walk through a link of `/proc/PID` takes the lock under a mount's namespace lock. So its holder may wait for no lock that somebody holds while waiting for a namespace lock. Two calls did.

* `kcmp` with `KCMP_EPOLL_TFD` took the epoll set's mutex in the hold. `epoll_wait` holds that mutex while it copies the events out, and the copy's fault on a page of a KRFFS file takes the namespace lock of KRFFS. With a walk and an `execve` beside them the four stop for good.
* `pidfd_getfd` made room for its new descriptor in the hold. The heap may write files back for the room. This one is by the code alone.

a534618ae has both take a reference in the hold, and look in the set or make the room after it. So does Linux's `__pidfd_fget`; Linux's `kcmp` does look in the set in the hold, and has no lock of a walk above it.

[eleventh/exec-locks.c](eleventh/exec-locks.c) makes the lock checker see the circle in half a second. On 6a93defa4 it is silent, and in one run each on x86-64 and the lock checker's kernel:

| In 15 s and 4 s | x86-64 | Lock checker's |
|---|---:|---:|
| Programs run beside three readers of `/proc/PID` and a tracer | 2,400 | 2,000 |
| Attaches of the tracer | 159,222 | 125,101 |
| Calls of `execve` that failed after the guard, beside a timer's signals and filters for all threads | 778,528 | 466,734 |
| Of those, answered `EINTR` | 0 | 0 |

The first form of the program hung on a good kernel. Its tracer did not wait for a tracee that `PTRACE_INTERRUPT` answered `ESRCH` for. An ended tracee answers that here and 0 on Linux, so the tracer kept it, and its parent was never told. This difference is for the later list.

## A thread that is still built is not an old leader

de5411d66 has `kill` go on when the record it found is off the list and its process lives, since another thread's `execve` may have taken the leader's place. A thread that its `clone` still builds looks the same: its record is not in use yet, and its process lives. `clone` stores the thread's number for its siblings before it makes the thread one of the process, so a sibling could send to it. `tgkill` then answered 0 and dropped the signal, where the tenth answered `ESRCH`.

a30f05c8a tells the two apart by `exit_begun`, which every thread sets as it ends and a thread being built has not. The same commit has `procfs_resolve_id` read a thread and its leader between two moves of the index; that gap is by the code alone.

[eleventh/early-tid.c](eleventh/early-tid.c) sends to each thread the moment its number is stored, for 8 s or until `clone` fails (below), on x86-64:

| Kernel | Sends answered 0 | Of them lost | `ESRCH` |
|---|---:|---:|---:|
| The tenth | 3,375 | 0 | 6,318 |
| de5411d66 alone, `33a3b27e4b8a` | 9,601 | 3,612 | 0 |
| de5411d66 in the eleventh, `8f38b9ff6084` | 21,168 | 8,852 | 0 |
| The closed head | 59,748 | 0 | 58,747 |
| The closed head, lock checker's | 2,631 | 0 | 2,070 |

[eleventh/leader-exec.c](eleventh/leader-exec.c) has a process run itself again from its second thread, some 20,000 times in 20 s, while three threads of its parent call it by its number. The process lives throughout:

| Answered `ESRCH` | The tenth | The closed head |
|---|---:|---:|
| `kill`, 106 to 108 million calls | 154 | 0 |
| `tgkill`, 136 million | 195 | 0 |
| `prlimit`, 63 to 64 million | 0 | 0 |

## `ENOMEM` from `clone` on a small guest

The tenth has it too, and the version after repairs it ([twelfth.md](twelfth.md)). `early-tid.c` alone on a guest of 512 MiB often ends after 1 to 3 s with `ENOMEM`, with 277 MB of memory free. It then makes some 22,000 threads a second. The records and stacks of ended threads wait for a grace period, 4,582 of them in the run that was measured, and they fill the heap's region of 256 MiB. All were back 20 ms later, and nothing leaks. The region is an eighth of memory above 2 GiB, so a PC of 16 GiB has eight times the room. Linux's allocator waits where this heap answers at once.

## Checked

Once each, on 6a93defa4 unless said, on x86-64, i686 and the lock checker's kernel:

| Check | Result |
|---|---|
| The three kernels link | yes |
| The host tests `poll_deadline`, `epoll`, `unix`, `drm_core` and `procfs` | pass; `drm_core` has a row for the repair |
| `one-walk/answers.c`, x86-64 | the tenth's answers, 39,156 paths |
| Removed roots, listings of `/proc`, its open files, a tmpfs that comes and goes, on x86-64 and the lock checker's | 0 faults, no report |
| Paths beside renames, the short race of names and mounts, the race of names on ext2, the timers and the sleeps, before the join of `later/unix-calls` | 0 faults, no report |
| The writes of a small file and of a set-up, before that join too | the tenth's, 22 and 4,996 |

Once each on the code of the closed head:

| Check | Result |
|---|---|
| The three kernels link | yes |
| `runtime` of ext2cut, in memory | pass, 6,295 cuts |
| `exec-locks.c` on the lock checker's kernel | 0 `EINTR`, no report |
| The host tests `proc_ref`, `procfs`, `open`, `ptrace`, `syscall` and `corefile` | pass |

Not checked: the forced programs on i686, the closed head on the LENOVO, a desktop, the suites.
