# Names, places and the types in memory without the big lock

The part of 94-9 of [the plan](plan.md) for what `syscall_fs.c` and `fs/` had left (#6934), written on 24 December 2026 and read beside Linux 6.18.67. The code is on `later/names-left` and joined on `later/lock-out`, up to 00315e88fa. All of it ran in QEMU on the testing host and nothing on the LENOVO.

* **Done:** `unlink`, `openat2`, the calls on the root and the working directory, `statfs`, the calls that make a mount in steps, names below an open directory of `/proc`, `/sys` and `/dev`, inotify, the four small types in memory, the nodes that drivers register in `/dev`, the walk of a path itself, and the second tries of `stat`, `access`, `readlink` and `statfs`.
* **Left:** the second tries of the other calls, which take the lock and walk again when eight tries lost to other changes or the first walk could not go on; then the making, the end and the change of options of a volume's mount.
* **Holds by calls** of the installed desktop's system fell from 57,687 to 5,988 up to the login screen, and from 29,207 to 2,028 in one login. The parts of other cards are in those figures. A third of what is left is `openat`, 1,967 up to the login screen.

## What each part has in place of the lock

| Part | Ours | Linux |
|---|---|---|
| a name below a directory of a table | the walk comes down to it again from the mount's root and asks at the end whether it is still that directory (`walk_from_table`) | the dentry |
| a name made under `/dev` | a spinlock over the list and its tables, held for a chain or two at a time | the directory's `i_rwsem`, the dentry |
| a root and a working directory | the spinlock of `struct fs_struct` and its count | `fs->lock`, `fs->seq` |
| a file of mqueue, debugfs, pstore or nsfs | a lock and a count of its type; freed a grace period after its last user | the inode's count |
| a node a driver registers | a mutex for the registrations, one hold of a spinlock for a look, a count of the opens under way, for which a withdrawal waits | `chrdevs_lock`, `cdev_get`, devtmpfs's thread |
| the last try of a walk | the one sequence; the big lock only while a KRFFS is mounted | references, and `mount_lock`'s sequence |
| a call whose first walk could not go on | no lock while no KRFFS is mounted; a walk that ends on one mounted meanwhile runs the call again (`vfs_names_lock`) | references |
| a walk that loses again and again | a change of a name waits for it before it begins, 20 ms at most | a walk goes on with references; `prepend_path`, which reads the names above, takes `rename_lock` |

## The races, forced once

Each ran for 2 to 5 s with a window held open, on x86-64, i686 and the lock checker's kernel, and once on x86-64 with its protection taken out. With the protection every count is 0 and the lock checker reported nothing.

| Race | Without the protection |
|---|---|
| two interfaces swap names, and a program asks below the directory of one | 9 wrong of 21,888 |
| a mount comes over an open directory of `/sys` | 784 wrong |
| a process ends and the next takes its number | 13 wrong of 539,482 |
| a mount made in steps ends beside a scan of who sees it | 227 scans without end |
| a name made under `/dev` goes while it is read ([made.c](places/made.c)) | the kernel stops |
| `chmod` of such a name beside its change of owner | 7,916 of 9,238 rounds land on the new owner's |
| threads that share their directories move them beside a mount that moves ([share.c](places/share.c)) | an old path after 111 of 299 moves |
| a file of the four types ends beside a walk to it ([kinds.c](places/kinds.c)) | mqueue hangs, debugfs and pstore read a freed file; for nsfs nothing, since the walk holds the bind before the file |
| a node of `/dev` is registered, read and withdrawn ([regs.c](places/regs.c)) | the mode of another node, 24 opens of a freed node, one name registered twice |
| a KRFFS is mounted under a walk that began without the lock ([stray.c](places/stray.c)) | the walk comes to it, but no answer was wrong: the check rests on reading |

[crowd.c](places/crowd.c) has walks that go again for every change beside four threads that rename without end, 3 s on six processors. The first figure is the mean and the second the longest, in us. The host was busy, and a second series had calls of 100 ms and more on every kernel.

| | Before, b24ec85129 | Now | Now, no change waits |
|---|---:|---:|---:|
| `stat` through `..` | 289, 10,007 | 1,152, 14,113 | 4,946, 59,269 |
| a bind and its unmount | 795, 50,848 | 637, 6,010 | 1,081, 14,074 |
| a file made and removed through `..` | 614, 56,008 | 2,010, 16,063 | 7,664, 46,337 |
| renames | 1,342,133 | 681,175 | 1,064,168 |

## The answers

[tabs.c](places/tabs.c) asks 23,000 questions about names below 60 directories of the tables, as root and as a user. The rows that changed answer as Linux does now:

* `absent/..` is `ENOENT`, where it gave the directory, and `file/..` is `ENOTDIR`.
* `mkdir`, `symlink`, `unlink` and `rmdir` of a path past an absent name of `/dev` are `ENOENT`, where they were `ENOTDIR`.
* A name too long only because of the directory's own path, as one of 4,080 bytes below `/sys/kernel/debug`, is `ENOENT`, where it was `ENAMETOOLONG`.

With every walk forced into its last try (`k10big` of [hook10.py](places/hook10.py)) nine rows differ: six give the older answer for a name that is too long, and three hold the size of the log itself. The rows are the same with the big lock of the calls and without it (`k10free`), and the same again once `stat`, `access`, `readlink` and `statfs` left it.

## Old faults repaired on the way

* A file of `/proc/PID` kept open and read again gave the text of the next process with that number. It gives `ESRCH`.
* `fchdir` stored a path made before a mount moved.
* A read of a link of `/proc` to a directory of debugfs took the big lock inside a spinlock, and the machine stopped.
* A watch on a tmpfs file, added while its last name went, stayed for good.
* A listing of the names made under `/dev` left one out when another was removed, and a made directory of mode 0700 let any user in.
* Two first binds of a namespace at once could make two mounts of nsfs.
* The last user of a namespace of message queues unmounted them under the lock of the namespace files.

## Known corners

None loses data.

* A mount hidden by `pivot_root` keeps a parent that is a bind while some namespace still sees that file system.
* After an unmount that answered 0 beside a program's long operation, the disk is let go of only at the next change of mounts.
* The mounts of a namespace that ended stay connected to one another.
* `getcwd` after a lazy unmount still answers the old path. A process that unshares or forks its directories in the moment a mount moves may keep the old text until its next `chdir`.
* A `sync` asleep in a dead FUSE mount holds a plain `umount` of it for good, also when binds keep it. An `umount` of a mount that five threads keep busy may wait for 2 s.
* Three renames within microseconds can deceive the second try of a call below an interface's directory.
* An open of a file of `/proc` is checked by number before its process is kept.
* A descriptor of a withdrawn node of `/dev` may give the numbers of the node that took its place.
* Other than on Linux: an `unlink` or a `rename` of an absent name of `/dev` is `EROFS`; an open of a device by a link made there tells no watch of `/dev`; a watch added on an overlay beside an `unlink` may stay until its instance closes; after `pivot_root` a working directory on the old root is not reached again.

## Running the programs

Each program is the first process of a small guest and writes to `/out`. `guest.sh KERNEL PROGRAM LOG WORDS` boots it; the words name the seconds and the windows, as the first comment of each program and hook says. `hookN.py TREE` puts the windows and the controls into a copy of the kernel's sources: 7 for `share.c`, 8 for `kinds.c`, 9 for `regs.c`, 10 for `crowd.c` and `stray.c`. `compare.py OLD NEW` compares two logs of `tabs.c`. `stray.c` needs `KR=1`, which makes the second disk a KRFFS.
