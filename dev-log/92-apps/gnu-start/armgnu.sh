#!/bin/sh
#
# armgnu.sh: arm one start of the GNU root, partition 3, with a trial kernel,
# and have any restart after it start the installed kernel with the old system.
# Run as root on the new system, or on the old one after such a restart, as
# `sh -s ARGS` with the script on stdin.
#
# Usage: armgnu.sh KERNEL SHA256 INSTALLED NEW OLD
#
# KERNEL is the trial kernel's file on the machine, SHA256 its digest, and
# INSTALLED the digest of the kernel that the fallback slot must hold already,
# or its first 12 digits or more. NEW and OLD are the store paths of the
# running and the fallback record of rach2-generation.
#
# The menu slot gets two blocks, which GRUB runs before its own menu:
#
#   next_entry=candidate                   partition 3 with /boot/kernel, once
#   no next_entry, rach2_generation=fallback
#                                          the root image's fallback record, OLD,
#                                          with /boot/fallback, once
#
# After both, the menu's default is saved_entry=fallback, which `bootctl kernel`
# sets: partition 3 with /boot/fallback. The writes go in the order that leaves
# a machine cut off between two of them a system to start: the menu, the
# fallback's record, then the kernel, whose last write arms the start. The lines
# are this boot's own words. DIR/back.cfg is the menu that backgnu.sh stages.
#
# It restarts nothing. Exit 0 when all reads back as written; otherwise 1, the
# reason on stderr.

set -eu
DIR=/data/trial/6799
SERIAL=1ACE-F00D

fail()
{
    echo "armgnu: $*" >&2
    exit 1
}

# alone: end when somebody is signed in, by the sessions of accounts from 1000
# on, which root's and the login window's are not.
alone()
{
    who=$(loginctl list-sessions --no-legend --no-pager) || fail "logind does not tell who is signed in"
    [ "$(printf '%s\n' "$who" | awk '$2 >= 1000 && $2 < 60000' | wc -l)" -eq 0 ] || fail "somebody is signed in"
}

# extent NAME: the sector runs, FIRST+COUNT each, of a file of the boot
# partition that `bootctl status` lists.
extent()
{
    rach2-bootctl status | awk -v n="$1:" '
        $2 == n && $3 == "first" { sub(",", "", $5); r = $5 "+" $6 }
        $2 == n && $3 == "runs:" { r = ""; for (i = 4; i <= NF; i++) r = r " " $i }
        END { print r }'
}

# raw NAME: the bytes of that file.
raw()
{
    runs=$(extent "$1")
    [ -n "$runs" ] || fail "bootctl status does not say where $1 is"
    for r in $runs; do
        dd if=/dev/bootpart bs=512 skip="${r%+*}" count="${r#*+}" 2> /dev/null
    done
}

# slot NAME: the digest of the kernel in a slot, whose end its ELF64 header
# gives.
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

# block TEXT: print the variables of GRUB's block after TEXT.
block()
{
    echo "armgnu: GRUB's block $1:"
    raw grubenv | tr -d '#' | grep '=' | sed 's/^/    /'
}

# entry KERNEL WORD...: the lines that load a kernel of the boot partition with
# a boot line and start it.
entry()
{
    k=$1
    shift
    echo "        search --no-floppy --fs-uuid --set=root $SERIAL"
    echo "        multiboot2 $k $*"
    # shellcheck disable=SC2016 # GRUB expands the variable
    echo '        if [ "$grub_platform" = pc ]; then set gfxpayload=auto; fi'
    echo '        boot'
}

# menu FILE WORD...: write the menu whose first block starts /boot/kernel with
# WORDs, and the second the fallback record. A kernel of the first that does
# not load leaves next_entry empty, and the second runs at once.
menu()
{
    f=$1
    shift
    # shellcheck disable=SC2016 # GRUB expands the variables
    {
        echo '# 6799: one start with next_entry=candidate, then one of the fallback record'
        echo 'if [ "${next_entry}" = "candidate" ]; then'
        echo '    set next_entry='
        echo '    save_env next_entry'
        entry /boot/kernel "$@"
        echo 'fi'
        echo 'if [ -z "${next_entry}" ]; then'
        echo '    if [ "${rach2_generation}" = "fallback" ]; then'
        echo '        rach2_candidate'
        entry /boot/fallback '${rach2_image}' "$words" rach2.slot=fallback
        echo '    fi'
        echo 'fi'
    } > "$f"
    rach2-bootctl check-config "$f" || fail "$f is refused"
}

[ $# -eq 5 ] || {
    echo "usage: armgnu.sh KERNEL SHA256 INSTALLED NEW OLD" >&2
    exit 2
}
kernel=$1 want=$2 installed=$3 new=$4 old=$5
[ "$(id -u)" -eq 0 ] || fail "only root may do this"
[ ${#want} -eq 64 ] || fail "SHA256 is not 64 digits"
[ ${#installed} -ge 12 ] || fail "INSTALLED is shorter than 12 digits"
alone

status=$(rach2-generation status) || fail "this is no system on the root image"
echo "$status"
echo "$status" | grep -qx "running: $new" || fail "the running record is not $new"
echo "$status" | grep -qx "fallback: $old" || fail "the fallback record is not $old"
echo "$status" | grep -qx "candidate: none" || fail "a candidate is published; run rach2-generation cancel"
[ -x "$old/init" ] || fail "$old has no init"

have=$(sha256sum "$kernel" | cut -c 1-64)
[ "$have" = "$want" ] || fail "$kernel is $have"
have=$(slot fallback)
case $have in "$installed"*) ;; *) fail "the fallback slot holds $have" ;; esac
echo "armgnu: the fallback slot holds $have"

# This boot's words, less the path, the slot and what chooses the root's record.
image='' root='' words='' gnu=''
# shellcheck disable=SC2013 # words, not lines
for w in $(cat /proc/cmdline); do
    case $w in
        /* | rach2.generation=* | rach2.slot=*) continue ;;
        rach2.rootimage=*) image=$w; continue ;;
    esac
    words="$words $w"
    case $w in rach2.root=*) root=$w ;; esac
    case $w in rach2.desktop=* | rach2.console=*) ;; *) gnu="$gnu $w" ;; esac
done
words=${words# }
[ -n "$image" ] || fail "this boot's line has no root image"
case $root in *,3) ;; *) fail "this boot's line does not name partition 3: ${root:-no rach2.root}" ;; esac
gnu="${gnu# } rach2.slot=candidate rach2.desktop=console rach2.console=term"
for w in rach2.i915 'ramoops.*' 'netconsole=*'; do
    # shellcheck disable=SC2027,SC2254 # $w is a pattern
    case " $gnu " in *" "$w" "*) ;; *) fail "this boot's line has no $w" ;; esac
done

case $words in
    *[\;\|\&\<\>\$\"\'\\{}]*) fail "this boot's line has a character that GRUB's script would take: $words" ;;
esac

mkdir -p "$DIR"
menu "$DIR/gnu.cfg" "$gnu"
menu "$DIR/back.cfg" "$image $words rach2.slot=candidate"
sync
echo "armgnu: the GNU root's line: $gnu"
block "before"

alone
rach2-bootctl config "$DIR/gnu.cfg"
rach2-generation rollback
rach2-bootctl kernel "$kernel"
sync

if [ "$(slot candidate)" != "$want" ] || [ "$(slot fallback)" != "$have" ] ||
    ! raw boot.cfg | head -c "$(wc -c < "$DIR/gnu.cfg")" | cmp -s - "$DIR/gnu.cfg"; then
    rach2-bootctl cancel
    fail "a slot or the menu does not read back; the start is taken back, and a restart takes the old system"
fi
block "now, before the start"
echo "armgnu: armed: the next start is partition 3 with $want; any other after it is $old with $have"
