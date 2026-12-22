#!/bin/sh
#
# backgnu.sh: on the GNU root that armgnu.sh started, arm one start of the new
# system with a given kernel, and leave the installed kernel with the old
# system for any restart after it. Run as root, as `sh -s ARGS` with the script
# on stdin.
#
# Usage: backgnu.sh KERNEL SHA256 INSTALLED
#
# KERNEL is the file of the kernel to start the new system with, SHA256 its
# digest, and INSTALLED the digest of the kernel in the fallback slot, or its
# first 12 digits or more. The menu is DIR/back.cfg, which armgnu.sh wrote: its
# first block starts the root image's own record, the new system, with
# /boot/kernel, and its second is armgnu.sh's. The order of the writes is
# armgnu.sh's too.
#
# It restarts nothing. Exit 0 when all reads back as written; otherwise 1, the
# reason on stderr.

set -eu
DIR=/data/trial/6799

fail()
{
    echo "backgnu: $*" >&2
    exit 1
}

# alone: end when an account from 1000 on is signed in.
alone()
{
    who=$(who) || fail "who does not tell who is signed in"
    for u in $(printf '%s\n' "$who" | awk '{ print $1 }' | sort -u); do
        n=$(id -u "$u" 2> /dev/null) || fail "$u is signed in and has no account"
        [ "$n" -lt 1000 ] || [ "$n" -ge 60000 ] || fail "somebody is signed in"
    done
}

# extent, raw, slot and block are armgnu.sh's, with this root's bootctl.
extent()
{
    bootctl status | awk -v n="$1:" '
        $2 == n && $3 == "first" { sub(",", "", $5); r = $5 "+" $6 }
        $2 == n && $3 == "runs:" { r = ""; for (i = 4; i <= NF; i++) r = r " " $i }
        END { print r }'
}

raw()
{
    runs=$(extent "$1")
    [ -n "$runs" ] || fail "bootctl status does not say where $1 is"
    for r in $runs; do
        dd if=/dev/bootpart bs=512 skip="${r%+*}" count="${r#*+}" 2> /dev/null
    done
}

slot()
{
    size=$(raw "$1" | head -c 64 | od -An -tu1 -v | awk '
        { for (i = 1; i <= NF; i++) b[n++] = $i }
        function le(at, len,   v, i) { v = 0; for (i = len - 1; i >= 0; i--) v = v * 256 + b[at + i]; return v }
        END {
            if (n < 64 || b[0] != 127 || b[1] != 69 || b[2] != 76 || b[3] != 70 || b[4] != 2) exit 1
            printf "%d\n", le(40, 8) + le(58, 2) * le(60, 2)
        }') || fail "the $1 slot holds no x86-64 kernel"
    raw "$1" | head -c "$size" | sha256sum | cut -c 1-64
}

block()
{
    echo "backgnu: GRUB's block $1:"
    raw grubenv | tr -d '#' | grep '=' | sed 's/^/    /'
}

[ $# -eq 3 ] || {
    echo "usage: backgnu.sh KERNEL SHA256 INSTALLED" >&2
    exit 2
}
kernel=$1 want=$2 installed=$3
[ "$(id -u)" -eq 0 ] || fail "only root may do this"
[ ${#want} -eq 64 ] || fail "SHA256 is not 64 digits"
[ ${#installed} -ge 12 ] || fail "INSTALLED is shorter than 12 digits"
line=$(cat /proc/cmdline)
case " $line " in
    *" rach2.rootimage="*) fail "this is not the GNU root" ;;
    *" rach2.slot=candidate "*) ;;
    *) fail "this start was not armgnu.sh's: $line" ;;
esac
grep -q ' /data ' /proc/mounts || fail "the data partition is not mounted"
[ -f "$DIR/back.cfg" ] || fail "$DIR/back.cfg is not there"
bootctl check-config "$DIR/back.cfg" || fail "$DIR/back.cfg is refused"
alone

have=$(sha256sum "$kernel" | cut -c 1-64)
[ "$have" = "$want" ] || fail "$kernel is $have"
have=$(slot fallback)
case $have in "$installed"*) ;; *) fail "the fallback slot holds $have" ;; esac
echo "backgnu: the fallback slot holds $have"
block "before"

bootctl config "$DIR/back.cfg"
bootctl generation fallback
bootctl kernel "$kernel"
sync

if [ "$(slot candidate)" != "$want" ] || [ "$(slot fallback)" != "$have" ] ||
    ! raw boot.cfg | head -c "$(wc -c < "$DIR/back.cfg")" | cmp -s - "$DIR/back.cfg"; then
    bootctl cancel
    fail "a slot or the menu does not read back; the start is taken back, and a restart takes the old system"
fi
block "now, before the start"
echo "backgnu: armed: the next start is the new system with $want; any other after it is the old system with $have"
