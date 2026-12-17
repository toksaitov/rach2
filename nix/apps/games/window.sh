#!/bin/sh
# window.sh: run window.exe through rach2-game as an ordinary account of the
# new system, in a copy of a prefix, on a desktop of its own that no screen
# shows, and keep its verdict and a picture of the desktop.
#
#   sh -s ACCOUNT PREFIX EXE OUT < window.sh
#
# Run as root on the machine. ACCOUNT is the account, numbered 1000 or above,
# PREFIX a prefix of rach2-game (the directory that holds `pfx` and `version`),
# EXE window.exe (window.nix), which the account must be able to read, and OUT
# a directory to make, which must not exist. The copy of PREFIX goes in a
# scratch directory of the account's home, given to the account, which is also
# the programs' HOME, so that their caches leave the home as it was. The
# desktop is labwc's headless output, drawn by the processor, with Xwayland,
# so that neither the panel nor the sound changes. OUT gets `window.out`,
# what window.exe printed, `game.log`, `labwc.log` and `shot.log`, the output
# of rach2-game, labwc and the picture's program, and `window.png`, the
# desktop with the window on it; OUT is the account's.
#
# The status is 0 when window.exe said `window: draw OK` and the picture was
# taken, 1 otherwise, and 2 for a wrong usage. The scratch directory is
# removed on every exit; PREFIX itself is only read.

PATH=/run/wrappers/bin:/run/current-system/sw/bin:$PATH
work=''
desktop=''

fail()
{
    echo "window: $*" >&2
    exit 1
}

# shellcheck disable=SC2329 # the exit trap runs it
cleanup()
{
    [ -z "$desktop" ] || kill "$desktop" 2> /dev/null
    [ -z "$work" ] || rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

[ $# -eq 4 ] || {
    echo 'usage: window.sh ACCOUNT PREFIX EXE OUT' >&2
    exit 2
}
account=$1 prefix=$2 exe=$3 out=$4
[ "$(id -u)" -eq 0 ] || fail "run as root"
uid=$(id -u "$account" 2> /dev/null) || fail "no account $account"
[ "$uid" -ge 1000 ] || fail "$account is a system account"
home=$(getent passwd "$account" | cut -d: -f6)
[ -d "$prefix/pfx" ] && [ -f "$prefix/version" ] || fail "$prefix is not a prefix of rach2-game"
runuser -u "$account" -- test -r "$exe" || fail "$account cannot read $exe"
command -v rach2-game > /dev/null || fail "this system has no rach2-game"
mkdir "$out" || exit 1
out=$(cd "$out" && pwd)

# The copy needs the prefix's size and a gibibyte more on the home's volume.
need=$(du -sk "$prefix" | cut -f 1)
free=$(df -Pk "$home" | awk 'NR == 2 { print $4 }')
[ "$free" -gt $((need + 1048576)) ] || fail "$home has $free KiB free, and the copy takes $need"
work=$(mktemp -d "$home/.rach2-window.XXXXXX") || exit 1
echo "window: copying $need KiB of $prefix"
cp -a "$prefix" "$work/prefix" || fail "the prefix could not be copied"
mkdir -m 0700 "$work/run" "$work/config" "$work/home"
chown -R "$account:" "$work" "$out" || fail "the copy could not be given to $account"

# What runs inside the desktop, with labwc's DISPLAY: the program, and the
# picture once it has drawn, while its window is still up. Each wait is
# bounded, the program by ten minutes, so that the desktop always ends.
win=$(printf 'Z:%s/window.out' "$out" | tr / '\134')
cat > "$work/inside" << EOF
timeout -k 10 600 rach2-game --prefix '$work/prefix' '$exe' 40 '$win' > '$out/game.log' 2>&1 &
game=\$!
i=0
until grep -q '^window: draw' '$out/window.out' 2> /dev/null; do
    i=\$((i + 1))
    kill -0 \$game 2> /dev/null && [ \$i -lt 300 ] || break
    sleep 1
done
sleep 5
timeout -k 5 30 xfce4-screenshooter -f -s '$out/window.png' > '$out/shot.log' 2>&1
wait \$game
echo "window: rach2-game exited \$?" >> '$out/game.log'
labwc --exit
EOF
chown "$account:" "$work/inside"

echo "window: starting $exe as $account"
cd "$work" || exit 1
runuser -u "$account" -- env -i HOME="$work/home" USER="$account" LOGNAME="$account" PATH="$PATH" \
    XDG_RUNTIME_DIR="$work/run" WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1 \
    WLR_RENDERER=pixman WLR_LIBINPUT_NO_DEVICES=1 \
    labwc --config-dir "$work/config" -s "sh $work/inside" > "$out/labwc.log" 2>&1 &
desktop=$!
wait "$desktop"
desktop=''
# window.exe writes its lines as Windows does, each ended by CR LF.
tr -d '\r' < "$out/window.out" 2> /dev/null
tail -n 1 "$out/game.log"
tr -d '\r' < "$out/window.out" 2> /dev/null | grep -qx 'window: draw OK' ||
    fail "window.exe did not draw its triangle"
[ -s "$out/window.png" ] || fail "no picture of the desktop: $(tail -n 1 "$out/shot.log" 2> /dev/null)"
echo "window: result: draw OK, picture $out/window.png"
