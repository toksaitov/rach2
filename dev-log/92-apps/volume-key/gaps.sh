#!/bin/sh
# gaps.sh: play a tone in a machine, change the volume once a second, and count
# the gaps in the sound that QEMU wrote.
#
# Usage: gaps.sh NAME base|pactl|open|true|key|fork|vfork COUNT [FRAMES]
#
# NAME is a machine that machine.sh started, and FRAMES the player's buffer,
# 1024 when it is not given. The changes are `pactl` from a shell, one
# connection that stays open (vol.c), `true` started by labwc on F9, which
# machine.sh binds, the volume keys, and a bare fork or vfork of a large
# process with no change of the volume (forker.c). LOAD is a number of busy
# loops beside the tone, and TAG a suffix of the run's directory,
# build/volume/out/NAME-CHANGE-FRAMES[-TAG], which keeps what was read: the
# gaps (gaps.py), the player's underruns (tone.c), PipeWire's error counts
# (pw-top) and the kernel's /proc/audio before and after.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
work=$(cd "$here/../../.." && pwd)/build/volume
m=$1 v=$2 n=$3 frames=${4:-1024}
o=$work/out/$m-$v-$frames${TAG:+-$TAG}
wav=$work/$m/sound.wav
mkdir -p "$o"
machine() { sh "$here/machine.sh" "$m" "$@"; }
state() { machine root 'cat /proc/audio 2> /dev/null | grep -E "^(service|queue|stream)"' || true; }

machine in 'pactl set-sink-volume @DEFAULT_SINK@ 50%'
[ -z "${LOAD:-}" ] || machine in "for i in \$(seq $LOAD); do echo 'while :; do :; done &'; done > /tmp/hog.sh
    echo wait >> /tmp/hog.sh; systemd-run -q --user --unit=hog --collect bash /tmp/hog.sh"
begin=$(stat -c %s "$wav")
[ "$begin" -ge 44 ] || begin=44
state > "$o/audio.0"
machine in "/home/test/tone $frames $((n + 6))" > "$o/tone" 2>&1 &
player=$!
machine in "sleep 1; pw-top -b -n $((n + 2))" > "$o/top" 2>&1 &
top=$!
sleep 2
case $v in
    base) sleep "$n" ;;
    pactl) machine in "for i in \$(seq $n); do if [ \$((i % 2)) = 1 ]; then s=+5%; else s=-5%; fi
        pactl set-sink-volume @DEFAULT_SINK@ \$s; sleep 1; done" ;;
    open) machine in "/home/test/vol $n 1000 55 50" > /dev/null ;;
    fork | vfork) machine in "f=\$(find /nix/store/*llvm*/lib -name 'libLLVM*.so*' -type f | head -1)
        /home/test/forker $v 50 \$f $n" > "$o/fork" ;;
    true | key)
        i=0
        while [ $i -lt "$n" ]; do
            i=$((i + 1))
            if [ "$v" = true ]; then k=f9; elif [ $((i % 2)) = 1 ]; then k=volumeup; else k=volumedown; fi
            machine keys $k
            sleep 1
        done > /dev/null ;;
esac
# The next login forks in the machine too, so what is judged ends before it.
sleep 1.5
end=$(stat -c %s "$wav")
wait "$player" "$top"
[ -z "${LOAD:-}" ] || machine in 'systemctl --user stop hog'
state > "$o/audio.1"
python3 "$here/gaps.py" "$wav" "$begin" "$end" > "$o/gaps" || true
echo "== $(basename "$o"): $(sed -n 's/^tone: [0-9.]* end: //p' "$o/tone")"
grep -E '^(level|interr|no tone)' "$o/gaps"
grep '^  at' "$o/gaps" | head -"${LINES_MAX:-6}" || true
awk '$NF ~ /rach2-output$/ || /tone$/ {e[$NF] = $9} END {for (k in e) print "pw-top errors: " k " " e[k]}' "$o/top"
sed -n 's/ clock-us.*//; /^service/p' "$o/audio.0" "$o/audio.1"
