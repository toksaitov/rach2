# 95 ext4: the user test

The plan of the user test of `milestone/95-ext4`, as `AGENTS.md`'s Testing section asks before the review. One tester who wrote none of the milestone does it in QEMU on WSL, at the branch's head, in an hour at most. Every step was tried once while this plan was written (#7016), and the times below are of that trial.

The test asks whether the owner, using the machine as on any day, finds a system that starts, keeps what was saved, takes the disks of a Linux computer and says plainly what is wrong when something is. How the driver works inside is the suites' matter: nobody who does this test needs to read a journal.

## The owner's words

* R1: "We want to migrate the system to ext4, still have solid boot and and general mount support for ext2 and ext3, [...] not at an expense of security and reliability though."
* R2: "It is probably better to add ext3 and ext4 support, to be more robust and compatible with Linux systems."

[The plan's goal](plan.md#goal) says what a user gets from them: a system on ext4, a power cut that leaves the volumes whole, disks that go both ways, a machine that starts, falls back and recovers, and programs that wait less.

## How the test is done

By keyboard, pointer and screen, as a user does. A terminal is used where a user would open one, and it is the desktop's own. [ext4.sh](../../tests/fixtures/user-test/ext4.sh) makes, starts and works the machines, and its header has every command.

### Before the hour

```sh
export RACH2_USER_TEST_EXT4=/dev/shm/ext4-test-$USER
e=tests/fixtures/user-test/ext4.sh
sh $e make
sh $e start
sh $e prepare
```

`make` makes the machine at the branch's head, in one to five minutes. `take DIR` in its place uses one that the same clone made before at the same head, since root there takes that clone's SSH key alone. `start` returns at the login window, and `prepare` gives `desktop` a password, on the line `desktop` of `build/flow/user-test/passwords`, and puts `~/user-test` into its home. All of it is in memory, 8 GiB for the machine and some 5 more for what the hour writes, so look at `free -g` first. A round begins with the commit and with what `prepare` prints.

There are two machines. The first is the installed system with the desktop: 4 processors, 8 GiB of memory, `/` and `/data` on ext4, a data partition of 16 GiB with 3.8 GiB free, and a USB port. The second is an empty disk of 8 GiB and the install stick.

### Working them

* `sh $e run click X Y`, `sh $e run keys CHORD...` and `sh $e run type TEXT` work the first machine, `sh $e new click|keys|type` the second. `sh $e shot NAME` and `sh $e new shot NAME` take a picture. Look before typing: a window takes keys once it is there, and the panel takes a click some three seconds after the desktop is drawn.
* `click` is one click. An icon opens by a click and then `keys ret`.
* `sh $e plug NAME` puts a USB disk in, `unplug` pulls it out, and `look NAME...` has Linux read disks that are out. `sh $e cut` pulls the machine's plug.
* GRUB's menu waits three seconds. To hold it, press Up every 0.4 s from the restart on, until the menu is there.
* `sh $e run ssh COMMAND` is root's shell. It is for looking, such as at `dmesg`, and never does a step.

### Pictures

Each scenario names its pictures, which `shot` keeps as `build/user-test/ROUND/ext4/NAME.png`, never in the repository. ROUND is `RACH2_USER_TEST_ROUND`, or `round-1`. No picture shows a password.

### What counts as a fault

* Lost or changed data comes first: a file saved more than some five seconds before a pulled plug that is missing, empty or different; a file nobody touched that changed; a disk on which Linux finds fewer files, other contents or something to mend.
* A start that stops, asks a question or ends in a read-only system.
* A message that does not say what is wrong, a window that hangs, a picture that is broken.
* A wait with no sign of progress for 30 s, but for the ones named below.
* Each fault becomes a card at once, at the top of the board, with its picture and the last 30 lines of `dmesg`, and the test goes on to its end.

## Scenarios

| ID | Scenario | Words | Minutes |
|---|---|---|---:|
| E1 | A new machine from the install stick | R1 | 7 |
| E2 | A day's work | R1 | 12 |
| E3 | The disks of a Linux computer | R2 | 13 |
| E4 | The plug pulled, twice | R1 | 9 |
| E5 | The fallback and recovery | R1 | 8 |
| E6 | A full disk | R1 | 9 |
| | Total | | 58 |

They are done in this order, since each uses what the one before it left.

### E1: a new machine from the install stick

* Steps:
  1. `sh $e new stick`. At the prompt type `rach2-install`. Answer `1`, the only disk in its list, then a password for root, an account and its password, nothing for the two keys, `2G` for the root and `Asia/Bishkek`. Read the summary, and type `/dev/disk0` to go on.
  2. `poweroff`, then `sh $e new disk`. Touch nothing in GRUB's menu. Log in as root.
  3. `df -h / /data`, `mount`, `date`. Write a note, `echo The first note > /data/note.txt`, and wait six seconds. Start a copy that does not end, `i=0; while :; do i=$((i+1)); mkdir /data/c$i; cp -r /usr /lib /bin /data/c$i; done`, and pull the plug some 12 s later: `sh $e new cut`. A single copy of the small root's `/usr/share` is over in a tenth of a second, before anything reaches the disk.
  4. `sh $e new disk`, log in, `cat /data/note.txt`, `rm -r /data/c*`. Then `sh $e new cut`.
* Sees: the summary names the disk, its size, the accounts and the zone, and says that all on the disk is erased. The installation says what it does, makes `/data` on ext4 and ends in `installed: /dev/disk0 now carries this system`, 4 s after the last answer. The machine starts from its disk by itself, and `/data` is ext4. `/` is ext2, since the installer's images stay so in this release ([plan.md](plan.md#the-root-image)). The clock shows UTC: the small root on this stick has no zone database, which the installer says on the way, while a release's root has one. After the pulled plug it starts as quickly and without a question, and the note is there. The kernel checks the ext2 root by itself, in a tenth of a second.
* A failure looks like: the installer stops with an error; the start stops at GRUB or asks for a repair; `/data` is missing from `mount` or is `ro`; the note is missing or empty.
* Pictures: `e1-summary`, `e1-installed`, `e1-first`, `e1-after-cut`.

### E2: a day's work

* Steps, as `desktop`:
  1. Log in with the password. Open the terminal: `mount | grep -E ' (/|/home) '`, `systemctl --failed`.
  2. Build a program: `cd ~/user-test/c && make run`.
  3. Install one: `rach2-profile add nixpkgs#geany`. Open it from the menu, type a line, and save it as `saved.txt` in the home.
  4. In the file manager make a folder, Ctrl+Shift+N, and name it `Trip`. Rename it with F2 to `Trip to the lake`. Move `saved.txt` into it with Ctrl+X and Ctrl+V. Open it there by a click and Enter, and read the line.
  5. Copy `~/user-test` into the folder, with Ctrl+C and Ctrl+V, and put the copied `text.utf8` into the bin with Delete. Bring it back from the Trash.
* Sees: both volumes are ext4 and `rw`, and no service has failed. The program prints `C: total: 42 som`. Geany says how much it needs and how much is free, takes some 20 s, and is in the menu with no new login. Each change in the file manager shows at once, and no name appears twice or stays behind.
* A failure looks like: a file that does not open or is empty, an icon that stays after its file has moved, an error window, a file manager that stops for seconds at a rename or a removal.
* Time: the installation of Geany; Enter at the password to the panel drawn.
* Pictures: `e2-built`, `e2-geany`, `e2-moved`, `e2-restored`.

### E3: the disks of a Linux computer

Three USB disks, on which Linux wrote a letter, photographs, a film of 60 MiB, a folder of 3,000 notes and a folder with a Russian name: `ext4`, `ext3` and `ext2`. Do it with each in turn; the second and the third go quicker.

* Steps:
  1. `sh $e plug ext4`, and wait for its window. Open a photograph, and the folder `Notes`.
  2. Open `A letter.txt`, add a line at its end, and save it with Ctrl+S. Make a folder `From Rach2`, and copy `Film.bin` into it.
  3. Press the eject button beside the disk in the file manager's sidebar, and wait for the message. `sh $e unplug ext4`.
  4. `sh $e look ext4`.
  5. The same with `ext3` and `ext2`.
  6. Plug `ext3` once more, copy its `Notes` into `~/Documents`, and pull the disk out without ejecting it, as people do. Then `sh $e look ext3`.
* Sees: a window with the disk's files opens by itself, 6 s after the plug, of which Thunar's volume manager waits five on any system. The disk has its name, `linux-ext4`, on the desktop and in the sidebar. The files open and are the account's own, so that nothing asks for a password. After the eject a message says that the disk can be unplugged, its icon is dimmed, and it goes when the disk is pulled. Linux then says `3005 of 3006 files as Linux wrote them`, shows the letter with the new line as the one that changed, `From Rach2/Film.bin` as new, and ends in `e2fsck -fn: status 0` and `linux: result: ok`. After the disk that was pulled without ejecting it, its icon goes and the desktop goes on, and Linux finds the disk whole again. A file manager that stood in the disk's folder says `Failed to open directory` and `Permission denied`, and after Close stays on the folder, empty: that is Thunar's, on Linux too ([upstream.md](upstream.md#thunar-stays-in-the-folder-of-a-disk-that-was-pulled-out)). `dmesg` has one line `vfs: read-only:` for the disk, which names its folder.
* A failure looks like: no window after 15 s; a window that says the disk could not be mounted or ejected; `changed` before any other file; `e2fsck` that names something to mend; `linux: result: failed`.
* Pictures: `e3-ext4-open`, `e3-letter`, `e3-ejected`, `e3-ext3-open`, `e3-ext2-open`. Keep what `look` prints with the round.

### E4: the plug pulled, twice

* Steps:
  1. In Geany write a new text, save it as `before.txt` in `~/Documents`, and wait six seconds. Plug the `ext4` disk, copy its `Notes` and `Film.bin` into `~/Projects` in the file manager, and pull the plug while the copy runs, within a second of Ctrl+V: `sh $e cut`. A click takes `Notes`; Ctrl with the arrows and Ctrl+Space add `Film.bin`. `sh $e start`, and log in.
  2. Read `before.txt` and `Trip to the lake/saved.txt`. Look into `~/Projects`, and start Geany from the menu.
  3. `sh $e unplug ext4` and `sh $e look ext4`.
  4. In the terminal `rach2-profile add nixpkgs#gimp`, and pull the plug some 25 s later, when it says how much it downloads. Start, log in, and give the same command again. Start GIMP from the menu.
* Sees: the machine is at its login window as soon as after a proper shutdown, some 9 s, with no check of the disk and no question. All that was saved is there with its contents. Of the copy under way a part is there or nothing, and what is there can be removed. Linux finds the USB disk whole, all its files as they were. The second installation ends as if the first had not been, in some 35 s, and GIMP opens.
* A failure looks like: a saved file that is missing or empty; a login that is refused or a desktop without its settings; a package that Nix calls valid and that does not start; `ro` beside `/` or `/home` in `mount`.
* Time: `start` after each cut, beside `start` before E2.
* Pictures: `e4-copying`, `e4-after`, `e4-adding`, `e4-gimp`.

The journal's line `corrupted or uncleanly shut down, renaming and replacing` is systemd's about its own log file, and is said on Linux too.

### E5: the fallback and recovery

* Steps:
  1. Restart from the desktop's menu and hold GRUB's menu. Open `Advanced options` and start `Rach2 with the previous kernel`. Log in as `root` over `sh $e run ssh`, since the small root that stands for the fallback here has no other account: `mount`, `ls /data/home/desktop`.
  2. `reboot`, hold the menu, and in `Advanced options` start `Rach2 recovery`. Read what the screen says.
  3. Type the two commands that it names, one for the installed system and one for its data partition. Then the thorough check, `/sbin/e2fsck -f /dev/disk0p5`.
  4. `mount -r /dev/disk0p5 /mnt`, `ls /mnt/home/desktop`, `umount /mnt`.
  5. `reboot`, touch nothing, and log in to the desktop.
* Sees: the menu's words say what each entry is for. The fallback starts in 7 s, with `/` and `/data` on ext4 and the user's files there. Recovery starts from memory, says that it leaves the disk unmounted, and names the partitions by their devices. Both checks say `clean`; the thorough one takes some 20 s, says nothing for most of that, asks nothing and finds no fault. On this machine it says `Pass 3A: Optimizing directories` and `FILE SYSTEM WAS MODIFIED` the first time, since the `mke2fs` that made the disk gave its large directories no index, and `e2fsck -f` gives them one. The files are there to read, and the desktop starts afterwards as before.
* A failure looks like: an entry that does not start; a command of the greeting that is not found or names another partition; `e2fsck` that finds something, or refuses the volume for a feature it does not know.
* Pictures: `e5-menu`, `e5-fallback`, `e5-recovery`, `e5-checked`.

### E6: a full disk

* Steps:
  1. `sh $e plug small`, a disk with 6 MiB free. In its window copy `An old film.bin` and paste it there. Read the message, and choose Copy Anyway. Remove the part that was copied, eject, `sh $e unplug small`, `sh $e look small`.
  2. In the terminal `df -h ~`, then `fallocate -l 2G ~/big`, or as much as leaves 1 GiB free, and `rach2-profile add nixpkgs#inkscape`.
  3. Fill the rest: `dd if=/dev/zero of=~/rest bs=64k`. Open `~/user-test/note.txt` in Mousepad and add a line. Take the last blocks, which the desktop may have freed meanwhile, `dd if=/dev/zero of=~/rest2 bs=4k`, and save the text with Ctrl+S. Close the message, and read the file in the terminal, `cat ~/user-test/note.txt`.
  4. Restart with the disk full, and log in.
  5. `rm ~/big ~/rest ~/rest2`, `df -h ~`. Open the text, add the line again, and save it.
* Sees: the file manager says before it copies that there is not enough space, and when it is told to go on, `No space left on device`. Linux finds the small disk whole. The package is refused within half a minute and before anything is downloaded, with what it needs, the reserve and what is free. Mousepad says `Failed to save the document` and why, and keeps the text in its window; the file has its old text. The machine starts with the full disk as with an empty one: the login window comes, the password is taken, the desktop is drawn, and `/` is `rw`. What is removed is free at once, and the text saves.
* A failure looks like: a copy that ends without a word and is shorter than its file; a text that is empty or cut after the save that failed; a login that is refused, or a system that is read-only after the restart; space that does not come back.
* Pictures: `e6-warning`, `e6-refused`, `e6-not-saved`, `e6-full-login`, `e6-freed`.

## What the test leaves out

* A disk that loses what it had answered for: QEMU ends at once at `cut`, but its disk keeps every write that it took. `tests/run ext2cut` and `ext4cut` cut below that, at every write.
* A machine whose system or fallback is on ext2 or ext3, and the start from each: the cases `starts-ext2`, `starts-ext3` and `starts-ext4` of `tests/run nix-boot` have the nine starts after a pulled plug.
* The move of an installed machine from ext2 to ext4, which the rehearsal (#7009) goes through.
* The Lenovo, whose half of the test is a card of its own, and the GNU root as the fallback, for which a small root stands here.
* Speed, but for a wait that a user would notice. [write-cost.md](write-cost.md) and [figures.md](figures.md) have the measurements.

## For the owner

With the pictures the chat sends three things to try on the ready machine, some ten minutes in all:

* Plug in a disk from a Linux computer, change a file, eject it, and look at it on that computer. In QEMU this is E3 with the disk `ext4`.
* Save a text, wait a few seconds, start a big copy, and pull the plug. Start the machine again and open the text.
* Restart into `Rach2 recovery`, and check the data partition with the command on the screen.

## Rounds

### Round 1, 2026-12-25, 11:05 to 11:29

At b1132f0558, by loop d, on a machine that `make` made in 2 min. Nothing that the machine runs differs from 7a7cd887ea.

No saved file was lost or changed. The plug was pulled six times, and each start came back by itself, to `rw` volumes. Linux read the USB disks seven times and each time found every file and nothing to mend.

| Scenario | Result |
|---|---|
| E1 | passed; the plan was wrong on the type of `/`, on the clock and on the length of the copy, and says now what is seen |
| E2 | passed |
| E3 | passed but for step 6: a disk pulled out of its open folder brings `Permission denied`, and the file manager stays on the folder that is gone (#7022) |
| E4 | passed |
| E5 | passed but for step 3: the thorough check asks whether to optimize the extents of the root image, though nothing is damaged (#7024) |
| E6 | passed |

| Time | Plan | Round 1 |
|---|---:|---:|
| the installation, from the last answer | 4 s | 3.5 s |
| the new machine to its login, first and after three cuts | | 4.6 s; 4.7, 4.7, 5.6 s |
| `start` before E2 | 9 s | 9.8 s |
| `start` after each cut of E4 | 9 s | 8.4, 8.4, 15.6 s |
| a restart to the login window, with the disk full | | 8.9 s |
| the name and the password typed, to the panel | | 2.2 s |
| Geany installed | 20 s | 16 s |
| a USB disk, from the plug to its mount | 6 s | 5.8, 5.9, 5.2 s |
| an eject | | 0.3 s |
| GIMP installed at the second try | 35 s | 18 s |
| the fallback, from the menu to SSH | 7 s | 1.7 s |
| Inkscape refused | | 24 s |

* The start of 15.6 s fell in a minute when the host's load was 20 on its 10 processors. The kernel had replayed 343 and 49 transactions by 0.8 s, and the login window was up at 6.0 s of the boot.
* The first cut of E4 came with no copy under way, by the tester's mistake, and the step was done again. The cut in the copy left nothing of it; the one in the installation came when Nix counted 15 of 26 packages as copied. The second try found 14 of them and fetched the other 12, and all 225 paths of the account's profile have the contents that Nix has on record.
* The thorough check was not timed, since it waited for the answer.
* Three things are the programs' own and no fault of the system: Thunar's progress window covers half of its question about the space, Mousepad's error window has no button and closes with Escape, and Thunar's `Permission denied` of E3, step 6, came with the same disk on Linux too, as #7022 found. That task repaired the 25 lines in the log beside it, one of which named `/`.

### Round 2, 2026-12-25, 11:45 to 11:54

At e914d9e125, by loop d, on a new machine that `make` made in 2.5 min. Only what round 1 failed was done again, and both steps passed.

| Step | Result |
|---|---|
| E3, step 6 | passed: 3,000 notes were copied from the disk `ext3` to `~/Documents`, each with the contents that Linux gave it, and the disk was pulled out of its open folder. Thunar said `Permission denied`, as it does on Linux, and after Close went on to the home. `dmesg` has one line `vfs: read-only:`, which names the disk's folder, and none names `/`. Linux found 3006 of 3006 files and `e2fsck -fn` ended with status 0 |
| E5, step 3 | passed: `/sbin/e2fsck -f /dev/disk0p5` asked nothing and ended with status 0 after 18 s. It said `Pass 3A: Optimizing directories` and `FILE SYSTEM WAS MODIFIED`, as the plan foretells. The files were there to read, and the desktop started afterwards with no service failed |

* A new machine's root image has 208 extents in one leaf, of which the check would ask nothing with or without the repair. So 900 blocks of a reserved file in `/` were written in random order first, over SSH, which made 1,999 extents in 8 leaves where 6 hold them. In recovery `e2fsck -fn` without the repair's `e2fsck.conf` then said `could be narrower. Optimize? no`, and the user's command after it did not. The file had the same contents after the check.
* `start` took 8.2 s, and the disk was mounted 5 s after the plug.

### Round 3, 2026-12-25, 13:15 to 13:26

At 31b09c1ae1, by loop d, on a new machine that `make` made in 2.2 min, once several writes at once (#7018) and the blocks taken ahead (#7019) were on the branch. E2's steps 4 and 5 and E4 were done again, with the installation of Geany before them, and all of it passed. No saved file was lost or changed.

| Step | Result |
|---|---|
| E2, step 4 | passed: the folder was made, renamed and shown at once, and `saved.txt` was moved into it and read there |
| E2, step 5 | passed: the copy of `~/user-test` is the same as the folder, and so it is after `text.utf8` came back from the Trash |
| E4, steps 1 to 3 | passed: the plug was pulled 0.6 s after Ctrl+V. `before.txt` and `saved.txt` were whole, nothing of the copy was there, and Linux found 3006 of 3006 files on the USB disk and `e2fsck -fn` ended with status 0 |
| E4, step 4 | passed: the plug was pulled when Nix counted 16 of 26 packages as copied. The second try found 4 of them and fetched the other 22, GIMP opened, and all 225 paths of the account's profile have the contents that Nix has on record |

| Time | Plan | Round 1 | Round 3 |
|---|---:|---:|---:|
| `start` before E2 | 9 s | 9.8 s | 8.3 s |
| `start` after each cut of E4 | 9 s | 8.4, 8.4, 15.6 s | 8.2, 8.7, 8.8 s |
| the name and the password typed, to the panel | | 2.2 s | 2.6 s |
| Geany installed | 20 s | 16 s | 13 s |
| GIMP installed at the second try | 35 s | 18 s | 22 s |

* The same copy, done again and left to end, took 0.8 s from its first name, so the first cut fell inside it. Its 3,000 notes and the film had the contents that Linux gave them, and still had them after the two cuts that followed.
* The 12 packages that Nix had counted and the machine had lost were younger than the five seconds that the plan allows: Nix registered the first of the 26 at 13:24:44, those of that second were kept, and the plug was pulled at 13:24:47.7.
* The plug was pulled three times and not twice. The first cut of step 4 came 1.9 s after the command, while it still counted, by the tester's mistake, and the step was done again.
* The start after the cut in the installation replayed 1,012 transactions, 7,803 blocks, on the data partition, and the volume was mounted 0.33 s after the kernel's start.
* What reached the branch after 31b09c1ae1 was not in this round.

Nothing is left of this half of the test.
