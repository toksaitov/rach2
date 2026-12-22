# A new save for games/crysis.load

The clean install of 2026-12-19 made the Lenovo's data partition anew, and the save that `games/crysis.load` loads, 80-9's `default_accept_s2`, went with it. The case also needs a prefix that is there before the load, and the partition has none. This task (#6820) keeps the tests' files apart from the player's, has `tests/native/keptcopy.sh` put them back by digest, and records the save again in two boots of the GNU root. [Native cases](../../tests/native/Readme.md#the-files-of-the-data-partition) says how it works; this page is the step and its checks.

## The step

[`crysis-save/step.sh`](crysis-save/step.sh), whose header gives its verbs, runs from the tree's root under the Lenovo's lock. The game takes the screen, at brightness 1, and the volume is 0. DIR is the directory that keeps the files, with 1 MiB more for the save.

1. Boot the installed GNU root, whose fstab mounts the data partition on `/data`. The kernel and the root are the release's, so the step runs no code of its own in the kernel.
2. `sh dev-log/92-apps/crysis-save/step.sh ready`, then `... save DIR`. Passes: `crysis: check: load`, `prompt` and `saved` ok, `crysis-case: result: pass`, `crysis-shm: data: unchanged`, and two lines for `kept.sha256`. 80-9's level loaded in 52 s, and its save came at the sixth try, ten seconds or more apart, after a wait of 90 s.
3. Add the two lines to `tests/native/kept.sha256`, then `... keep DIR`. Passes: `copied` for the save and its XML and `kept` for the rest.
4. Boot the GNU root again, `... ready`, `... load`. Passes: `check: bytes`, `load`, `prompt` and `prefix` ok for `load-new` and for `load-update`, and `crysis-case: result: pass`.
5. `... clean`, whether the step passed or not, then the boot back to the installed system. Commit the two lines.

`save` and `load` compare the metadata of `/data/crysis` before and after. `keep` is the only verb that writes the partition, and it writes the listed names alone; the check before the game makes and removes a sentinel in `/data/native`.

## Checked

On 2026-12-23, on the testing host:

* `games.sh` with Debian's SuperTuxKart 1.4 in the Debian guest: ten short races, each ended by the known fault. Under scratch paths 11 and 26 letters longer than the usual one the old script failed both of its races and the new one passed both. The new check refuses the game's log cut at any of the table's last lines.
* `keptcopy.sh` and `display.sh kept` against a Rach2 guest, the recovery image on the branch's x86-64 kernel, with the partition mounted on `/data` and not mounted; `e2fsck -fn` found the volume clean.
* `crysis.sh` (`check`, `save` and `load`) and `step.sh` from `ready` to `clean` in the Debian guest, with the partition mounted and not, and with a prefix of the game's own and without. The game's process and the desktop's supervisor were stand-ins, the rest the real scripts. The accounts and the partition were as before.

Not checked: the game itself in this step, `crysis.sh` on a GNU root of Rach2, and anything on the Lenovo.
