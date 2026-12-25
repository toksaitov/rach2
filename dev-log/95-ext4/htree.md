# The index of large directories: proof with Linux, and cost

Taken on 2026-12-25 on the testing PC in QEMU with KVM, 4 processors, volumes in memory, on the kernels of task #7002. Linux is Debian's 6.12.107 of `tests/system/ext4/mklinux.sh`. The design is in [ext2.Readme.md](../../rach2/sys/fs/ext2.Readme.md#indexed-directories), and the tests that run with the suites are `tests/host/ext4_htree_hosttest.c` and `tests/fuzz/ext4_htree_fuzz.c`.

## Rach2 and Linux in turn

`htree/turns.sh` has both change the same directory in turn, five times each, on six volumes: ext3 with blocks of 4, 2 and 1 KiB and each of the three hashes, 48 names among them that share three hashes of the legacy kind, and one volume that Rach2 filled as ext2 before it got a journal, so that its directory has no index. A turn looks for each of 24,000 names, lists the directory twice, makes 10,000 changes (30,000 in the first turn) from four processes while a fifth lists, and looks and lists again. `e2fsck -fn` reads every volume after every turn.

* With the x86-64 kernel and with the i686 one: ten turns, no fault, and nothing for `e2fsck` to say.
* The first run of the final kernel stopped at a listing of Linux's that gave names twice. That is a fault of Linux's in a directory without an index, forced by `htree/again.c` and recorded in [upstream.md](upstream.md#linuxs-ext4-lists-a-block-again-when-its-last-names-go). The judge now lets Linux do so there.

## What a large directory costs

`htree/large.c`: one directory of 100,000 names, microseconds a call, one run. `find` is a first look-up after a new mount and `absent` one of a name that is not there.

| | make | find | again | absent | list, a name | unlink |
|---|---:|---:|---:|---:|---:|---:|
| Rach2, ext2 | 407 | 249 | 0.8 | 204 | 0.04 | 398 |
| Rach2, ext3 with the index | 5.3 | 63 | 0.7 | 16 | 0.32 | 3.3 |
| Linux, ext3 | 3.5 | 62 | 0.5 | 16 | 0.25 | 1.7 |

A listing costs more with the index than without, since it sorts the names by their hashes, as Linux does.

## The calls on names

`../94-big-lock/writes/names-scale.sh`, directories of 250 names, microseconds a call by one process and by four at once:

| | Rach2, ext2 | | Rach2, ext3 | | Linux, ext4 | |
|---|---:|---:|---:|---:|---:|---:|
| create and close | 4.3 | 14 | 3.8 | 7.9 | 7.4 | 26 |
| `link` | 3.0 | 6.4 | 2.7 | 4.1 | 5.3 | 5.6 |
| `rename`, a file with two names | 574 | 556 | 6.3 | 11 | 8.5 | 8.9 |
| `unlink` of one of the two | 4.5 | 17 | 2.0 | 3.9 | 6.3 | 3.4 |
| `unlink` of the last | 3.6 | 13 | 2.9 | 11 | 5.1 | 5.3 |
| `mkdir` | 52 | 328 | 3.8 | 18 | 11 | 19 |
| `rmdir` | 6.3 | 52 | 4.3 | 18 | 7.6 | 11 |
| list one directory | 1.3 | 1.7 | 5.2 | 5.0 | 3.3 | 3.4 |

* Linux's volume has checksums and ours has none. [figures.md](figures.md#the-names) has the rows with checksums on both.
* `rename` took 13 us at first. debugfs's `profile` gave two thirds of it to the records of one block, each checked by three calls and its name copied out. A search now goes past them in one loop (`dir_skip`).
* Four processes that remove last names, or make and remove directories, still wait for one another. Their directories are their own, so the wait is not for the index.

## Running them

`../94-big-lock/timers-graphics/build.sh` builds each program, `tests/system/ext4/mklinux.sh OUT PROGRAM` makes a Linux guest of it, and the head of each script says the rest.
