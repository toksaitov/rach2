# Reading the programs' files ahead after a login

[Issue #6860](https://github.com/toksaitov/rach2/issues/6860). The first start of a large program after a restart is slower than a later one, since its files come from the disk. `rach2-read-ahead` reads them after the login, while nobody else uses the disk and a quarter of the memory is free. [Its Readme](../../nix/read-ahead/Readme.md) says how it works and [rach2-read-ahead(8)](../../man/man8/rach2-read-ahead.8) what it promises; this is how it was made and measured.

All of it was measured in QEMU on the testing host. The LENOVO was not touched; its figures come from issue #6858.

## What a start reads

| Program | Files | Runs | MiB in the list |
|---|---:|---:|---:|
| Firefox | 50 | 250 | 158.9 |
| Chromium | 327 | 722 | 416.6 |
| VS Code | 110 | 309 | 207.8 |
| IDEA, to its agreement window | 1614 | 2642 | 754.8 |
| Steam, without its own client | 918 | 1349 | 218.1 |
| Blender | 337 | 718 | 223.1 |

The six lists name 1865 MiB in all, once a page that several programs read is counted once. The lists are in the order in which a start first reads each file. 384 MiB of the files' pages are in memory after any login and are in no list.

## The first start after a restart

Three boots each way, each program started once in a boot, in the order of the table, after the reading had ended or 45 s after the panel. Medians, with the least and the most in brackets: seconds to the window, and MiB that the disk read until then.

| Program | Without | With the reading ahead |
|---|---:|---:|
| Firefox | 3.78 s (3.05 to 5.51), 147 MiB | 2.68 s (2.38 to 2.99), 22 MiB |
| Chromium | 4.38 s (3.43 to 5.62), 368 MiB | 1.71 s (1.49 to 3.23), 18 MiB |
| VS Code | 3.51 s (3.29 to 4.27), 161 MiB | 1.47 s (1.41 to 1.58), 7 MiB |
| Steam | 27.45 s (27.11 to 28.11), 462 MiB | 33.45 s (28.15 to 37.17), 330 MiB |
| Blender | 2.13 s (1.76 to 2.42), 169 MiB | 1.03 s (0.75 to 1.23), 4 MiB |

* **Two guests.** Each way had a guest of its own, copies of one disk, and the one without the reading was the slower of the two: its panel came some 0.5 s later too, before any reading. The MiB do not depend on that. In the rounds below, where all the ways share a guest, Firefox, Chromium and Blender gain as much, and VS Code nothing.
* **Steam** gains nothing. Its window waits for its own client, which is in the home directory and in no list, and for the network.
* **IDEA** has no fair figure here. With the reading its window came after 10.87 to 13.78 s, without it after 25.52 and 30.67 s; but in the guest without it IDEA also used 43 to 52 s of the processors, against 9 to 27, and read some 200 MiB more than in the first cold boots, so its home differed after the many starts that the rounds had cut short. The rounds have 4.99 s cold and 4.43 s ahead. A third start did not come up: IDEA's lock from the boot before named a process number that the new boot had given out again, and IDEA took itself to be running.
* **On the LENOVO** the same start is best compared on one installation, with the service and with the entry hidden: `Hidden=true` in `~/.config/autostart/rach2-read-ahead.desktop` of the test's account.

## While another program starts

Each start began from a cache without the lists' files: alone (cold), after its own list was read (ahead), beside the reading of the other five lists (beside), and beside `dd`, which reads the same files and gives way to nobody (greedy). Medians of three rounds, seconds to the window and MiB that the disk read until then, everybody's reads included.

| Program | Cold | Ahead | Beside | Greedy |
|---|---:|---:|---:|---:|
| Firefox | 2.64 s, 125 MiB | 1.10 s, 1 MiB | 1.39 s, 124 MiB | 3.16 s, 749 MiB |
| Chromium | 2.25 s, 351 MiB | 1.41 s, 4 MiB | 3.52 s, 351 MiB | 6.46 s, 1605 MiB |
| VS Code | 1.28 s, 164 MiB | 1.31 s, 12 MiB | 1.74 s, 156 MiB | 3.56 s, 775 MiB |
| IDEA | 4.99 s, 429 MiB | 4.43 s, 10 MiB | 5.37 s, 400 MiB | 9.39 s, 1771 MiB |
| Steam | 15.16 s, 190 MiB | 16.58 s, 5 MiB | 13.39 s, 551 MiB | 21.26 s, 3772 MiB |
| Blender | 1.87 s, 164 MiB | 0.57 s, 1 MiB | 1.15 s, 165 MiB | 3.60 s, 855 MiB |

The disk says it most clearly: beside the reader it read what a start alone has it read, for every program but Steam, so the reader stood still. Beside `dd` it read four to six times as much, and the window came later. The seconds scatter with the load of the host, on which others' guests ran. Of nine more pairs of a cold start and one beside the reader, of Firefox, Chromium, VS Code and IDEA, the one beside it was the faster in five and the slower in four. Steam's start leaves the disk at rest for seconds, and the reader goes on in those.

## The login, the memory and the remote desktop

* **The login.** The panel came 1.85 to 2.03 s after the session's start in four boots with the service, and 2.20 to 2.53 s in four boots of another guest whose account hides the entry. The session starts the entry after the panel, so the difference is the guests' and no gain. In one guest alone the login was not compared.
* **The cost.** On a quiet host the six lists took 14 s after the login, of which 7 s were rests, and 1.6 s of a processor in the idle class; on a loaded host 20 s and more, and up to 2.8 s of a processor.
* **Memory.** A program that took 5 GiB while the lists were read ended the reading with 2034 MiB free of 8170, and on a machine of 3 GiB it ended after 1372 MiB. The kernel took back no page from anybody in either case.
* **The remote desktop.** The service starts there too. Its session has a runtime directory and a bus of its own, in which `systemctl --user` finds no manager, so the entry names the account's.
* **Off.** A system built with `rach2.desktop.readAhead = false` has no entry, service, program or list. On, they are 457 KB.

## Two faults of the first version

* It rested after about every fifteenth file of IDEA's list on a freshly booted machine, 104 times and 52 s in all. The kernel's cache of the disk's blocks reads 128 KiB for each block of a file's map that it lacks, and the program took them for another's reads. It now counts them as its own where a file's map can need one, and the list takes 4 s. The message of the commit that repaired it, b44ede805, says every eighth file, which is wrong.
* Over the remote desktop it did not start, as above.

## The method

[guest.sh](read-ahead/guest.sh) runs the installed desktop with the GNU root beside it, 4 processors, 8 GiB of memory and two disks that give 250 MiB a second together, on Rach2 or on Linux 6.18.67. [lists.sh](read-ahead/lists.sh) makes the lists: Linux names the files and their order by its trace of the page cache ([record.py](read-ahead/record.py)), and Rach2's own cache after a cold start gives the pages ([cached.py](read-ahead/cached.py)). It made Blender's list a second time: 221.2 MiB of the first one's 223.1 were the same. [start.py](read-ahead/start.py) times a start, [first.sh](read-ahead/first.sh) the starts after a boot, [rounds.sh](read-ahead/rounds.sh) the four ways, [login.sh](read-ahead/login.sh) the login and [memory.sh](read-ahead/memory.sh) the end of the reading. The trial of the repaired form, issue #6874, added [turns.sh](read-ahead/turns.sh), the first starts after a restart in one guest in turn, [beside.sh](read-ahead/beside.sh), what the two minutes read beside other work at the disk, and [sudden.sh](read-ahead/sudden.sh), a start after another program has taken the memory.

Linux's lists would not do for Rach2: for the same cold start Linux read 457 MiB for Firefox and 2181 for IDEA, since its readahead around a fault in a program's text is larger.

## For later

Differences from Linux that the study met. None stops a program that the project targets, and the fix-up changes no file system.

* `cachestat(2)` counts the blocks of the buffer cache and not the pages of the file cache, so it reports a file as absent whose pages are all in memory.
* `preadv2` with `RWF_NOWAIT` answers `EOPNOTSUPP` for a file of ext2.
* `ioprio_set` keeps the class and no disk queue orders by it, so a reader in the idle class competes with everybody.
* `/proc/sys/vm/drop_caches` and `/proc/PID/io` are not there.

## Not checked

* The LENOVO: its times, and its lists' fit to a start that draws on its GPU.
* IDEA beyond JetBrains' User Agreement, which only a person may accept, and Steam beyond its sign-in window.
* A second account that logs in while the first one's reading goes on.
