#!/bin/sh
#
# qemu.sh: make, start and use the machine of the user test's QEMU half, the
# installed system with the Lenovo's memory settings and a swap disk, as the
# test's plan under dev-log/ says.
#
# Usage: qemu.sh make
#        qemu.sh start [KERNEL]
#        qemu.sh prepare
#        qemu.sh shot NAME
#        qemu.sh probe SECONDS
#        qemu.sh ports
#        qemu.sh run COMMAND [ARG...]
#        qemu.sh client start|stop
#        qemu.sh client xdotool|measure ARG...
#        qemu.sh client shot NAME
#        qemu.sh stop
#
# `make` builds what the machine needs at this tree's commit and the systems
# of machine/systems.nix, makes the machine's disk with disk.py and its swap
# disk of SWAP_GIB GiB, or 8, whose one partition is a swap area with the
# label `swap` that nix/memory names, and drops the overlay of an earlier
# disk, with all that machine wrote. The disk's first start takes KVM when
# /dev/kvm is there, as the machine's own does. `start`
# starts the machine through ../../system/installed-desktop/run.sh with the
# swap disk and the forwards of the plan's U7, U8 and U9, and returns at its
# login window. A start through the disk's own menu keeps the kernel's line
# of the menu's entry; `start KERNEL` starts that line with the Rach2 kernel
# KERNEL in place of the menu's, so that a machine prepared at one commit
# takes a later commit's kernel. `prepare` runs prepare.sh's QEMU half on the
# machine, which restarts it at the end.
#
# `shot` writes a picture of the screen to
# build/user-test/ROUND/qemu/NAME.png, where ROUND is RACH2_USER_TEST_ROUND,
# or round-5, and refuses a NAME that has one. `probe` opens a new SSH
# connection to the machine every 2 s for SECONDS, runs a command as root
# there and prints the time each took, then the count of probes over 3 s and
# of those that failed or took over 20 s; its status is 1 when one did.
# `ports` prints the host's ports of the machine's SSH, remote desktop and
# port 8080. `run` gives the machine one of run.sh's commands, such as
# `run keys print` or `run ssh`. `stop` switches the machine off and keeps
# its disks and its overlay.
#
# `client` uses the machine's remote desktop from the host as a person does,
# with ../../../rdp/measure's client by hand: `client start` starts a screen
# of 1400x800 that no display shows, with a window manager, and FreeRDP's X11
# client in it, which connects as `second` with its password `second-rdp`
# of prepare.sh; it starts again what is not running, so that it connects
# once more after the client's window has ended. `client xdotool` gives that
# screen keys and the pointer, as `client xdotool key ctrl+alt+t` does,
# `client shot NAME` keeps a picture of it as `shot` does, and `client
# measure` runs rdp-measure with its options and the connection's, as
# `client measure -n 30 scroll` does, which takes the desktop from the
# window. `client stop` stops the client, its screen and the window manager.
#
# Everything of the machine is in build/user-test/machine, or the directory
# RACH2_DESKTOP names. The host's ports of the remote desktop and of port
# 8080 are chosen free at each start, and `ports` names them. The machine's
# Tailscale reaches the test's control server of U7 at 10.0.2.100, through
# build/tests/system/tailscale/tailnet on the host's ports 18443 and 18444.
# It needs what run.sh, disk.py and prepare.sh need, and mkswap. The exit
# status is 0 when the command did its work, 1 when it failed and 2 for a
# wrong usage; `run` gives run.sh's.

set -eu

here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
RACH2_DESKTOP=${RACH2_DESKTOP:-$top/build/user-test/machine}
RACH2_DESKTOP_INSTALLED=$RACH2_DESKTOP/installed.disk
export RACH2_DESKTOP RACH2_DESKTOP_INSTALLED
# The Lenovo has 16 GiB of memory and 16 of swap; the machine has 8 of each.
swap_gib=${SWAP_GIB:-8}
pictures=$top/build/user-test/${RACH2_USER_TEST_ROUND:-round-5}/qemu
desktop=$top/tests/system/installed-desktop/run.sh
client=$RACH2_DESKTOP/client

usage()
{
    sed -n 's/^# Usage: /usage: /p; s/^#        qemu/       qemu/p' "$0" >&2
    exit 2
}

# fail TEXT: say why the command ends, and end it.
fail()
{
    echo "user-test: $*" >&2
    exit 1
}

# say TEXT: name the step that begins.
say()
{
    echo "user-test: $*"
}

# free_port: print a TCP port of 127.0.0.1 that nothing listens on now.
free_port()
{
    python3 -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])'
}

# machine COMMAND...: give run.sh a COMMAND with this machine's environment.
machine()
{
    tailnet=$top/build/tests/system/tailscale/tailnet
    net="hostfwd=tcp:127.0.0.1:$(cat "$RACH2_DESKTOP/rdp-port")-:3389"
    net="$net,hostfwd=tcp:127.0.0.1:$(cat "$RACH2_DESKTOP/web-port")-:8080"
    net="$net,guestfwd=tcp:10.0.2.100:443-cmd:$tailnet pipe 18443"
    net="$net,guestfwd=tcp:10.0.2.100:8443-cmd:$tailnet pipe 18444"
    RACH2_DESKTOP_NET=$net \
        RACH2_DESKTOP_DEVICES="-drive file=$RACH2_DESKTOP/swap.disk,format=raw,if=virtio" \
        sh "$desktop" "$@"
}

do_make()
{
    say "build: the kernel, the system and the disks' parts"
    make -C "$top" ARCH=x86_64 nix-system nix-init rach2 \
        build/x86_64/images/installer-test.disk build/x86_64/images/installer-root.ext4 \
        build/x86_64/vendor/e2fsprogs/e2fsck \
        build/tests/system/tailscale/tailnet
    say "build: the systems of machine/systems.nix"
    mkdir -p "$top/build/user-test"
    nix-build "$here/machine/systems.nix" -o "$top/build/user-test/system"
    say "build: the remote desktop's client"
    nix-build "$top/rdp/measure" -o "$top/build/user-test/rdp-measure"
    nix-build "$top/rdp/measure" -A desktop -o "$top/build/user-test/rdp-desktop"
    if [ -s "$RACH2_DESKTOP/pid" ] && kill -0 "$(cat "$RACH2_DESKTOP/pid")" 2> /dev/null; then
        fail "the machine runs; stop it first"
    fi
    mkdir -p "$RACH2_DESKTOP"
    say "disk: the swap disk, $swap_gib GiB"
    swap=$RACH2_DESKTOP/swap.disk
    rm -f "$swap"
    truncate -s "${swap_gib}G" "$swap"
    # One partition from the first MiB to the end, as the Lenovo's swap is a
    # partition. mkswap warns of the holes of a sparse file, which QEMU fills.
    printf 'label: dos\nstart=2048, type=82\n' | sfdisk -q "$swap"
    mkswap -L swap -o 1048576 "$swap" > /dev/null 2>&1
    [ "$(blkid -p -O 1048576 -s LABEL -o value "$swap")" = swap ] ||
        fail "$swap: no swap area labelled swap in its partition"
    say "disk: the installed machine"
    # Under TCG, which a shared host's RACH2_QEMU_ACCEL chooses for its suites,
    # the disk's first start can outlast disk.py's waits; run.sh takes KVM too.
    if [ -w /dev/kvm ]; then
        RACH2_QEMU_ACCEL=kvm
        export RACH2_QEMU_ACCEL
    fi
    python3 -I "$here/disk.py" "$RACH2_DESKTOP" "$top"/build/user-test/system*
    rm -f "$RACH2_DESKTOP/disk.qcow2" "$RACH2_DESKTOP/backing" "$RACH2_DESKTOP/cmdline"
    say "made: start it with: sh $0 start"
}

do_start()
{
    [ -f "$RACH2_DESKTOP_INSTALLED" ] || fail "no machine in $RACH2_DESKTOP; make one first"
    [ -f "$RACH2_DESKTOP/swap.disk" ] || fail "$RACH2_DESKTOP/swap.disk: not made"
    free_port > "$RACH2_DESKTOP/rdp-port"
    free_port > "$RACH2_DESKTOP/web-port"
    if [ $# -eq 1 ]; then
        [ -s "$RACH2_DESKTOP/cmdline" ] ||
            fail "no kernel's line kept: start the machine once through its menu"
        RACH2_DESKTOP_KERNEL=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
        export RACH2_DESKTOP_KERNEL
        # shellcheck disable=SC2046 # the line is words
        machine start $(cat "$RACH2_DESKTOP/cmdline")
    else
        machine start
        machine ssh 'cat /proc/cmdline' < /dev/null > "$RACH2_DESKTOP/cmdline.new"
        mv "$RACH2_DESKTOP/cmdline.new" "$RACH2_DESKTOP/cmdline"
    fi
    machine ssh 'uname -v; swapon --show --noheadings' < /dev/null
    do_ports
}

do_ports()
{
    echo "ssh $(cat "$RACH2_DESKTOP/port"), remote desktop $(cat "$RACH2_DESKTOP/rdp-port"), 8080 at $(cat "$RACH2_DESKTOP/web-port"), on 127.0.0.1"
}

# check_name NAME: refuse a picture's NAME that is no word or is taken.
check_name()
{
    case $1 in
        '' | */* | .*) fail "a picture's name is a word: $1" ;;
    esac
    mkdir -p "$pictures"
    [ ! -e "$pictures/$1.png" ] || fail "$pictures/$1.png: taken already"
}

do_shot()
{
    check_name "$1"
    machine shot "$pictures/$1.png"
    echo "$pictures/$1.png"
}

# now_ms: print the time in milliseconds.
now_ms()
{
    echo $(($(date +%s%N) / 1000000))
}

do_probe()
{
    case $1 in
        '' | *[!0-9]*) fail "probe: a number of seconds, please: $1" ;;
    esac
    end=$(($(now_ms) + $1 * 1000))
    count=0
    slow=0
    lost=0
    while [ "$(now_ms)" -lt "$end" ]; do
        begin=$(now_ms)
        if RACH2_REFERENCE_PATIENCE=20 timeout 20 sh "$desktop" ssh true < /dev/null 2> /dev/null; then
            took=$(($(now_ms) - begin))
            [ "$took" -le 3000 ] || slow=$((slow + 1))
            printf 'probe: %s: %d.%03d s\n' "$(date +%T)" $((took / 1000)) $((took % 1000))
        else
            lost=$((lost + 1))
            echo "probe: $(date +%T): failed"
        fi
        count=$((count + 1))
        left=$((begin + 2000 - $(now_ms)))
        [ "$left" -le 0 ] || sleep "$((left / 1000)).$(printf %03d $((left % 1000)))"
    done
    echo "probe: result: $count probes, $slow over 3 s, $lost failed"
    [ "$slow" -eq 0 ] && [ "$lost" -eq 0 ]
}

# running NAME: whether the client's process NAME runs.
running()
{
    [ -s "$client/$1.pid" ] && kill -0 "$(cat "$client/$1.pid")" 2> /dev/null
}

# spawn NAME COMMAND...: start COMMAND in the background, apart from this
# shell's terminal, as the client's process NAME, with its output in
# NAME.log.
spawn()
{
    name=$1
    shift
    setsid nohup "$@" > "$client/$name.log" 2>&1 < /dev/null &
    echo $! > "$client/$name.pid"
}

# connection: print FreeRDP's options for the machine's remote desktop.
connection()
{
    echo "/v:127.0.0.1:$(cat "$RACH2_DESKTOP/rdp-port") /u:second /size:1280x720 /cert:tofu"
}

do_client()
{
    bin=$top/build/user-test/rdp-desktop/bin
    [ -x "$bin/xfreerdp" ] || fail "no client in $bin; make the machine first"
    [ -s "$RACH2_DESKTOP/rdp-port" ] || fail "start the machine first"
    action=$1
    shift
    if [ "$action" != start ] && [ "$action" != stop ]; then
        running freerdp || running xvfb || fail "no client runs; start it first"
        DISPLAY=:$(cat "$client/display")
        HOME=$client/home
        export DISPLAY HOME
    fi
    case $action in
        start)
            mkdir -p "$client/home"
            secrets=$top/build/flow/user-test/passwords
            (umask 077 && awk '$1 == "second-rdp" { print $2 }' "$secrets" > "$client/password") 2> /dev/null || :
            [ -s "$client/password" ] || fail "no password second-rdp in $secrets; prepare the machine first"
            if ! running xvfb; then
                rm -f "$client/display"
                # Xvfb writes the number of the display it took on its third
                # descriptor, which spawn's redirections leave alone.
                spawn xvfb "$bin/Xvfb" -displayfd 3 -screen 0 1400x800x24 -nolisten tcp 3> "$client/display"
                until [ -s "$client/display" ]; do
                    running xvfb || fail "Xvfb ended; see $client/xvfb.log"
                    sleep 1
                done
            fi
            DISPLAY=:$(cat "$client/display")
            HOME=$client/home
            export DISPLAY HOME
            running openbox || spawn openbox "$bin/openbox"
            if ! running freerdp; then
                # The X11 client: FreeRDP's SDL client can stay in its window
                # "Connecting to", never shown, with the session attached.
                # shellcheck disable=SC2046 # the options are words
                setsid nohup "$bin/xfreerdp" $(connection) -multitransport /from-stdin:force \
                    < "$client/password" > "$client/freerdp.log" 2>&1 &
                echo $! > "$client/freerdp.pid"
            fi
            echo "user-test: client: on display $DISPLAY, its log $client/freerdp.log"
            ;;
        xdotool)
            "$bin/xdotool" "$@"
            ;;
        shot)
            [ $# -eq 1 ] || usage
            check_name "$1"
            "$bin/scrot" -o "$pictures/$1.png"
            echo "$pictures/$1.png"
            ;;
        measure)
            # shellcheck disable=SC2046 # the options are words
            "$top/build/user-test/rdp-measure/bin/rdp-measure" "$@" -- $(connection) /from-stdin:force < "$client/password"
            ;;
        stop)
            for name in freerdp openbox xvfb; do
                ! running "$name" || kill "$(cat "$client/$name.pid")"
                rm -f "$client/$name.pid"
            done
            rm -f "$client/password"
            ;;
        *)
            usage
            ;;
    esac
}

command=${1:-}
[ "$#" -eq 0 ] || shift
case $command in
    make)
        [ $# -eq 0 ] || usage
        do_make
        ;;
    start)
        [ $# -le 1 ] || usage
        do_start "$@"
        ;;
    prepare)
        [ $# -eq 0 ] || usage
        [ -s "$RACH2_DESKTOP/rdp-port" ] || fail "start the machine first"
        machine ssh true < /dev/null || fail "the machine does not answer; start it first"
        sh "$here/prepare.sh" qemu sh "$top/tests/fixtures/user-test/qemu.sh" run ssh
        ;;
    shot)
        [ $# -eq 1 ] || usage
        do_shot "$1"
        ;;
    probe)
        [ $# -eq 1 ] || usage
        do_probe "$1"
        ;;
    ports)
        [ $# -eq 0 ] || usage
        do_ports
        ;;
    run)
        [ $# -ge 1 ] || usage
        [ -s "$RACH2_DESKTOP/rdp-port" ] || fail "start the machine first"
        machine "$@"
        ;;
    client)
        [ $# -ge 1 ] || usage
        do_client "$@"
        ;;
    stop)
        [ $# -eq 0 ] || usage
        sh "$desktop" stop
        ;;
    *)
        usage
        ;;
esac
