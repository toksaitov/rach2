# Why a volume key interrupts the sound

Task 6821. A press of a volume key interrupts the sound that plays, on a machine whose processors are slow or busy. The cause is the kernel's `fork`. labwc starts the key's `pactl` by two forks, and each copied the entry of every page that labwc maps in one hold of the big kernel lock: 36,000 entries, all but labwc's own 13,000 of them pages of files. No sleeping thread returns from its wait until that hold ends, whatever its priority, so the player and PipeWire write late.

It is not the change of the volume, nor the pop-up, nor the audio threads' priority, nor the system's configuration: Linux with the same packages, in the same slow guest, loses nothing.

## Results

The slow guest emulates its processors. A gap is silence or a jump in the tone's phase in the sound that QEMU wrote, from the stream's first second on. The kernel is the release's, 953f8c600, where no other is named. One pause of the host, which fell on four guests at the same moment, is left out.

| Slow guest | Presses or changes | Gaps | Silence |
|---|---|---|---|
| no key | 0 | 0 | 0 ms |
| `pactl` from a shell | 75 | 3 | 85 ms |
| one open connection to PipeWire | 45 | 4 | 85 ms |
| the volume key | 15 | 33 | 663 ms |
| `true` by a key | 15 | 31 | 544 ms |
| a bare `fork` each second, by a small program | 15 | 12 | 167 ms |
| the same by `vfork` | 15 | 0 | 0 ms |
| the volume key, the audio threads at real-time priority | 15 | 35 | 1204 ms |
| Linux: the key, `true`, `pactl`, an open connection, a bare `fork` | 12 to 15 of each | 0 | 0 ms |

* **In a fast guest** that is otherwise idle no way of changing the volume makes a gap. With one and two busy loops for each processor, 12 changes on each of four machines, all of them together gave 1 gap with no change, 1 with `pactl` and 7 with the key.
* **The fork in the slow guest,** means of 12: 1.2 ms for the walk that marks the regions with pages of their own, 50.9 ms for the copy and 0.7 ms for the regions.

### On the LENOVO

The installed release, 5abdd7f23, on 2026-12-23: two runs of 20 presses a second apart, each pass 24 s of silence played with a buffer of 768 frames, the size that its server chose. PipeWire's cycle there is 256 frames, 5.3 ms.

| Pass | Cycles the card's sink missed | The player's errors | Its underruns | Sound short of the first pass |
|---|---|---|---|---|
| no key | 0, 0 | 0, 0 | 0, 0 | |
| the key | 16, 18 | 2, 4 | 0, 0 | 41, 49 ms |
| no key, a busy loop for each processor | second run only: 19 | 13 | 0 | 67 ms |
| the key, the same loops | 40, 39 | 142, 156 | 4, 6 | 501, 515 ms |

A press wakes the real-time thread of every processor late twice in a row, once for each of labwc's forks. At the first press that was by 12.6 to 12.8 ms, and the latest wake of a run was 13.5 and 13.7 ms. This labwc mapped 61 MB of files and had 31 MB of its own.

These are PipeWire's and the player's counts. What the card played was not recorded, and the driver's own counters stayed at 0.

**With the repaired labwc** a press costs what no press costs. The trial system of the same night, with the kernel c5bf96d13, gave in the same two runs:

| Pass | Cycles the card's sink missed | The player's errors | Its underruns | Sound short of the first pass |
|---|---|---|---|---|
| no key | 0, 0 | 0, 0 | 0, 0 | |
| the key | 0, 0 | 0, 0 | 0, 0 | 38, 39 ms |
| no key, a busy loop for each processor | 4, 0 | 8, 6 | 0, 0 | 65, 52 ms |
| the key, the same loops | 4, 0 | 4, 6 | 0, 0 | 52, 53 ms |

* The latest wake of a real-time thread was 1.4 and 2.4 ms. The calls of `clone` in the last pass, 149 and 157, held the big lock 0.6 ms each on average.
* The 38 and 39 ms are not lost sound. The first pass wrote some 2,385 frames more than its time holds, in a buffer of 768, so every later pass reads short beside it; the key's pass wrote some 540 more. The cause in the first pass was not looked for.
* The kernel is new too, and the old labwc has not run on it. The passes with the loops and no key are better as well, so the gain there is not labwc's alone.

## Repair

* **labwc starts its programs by `vfork`:** task 6825, `nix/desktop/labwc-vfork.patch`. The key makes no copy of labwc's map any more. On the LENOVO the key then missed no cycle, as the second table above shows.
* **Fork passes over the pages of files** that the child can fault in, as Linux's `vma_needs_copy` does: branch `later/fork-files`, for a release that runs the suites. In the slow guest it left 9 and 11 gaps where the unmodified kernel beside it had 51 and 56, and the copy took 19.8 ms and not 50.9.
* **Fork gives way after each page table:** three lines, on the task with the reasons for it and what to read again first. With both changes the slow guest had no gap, beside 29.

## Running

The guest is the installed desktop of the x86-64 system, booted from the disk that `make nix-desktop` writes. Once, from the top of the tree:

    make -j16 ARCH=x86_64 nix-desktop NIX_MODULES="[ $PWD/nix/desktop/standard.nix $PWD/tests/system/installed-desktop/trial.nix ]"
    nix-build -o build/volume/tools dev-log/92-apps/volume-key/tools.nix

Then, with `V=dev-log/92-apps/volume-key`:

    sh $V/machine.sh slow up rach2 tcg [KERNEL]
    sh $V/gaps.sh slow base 20
    sh $V/gaps.sh slow key 20
    sh $V/machine.sh slow stop

* `tcg` emulates the processors, about ten times slower than `kvm`, and is where the gaps show. A kernel to compare runs in a machine of its own at the same time, so that a pause of the host falls on both.
* `gaps.sh` prints the player's underruns, the gaps from the stream's first second on with the time of each, PipeWire's error counts and the `service` line of `/proc/audio`. [gaps.py](volume-key/gaps.py) takes silence and a jump in the tone's phase for a gap, and not the step in level.
* [hostwatch.py](volume-key/hostwatch.py) prints the host's own late wakes. A run with a pause of the host in it says nothing.
* `machine.sh NAME in pactl get-default-sink` must answer `rach2-output`. When several machines start at once, PipeWire may open `/dev/dsp` before the login has the right to it and play into `auto_null`; `systemctl --user restart pipewire` puts it right.
* The pop-up is off after `machine.sh NAME in 'xfconf-query -c xfce4-panel -p /plugins/plugin-19/show-notifications -n -t bool -s false'`.
* A changed labwc comes with a system of its own: `RACH2_DESKTOP_DISK` names the disk that `make nix-desktop` wrote in another tree.
* Linux on the same disk: `nix-build -o build/volume/linux nix/reference/installed.nix`, then `machine.sh NAME up linux kvm|tcg`, and `pactl set-default-sink rach2-output`.

## Running on an installed machine

[step.sh](volume-key/step.sh) presses the key on an installed machine without showing or playing anything, by [lenovo.sh](volume-key/lenovo.sh), whose header has its conditions. A run of 20 presses takes two minutes. With the machine's lock held, and `SSH` the command that reaches it as root:

    sh $V/step.sh build/volume/first 20 SSH

* The session is of an account that systemd makes and takes away, with a PipeWire and a labwc of its own on an output that no screen shows. labwc is the one in the system's path.
* [sums.py](volume-key/sums.py) prints the figures of the table above from the files that `step.sh` fetched.
