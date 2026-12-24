# Names relative to an open directory

Task 6882, December 23. A call that names a file by a directory's descriptor, as Steam's container program makes by the hundred thousand, first wrote out the directory's path. That path cost 8 to 9 of the 10 to 11 microseconds of such a call. Loop d's 6cd38e16c on `later/kept-path` keeps it in the directory's node, and is this task's result. The further step, a walk of such a name without the big lock, saves half of what is left. The manager stopped it: its gain in Steam's start is some 0.3 s by an estimate, too little for a change in how every relative name resolves.

## What a call costs

The full walk already started at the descriptor's directory (`path_buf_set_dir` in `syscall_fs.c`), and not at the root as the task supposed. What the call paid was the text of the path, for which `fd_dir_path` climbed from the directory to the root and searched each parent for its child's name.

[relcalls.c](relative-names/relcalls.c) times the calls from one thread as the guest's init. Its root is laid out as `bwrap` lays it out, a tmpfs with the ext2 volume bound below it. The directory is 14 levels deep and has 600 files. The guest had 2 processors under KVM on WSL. Each figure is the middle of three boots, in microseconds a call by a descriptor on the bound ext2; [rows.tsv](relative-names/rows.tsv) has every boot, with the same calls from the working directory and by absolute paths. The kernels of a pair took turns. The host was busier during the second pair, with a load average of 74, so compare within a pair.

| Call | 95ec8b117 | a77db6124, the kept path | a77db6124 again | The further step |
|---|---:|---:|---:|---:|
| `openat` O_PATH and `close`, a file | 10.70 | 1.32 | 1.93 | 1.86 |
| `openat` O_PATH, a missing name | 9.93 | 1.02 | 1.31 | 0.45 |
| `openat` to read and `close`, a file | 11.00 | 2.34 | 2.39 | 1.92 |
| `openat` to read, a missing name | 10.70 | 1.68 | 1.55 | 0.66 |
| `fstatat` | 9.78 | 1.71 | 1.74 | 0.67 |
| `faccessat` | 9.96 | 1.42 | 1.65 | 0.58 |
| `readlinkat` | 9.93 | 1.37 | 1.65 | 0.61 |
| Five names, one below the other, each with O_PATH and `readlinkat` of the descriptor | 48.37 | 6.43 | 9.79 | 6.18 |

* On the root tmpfs the kept path changes little, since a path there is short and cheap: `openat` to read and `close` took 2.01 and 1.99. The further step saves nothing there while the cached walk leaves a tmpfs to the full one, and its `fstatat`, `faccessat` and opens to read took 0.2 to 0.5 more, some of it the host's.
* `mkdirat`, `linkat` and `unlinkat` on ext2 take 1.4 to 3.5 ms for a pair, for their writes. The path does not show in them.
* The 0.3 s supposes that two thirds of the 125,000 `openat` of a start name a descriptor. That share was not counted. The waits for the big lock would come on top.

## What the names answer

[relcases.c](relative-names/relcases.c) asks each kind of open, `fstatat`, `faccessat` and `readlinkat` for names by the descriptor of a directory, and makes and removes names there, on ext2 and on a tmpfs. The directory stands where it was opened, has moved, was removed, was removed and made again, is covered by a mount, has a mount below it, belongs to a mount that was detached, lies outside the caller's root after `chroot`, or belongs to another mount namespace. It also asks as a user without rights. Each call is made twice, so that the second finds the name cached.

* The kept path changes no answer: 95ec8b117 and a77db6124 printed the same 3,823 lines on x86-64, and a77db6124 printed them on i686 too.
* Against Linux 6.18 on the testing host, 3,805 lines, without the ones for a user without rights, differ only in the two cases below, and for `/etc`, which is another directory there.

Both differences are older than the kept path. Neither is a fault the project has met in a program, and they stay here as the list for later:

* A removed directory. Linux still answers `.`, `..` and `../name` by its descriptor. Rach2 answers ENOENT, since `fd_dir_path` finds no path for it.
* A mount detached with MNT_DETACH, by a descriptor of its root. On Linux `..` stays at that root, and the path in `/proc/self/fd` begins there. On Rach2 `..` leads to the directory above the place where the mount was, and the path still names that place.

The cases also showed that `statx` runs under the big lock as a whole, with the full walk: `unlock_file_calls` in `syscall.c` does not mark it, while it marks `fstatat64`. musl and glibc on i386 call `statx` first for every `stat`. That is for task 6883, which looks for the lock's holders.

## The further step, as it stands

It is 4b71a870e on `later/relative-names`, one commit above a77db6124, and is not to be joined. `path_from_text_unlocked` takes the descriptor's directory as the start of the cached walk, so that `stat`, `access`, `readlink` and `open` of a relative name run without the big lock. An O_PATH open does too. The directory's path is made after the walk has found the file (`unlocked_path_text`), and the call falls back to the full walk when the walk sequence has moved by then.

Both kernels link. The program of cases ran on it once on each architecture. Its answers are those of a77db6124 but for `.` at a removed directory on ext2, where `faccessat` and `fstatat` now succeed as on Linux, while the opens, and `statx`, which i686's `fstatat` calls, still answer ENOENT. No load of renames or mounts beside such calls ran on it, no lock checker, no host test and no start of Steam. Whoever takes it up owes those, one answer for `.` in both walks, and stubs for `vfs_node_path_unlocked` and `vfs_root_path_unlocked` in the host tests that define `vfs_node_path`.

## Run and limits

Build a program with `RACH2_ARCH=x86_64 sh vendor/musl/muslgcc -O2 -static -o build/tmp/relcases dev-log/92-apps/relative-names/relcases.c` and boot it with [guest.sh](relative-names/guest.sh), as `sh dev-log/92-apps/relative-names/guest.sh build/x86_64/rach2/kernel build/tmp/relcases build/tmp/relcases.log`. On Linux run it as `unshare -Urm build/tmp/relcases DIRECTORY` with an empty directory. The logs end with `MEASURE DONE` and `CASES DONE`.

The programs ran on the testing host only, and no Linux figures for the times were taken. The cases change nothing beside the calls, so they show no race. The kept path's own proof, its loads of renames and the file systems' cases, is loop d's on task 6877. No suite ran here, and the LENOVO was not used.
