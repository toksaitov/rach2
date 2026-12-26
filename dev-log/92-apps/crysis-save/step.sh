#!/bin/sh
# step.sh: record a new save for the native case games/crysis.load on the
# Lenovo in one boot of its GNU root and load it in a later one.
#
#   step.sh ready          the root, /data, the logins, the account, silence
#   step.sh save DIR       the save, fetched to DIR/native/crysis
#   step.sh keep DIR       keptcopy.sh, from DIR to the data partition
#   step.sh load           the save loaded, in a later boot
#   step.sh clean          the workspaces and the account removed
#
# Run from the tree's root on a computer that reaches the Lenovo, with
# RACH2_MACHINE_ADDRESS and RACH2_MACHINE_KEY set, under the Lenovo's lock, with
# the machine on its GNU root. `save` prints two lines for
# tests/native/kept.sha256, which must hold them before `keep` and `load`.
#
# `ready` makes the account `desktop`, which the release removed, as the GNU
# image has it, when the root has none, and marks it in
# /root/crysis-save.account, so that `clean` removes only what this script made.
# The screen shows the game at brightness 1 and the volume is 0. Every verb
# but `clean` first refuses a machine that somebody has signed in to. The last
# line is `crysis-save: VERB: ok`, or `failed: WHY` with exit status 1.
set -eu

verb=${1:-} dir=${2:-}
work=/var/native/crysis-save
mark=/root/crysis-save.account

fail()
{
    echo "crysis-save: $verb: failed: $*" >&2
    exit 1
}

case $verb:$# in
    ready:1 | save:2 | keep:2 | load:1 | clean:1) ;;
    *) echo "usage: step.sh ready | save DIR | keep DIR | load | clean" >&2; exit 2 ;;
esac
[ -n "${RACH2_MACHINE_ADDRESS:-}" ] && [ -n "${RACH2_MACHINE_KEY:-}" ] || fail "no address or key"
[ -f tests/native/crysis-shm.sh ] || fail "not the tree's root"

L()
{
    ssh -i "$RACH2_MACHINE_KEY" -p "${CRYSIS_PORT:-22}" -o BatchMode=yes -o IdentitiesOnly=yes \
        -o ConnectTimeout=10 -o ServerAliveInterval=15 -o ServerAliveCountMax=4 -o LogLevel=ERROR \
        -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no "root@$RACH2_MACHINE_ADDRESS" "$@"
}

# stage NAME: a new workspace with the scripts, root's.
stage()
{
    L "[ -d /var/native ] || mkdir -m 0711 /var/native; rm -rf $work/$1 && mkdir -p $work/$1" < /dev/null
    tar -cf - -C tests/native crysis-shm.sh crysis.sh kept.sha256 \
        -C ../system/games crysis.py wm.py | L "tar -xf - -C $work/$1 && chown -R 0:0 $work/$1"
}

if [ "$verb" != clean ]; then
    who=$(L 'who | wc -l' < /dev/null) || fail "the machine does not answer"
    [ "$who" -eq 0 ] || fail "somebody is signed in"
fi

case $verb in
    ready)
        L "sh -s $mark" << 'EOS' || fail "the root is not ready"
set -eu
[ -x /usr/libexec/rach2-desktop ] && command -v crysis.sh > /dev/null || { echo "not the GNU root"; exit 1; }
grep -q '^/dev/disk0p6 /data ext[234] rw' /proc/mounts || { echo "/dev/disk0p6 is not on /data"; exit 1; }
[ -f /data/crysis/game/Bin64/Crysis.exe ] || { echo "no game on /data"; exit 1; }
df -Pk /var | awk 'NR == 2 && $4 < 12582912 { print "less than 12 GiB free"; exit 1 }'
if ! grep -q '^desktop:' /etc/passwd; then
    : > "$1"
    grep -q '^desktop:' /etc/group || groupadd -g 1001 desktop
    useradd -u 1001 -g desktop -G seat,video,render,kvm,input,audio -m -d /home/desktop -s /bin/bash desktop
    chmod 0700 /home/desktop
fi
[ "$(id -u desktop)" = 1001 ] || { echo "desktop is not uid 1001"; exit 1; }
# The supervisor ends at its start on a root with no such account.
i=0
until [ -s /run/rach2-desktop.pid ] && kill -0 "$(cat /run/rach2-desktop.pid)" 2> /dev/null; do
    i=$((i + 1))
    [ "$i" -ne 20 ] || setsid /usr/libexec/rach2-desktop > /var/log/crysis-save.desktop 2>&1 < /dev/null &
    [ "$i" -lt 60 ] || { echo "no desktop supervisor"; exit 1; }
    sleep 1
done
echo 1 > /sys/class/backlight/intel_backlight/brightness
mixer vol 0 > /dev/null
mixer speaker 0 > /dev/null
echo "account $(id desktop); $(desktopctl current | tr '\n' ' ')"
EOS
        ;;
    save)
        [ -d "$dir" ] || fail "no $dir"
        stage save
        L "cd $work/save && CRYSIS_VOLUME=0 sh ./crysis-shm.sh save s2" < /dev/null || fail "the save's run"
        mkdir -p "$dir/native/crysis"
        L "tar -cf - -C $work/save/out/save ." < /dev/null | tar -xf - -C "$dir/native/crysis"
        echo "crysis-save: the lines for tests/native/kept.sha256:"
        (cd "$dir" && for f in native/crysis/default_accept_s2.*; do shasum -a 256 "$f" 2> /dev/null || sha256sum "$f"; done)
        ;;
    keep)
        sh tests/native/keptcopy.sh "$dir" "$RACH2_MACHINE_ADDRESS" "$RACH2_MACHINE_KEY" "${CRYSIS_PORT:-22}" ||
            fail "the files are not on the partition"
        ;;
    load)
        stage load
        L "cd $work/load && CRYSIS_VOLUME=0 sh ./crysis-shm.sh load default_accept_s2.CRYSISJMSF kept.sha256" \
            < /dev/null || fail "the load's run"
        ;;
    clean)
        L "sh -s $mark $work" << 'EOS' || fail "something is left"
set -eu
rm -rf "$2"
if [ -e "$1" ]; then
    [ ! -s /run/rach2-desktop.pid ] || kill -USR2 "$(cat /run/rach2-desktop.pid)" 2> /dev/null || :
    sleep 3
    pkill -KILL -u desktop || :
    ! grep -q '^desktop:' /etc/passwd || userdel -f desktop
    ! grep -q '^desktop:' /etc/group || groupdel desktop
    rm -rf /home/desktop "$1"
fi
EOS
        ;;
esac
echo "crysis-save: $verb: ok"
