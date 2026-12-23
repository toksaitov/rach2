# How the tenth system is put together

The tenth system is a kernel alone, over the ninth, f8c7f7197. It is `later/tenth`, and is not closed yet. A branch goes in when a second reader has said yes to it. Written on 24 December 2026; times are UTC+6.

| Its parts, in the order of the merges | The reader's yes |
|---|---|
| `later/sync-marked` 7ef25dccf | before 01:49 |
| `later/idea-first` 8a00ace94 | before 01:49 |
| `later/keep-no-flush` 86c2d5831 | 01:49 |
| 262,144 names in the name cache again, 06c9c320f | with the first |
| `later/unlocked-closes` a36c34f97 | 01:28 |

Waiting, joined and checked but not pushed: `later/fork-ids` ece9da4cc, which holds `later/fork`, then `later/attach-once` b16d77947 and `later/peek-socket` 2e195bde4. The repairs of the first wait for their reader. The one walk ([one-walk.md](one-walk.md)) waits for its reader too, and `later/rename-order` for its case.

## What the merges had to decide

* **A close without the big lock.** The ninth asks a file's type whether its end needs the lock (`fd_ends_unlocked`) at the end of a process as well as at a close. The answer of `later/unlocked-closes`, which knows tmpfs, `/proc`, `/sys` and `/dev`, serves both now.
* **The working directory and the root of another process.** Both sides had repaired how a reader of `/proc` holds them. The ninth's repair stays, in `procfs.c`, `pathbuf.c` and `pathbuf.h`.
* **A stand-in of the `krffs_open` fixture.** The ninth had two definitions of `proc_dir_held`, in the fixture and in `compat/dir_held_host.c`. The fork's side takes the first away.

## Checked

Once each, on e20293924 and again with the three that wait, on x86-64, i686 and the kernel with the lock checker:

| Check | Result |
|---|---|
| Paths beside renames from an image root | 0 wrong of 10,145 rows, twice on each |
| The short race of names, binds, roots and unmounts | 15 rows of 15 on each |
| The race of names on ext2, x86-64 and the lock checker's | 0 failed, the volume clean |
| Removed roots, listings of `/proc`, its open files, and a tmpfs that comes and goes, on the same two | 0 faults, no report |
| The timers and the sleeps of a process, on the same two | no fault, no report |
| `one-walk/answers.c` | the ninth's answers, all of them |
| The writes of a small file and of a set-up | the seventh's, 22 and 4,750, and the same tree |
| `processes/forkids.c`, with the three that wait | 0 faults in 27,634 and 23,450 rounds of the limit, and in 103,831 and 86,302 of the group |

Not checked: the LENOVO, a desktop, the suites, and `runtime` of ext2cut, which runs once for the closed head.
