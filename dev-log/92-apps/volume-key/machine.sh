#!/bin/sh
# machine.sh: the study's guests, on the disk that `make nix-desktop` wrote.
#
# Usage: machine.sh NAME up rach2|linux kvm|tcg [KERNEL]
#        machine.sh NAME in COMMAND      as the account test, in its session
#        machine.sh NAME root COMMAND    as root
#        machine.sh NAME keys KEY        press a key
#        machine.sh NAME stop
#
# A machine keeps its files in build/volume/NAME, sound.wav among them, which
# holds what its card played. tcg emulates the processors, about ten times
# slower than kvm. KERNEL is another Rach2 kernel than build/x86_64's; SMP is
# the number of processors, 4 when it is not set. linux needs
# build/volume/linux, a link to what nix/reference/installed.nix builds.
# RACH2_DESKTOP_DISK names another disk than build/nix/desktop.disk.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
work=$repo/build/volume
name=$1 what=$2
shift 2
mkdir -p "$work"
export RACH2_DESKTOP="$work/$name"
# The desktop's own script, with the processors' kind and number to choose.
accel='kvm -cpu host'
[ "$what" != up ] || [ "${2:-kvm}" != tcg ] || accel='tcg,thread=multi -cpu max'
run=$work/run-$name.sh
[ "$what" != up ] || sed -e "s#^here=.*#here=$repo/tests/system/installed-desktop#" \
    -e "s#accel=\"kvm -cpu host\"#accel=\"$accel\"#" -e "s# -smp 4 # -smp ${SMP:-4} #" \
    "$repo/tests/system/installed-desktop/run.sh" > "$run"
case $what in
    up)
        boot=
        export RACH2_DESKTOP_SOUND=wav,path=sound.wav,out.frequency=48000
        if [ -n "${3:-}" ]; then
            RACH2_DESKTOP_KERNEL=$(realpath "$3")
            export RACH2_DESKTOP_KERNEL
        fi
        if [ "$1" = linux ]; then
            export RACH2_DESKTOP_INSTALLED="${RACH2_DESKTOP_DISK:-$repo/build/nix/desktop.disk}"
            export RACH2_DESKTOP_LINUX="$work/linux"
            boot="rach2.rootimage=GPTID=6e697873-7973-4d31-8000-000000000001,1:/nixos/root.ext2"
            # The login window needs Linux's terminals out of its way first.
            (until RACH2_REFERENCE_PATIENCE=5 sh "$run" ssh true < /dev/null 2> /dev/null; do
                sleep 1
            done
            sh "$run" ssh 'bash -s' < "$here/hide.sh") > "$work/$name.hide" 2>&1 &
        fi
        sh "$run" start $boot
        sh "$run" login
        for f in tone vol lat forker; do
            sh "$run" ssh "cat > /home/test/$f; chmod 755 /home/test/$f" < "$work/tools/bin/$f"
        done
        # F9 has labwc start `true`, a command that touches no sound.
        sh "$run" ssh 'f=/home/test/.config/xfce4/labwc/rc.xml
            grep -q "\"F9\"" $f || sed -i "s|^  </keyboard>|    <keybind key=\"F9\"><action name=\"Execute\" command=\"true\"/></keybind>\n&|" $f
            kill -HUP $(pgrep -u test -x labwc); grep -q "\"F9\"" $f' < /dev/null
        echo "$name up"
        ;;
    in)
        line=$(printf '%s' "$*" | sed "s/'/'\\\\''/g")
        exec sh "$run" ssh "systemd-run -q --user --machine=test@ --collect --pipe --wait -- \
            /run/current-system/sw/bin/bash -lc '$line'" < /dev/null
        ;;
    root) exec sh "$run" ssh "$@" < /dev/null ;;
    keys) exec sh "$run" keys "$@" ;;
    stop) exec sh "$run" stop ;;
    *) echo "usage: machine.sh NAME up|in|root|keys|stop ..." >&2; exit 2 ;;
esac
