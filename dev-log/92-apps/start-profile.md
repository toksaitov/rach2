# Where the time of six programs' starts goes

Firefox, Chromium, VS Code, Steam, IDEA and Blender, each from its command to its drawn window, cold right after a restart and warm. The scripts in `start-profile/` give, for one start, the processors' time of the program, the kernel's part of it by cause, the waits for the disk, for the big lock and for other locks, the calls that change a name or save a file, and the longest hold of the big lock with its path. They run on Rach2 and, for a comparison on the same machine, on NixOS's own Linux kernel over the same installed system.

## Use

As root on the installed system, in a directory of the data partition that holds `start-profile/` and `tests/graphics/zoom.py`:

| Command | What it does |
|---|---|
| `sh run.sh first` | makes the account `startbench` and starts each program once, which sets up its profile there |
| `sh run.sh arm`, then a restart | has that one start count each call's time (`rach2.cycleaccount`) |
| `sh run.sh cold` | starts each program once; run it right after the restart |
| `sh run.sh arm KERNEL`, then a restart | has that one start be of KERNEL, a file of the directory, which GRUB reads from the data partition |
| `sh run.sh disarm` | puts the boot menu back, and the whole boot partition after a KERNEL |
| `sh run.sh warm` | starts each once without a count, then three times |
| `sh run.sh counting firefox code` | eight starts each, with and without the counting in turn |
| `sh run.sh install` | has Steam's updater install its last update again from the packages it keeps |
| `sh run.sh copies` | starts Steam with and without its container's old copy, in turn |
| `sh run.sh memory` | starts Steam with its container's runtime on the disk and in memory, in turn |
| `sh ahead.sh free`, `sh ahead.sh short` | compares the starts with and without the reading ahead of `nix/read-ahead`, whose files are in `ahead/`, with memory free and with 3 GiB of it free |
| `python3 table.py -s SYMBOLS` | prints the tables, with the kernel's functions named from `nm -n` of the kernel |
| `python3 compare.py BEFORE AFTER` | prints the middle starts of two directories of records side by side; with `-m without-free=ahead-free` and one directory twice, those of `ahead.sh` |
| `python3 line.py RECORD` | lays one start of Steam out second by second |
| `sh run.sh clean` | removes the account, its home and the directory |

The programs draw on a compositor of their own that has no screen, so the panel shows nothing, and their sound goes to a sink that plays nothing. No account signs in to any program. Each but Steam has no network, and Steam installs its update with none. A run stops before its next program when somebody signs in to the machine.

For Linux, `nix-build dev-log/92-apps/start-profile/linux.nix -o DIR` makes the kernel and an initrd, which go to `linux/` beside the scripts with the files that `linux.sh` names. `sh linux.sh arm` on Rach2 and a restart start it once. There `run.sh cold` and `run.sh warm` work as on Rach2, `sh linux.sh check` says what the disks were asked to write, and `sh linux.sh leave` switches the machine off and has its clock start it again. `sh linux.sh restore` on Rach2 puts the boot partition back. The records are in memory under Linux, so they are copied off the machine before it leaves.

## What is counted, and how

* **The drawn window** is the first picture of which nine tenths are the last one's. Every count ends there. `window` is the first toplevel that has the program's title.
* **The kernel's time by cause** is a profile: on Rach2 `bkl/profile` in its whole-kernel mode, on Linux `kprof.c`, which has the kernel's perf events sample each processor for every 4 ms in the kernel and writes the same lines.
* **The waits for the disk** are the pressure of the program's cgroup, `some` and `full`.
* **The waits for the big lock** come from `bkl/calls`, over all threads, so they can be longer than the start.
* **The time of renames, unlinks and fsyncs** is the kernel's own per call, from its entry to its return, with `rach2.cycleaccount`. Its sleep is what remains without the time it ran and waited for the big lock.
* **The longest hold** is the oldest that `bkl/long` sampled at 16 ms or more. It keeps 32.

## Results

On the Lenovo on 2026-12-23, seconds to the drawn window. The installed kernel is 58310f9c65, the joined one d37cbf3af3, and Linux is 6.18.67 over the same installed programs. The Rach2 columns have two rounds each, measured in the order installed, joined, joined, installed; a cold start is the middle of two there and a single one under Linux, a warm one the middle of six and of three.

| | Installed, cold | Joined, cold | Linux, cold | Installed, warm | Joined, warm | Linux, warm |
|---|---:|---:|---:|---:|---:|---:|
| Firefox | 3.79 | 3.68 | 2.97 | 2.75 | 2.70 | 2.14 |
| Chromium | 3.82 | 3.48 | 2.91 | 1.75 | 1.62 | 1.20 |
| VS Code | 5.31 | 5.17 | 4.62 | 4.85 | 4.45 | 3.89 |
| Steam | 20.56 | 19.42 | 11.56 | 18.27 | 16.24 | 7.41 |
| IDEA | 10.60 | 10.25 | 9.71 | 10.01 | 10.26 | 8.92 |
| Blender | 2.47 | 2.46 | 2.31 | 1.54 | 1.54 | 1.39 |

* The programs' own code takes about the same time on both systems. The kernel's time makes the difference: 19.0 s of a warm start of Steam on the installed kernel, 16.7 on the joined one and 4.0 on Linux.
* Steam's container makes most of Steam's gap. `pressure-vessel` removes its old copy of the container's files and makes a new one, one name after another, in 9.0 s on the installed kernel, 7.6 on the joined one and 1.9 on Linux.
* `openat` is the dearest call there, 4.5 s in 125,000 calls against Linux's 0.5. Steam runs in a `bwrap` whose root is a tmpfs, where each path takes the full walk under the big lock. A call relative to an open directory also has that directory's path written out first and walked again from the root.
* `rach2.cycleaccount` costs nothing that shows: Steam took 18.34 s without it and Firefox 2.74.
* The font caches of the later system were not installed, so VS Code's rows are without them.

## Limits

* Under Linux what is written goes to a tmpfs above the read-only partitions, so a rename, an unlink and an fsync wait for no disk there. Reads, page faults, opens and the processors' time compare.
* The calls of a 32-bit program count under their i386 numbers and so under a wrong cause. Steam's client is of 64 bits, but for a few of its helpers.
* `waits.c` reads `/proc`, which takes the big lock on Rach2, so a hold of its own can be the longest of a start. The table names the process.
* Linux's `kernel` row leaves out interrupts, which the rows by cause have.
