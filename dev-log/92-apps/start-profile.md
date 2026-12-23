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
| `sh run.sh own firefox idea` | starts each once, then three times with the processors' own counters running (`cycles.c`) |
| `sh run.sh counting firefox code` | eight starts each, with and without the counting in turn |
| `sh run.sh unwatched steam` | four starts, the last three with the profile alone, with the samples of the waits too, and with the profile alone |
| `sh run.sh same` | starts Firefox and Chromium four times each, every time from one copy of their profiles, which the first run keeps in `profiles/`, so that two kernels compare although a profile is used between them |
| `sh run.sh install` | has Steam's updater install its last update again from the packages it keeps |
| `sh run.sh copies` | starts Steam with and without its container's old copy, in turn |
| `sh run.sh memory` | starts Steam with its container's runtime on the disk and in memory, in turn |
| `sh run.sh profiles` | starts Firefox and Chromium with their profile and cache on the disk and in memory, in turn, since Linux's start has them in memory |
| `sh ahead.sh free`, `sh ahead.sh short` | compares the starts with and without the reading ahead of `nix/read-ahead`, whose files are in `ahead/`, with memory free and with 3 GiB of it free |
| `python3 login.py click chromium`, `beside`, `memory` | logs the account in with the service `rach2-read-ahead` and without it, and starts a program right after the login, while the service reads, or before it with little memory free |
| `python3 login.py trace chromium READER`, `pair chromium READER` | runs a build of the reader by hand after a login, alone and beside the program, or beside it and with no reader by turns |
| `python3 own.py out` | prints what the counters of `run.sh own` say of the programs' own code and the kernel's |
| `python3 table.py -s SYMBOLS` | prints the tables, with the kernel's functions named from `nm -n` of the kernel |
| `python3 compare.py BEFORE AFTER` | prints the middle starts of two directories of records side by side; with `-m without-free=ahead-free` and one directory twice, those of `ahead.sh` |
| `python3 line.py RECORD` | lays one start of Steam out second by second |
| `python3 hunt.py -n 30` | starts Steam in a row beside six busy threads, and leaves all as it is, with the waits and the sockets' queues kept, when a window is missing |
| `sh lost.sh LIBS PROGRAM` | runs PROGRAM, such as `x11-lost-window/xmap.py` on `later/x11-lost-window`, on fresh desktops with labwc's own wlroots and with the one in LIBS, by turns; `own` for LIBS leaves the second out |
| `python3 holds.py run`, `holds.py read DIRECTORY` | traces every hold of the big lock during two warm starts of Steam, and prints who held it and how long |
| `python3 dialog.py` | logs the account in and has polkit ask for its own password, looks whether the dialog's window stands and polkit's helper waits, takes a picture and cancels it |
| `python3 seat.py` | logs the account in at the login window with the machine's keyboard, on the panel, and out again |
| `sh remote.sh CLIENT` | connects twice to a remote desktop of the account, from a listener on the loopback with a credential of its own; CLIENT is `rdp/measure`'s `rdp-measure` |
| `sh run.sh clean` | removes the account, its home and the directory |

The programs draw on a compositor of their own that has no screen, so the panel shows nothing, and their sound goes to a sink that plays nothing. No account signs in to any program. Each but Steam has no network, and Steam installs its update with none. A run stops before its next program when somebody signs in to the machine.

For Linux, `nix-build dev-log/92-apps/start-profile/linux.nix -o DIR` makes the kernel and an initrd, which go to `linux/` beside the scripts with the files that `linux.sh` names. `sh linux.sh arm` on Rach2 and a restart start it once. There `run.sh cold` and `run.sh warm` work as on Rach2, `sh linux.sh check` says what the disks were asked to write, and `sh linux.sh leave` switches the machine off and has its clock start it again. `sh linux.sh restore` on Rach2 puts the boot partition back. The records are in memory under Linux, so they are copied off the machine before it leaves.

## What is counted, and how

* **The drawn window** is the first picture of which nine tenths are the last one's. Every count ends there. `window` is the first toplevel that has the program's title.
* **The kernel's time by cause** is a profile: on Rach2 `bkl/profile` in its whole-kernel mode, on Linux `kprof.c`, which has the kernel's perf events sample each processor for every 4 ms in the kernel and writes the same lines.
* **The kernel's stacks by a counter's interrupt** (`run.sh stacks`) are a sample for each million cycles of a processor's kernel. The tick and Linux's clock are both held back while interrupts are off, and what they then miss is charged on Rach2 to the return to the program and on Linux to the program itself, so the two profiles above do not compare there. On Rach2 this needs a test kernel, `later/nmi-profile-ninth`. In a guest the interrupt is slow and stretches each hold of a lock: the waits for spinlocks were ten times those without it. The samples end at the window, and the table is read once after it, since a read holds the big lock for most of a second.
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
* The second install's kernel, 0333df7565 of 95ec8b1176, takes 16.44 s for a warm start of Steam (16.27 to 16.92, three starts), as the joined one does. It ran without the counting, on the system that has the font caches.
* `rach2.cycleaccount` costs nothing that shows: Steam took 18.34 s without it and Firefox 2.74.
* The font caches of the later system were not installed, so VS Code's rows are without them.

### Steam's warm start, link by link

The seconds come from how long each process was seen, scaled to the start's length, and are good to some 0.3 s.

| | Installed | Joined | Linux |
|---|---:|---:|---:|
| The first `steam`, up to its container | 1.9 | 1.8 | 0.8 |
| `pressure-vessel` sets the container up | 9.0 | 7.6 | 1.9 |
| The second `steam`, up to its first helper window process | 2.6 | 2.1 | 0.8 |
| `steamwebhelper`, up to the sign-in window | 4.3 | 4.3 | 3.6 |

The kernel's seconds of the calls that cost most, from the profile. Linux's calls were not counted, so its microseconds take Rach2's number of calls.

| | Calls | Installed | Joined | Linux | Microseconds a call, installed and Linux |
|---|---:|---:|---:|---:|---|
| `openat` | 125,000 | 4.5 | 4.2 | 0.52 | 36, 4 |
| `unlinkat` | 9,800 | 1.75 | 0.83 | 0.05 | 177, 5 |
| Page faults | 375,000 | 1.7 | 1.7 | 1.0 | 4.4, 2.6 |
| `readlink` | 93,000 | 1.25 | 1.3 | 0.24 | 13, 2.5 |
| `read` | 120,000 | 1.2 | 0.9 | 0.22 | 10, 1.8 |
| `stat`, `access` | 67,000 | 0.86 | 0.87 | 0.23 | 13, 3.4 |
| `linkat` | 6,600 | 0.75 | 0.73 | 0.06 | 114, 9 |
| `close` | 138,000 | 0.61 | 0.57 | 0.10 | 4.4, 0.7 |
| `fstat` | 61,000 | 0.52 | 0.39 | 0.02 | 8.5, 0.4 |

* Steam runs in a `bwrap` from its first process on, whose root is a tmpfs, where each path takes the full walk under the big lock. That walk takes 2.3 to 2.7 s of the start.
* A call relative to an open directory has that directory's path written out first and walks it again from the root (`fd_dir_path`). Writing it out takes 1.3 to 2.5 s; the profile keeps four frames, which leaves 1.2 s of directory reading without its caller.

### Steam with a directory that keeps its path

Loop d's kernel, b093959b71ff, is the second install's, 0333df7565 of 95ec8b1176, with 6cd38e16c alone, by which ext2 keeps the path of a directory. Both ran on the same trial system on one day, one boot each: three warm starts before and six after, the middle one with the least and the most. The kernel's seconds by call come from the profile.

| Seconds | Before | After |
|---|---:|---:|
| Drawn window | 16.44 (16.27 to 16.92) | 13.68 (13.22 to 14.47) |
| The kernel for Steam | 16.25 | 13.03 |
| `pressure-vessel` in the kernel | 4.55 (4.50 to 4.74) | 2.06 (1.97 to 2.06) |
| `openat` | 4.18 (4.11 to 4.26) | 2.49 (2.30 to 2.58) |
| `linkat` | 0.77 (0.76 to 0.83) | 0.30 (0.27 to 0.34) |
| `unlinkat` | 0.85 (0.85 to 0.94) | 0.61 (0.48 to 0.66) |
| Removing the old copy, 8,937 names | 1.3 (1.1 to 1.3) | 0.9 (0.8 to 1.0) |

Making the new copy, 9,382 names or so, takes 4.1 to 4.4 s before and 2.0 s in four of the six starts after; in the other two it ran into the names that follow it, which hides its end. Page faults, the programs' own code and the disk's reads stay as they were. Linux takes 7.41 s for the start.

### The later kernel's repairs together

a8e50dba70, of 08c12a8517, joins that change with the other repairs of the later installation. It ran on the same trial system: seconds to the drawn window of warm starts, the middle one with the least and the most, of six for Steam, Firefox and Chromium and of three for the others. The joined kernel is that of the first table, on an earlier system.

| | Joined, d37cbf3af3 | Later, a8e50dba70 |
|---|---:|---:|
| Steam | 16.44 on 0333df7565 | 12.56 (12.07 to 13.88) |
| VS Code | 4.45 (4.33 to 4.65) | 4.42 (4.38 to 4.47) |
| IDEA | 10.26 (10.00 to 10.52) | 10.17 (10.08 to 10.19) |
| Blender | 1.54 (1.53 to 1.60) | 1.53 (1.52 to 1.54) |
| Firefox | 2.70 (2.62 to 2.75) | 2.86 (2.74 to 2.88) |
| Chromium | 1.62 (1.57 to 1.64) | 1.78 (1.71 to 2.02) |

* The kernel's time for Steam is 10.8 s, after 13.0 with the kept path alone and 16.3 before it, and the threads' waits for the big lock 1.8 s, after 2.9 and 3.5.
* Chromium's own code took 2.77 s in place of 2.23, with a tenth more page faults, and the account's profile had been used since. So the last two rows do not compare the kernels alone.
* `holds.py` traced the first 7.9 s of one start and the last 6.9 s of another. The lock is held for 3.2 s of a start of 12 s, and all threads wait 0.9 s for it without the profile. The middle hold is 1 to 2 us, 99 of 100 are below 80 us and the longest is 5.4 ms.

### The third installation's system

Its kernel is a89b4f5356be of 59faf49c1, the join with the processor's rates, on the system md49iy0k, whose labwc has both window repairs. It ran as a trial, with no cold start: seconds to the drawn window of three warm starts, the middle one with the least and the most, beside d37cbf3af3, for Steam 0333df7565, and Linux.

| | Before | Third installation | Linux |
|---|---:|---:|---:|
| Steam | 16.44 (16.27 to 16.92) | 12.05 (11.86 to 12.07) | 7.41 |
| IDEA | 10.26 (10.00 to 10.52) | 9.94 (9.93 to 10.10) | 8.92 |
| VS Code | 4.45 (4.33 to 4.65) | 4.42 (4.37 to 4.55) | 3.89 |
| Firefox | 2.70 (2.62 to 2.75) | 2.87 (2.81 to 2.96) | 2.14 |
| Chromium | 1.62 (1.57 to 1.64) | 1.70 (1.70 to 1.73) | 1.20 |
| Blender | 1.54 (1.53 to 1.60) | 1.54 (1.53 to 1.54) | 1.39 |

* Firefox and Chromium come later again, by 0.17 and 0.08 s. The kernel's time for them is that of d37cbf3af3 within 0.05 s, 2.05 and 1.75 s; their own code takes 0.17 and 0.48 s more. The next section compares two kernels from one profile.
* `lost.sh -t 1 own` ran `xmap.py 25 4` with the system's own wlroots: 3,425 windows, none missing, the longest after 0.094 s.
* `dialog.py`: the window stood 0.37 s after the question, polkit's helper waited for the password, and closing the window ended the check as dismissed. In a guest the same script fails on a kernel without `SO_PEERPIDFD`, with the helper's line in the journal.
* `remote.sh`: two connections of 2.3 and 1.1 s, the second to the desktop of the first.
* `seat.py`: the panel had loaded 5.7 s after Enter at the login window, and the window was back after the logout. At the end `dmesg` had no error of the kernel's and no unit had failed.
* Around one start of IDEA without the profile and the samples, 24.6 s in all, the timer's part under the big lock ran 1,410 times a second and took 5.5% of a processor, half of it in the part that `bkl/tick` calls `load`, 20 us a time.

### Firefox and Chromium from one profile

`run.sh same` on the third installation's system, with its kernel and then with the second's, 0333df7565, in a trial: four starts each after an uncounted one, seconds to the drawn window.

| | 0333df7565 | a89b4f5356 |
|---|---|---|
| Firefox | 2.95, 2.93, 2.92, 2.97 | 2.86, 2.87, 2.87, 2.88 |
| Chromium | 2.17, 1.74, 1.77, 2.18 | 1.84, 1.75, 1.76, 2.09 |

* Neither comes later on the third installation's kernel than on the second's. What made them later than on d37cbf3af3 is not shown: a change between that kernel and 0333df7565, the use of the profiles, or the system.
* Chromium has two kinds of start on both kernels, about 1.75 s and 2.1 to 2.2 s. The slow kind has 0.9 s more of its own code; its cause is not known.
* The starts on 0333df7565 began 99 s after the restart, the others after 1,042 s.

### Kernels after the third installation's

Each ran as a trial on a twin of the third installation's system, whose own kernel is the first column (`release-system/trykernel.sh`): `run.sh warm`, seconds to the drawn window, the middle of three starts with the least and the most. db6880e5a is that kernel with loop a's four repairs of the page faults. f35a12855 joins these with 24 more commits, among them the larger name cache, `mprotect` and `mmap` without the big lock, and fewer passes of the timer.

| | a89b4f5356, 59faf49c1 | db6880e5a | f35a12855 | Linux |
|---|---:|---:|---:|---:|
| Steam | 12.05 (11.86 to 12.07) | 11.84 (11.80 to 11.86) | 10.44 (10.26 to 10.64) | 7.41 |
| IDEA | 9.94 (9.93 to 10.10) | 10.00 (9.96 to 10.01) | 9.82 (9.56 to 9.88) | 8.92 |
| VS Code | 4.42 (4.37 to 4.55) | 4.33 (4.30 to 4.49) | 4.24 (4.24 to 4.36) | 3.89 |
| Firefox | 2.87 (2.81 to 2.96) | 2.83 (2.71 to 2.83) | 2.75 (2.67 to 3.01) | 2.14 |
| Chromium | 1.70 (1.70 to 1.73) | 1.70 (1.64 to 1.70) | 1.68 (1.62 to 1.79) | 1.20 |
| Blender | 1.54 (1.53 to 1.54) | 1.47 (1.47 to 1.49) | 1.44 (1.43 to 1.44) | 1.39 |

The kernel's seconds for the program, and in them those of the page faults, by the profile:

| | a89b4f5356 | db6880e5a | f35a12855 |
|---|---:|---:|---:|
| Steam | 10.23, 1.69 | 10.00, 1.40 | 8.68, 1.26 |
| IDEA | 3.53, 1.02 | 3.52, 0.83 | 3.12, 0.80 |
| VS Code | 3.20, 1.33 | 3.05, 1.01 | 2.90, 1.03 |
| Firefox | 2.05, 0.64 | 1.81, 0.49 | 1.61, 0.44 |
| Chromium | 1.75, 0.50 | 1.61, 0.39 | 1.52, 0.42 |
| Blender | 0.44, 0.23 | 0.45, 0.22 | 0.38, 0.18 |

* On f35a12855 Steam, IDEA, VS Code and Blender come sooner by more than the starts scatter. Firefox and Chromium do not, whose three starts there scatter by 0.34 and 0.17 s.
* The samples of `waits.c` cost less on f35a12855, which writes the text of /proc files faster, so a part of its gain is the measurement's own.

### The proof of the joined kernel

f35a12855 on the twin of the third installation's system, each check once:

* `dialog.py`: the window stood 0.37 s after the question, polkit's helper waited, and closing the window ended the check as dismissed.
* `seat.py`: a wrong password was refused 0.3 s after Enter and no session began. With the right one the panel had loaded after 5.0 s, and the window was back after the logout.
* `remote.sh`: two connections of 2.2 and 1.1 s, the second to the desktop of the first.
* By cable and by Wi-Fi, 100 of 100 pings came back in each case, the longest after 0.78 and 14.0 ms, and 148 MB arrived with the right digest in 22.6 and 36.0 s.
* The kernel's log had no kind of warning that the third installation's boot had not, and no unit had failed.
* At rest the timer looks at USB 10 times a second, where a89b4f5356 does so 1,900 times. Over 10 s of the camera's stream the count of fallbacks in `/proc/interrupts` grew by 921, and by 8,701 on a89b4f5356: on both about every second look of the timer finds an event with no interrupt pending. The interrupts came at 2,700 to 2,900 a second on both, and both streams were whole. Why a look finds events so often is not known.

### The first starts on the tenth system

On the LENOVO on 2026-12-24, one restart, then Firefox, Chromium and VS Code once each with `run.sh cold-stacks`, on the tenth system's 06c9c320f with the sampler. Linux's are the first starts of 2026-12-23, also one each. Its processor time has its interrupts added, which our tick books to the program.

| | Seconds after the restart | Window drawn, s | Linux | Processor time, s | Linux | Waits for the big lock, s | Text of the mount list, s |
|---|---:|---:|---:|---:|---:|---:|---:|
| Firefox | 17 | 3.20 | 2.97 | 4.96 | 4.76 | 0.44 | 0.18 |
| Chromium | 26 | 3.02 | 2.91 | 4.64 | 4.34 | 0.49 | 0.17 |
| VS Code | 35 | 4.47 | 4.62 | 8.27 | 8.67 | 0.03 | 0 |

* The last two columns are sums over the four processors, whatever ran there. Minutes after a restart the same programs have 0.03 to 0.05 s and under 0.01 s, on an earlier kernel. So they belong to the first half minute, in which the system's services still start. The samples do not name the process that reads the list.
* The text of `/proc/PID/mountinfo` walked the table of mounts, which has those of every namespace, once for each line, under the big lock. `later/mounts-in-order` 6bd7deec4 walks it once and sorts. In a guest with 61 mounts listed and 30 more namespaces a read takes 46 us in place of 576, and 531 in place of 1,063 in a namespace that receives mounts from another, where the search for the sending group is the rest (`vfs_mount_sender`). Six tables of 349 lines are the same to the byte on both kernels.
* Not measured: first starts with that repair on the LENOVO.

### What the measurement costs

On the same system, by turns with neither the samples of `waits.c` nor the profile and with both, two starts each way after an uncounted one, seconds to the drawn window:

| | With neither | With both | Later by |
|---|---:|---:|---:|
| Steam | 11.44, 11.45 | 12.01, 12.27 | 0.69 |
| IDEA | 9.52, 9.78 | 10.11, 10.21 | 0.51 |
| VS Code | 4.28, 4.15 | 4.61, 4.45 | 0.32 |
| Firefox | 2.78, 2.73 | 2.90, 2.86 | 0.12 |
| Chromium | 1.76, 1.71 | 1.81, 1.71 | 0.02 |

* The other tables of warm starts have both in them, Linux's too, where `waits.c` ran beside `kprof`. What the samples cost on both systems is in the next section; what the profile costs on Linux nobody measured.
* Over the whole block, 450 s with 25 starts and their pauses, the timer's handler passed its locked part 1,334 times a second and all its parts took 21.9 s, 4.9% of a processor: `load` 11.1 s, 18.6 us a time, `usb` 2.9 s and `wake` 1.6 s.

### Steam on both systems without the samples

`waits.c` opens three files of `/proc` for each thread it looks at, some 33,000 in one start of Steam, and every one is kernel time that the profile counts. So Steam started on f35a12855 and on Linux 6.18.67 without a count, with the profile alone, with the samples too, and with the profile alone again, each four in one boot. Kernel time in seconds over all processors:

| | Rach2 | Linux | Rach2 more | The samples, Rach2 | The samples, Linux |
|---|---:|---:|---:|---:|---:|
| open, stat, access, close | 2.44, 2.10 | 1.12, 1.04 | 1.19 | 0.95 | 0.30 |
| rename, unlink, make a name | 0.72, 0.70 | 0.14, 0.14 | 0.57 | -0.06 | 0.01 |
| page faults | 1.15, 1.17 | 0.86, 0.93 | 0.27 | 0.08 | 0.02 |
| read, write, `fstat` | 0.36, 0.33 | 0.14, 0.16 | 0.20 | 0.51 | 0.16 |
| poll, epoll, select | 0.28, 0.26 | 0.11, 0.13 | 0.15 | 0.00 | 0.01 |
| sockets | 0.25, 0.18 | 0.08, 0.05 | 0.15 | 0.05 | 0.00 |
| fsync | 0.12, 0.12 | 0, 0 | 0.12 | 0.02 | 0 |
| mounts | 0.08, 0.08 | 0, 0 | 0.08 | 0.03 | 0 |
| fork, exec, exit | 0.28, 0.26 | 0.20, 0.20 | 0.07 | 0.03 | 0.00 |
| futex | 0.10, 0.12 | 0.05, 0.04 | 0.07 | 0.04 | 0.03 |
| mmap, mprotect, munmap, madvise | 0.25, 0.23 | 0.18, 0.26 | 0.02 | 0.06 | 0.01 |
| other calls | 0.65, 0.70 | 0.65, 0.71 | 0.00 | 0.12 | 0.16 |
| all | 6.92, 6.40 | 4.16, 3.82 | 2.67 | 1.85 | 0.41 |
| the drawn window | 9.80, 9.88 | 7.40, 7.28 | 2.50 | 0.53 | 0.15 |

* "The samples" is the start with them less the mean of the two without. The gap of the sums with the samples in them, 4.8 s, is 2.1 s too wide.
* Names, in the first two rows, are two thirds of the gap.
* The waits for the big lock are 0.60 and 0.45 s in all without the samples and 1.11 s with them.
* On Linux 0.52 to 0.56 s of the other calls are samples whose call `kprof` could not name, most of them in the entry code. They belong to all the rows.
* The sums hold the ioctls, the kernel's threads and the interrupts too. Rach2's profile hangs on the timer's interrupt and does not see it, so interrupts do not compare.

### Steam's window under load

A guest's Steam twice made its sign-in window without the compositor listing it. On the Lenovo with 0333df7565, `hunt.py` started Steam 30 times in a row beside six busy threads, at a load of 8, and the window came each time, after 25 to 30 s. That speaks against a fault of one start in seven, as the guest had it with a later kernel, and not against a rare one.

The cause is in wlroots, and the Lenovo has it too. `lost.sh` ran `xmap.py`, whose four clients each map one window after another, for 25 s a turn on 0333df7565. With wlroots 0.20.2 as it is, a window was lost in each of four turns, a client's first or third, just after Xwayland had started. With the repairs of both faults that `xwayland/xwm.c` has, none of 13,537 was. Which of the two did it was not tried apart; the log line of the first repair came in no turn. A single client that connects while Xwayland starts lost no window in 17 turns with either library.

### Single calls

One thread's calls in microseconds with warm caches, the first of two runs that agree within 0.3. Rach2 ran without the counting. On Linux the directory of the ext4 row lies under an overlay, whose own cost it includes.

| | `gettid` | `fstat` | `stat` | `access` | `readlink` | `open` | `close` | a missing name |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| ext2, Rach2 | 0.17 | 0.46 | 3.31 | 3.13 | 3.20 | 9.6 | 1.75 | 2.91 |
| ext4, Linux | 0.42 | 0.74 | 2.89 | 2.68 | 2.88 | 4.7 | 1.45 | 2.46 |
| tmpfs, Rach2 | | | 4.78 | 4.37 | 4.37 | 9.3 | 1.57 | 4.20 |
| tmpfs, Linux | | | 2.00 | 1.84 | 1.92 | 2.7 | 0.71 | 2.60 |

### The reading ahead

`ahead.sh free` with b0b2a956c on the installed kernel, three starts each way in turn: the middle one with the least and the most, and the MiB read from the disk until the window was drawn. Names and inodes stay in memory between the starts, so these are not starts right after a restart.

| | Without | With | MiB, without and with |
|---|---:|---:|---:|
| Chromium | 3.45 (3.43 to 3.46) | 2.40 (2.34 to 2.42) | 357, 14 |
| Blender | 2.35 (2.34 to 2.38) | 1.64 (1.61 to 1.67) | 198, 3 |
| VS Code | 5.33 (5.24 to 5.55) | 4.79 (4.73 to 4.82) | 260, 64 |
| Firefox | 3.83 (3.71 to 4.12) | 3.34 (3.28 to 3.46) | 168, 30 |
| Steam | 19.39 (19.33 to 19.58) | 19.07 (18.63 to 19.78) | 678, 506 |
| IDEA | 10.27 (9.98 to 10.73) | 10.15 (9.60 to 10.15) | 388, 65 |

The reader takes 7.4 s for 1.92 GiB. It reads only while a quarter of the memory is free, so with 3 GiB of 16 free it reads nothing.

`login.py` on the system that has the service, by logins of the account in turn, seconds to the drawn window:

| | With the service | Without |
|---|---:|---:|
| Chromium, 1 s after the panel | 3.00, 3.09, 3.41 | 3.07, 3.09, 3.17 |
| Chromium, 1 s after the reader began | 3.95, 3.97, 4.03 | 3.75, 3.86, 3.97 |
| Steam, 1 s after the reader began | 19.4, 19.6, 20.1, 20.9 | 19.1, 19.4, 19.5, 20.7 |

* The reader begins 11 to 15 s after the login and needs some 20 s when nothing else runs, so a program started sooner gains nothing. The panel is loaded after 2.4 to 2.6 s with the service and without it.
* Beside Chromium it gave up after two minutes: 117 pauses in Chromium's list, 111 of them after a piece that came from memory, with one request in flight and nothing else read or written. The rule of 9a73b4b5b5 finished all lists there, with 147 such pauses, which took 68 s. By the code the request is the kernel's own reading ahead: `POSIX_FADV_RANDOM` stops it at a page that memory lacks, and not at a page in memory that an earlier reading ahead marked (`fc_async_ra`). A guest has forced it since. With the rule of cb1e64340, which counts that request as the reader's own, all six lists took 17 s beside Chromium in place of 85, and Chromium started as fast as without a reader: 3.29, 3.30 and 3.32 s to the drawn window against 3.28, 3.31 and 3.45, by turns. That rule hid the reads of other programs, and the one that took its place only asks for its pages; [its page](read-ahead-rule.md) has its runs on the Lenovo.
* With Chromium running and the memory taken down to 1 GiB while it read, it ended by itself, and no page was swapped or taken back.

## Limits

* Under Linux what is written goes to a tmpfs above the read-only partitions, so a rename, an unlink and an fsync wait for no disk there. Reads, page faults, opens and the processors' time compare.
* The calls of a 32-bit program count under their i386 numbers and so under a wrong cause. Steam's client is of 64 bits, but for a few of its helpers.
* `waits.c` reads `/proc`, which takes the big lock on Rach2, so a hold of its own can be the longest of a start. The table names the process.
* Linux's `kernel` row leaves out interrupts, which the rows by cause have.
* A session of `login.py` is not at the seat, so the network applet's scan asks for a password in a dialog. On a kernel without `SO_PEERPIDFD` the dialog failed and closed, and each login left three failed units of `polkit-agent-helper@`, which `systemctl reset-failed` clears. On one with it the dialog stays, and a window under it counts as drawn only when the dialog is there: 5.8 s in place of some 2.9 in a start of Chromium. `login.py` therefore holds the applet back; the logins recorded on this page had it.
