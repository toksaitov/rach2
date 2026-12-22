#!/bin/sh
# prove.sh VERB: task 6778's proof in QEMU that memaccept's cases 1 and 6
# leave the owner's home as it was, from the top of a tree on the testing
# host, after `make ARCH=x86_64 rach2 nix-init`.
#
#   build     the system of guest.nix and its disk, DISK, 28 GiB sparse
#   hold      boot it with 4 GiB of memory and a swap disk of 4 GiB, make the
#             made-up home (home.sh), and wait until `down`; run it under
#             etude-launch, which books the guest
#   end       case 1 for 90 s to its end
#   signal    the same, its script ended by SIGTERM at 45 s
#   kill      the same by SIGKILL, so that `clean` ends the view
#   login     the same, the owner logging in over SSH at 45 s
#   outside   the same, a program outside the view writing one file of the
#             real home at 45 s, which the comparison must find
#   client    case 6, the system's Steam on an empty home with the network
#   down      power the guest off
#
# Each run but `outside` passes when the manifest of the real home (names,
# types, modes, owners, sizes, times, inodes, links and digests) is the same
# before and after, case 1's comparison counts no file, no process of the
# owner's, mount, control group or scratch of the run is left, and, for
# `end`, the case itself passed; the others pass only with all four stand-ins
# running when the thing is done. `outside` passes when the case failed by
# that one file. DISK is /dev/shm/6778-s/disk unless given, and the runs'
# records and the guest's state are in STATE, build/tmp/6778 unless given, so
# that two guests run side by side with two of them. KERNEL names another
# kernel than the tree's. The exit status is 0 for a pass and 1 for none.
# shellcheck disable=SC2016,SC2086 # the guest's shell expands what is quoted; SSHO is words
set -u
here=$(cd "$(dirname "$0")" && pwd)
T=$(pwd)
S=${STATE:-$T/build/tmp/6778}
DISK=${DISK:-/dev/shm/6778-s/disk}
mkdir -p "$S"

fail()
{
    echo "prove: $*" >&2
    exit 1
}
desktop()
{
    RACH2_DESKTOP=$S/guest RACH2_DESKTOP_DISK=$DISK RACH2_DESKTOP_MEMORY=4G RACH2_DESKTOP_SOUND=none \
        RACH2_DESKTOP_KERNEL="${KERNEL:-$T/build/x86_64/rach2/kernel}" \
        RACH2_DESKTOP_DEVICES="-drive file=$S/swap.img,format=raw,if=virtio" \
        sh "$T/tests/system/installed-desktop/run.sh" "$@"
}
# g COMMAND: COMMAND as root in the guest. as_owner COMMAND: as the owner, by
# a login of the owner's own.
g() { ssh -i "$S/guest/key" -p "$(cat "$S/guest/port")" $SSHO root@127.0.0.1 "$@"; }
as_owner() { ssh -i "$S/guest/key" -p "$(cat "$S/guest/port")" $SSHO owner@127.0.0.1 "$@"; }
SSHO='-o BatchMode=yes -o LogLevel=ERROR -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no'

# left: what a run left in the guest, one a line, nothing when all is gone.
# The owner's own service manager, which a login starts, is none of the run's.
left()
{
    g 'PATH=/run/current-system/sw/bin:$PATH
        ls /data/trial 2> /dev/null | sed "s/^/scratch: /"
        grep -e memaccept -e " overlay " /proc/mounts | sed "s/^/mount: /"
        ls -d /sys/fs/cgroup/memaccept* /sys/fs/cgroup/rach2-desktop-* /run/memaccept* /run/rach2-desktop.* /run/rach2-unity.* /run/rach2-picture.* 2> /dev/null | sed "s/^/left: /"
        for p in $(pgrep -u owner); do
            grep -q "/user@[0-9]*.service/" /proc/$p/cgroup 2> /dev/null || ps -o pid=,args= -p $p | sed "s/^/process: /"
        done'
}

# alive: print how many of the four stand-ins run with their windows up: each
# window's program is its stand-in's child.
alive()
{
    g 'n=0
        for p in rider clion steam unity-standin; do
            for x in $(pgrep -u owner -f "xterm -T $p stand-in"); do
                up=$(ps -o ppid= -p "$x" | tr -d " ")
                ! tr "\0" " " < "/proc/$up/cmdline" 2> /dev/null | grep -q "standin.py $p " || { n=$((n + 1)); break; }
            done
        done
        echo $n'
}

# run HOW CASE WORDS...: one run of accept.sh, with HOW done to it at 45 s.
run()
{
    how=$1 dead=''
    shift
    out=$S/$how
    [ ! -e "$out" ] || mv "$out" "$out.$(date +%s)"
    mkdir -p "$out"
    g sh -s < "$here/manifest.sh" > "$out/before" || fail "no manifest"
    sh "$T/tools/lenovo/memaccept/accept.sh" run -x ping,rdp -g pixman -k "$S/guest/key" \
        -p "$(cat "$S/guest/port")" -o "$out/run" "$@" 127.0.0.1 > "$out/accept.txt" 2>&1 &
    pid=$!
    if [ "$how" != end ] && [ "$how" != client ]; then
        until grep -qs 'case 1: unity' "$out/accept.txt"; do
            kill -0 "$pid" 2> /dev/null || break
            sleep 1
        done
        sleep 45
        n=$(alive)
        echo "prove: $how: $n of the four stand-ins run when it is done"
        [ "$n" = 4 ] || dead=' standins'
    fi
    case $how in
        signal) g 'kill -TERM $(cat /data/trial/memaccept-*/case.pid)' ;;
        kill) g 'kill -KILL $(cat /data/trial/memaccept-*/case.pid)' ;;
        login) as_owner 'echo "prove: the owner logged in"; sleep 20' ;;
        outside) g 'runuser -u owner -- touch /home/owner/Projects/rider/src/1.c' ;;
    esac
    wait "$pid"
    rc=$?
    g sh -s < "$here/manifest.sh" > "$out/after" || fail "no manifest"
    left > "$out/left"
    bad=$dead
    grep -E '^memaccept: case [16]( [a-z]*)?: (view|begin|PASS|FAIL|the owner|a window|unity|steam)|clean:|owner connected|^Stopped' "$out/accept.txt"
    if cmp -s "$out/before" "$out/after"; then
        echo "prove: $how: the home's manifest is the same before and after, $(wc -l < "$out/before") lines"
    else
        echo "prove: $how: the home's manifest differs in $(diff "$out/before" "$out/after" | grep -c '^>') lines"
        [ "$how" = outside ] || bad="$bad manifest"
    fi
    [ ! -s "$out/left" ] || {
        cat "$out/left"
        bad="$bad left"
    }
    n=$(sed -n 's/.*view: written: \([0-9]*\) of .*/\1/p' "$out/accept.txt" | head -n 1)
    case $how in
        # accept.sh fails case 1 for want of the ping and desktop probes.
        end | client) grep -q '^memaccept: case [16] [a-z]*: PASS' "$out/accept.txt" && [ "$n" = 0 ] || bad="$bad case" ;;
        signal | kill) [ "$n" = 0 ] || bad="$bad comparison" ;;
        login) [ "$rc" = 3 ] && [ "$n" = 0 ] || bad="$bad comparison" ;;
        outside) [ "$rc" = 1 ] && [ "$n" = 1 ] || bad="$bad comparison" ;;
    esac
    ! grep -rh 'standin: .*: BAD' "$out/run/target" || bad="$bad standin"
    result=PASS
    [ -z "$bad" ] || result="FAIL:$bad"
    echo "prove: $how: $result, accept.sh status $rc"
    [ -z "$bad" ]
}

case ${1:-} in
    build)
        nix-build nix/system -A toplevel -o build/nix/case1-view --arg modules "[ $T/nix/memory $T/nix/python \
            $T/nix/apps/steam $here/../memaccept-trial/dryrun.nix $here/guest.nix ]" || fail "the system did not build"
        mkdir -p "$(dirname "$DISK")"
        sh tests/system/systemd/mkdisk.sh build/x86_64/nix-init/nix-init "$(readlink -f build/nix/case1-view)" "$DISK" 28
        ;;
    hold)
        rm -rf "$S/guest" "$S/swap.img"
        mkdir -p "$S/guest"
        truncate -s 4098M "$S/swap.img"
        printf 'label: gpt\nstart=2048, size=%d, type=swap\n' $((4096 * 2048)) | sfdisk -q "$S/swap.img" ||
            fail "sfdisk failed"
        mkswap -q -L swap -o 1048576 "$S/swap.img" $((4 * 1048576)) || fail "mkswap failed"
        desktop start || fail "the guest did not start"
        g 'cat > /root/standin.py' < "$here/standin.py" || fail "no stand-ins"
        g sh -s < "$here/home.sh" || fail "no home"
        echo "prove: hold: ready"
        while kill -0 "$(cat "$S/guest/pid")" 2> /dev/null; do sleep 2; done
        echo "prove: hold: ended"
        ;;
    end | signal | kill | login | outside) run "$1" -c 1 -w 90 -l 512,3500 ;;
    client) run client -c 6 ;;
    ssh)
        shift
        g "$@"
        ;;
    down)
        desktop stop
        rm -rf "$S/guest" "$S/swap.img"
        ;;
    *)
        echo "usage: prove.sh build|hold|end|signal|kill|login|outside|client|ssh COMMAND|down" >&2
        exit 2
        ;;
esac
