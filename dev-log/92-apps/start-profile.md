# Where the time of six programs' starts goes

Firefox, Chromium, VS Code, Steam, IDEA and Blender, each from its command to its drawn window, cold right after a restart and warm. The scripts in `start-profile/` give, for one start, the processors' time of the program, the kernel's part of it by cause, the waits for the disk, for the big lock and for other locks, the calls that change a name or save a file, and the longest hold of the big lock with its path. They run on Rach2 and, for a comparison on the same machine, on NixOS's own Linux kernel over the same installed system.

## Use

As root on the installed system, in a directory of the data partition that holds `start-profile/` and `tests/graphics/zoom.py`:

| Command | What it does |
|---|---|
| `sh run.sh first` | makes the account `startbench` and starts each program once, which sets up its profile there |
| `sh run.sh arm`, then a restart | has that one start count each call's time (`rach2.cycleaccount`) |
| `sh run.sh cold` | starts each program once; run it right after the restart |
| `sh run.sh disarm` | puts the boot menu back |
| `sh run.sh warm` | starts each once without a count, then three times |
| `sh run.sh counting firefox code` | eight starts each, with and without the counting in turn |
| `sh run.sh install` | has Steam's updater install its last update again from the packages it keeps |
| `python3 table.py -s SYMBOLS` | prints the tables, with the kernel's functions named from `nm -n` of the kernel |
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

## Limits

* Under Linux what is written goes to a tmpfs above the read-only partitions, so a rename, an unlink and an fsync wait for no disk there. Reads, page faults, opens and the processors' time compare.
* The calls of a 32-bit program count under their i386 numbers and so under a wrong cause. Steam's client is of 64 bits, but for a few of its helpers.
* `waits.c` reads `/proc`, which takes the big lock on Rach2, so a hold of its own can be the longest of a start. The table names the process.
* Linux's `kernel` row leaves out interrupts, which the rows by cause have.
