# The repaired reading ahead in the installed desktop guest

[Issue #6874](https://github.com/toksaitov/rach2/issues/6874), 23 December 2026. The reading ahead goes in, by b0b2a956c on `later/start-read-tried`. The form that the [second reading](read-ahead-second.md) proposed, a477436bf, does not: it had a fault that made it eight times slower, found here and repaired. All of this was measured in QEMU on the testing host. The LENOVO was not touched.

The branch is a477436bf and three commits. 81f177218 changes the program and its service; the other two change the study's scripts, its record and a paragraph of the Readme under `nix/`. The Lenovo's system builds from it, and it merges into `fixup/2026-12-23-speed` at 7c9b91bc9 without a conflict.

## What the trial repaired

* **The last page of a file.** The second reading had each run end at the file's length. The program then took a last page of 1,500 bytes for 3 sectors of its own, while the disk read the whole 8, and counted the other 5 as another program's. After some fifteen small files they passed the limit of 64, and the program rested for half a second. On a quiet desktop the six lists took 108 s, 92 s of them rests, in place of the 14 s that the study gives for the first form, so the bound of two minutes would have cut them short on any busier machine. With whole pages counted they took 11.6 s.
* **The two minutes.** systemd ended the service with the result `timeout`. The unit stood as failed, the account's manager as `degraded`, which the installed desktop's check counts as a failure, and the journal did not have the line of the list that was being read. The program now ends by itself two minutes after its start, with status 0, that line, and `stopped: two minutes have passed`. The unit has no limit of its own any more.

## The reading of the repair

* **The lock** is one file for all accounts, taken without waiting. Of two accounts that log in together, the second one's service said `another reader is running` and ended with status 0. When the first account logs out, its reading ends and nobody goes on with it.
* **The disk's transfers** now include writes. A program that writes 32 KiB in each half second therefore holds the reading off. The trial's own scripts did so at first: each question to an account's manager opens a session, whose record is written to the disk.
* **The scoped opens** left out no file of the store or of the GNU root.
* **The builder's omissions** are 96 lines of 3,356 in the Lenovo's system, 4.2 MiB of 1.9 GiB. Each names a file that two different store paths of one name hold with one size. For 43 of them the two files are the same byte for byte.
* **Free memory** is `MemFree`, without the page cache, so on a machine that has long been up a login may read little or nothing. After a restart it does not matter.

## What two minutes leave unread

| Beside | The service ended after | Read |
|---|---:|---|
| nothing | 31 s | all six lists |
| 8 MiB read and 2 MiB written every 3 s | 24 s | all six lists |
| 2 MiB written and waited for, then half a second of rest, over and over | 122 s | 505 MiB: Firefox, and 347 of Chromium's 415 MiB |

The lists are read in the order Firefox, Chromium, VS Code, IDEA, Steam, Blender, so work that keeps the disk moving costs the later ones their gain. What is unread the first start reads itself. How long the LENOVO takes for its lists beside a user's work was not measured.

## The first start after a restart

Five boots each way in one guest in turn. The way that went first and the order of the five programs changed with the round. Medians, with the least and the most in brackets: seconds to the window, and MiB that the disk read until then.

| Program | Without | With the reading ahead |
|---|---:|---:|
| Firefox | 2.81 s (2.29 to 4.12), 152 MiB | 2.06 s (1.39 to 3.90), 20 MiB |
| Chromium | 3.63 s (2.59 to 3.69), 366 MiB | 1.95 s (1.41 to 2.28), 17 MiB |
| VS Code | 2.05 s (1.63 to 2.45), 161 MiB | 2.70 s (1.31 to 4.25), 8 MiB |
| Blender | 2.23 s (1.57 to 2.77), 255 MiB | 0.80 s (0.62 to 2.00), 2 MiB |
| IDEA | 7.24 s (4.26 to 29.91), 466 MiB | 5.04 s (3.67 to 19.08), 64 MiB |

VS Code was slower here with the reading. In eight more pairs of it alone, without a restart but from a cache without the lists' files, its window came after 2.00 s (1.37 to 2.90) once its list had been read and after 3.23 s (2.47 to 4.56) without. Five such pairs gave Firefox 3.71 s against 5.95 s and IDEA 4.93 s against 12.11 s. The host was full throughout, with a load of 27 to 50 on 32 processors, which is why the seconds scatter; the MiB do not.

## A start during the reading

Each program from a cache without the lists' files, alone and beside the reading of the other five lists, five each in turn.

| Program | Alone | Beside the reading |
|---|---:|---:|
| Firefox | 3.81 s (2.77 to 5.78), 135 MiB | 2.45 s (2.18 to 5.96), 126 MiB |
| Chromium | 3.92 s (3.48 to 4.87), 360 MiB | 4.01 s (3.40 to 8.34), 350 MiB |
| VS Code | 2.42 s (1.94 to 3.02), 161 MiB | 2.78 s (1.71 to 5.85), 155 MiB |
| Blender | 3.50 s (3.01 to 5.15), 176 MiB | 1.98 s (1.53 to 2.86), 165 MiB |
| IDEA | 8.98 s (4.28 to 13.19), 421 MiB | 8.23 s (4.55 to 14.43), 393 MiB |

The disk read no more than for a start alone, the reader's own MiB included, so the reader stood still. No program's median is slower by more than its times scatter.

## Beside a program that takes the memory

Another program took 6 GiB of the guest's 8 as fast as it could, 3 s after the reading had begun, and kept them while the start ran. Five each in turn.

| Program | Without | With the reading |
|---|---:|---:|
| Firefox | 3.44 s (2.47 to 4.50), 127 MiB | 2.20 s (1.65 to 4.52), 2 MiB |
| Chromium | 5.03 s (3.61 to 7.23), 350 MiB | 3.03 s (2.53 to 8.96), 229 MiB |
| VS Code | 5.18 s (2.80 to 6.92), 170 MiB | 5.70 s (3.28 to 9.93), 167 MiB |

The reader ended each time, after 25 to 809 MiB, since less than a quarter of the memory was free. The other program had its memory after 2.3 to 6.2 s without the reading and after 2.5 to 10.8 s with it, with medians of 3.0 and 3.4 s. The kernel took back no page from anybody meanwhile. VS Code gains nothing here, since the reading ends before its list. Blender and IDEA were not tried this way.

## Logins, logouts, restarts, a suspend

| What | Without | With the reading | Pairs |
|---|---:|---:|---:|
| A login at the machine while another account's reading goes on, to its panel | 2.40 s (1.94 to 3.16) | 2.82 s (2.28 to 8.66) | 13 |
| A login over the remote desktop while the reading of the account at the machine goes on, to its panel | 0.72 s (0.58 to 5.48) | 0.72 s (0.51 to 1.86) | 15 |
| A logout during the reading, to the login window | 0.94 s (0.58 to 1.99) | 0.98 s (0.80 to 1.48) | 5 |
| A restart during the reading, to the machine's end | 5.8 s (3.5 to 8.7) | 5.3 s (2.9 to 6.6) | 8 |

* **None of them waits for the reading.** It was still going on after each login, and was running when each logout and restart was asked for. A login at the machine beside another account's reading comes some 0.4 s later, which its times suggest and do not prove. The account's own login is over when its reading begins.
* **The stop.** The reader is gone 5 ms after the signal, and at most 14 ms after it beside eight busy threads on four processors, so the idle class does not hold up a logout.
* **A suspend** to idle of 4 s, from the kernel's own file, ended after 4.4 and 4.8 s during the reading and after 4.3 to 4.7 s without it. The reading went on afterwards and read all its lists. The installed system offers no suspend.

## Not checked

* The LENOVO: its times, and how long its reading takes beside a user's work.
* Steam, which gained nothing in the study.
* The order of these figures on a quiet host.
