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

## On an installed machine

[lenovo.sh](volume-key/lenovo.sh) presses the key on an installed machine without showing or playing anything: in a session of an account that systemd makes and takes away, with a PipeWire and a labwc of its own on an output that no screen shows. Its header has its conditions and its files.
