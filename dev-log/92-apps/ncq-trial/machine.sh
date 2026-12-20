#!/bin/sh
# machine.sh VERB: the parts of task 6703's step that run on the Lenovo's
# installed system, as root over ssh, `sh -s VERB [WORD...]` with this file on
# standard input.
#
#   menu         print the menu slot's text, less the `#` that bootctl pads
#                it with
#   arm [WORD]   add to the menu slot a block that boots the candidate once
#                with this boot's line less `rach2.noncq`, the
#                `rach2.generation=` word, which names a record meant for one
#                boot, and the path GRUB puts first, and with a netconsole
#                word to the computer this ssh comes from and each WORD; then
#                arm one trial of the candidate
#   disarm       take that block out of the menu slot, leaving the rest
#
# The block runs when `next_entry` is `candidate`, before the stub's own test
# of it, and empties it as the stub does, as candidate.sh of 78-20 stages one:
# the boot after the trial, and a power cycle or a panic's reset during it,
# take the saved default, the committed candidate, whose own entry has
# rach2.noncq. The block marks no failed boot (`recordfail`), so a trial that
# fails does not send the machine to the fallback slot. The netconsole word
# is `netconsole=6665@SELF/,6666@PEER/STATION`, SELF and PEER this ssh's two
# ends and STATION PEER's station address in /proc/net/arp; with no such entry
# the line keeps the netconsole word it has. Exit 0 on success, 1 with the
# reason on stderr, 2 for a wrong use.

set -u
b=$(command -v rach2-bootctl || echo bootctl)
BEGIN='# ncq-trial: one boot of the candidate without rach2.noncq'
END='# ncq-trial: end'
CFG=/dev/shm/ncq-trial.cfg

fail()
{
    echo "machine: $*" >&2
    exit 1
}

# menu: print the menu slot's text, read from the boot partition at the
# sectors `bootctl status` gives, less the `#` that pad it.
menu()
{
    st=$($b status) || fail "bootctl status failed"
    runs=$(echo "$st" | awk '$2 == "boot.cfg:" && $3 == "runs:" { for (i = 4; i <= NF; i++) print $i }')
    [ -n "$runs" ] ||
        runs=$(echo "$st" | awk '$2 == "boot.cfg:" && $3 == "first" { sub(",", "", $5); print $5 "+" $6 }')
    size=$(echo "$st" | awk '$2 == "boot.cfg:" && $3 == "first" { print $(NF - 1) }')
    [ -n "$runs" ] && [ -n "$size" ] || fail "the disk has no menu slot"
    for r in $runs; do
        dd if=/dev/bootpart bs=512 skip="${r%+*}" count="${r#*+}" 2> /dev/null
    done | head -c "$size" | awk 'BEGIN { RS = "^$" } { sub(/#+$/, ""); printf "%s", $0 }'
}

# write TEXT: stage TEXT, or `#` for none, as the menu slot.
write()
{
    if [ -n "$1" ]; then
        printf '%s\n' "$1" > $CFG
    else
        printf '#' > $CFG
    fi
    { $b check-config $CFG && $b config $CFG; } || fail "the menu slot was not written"
    rm -f $CFG
}

case ${1:-} in
menu)
    menu
    ;;
arm)
    shift
    line=
    # shellcheck disable=SC2013 # the line's words
    for w in $(cat /proc/cmdline); do
        case $w in
            /* | rach2.generation=* | rach2.noncq) ;;
            *) line="$line $w" ;;
        esac
    done
    case " $line " in
        *" rach2.slot=candidate "*" rach2.rootimage="* | *" rach2.rootimage="*" rach2.slot=candidate "*) ;;
        *) fail "this boot is not the candidate's on a root image: $line" ;;
    esac
    words="$*"
    # shellcheck disable=SC2086 # the connection's four fields
    set -- ${SSH_CONNECTION:-}
    peer=${1:-} self=${3:-} station=
    [ -z "$peer" ] ||
        station=$(awk -v ip="$peer" '$1 == ip && $4 != "00:00:00:00:00:00" { print $4; exit }' /proc/net/arp)
    net=
    [ -z "$station" ] || net=netconsole=6665@$self/,6666@$peer/$station
    # shellcheck disable=SC2086 # the words are words of a boot line
    for w in $net $words; do
        case " $line " in
            *" $w "*) ;;
            *) line="$line $w" ;;
        esac
    done
    line=${line# }
    [ ${#line} -le 1022 ] || fail "the line is ${#line} bytes, past the kernel's 1022"
    old=$(menu) || exit 1
    case $old in
        *multiboot* | *"$BEGIN"*) fail "the menu slot already boots something: $old" ;;
    esac
    # GRUB expands next_entry and grub_platform when it reads the block.
    # shellcheck disable=SC2016
    block=$(printf '%s\n' "$BEGIN" 'if [ "${next_entry}" = "candidate" ]; then' \
        '    set next_entry=' '    save_env next_entry' \
        '    search --no-floppy --fs-uuid --set=root 1ACE-F00D' \
        "    multiboot2 /boot/kernel $line" \
        '    if [ "$grub_platform" = pc ]; then set gfxpayload=auto; fi' \
        '    boot' 'fi' "$END")
    write "${old:+$old
}$block"
    $b trial candidate || fail "the trial was not armed"
    echo "machine: the trial's line: $line"
    $b status | grep -e saved_entry -e next_entry -e recordfail -e 'root image'
    ;;
disarm)
    old=$(menu) || exit 1
    rest=$(printf '%s\n' "$old" | awk -v b="$BEGIN" -v e="$END" '$0 == b { skip = 1 } !skip { print } $0 == e { skip = 0 }')
    [ "$rest" != "$old" ] || echo "machine: the menu slot has no block of the trial"
    write "$rest"
    $b status | grep -e saved_entry -e next_entry -e recordfail -e 'root image'
    ;;
*)
    echo "usage: machine.sh menu | arm [WORD...] | disarm" >&2
    exit 2
    ;;
esac
