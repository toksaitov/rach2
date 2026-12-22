#!/bin/sh
#
# lockguard.sh: the machine's half of lockcheck.py, which runs it as root over
# ssh for as long as the check takes and ends it by closing its input.
#
# Usage: lockguard.sh PLACE ACCOUNT PORT LIMIT KERNEL SYSTEM
#
# It reads target.sh of tools/lenovo/memaccept from its input, up to a line
# `end of target.sh`, then a line with the remote desktop's password and one
# with ACCOUNT's own. It keeps both in its memory alone: they go on by pipes
# from the shell itself, to no file and no command line. It makes PLACE, a
# directory under /data/trial, the account ACCOUNT and a second listener of the
# remote desktop on 127.0.0.1:PORT, and says `ready`. From then on it looks once
# a second for a login of any account but ACCOUNT and for an event of the
# machine's own keyboards and pointers, and ends at the first, as it does when
# its input ends or after LIMIT seconds. On every way out it ends ACCOUNT's
# session, removes all that it made, and looks that nothing is left.
#
# It makes nothing, and exits 4, when somebody is signed in, when ACCOUNT or
# PLACE is there already, when the kernel in the slot that this boot came from
# has another SHA-256 than KERNEL, or when another system than SYSTEM runs; `-`
# for either asks for none. A line of its output is one of
#
#   refused: WHY   nothing was made
#   say: TEXT      what it did
#   ready
#   stop: WHY      the check must end; what it made is being removed
#   rdpd: LINE     the listener's log
#   left: WHAT     what could not be removed
#
# Exit 0 when the machine is as it was, 5 when something is left.

set -u
umask 077
PATH=/run/wrappers/bin:/run/current-system/sw/bin:/bin:/sbin:/usr/bin:/usr/sbin:$PATH
export PATH
[ $# -eq 6 ] || { echo "refused: lockguard.sh takes six arguments"; exit 4; }
place=$1 account=$2 port=$3 limit=$4 kernel=$5 system=$6
log=/run/lockguard.log
uid='' home='' kids='' failed=''
# The background readers take the input from here, since a shell gives them
# /dev/null for theirs.
exec 3<&0

refuse()
{
    echo "refused: $*"
    exit 4
}

# others: the number of sessions of accounts from 1000 on but ACCOUNT's; the
# login window's account and the health check's are below. It fails with logind.
others()
{
    who=$(loginctl list-sessions --no-legend --no-pager) || return 1
    printf '%s\n' "$who" | awk -v own="$uid" '$2 >= 1000 && $2 < 60000 && $2 != own { n++ } END { print n + 0 }'
}

# raw NAME: the bytes of the slot NAME, by the sectors that bootctl gives.
raw()
{
    runs=$(rach2-bootctl status | awk -v n="$1:" '
        $2 == n && $3 == "first" { sub(",", "", $5); r = $5 "+" $6 }
        $2 == n && $3 == "runs:" { r = ""; for (i = 4; i <= NF; i++) r = r " " $i }
        END { print r }')
    for r in $runs; do
        dd if=/dev/bootpart bs=512 skip="${r%+*}" count="${r#*+}" 2> /dev/null
    done
}

# booted: the SHA-256 of the kernel in the slot this boot came from. Its
# section headers come last in the file, so its ELF64 header gives its size.
booted()
{
    slot=$(tr ' ' '\n' < /proc/cmdline | sed -n 's/^rach2\.slot=//p' | tail -n 1)
    size=$(raw "$slot" | head -c 64 | od -An -tu1 -v | awk '
        { for (i = 1; i <= NF; i++) b[n++] = $i }
        function le(at, len,   v, i) { v = 0; for (i = len - 1; i >= 0; i--) v = v * 256 + b[at + i]; return v }
        END {
            if (n < 64 || b[0] != 127 || b[1] != 69 || b[2] != 76 || b[3] != 70 || b[4] != 2) exit 1
            printf "%d\n", le(40, 8) + le(58, 2) * le(60, 2)
        }') || return 1
    raw "$slot" | head -c "$size" | sha256sum | cut -c 1-64
}

# broken: the units that have failed, in one line.
broken() { systemctl --failed --no-legend --plain | awk '{ printf "%s ", $1 }'; }

# leftovers: a line for each thing of the check that is still there.
leftovers()
{
    ! id "$account" > /dev/null 2>&1 || echo "the account $account"
    for f in "$place" /run/memaccept-rdp /run/as ${home:+"$home"} ${uid:+"/run/user/$uid"}; do
        [ ! -e "$f" ] || echo "$f"
    done
    [ -z "$uid" ] || {
        ! pgrep -u "$uid" > /dev/null || echo "processes of $account: $(pgrep -l -u "$uid" | tr '\n' ' ')"
        ! loginctl list-sessions --no-legend --no-pager | awk '{ print $2 }' | grep -qx "$uid" ||
            echo "a session of $account"
    }
    ! systemctl -q is-active memaccept-rdpd.service || echo "the check's listener"
    now=$(broken)
    [ "$now" = "$failed" ] || echo "failed units: ${now:-none }which were: ${failed:-none}"
}

# fin: remove what was made. The removal writes to a file first, since the
# connection that shows it may be gone.
# shellcheck disable=SC2329 # the trap runs it
fin()
{
    trap - EXIT
    trap '' HUP INT PIPE TERM
    for p in $kids; do kill "$p" 2> /dev/null; done
    if [ -f "$place/rdp/rdpd.log" ]; then
        sed 's/^/rdpd: /' "$place/rdp/rdpd.log"
    fi
    if [ -f "$place/target.sh" ]; then
        sh "$place/target.sh" "$place" clean > $log 2>&1 3<&-
    fi
    rm -rf "$place" /run/as
    n=0
    while left=$(leftovers) && [ -n "$left" ] && [ $n -lt 20 ]; do
        sleep 1
        n=$((n + 1))
    done
    [ ! -f $log ] || sed 's/^/say: /' $log
    rm -f $log
    [ -z "$left" ] || {
        printf '%s\n' "$left" | sed 's/^/left: /'
        exit 5
    }
    echo "say: the session has ended, and nothing of the check is left"
    exit 0
}

n=$(others) || refuse "logind does not tell who is signed in"
[ "$n" -eq 0 ] || refuse "somebody is signed in"
! id "$account" > /dev/null 2>&1 || refuse "the machine has an account $account already"
[ ! -e "$place" ] || refuse "$place is there already"
[ "$system" = - ] || [ "$(readlink -f /run/current-system)" = "$system" ] ||
    refuse "the system that runs is $(readlink -f /run/current-system)"
[ "$kernel" = - ] || {
    is=$(booted) || refuse "the kernel of this boot could not be read from its slot"
    [ "$is" = "$kernel" ] || refuse "the kernel of this boot is $is"
    echo "say: runs $system on kernel $is, from the $slot slot"
}
failed=$(broken)

trap fin EXIT
trap 'exit 1' HUP INT PIPE TERM
mkdir -p "${place%/*}" && mkdir "$place" || exit 1
while IFS= read -r line <&3 && [ "$line" != 'end of target.sh' ]; do
    printf '%s\n' "$line"
done > "$place/target.sh"
if ! IFS= read -r remote <&3 || ! IFS= read -r own <&3; then
    echo "stop: the input ended early"
    exit 1
fi
{
    while read -r line <&3; do :; done
    : > "$place/gone"
} > /dev/null 2>&1 &
kids=$!
# target.sh removes the files input.* of PLACE at its end, so these have
# another name.
i=0
for d in /dev/input/by-path/*-event-kbd /dev/input/by-path/*-event-mouse; do
    [ -c "$d" ] || continue
    i=$((i + 1))
    dd if="$d" of="$place/event.$i" bs=4096 count=1 2> /dev/null &
    kids="$kids $!"
done
echo "say: reads $i keyboards and pointers of the machine"

# printf is the shell's own, so no password is in a program's arguments.
printf '%s\n' "$remote" | sh "$place/target.sh" "$place" enrol "$account" "$port" > "$place/said" 2>&1 3<&- || {
    echo "stop: $(tail -n 1 "$place/said")"
    exit 1
}
sed 's/^/say: /' "$place/said"
uid=$(id -u "$account")
home=$(getent passwd "$account" | cut -d: -f6)
printf '%s:%s\n' "$account" "$own" | chpasswd || { echo "stop: chpasswd failed"; exit 1; }
unset remote own
# target.sh turns the account's screen saver off; the check wants the system's
# own settings.
rm -f "$home/.config/xfce4/xfconf/xfce-perchannel-xml/xfce4-screensaver.xml"
echo ready

n=0
while [ ! -e "$place/gone" ]; do
    k=$(others) || { echo "stop: logind does not tell who is signed in"; exit 1; }
    [ "$k" -eq 0 ] || { echo "stop: somebody signed in"; exit 1; }
    for f in "$place"/event.*; do
        [ ! -s "$f" ] || { echo "stop: the machine's own keyboard or pointer was used"; exit 1; }
    done
    [ $n -lt "$limit" ] || { echo "stop: $limit seconds are over"; exit 1; }
    n=$((n + 1))
    sleep 1
done
