# Naming descriptors in a library lookup

Task 6885 follows the [short process study](short-processes.md) and the [relative name study](relative-names.md). The requested code base is `b812b93df6` on `later/kept-path-joined`. The task's board branch is `later/volume-study`. The changes are also on `later/opath-walk` at `011f838137`, from the requested code base. They have not been joined into the Steam start kernel.

## Calls of the load

The actual pressure-vessel runtime was absent from this worker's build copy. [calls.c](opath-walk/calls.c) makes a synthetic library tree below an ext2 bind in a tmpfs root, and a second tree on that tmpfs. One lookup opens the three directory components using O_PATH and O_DIRECTORY, opens a symbolic link and its regular target using O_PATH and O_NOFOLLOW, reads the link through its descriptor, stats both objects by their descriptors, then opens the target to read its header. The measured thread makes 3,000 complete lookups per volume after warming the names. Counts are of the calls made by that program, at the libc interface, excluding the timing clock, setup, output and other threads. In particular, musl may use statx for fstatat on i686. These counts describe the load and cannot establish the distribution of flags in Steam.

The initial one-processor guests ran on QEMU/KVM in WSL, with 1 GiB, on the two `b812b93df6` kernels built on the Mac. Their figures are microseconds per call, with the two clock readings included.

| Call | Flags | Relative to descriptor | Count | ext2 x86-64 | tmpfs x86-64 | ext2 i686 | tmpfs i686 |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: |
| openat | O_PATH, O_NOFOLLOW, O_DIRECTORY, O_CLOEXEC | no | 3000 | 0.984 | 0.925 | 1.647 | 1.558 |
| openat | O_PATH, O_NOFOLLOW, O_DIRECTORY, O_CLOEXEC | yes | 6000 | 1.239 | 1.182 | 2.005 | 1.907 |
| openat | O_PATH, O_NOFOLLOW, O_CLOEXEC | yes | 6000 | 1.481 | 1.376 | 2.170 | 2.035 |
| readlinkat | empty path | yes | 3000 | 0.364 | 0.316 | 0.866 | 0.804 |
| fstatat | AT_EMPTY_PATH | yes | 6000 | 0.242 | 0.355 | 1.153 | 1.212 |
| openat | O_RDONLY, O_CLOEXEC | yes | 3000 | 1.707 | 1.576 | 2.457 | 2.302 |
| read | | | 3000 | 0.357 | 0.674 | 1.004 | 1.507 |
| close | | | 18000 | 0.372 | 0.445 | 0.967 | 1.024 |

The 48,000 calls per volume have 15,000 O_PATH opens (31.25%), all of them with O_NOFOLLOW, and 9,000 with O_DIRECTORY. Of the O_PATH opens, 12,000 name a directory descriptor, and 3,000 name an absolute path. The five naming opens per lookup are fixed by the program. The largest other open cost per call is O_RDONLY relative to a directory. Its full walk, like those of the relative O_PATH opens, takes the big lock. The table measures elapsed time, including a caller's waits, and does not measure the time each call holds that lock. Close has no path to walk. The watch's cost on ordinary opens is task 6883's work.

## The cached open

`open_cached_path` accepts O_PATH opens whose absolute path or path relative to the working directory finishes in the existing cached walk. It drops the flags that O_PATH ignores, passes O_NOFOLLOW to the walk and checks the file type without requesting permission to open the file. It calls no open operation. The descriptor's name record goes in before the descriptor is published (`path_publish`), including on the full O_PATH open and the open through a proc descriptor link. This also removes the interval after publishing a descriptor in which another thread could close or replace its slot before the old open recorded its name.

The initial change asked for a name record and the namespace lock for every O_PATH. The combined trial with `e55f5361c2` showed that this sent even a cached directory on tmpfs back to the full walk. An O_DIRECTORY open needs neither a name record nor a namespace lock: the full walk records an entry for a regular file and refuses it if O_DIRECTORY is present. The second change asks for neither when O_DIRECTORY is set, uses the type's attributes for the walk and transfers the held directory to the naming descriptor. It makes no file system changes. The base kernel supports this for ext2. The tmpfs walk admits tmpfs itself and ext2 beyond it. An O_PATH on a file still needs the record the full walk makes for a regular file.

There remains a separate problem for relative names. `fd_get` can keep a descriptor's directory, and the cached walk can start at that held pair, but an open description also needs the path it records for procfs. `fd_dir_path` obtains that text using `vfs_node_path`, whose mount place and bind root strings are read while the big lock is held. A walk sequence check after reading cannot keep the strings allocated across a concurrent change of the mount. The experimental `4b71a870ec` of task 6882 added unlocked path reconstruction functions in VFS and changed the contract of relative walks. That branch was stopped and is explicitly not for joining. Reusing a directory's old saved path would also give the wrong fallback for a removed file after a rename of the directory. A VFS interface that makes and validates the recorded path from a held directory without the big lock is needed before this task can finish the relative O_PATH opens and the next ordinary relative open. The assigned scope permits no VFS changes; the two changes here leave the relative full walk in place.

## Timings under a tmpfs root

The joined scratch kernel is `e55f5361c2` of `later/tmpfs-walk`, with [tmpfs-integration.diff](opath-walk/tmpfs-integration.diff) applied to `syscall_fs.c`. The base for each pair is `e55f5361c2` alone. This is the tmpfs walk as it stood when the task began, without task 6883's later watch change. Each guest has either one or four processors, 1 GiB, an ext2 root on a disposable virtio disk and a tmpfs chroot with ext2 bound below it. The `PRESSURE` rows run three other threads repeatedly opening, reading and closing a file on the tmpfs. The watched rows have inotify watches for IN_ATTRIB on one directory of each volume throughout the measurement. The middle of three paired per-boot means is given for the absolute O_PATH, O_DIRECTORY open alone, before / after in microseconds. The full counts and per-call figures, including the ext2 root before the chroot and the other seven call rows, are in [rows.tsv](opath-walk/rows.tsv).

| Architecture | CPUs | Volume | Quiet | With watches | Pressure | Pressure and watches |
| --- | ---: | --- | ---: | ---: | ---: | ---: | ---: |
| x86-64 | 1 | ext2 | 0.986/0.687 | 1.011/0.469 | 4.045/3.846 | 5.684/4.182 |
| x86-64 | 1 | tmpfs | 0.932/0.449 | 0.847/0.381 | 2.763/0.686 | 3.895/2.845 |
| x86-64 | 4 | ext2 | 0.998/0.727 | 0.685/0.461 | 6.089/1.515 | 5.997/1.213 |
| x86-64 | 4 | tmpfs | 0.905/0.626 | 0.969/0.627 | 3.778/1.023 | 5.496/0.844 |
| i686 | 1 | ext2 | 1.660/1.315 | 1.691/1.372 | 4.551/5.174 | 7.858/6.254 |
| i686 | 1 | tmpfs | 1.560/1.241 | 1.561/1.262 | 6.526/4.385 | 3.868/5.161 |
| i686 | 4 | ext2 | 1.569/1.344 | 1.305/1.125 | 7.105/2.116 | 8.174/2.390 |
| i686 | 4 | tmpfs | 1.492/1.243 | 1.208/1.267 | 6.402/1.640 | 7.359/1.808 |

The quiet rows show a small change, and the one-processor pressured rows vary more than that. On four processors under pressure with watches, the x86-64 row falls from 6.0 to 1.2 us on ext2 and from 5.5 to 0.8 us on tmpfs. The i686 rows fall from 8.2 to 2.4 us and 7.4 to 1.8 us. These are per-call elapsed times; the competing work and the host's stalls contribute to the variation. The test covers the absolute directory open, which accounts for only 3,000 of the synthetic load's 48,000 calls. Its gain in Steam remains unmeasured.

## Proof and remaining work

Both kernels linked on the task and code branches. Both linked again with the tmpfs walk's scratch integration. All 24 paired guests printed `OPATH COUNTS DONE` and powered off. The flag checks above the measurement verify that O_PATH with O_NOFOLLOW names the final symbolic link, that O_DIRECTORY on it fails with ENOTDIR and that opening its target with O_PATH and O_TRUNC leaves the file unchanged. The two task branch guests also reached the completion mark.

[race.diff](opath-walk/race.diff) changes the earlier [open race](open-locks/race.c) to check an O_PATH descriptor by fstat and the failure of read with EBADF. For the covered directory it also checks the inode against the two views. The four-processor guests ran beside 300 each of successive renames, removals, mount/unmounts and private namespace mount/unmounts. The normal and lock-checker kernel figures below are the counts of successful naming opens in each row.

| Architecture | Kernel | Rename | Removal | Mount and unmount | Namespace |
| --- | --- | ---: | ---: | ---: | ---: |
| x86-64 | normal | 74204 | 64440 | 101129 | 7383 |
| x86-64 | lock checker | 30276 | 70363 | 108793 | 6281 |
| i686 | normal | 23180 | 54848 | 56032 | 1864 |
| i686 | lock checker | 22054 | 37651 | 28907 | 7321 |

[dir-race.c](opath-walk/dir-race.c) exercises the new O_DIRECTORY path on both volumes under the tmpfs root. Three readers run beside 300 each of directory renames, removals followed by recreation, and bind mounts followed by lazy unmounts. The normal kernels completed 4523 and 978 naming opens on ext2 and tmpfs respectively on x86-64, and 2916 and 1686 on i686. The lock-checker kernels completed 4426 and 1192 on x86-64, and 3002 and 1391 on i686. All eight race guests powered off with their success marks. Every lock-checker run reported zero reports and zero reports not made.

No suite, host test, review, install or Lenovo boot ran. The real library helper and container setup counts, the descriptor-relative cached paths and the next relative open remain open. The absolute and working-directory changes are on `later/opath-walk`; their measurements and scratch integration are retained for the manager. The task branch has not been merged into the milestone.
