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
sh $e take /dev/shm/ext4-user-test
sh $e start
sh $e prepare
```

`take` uses the machine that #7016 left ready, whose commit its last comment names. When the branch's head has changed the kernel, the system or the installer since, `sh $e make` in place of `take` makes the machine at the head, in three to five minutes. `start` returns at the login window, and `prepare` gives `desktop` a password, on the line `desktop` of `build/flow/user-test/passwords`, and puts `~/user-test` into its home. All of it is in memory, 8 GiB for the machine and some 5 more for what the hour writes, so look at `free -g` first. A round begins with the commit and with what `prepare` prints.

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
  3. `df -h / /data`, `mount`, `date`. Write a note, `echo The first note > /data/note.txt`, and wait six seconds. Start a long copy, `cp -r /usr/share /data/share`, and pull the plug while it runs: `sh $e new cut`.
  4. `sh $e new disk`, log in, `cat /data/note.txt`. Then `sh $e new cut`.
* Sees: the summary names the disk, its size, the accounts and the zone, and says that all on the disk is erased. The installation says what it does, makes `/data` on ext4 and ends in `installed: /dev/disk0 now carries this system`, 4 s after the last answer. The machine starts from its disk by itself, `/` and `/data` are ext4, and the clock is Bishkek's. After the pulled plug it starts as quickly, without a check of the disk and without a question, and the note is there.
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
* Sees: a window with the disk's files opens by itself, 6 s after the plug, of which Thunar's volume manager waits five on any system. The disk has its name, `linux-ext4`, on the desktop and in the sidebar. The files open and are the account's own, so that nothing asks for a password. After the eject a message says that the disk can be unplugged, its icon is dimmed, and it goes when the disk is pulled. Linux then says `3005 of 3006 files as Linux wrote them`, shows the letter with the new line as the one that changed, `From Rach2/Film.bin` as new, and ends in `e2fsck -fn: status 0` and `linux: result: ok`. After the disk that was pulled without ejecting it, the desktop goes on, the file manager leaves the folder, and Linux finds the disk whole again.
* A failure looks like: no window after 15 s; a window that says the disk could not be mounted or ejected; `changed` before any other file; `e2fsck` that names something to mend; `linux: result: failed`.
* Pictures: `e3-ext4-open`, `e3-letter`, `e3-ejected`, `e3-ext3-open`, `e3-ext2-open`. Keep what `look` prints with the round.

### E4: the plug pulled, twice

* Steps:
  1. In Geany write a new text, save it as `before.txt` in `~/Documents`, and wait six seconds. Plug the `ext4` disk, copy its `Notes` and `Film.bin` into `~/Projects` in the file manager, and pull the plug while the copy runs: `sh $e cut`. `sh $e start`, and log in.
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
* Sees: the menu's words say what each entry is for. The fallback starts in 7 s, with `/` and `/data` on ext4 and the user's files there. Recovery starts from memory, says that it leaves the disk unmounted, and names the partitions by their devices. Both checks say `clean`; the thorough one takes some 20 s, says nothing for most of that, and mends nothing. The files are there to read, and the desktop starts afterwards as before.
* A failure looks like: an entry that does not start; a command of the greeting that is not found or names another partition; `e2fsck` that finds something, or refuses the volume for a feature it does not know.
* Pictures: `e5-menu`, `e5-fallback`, `e5-recovery`, `e5-checked`.

### E6: a full disk

* Steps:
  1. `sh $e plug small`, a disk with 6 MiB free. In its window copy `An old film.bin` and paste it there. Read the message, and choose Copy Anyway. Remove the part that was copied, eject, `sh $e unplug small`, `sh $e look small`.
  2. In the terminal `df -h ~`, then `fallocate -l 2G ~/big`, or more, until less than 1.5 GiB is free, and `rach2-profile add nixpkgs#inkscape`.
  3. Fill the rest: `dd if=/dev/zero of=~/rest bs=1M`. Open `~/user-test/text.utf8` in Mousepad, and save it under a new name with Ctrl+Shift+S.
  4. Restart with the disk full, and log in.
  5. `rm ~/big ~/rest`, `df -h ~`, and save the text again.
* Sees: the file manager says before it copies that there is not enough space, and when it is told to go on, `No space left on device`. Linux finds the small disk whole. The package is refused in seconds and before anything is downloaded, with what it needs, the reserve and what is free. Mousepad says `Failed to save the document` and why, and keeps the text in its window. The machine starts with the full disk as with an empty one: the login window comes, the password is taken, the desktop is drawn, and `/` is `rw`. What is removed is free at once, and the text saves.
* A failure looks like: a copy that ends without a word and is shorter than its file; a login that is refused, or a system that is read-only after the restart; space that does not come back.
* Pictures: `e6-warning`, `e6-refused`, `e6-not-saved`, `e6-full-login`, `e6-freed`.

One fault is known here and needs no card: a text that Mousepad saves over its old file, and not under a new name, leaves that file empty when the disk is full. It is [GLib's](upstream.md#glib-empties-the-file-it-replaces-when-the-disk-is-full), the same on Linux, and repaired upstream. The text is still in the window, and saving it once there is room writes it.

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

None yet.
