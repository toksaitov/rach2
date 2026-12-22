# Why a volume key interrupts the sound

Task 6821 looks for the cause of the gaps that a press of a volume key makes in the sound that plays. The figures and the cause are on the task until this record is complete. This page says how to start its guest and count the gaps.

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
