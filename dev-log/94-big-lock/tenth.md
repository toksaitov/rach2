# How the tenth system is put together

The tenth system is a kernel alone, over the ninth, f8c7f7197. It is `later/tenth`, closed at 02:57 at 82a20f064, with one sentence of `nix/Readme.md` over it, 3fb7b9877, which gives the installed system a path of its own. It is on the LENOVO since 03:15. A branch went in when a second reader had said yes to it. Written on 24 December 2026; times are UTC+6.

| Its parts, in the order of the merges | The reader's yes |
|---|---|
| `later/sync-marked` 7ef25dccf | before 01:49 |
| `later/idea-first` 8a00ace94 | before 01:49 |
| `later/keep-no-flush` 86c2d5831 | 01:49 |
| 262,144 names in the name cache again, 06c9c320f | with the first |
| `later/unlocked-closes` a36c34f97 | 01:28 |
| `later/fork-ids` ece9da4cc, which holds `later/fork` | 02:11 the fork, 02:21 its two repairs |
| `later/attach-once` b16d77947 | 02:11 |
| `later/peek-socket` 2e195bde4 | 01:58 |
| `later/rename-unsynced` 071940eec | 02:45 |

The one walk ([one-walk.md](one-walk.md)) is joined and checked beside it, on `later/tenth-walk` e9744737b, and waits for its reader and the eleventh ([eleventh.md](eleventh.md)).

## What the merges had to decide

* **A close without the big lock.** The ninth asks a file's type whether its end needs the lock (`fd_ends_unlocked`) at the end of a process as well as at a close. The answer of `later/unlocked-closes`, which knows tmpfs, `/proc`, `/sys` and `/dev`, serves both now.
* **The working directory and the root of another process.** Both sides had repaired how a reader of `/proc` holds them. The ninth's repair stays, in `procfs.c`, `pathbuf.c` and `pathbuf.h`.
* **A stand-in of the `krffs_open` fixture.** The ninth had two definitions of `proc_dir_held`, in the fixture and in `compat/dir_held_host.c`. The fork's side takes the first away.

## A rename over a file that nobody synced

A power cut within half a minute of a `git commit` left the branch naming a commit that the disk did not have. The seventh system and all after it have this. git syncs nothing: it links the objects to their names and renames `refs/heads/master.lock` over `refs/heads/master`. ext2 writes the entry of a rename over a file at the call, since the old inode loses its count next, and everything older was still in memory.

The first repair, 45d439233, wrote everything older before every such rename. It undid the repair of #6540: an editor's save beside a large copy waited for the copy again. Two rows of the host test `ext2` said so (`fsync_save_row`). `../92-apps/save-wait/beside.c`, 8 saves a row beside a copy of 2 GiB, the disk held to 300 MiB/s:

| Kernel | Inodes side by side: middle, longest, s | Far apart |
|---|---:|---:|
| the tenth without a repair | 0.03, 0.04 | 0.03, 0.04 |
| with 45d439233 | 0.23, 0.45 | 0.12, 0.14 |
| the ninth, in a second run | 0.03, 0.05 | 0.03, 0.06 |
| with 071940eec, beside it | 0.02, 0.04 | 0.02, 0.04 |

071940eec asks first whether the renamed file has changes of its own that no `fsync` covered. An editor syncs its file, and its rename waits for nothing. A file nobody synced is what a program renames when it relies on the order of its changes. Each file has a count of the changes of its bytes and size, which goes up after the bytes are in. A sync that succeeds keeps the count it found at its start, so a write beside a sync leaves the file changed. A file read anew from the disk counts as changed, and so does a symbolic link.

`commits` of ext2cut, loop d's, makes git's calls and cuts the power after every write: 2,725 cuts pass, and the ninth fails. Three cases stay open: a program that syncs the renamed file and not the others it names, a branch in `packed-refs`, whose name goes to a free name, inside a write-out alone, and bytes written through a shared mapping after the last sync, until their write-back. Linux's ext4 keeps the order of names and inodes and not of the bytes: loop d found the commit's files empty there some seconds after the commit.

## Checked

Once each, on e20293924, on 74813e4bc with the fork, the attach and the socket, and on 82a20f064 with the rename, on x86-64, i686 and the kernel with the lock checker:

| Check | Result |
|---|---|
| Paths beside renames from an image root | 0 wrong of 10,145 rows, twice on each |
| The short race of names, binds, roots and unmounts | 15 rows of 15 on each |
| The race of names on ext2, x86-64 and the lock checker's | 0 failed, the volume clean |
| Removed roots, listings of `/proc`, its open files, and a tmpfs that comes and goes, on the same two | 0 faults, no report |
| The timers and the sleeps of a process, on the same two | no fault, no report |
| `one-walk/answers.c` | the ninth's answers, all of them |
| The writes of a small file and of a set-up | the seventh's, 22 and 4,750, and the same tree; 22 and 4,996 on 82a20f064, since the set-up renames unsynced files over others |
| `processes/forkids.c`, on 74813e4bc | 0 faults in 27,634 and 23,450 rounds of the limit, and in 103,831 and 86,302 of the group |
| `runtime` of ext2cut, on 82a20f064 | pass, 6,295 cuts |

74813e4bc ran on the LENOVO as a trial before the install. Not checked: the suites.
