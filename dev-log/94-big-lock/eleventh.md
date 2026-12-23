# How the eleventh system is put together

The eleventh system is a kernel alone, over the tenth, 3fb7b9877 ([tenth.md](tenth.md)). It is `later/eleventh`, and is not closed yet. A branch goes in when a second reader has said yes to it. Written on 24 December 2026; times are UTC+6.

| Its parts, in the order of the merges | The reader's yes |
|---|---|
| `later/mounts-in-order` 6bd7deec4: `/proc/mounts` in the order of the mounts, with no sort of the whole table | 03:01 |
| `later/read-copied` efa65a6f3: a direct read whose buffer is taken away again and again goes by a kernel page | 02:52 |
| One sentence in ext2's Readme on the bytes of a shared mapping, a5b434102 | |
| `later/exec-commit` 801a3cabe: Linux's `exec_update_lock` and `cred_guard_mutex` | 03:22, with the repair below |
| `later/unix-calls` d3ed887d2: a poll wakes only for the kinds of change it asks for | 03:22 |

Still to come: `later/first-repairs`, two faults of the installed tenth, and the one walk ([one-walk.md](one-walk.md)).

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

Not checked: `exec-locks.c` on i686, the LENOVO, a desktop, the suites, and `runtime` of ext2cut, which runs once on the closed head.
