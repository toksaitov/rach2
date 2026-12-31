#!/bin/sh
# Arm one visit boot from the machine's verified system, a GNU root or NixOS.
# The operator checks the disk and both slot digests and starts netconsole
# before invoking this file.
# Usage: arm.sh ROOT-SPEC NAME KERNEL [NETCONSOLE-WORD]
# NAME is the trial's root digest, or "pressure" for the installed system,
# whose root image, if it has one, stays on the line.
# This command changes the candidate and its own block of the menu slot, then
# returns. The slot's other entries stay, on the Lenovo Debian's.

set -eu
[ "$#" -ge 3 ] && [ "$#" -le 4 ] || {
    echo 'usage: arm.sh ROOT-SPEC NAME KERNEL [NETCONSOLE-WORD]' >&2
    exit 2
}
spec=$1 name=$2 kernel=$3 net=${4:-}
case $spec in ''|*[!A-Za-z0-9.,_=/+-]*) exit 2 ;; esac
case $net in *[!A-Za-z0-9@.,:/=_+-]*) exit 2 ;; esac
case $net in ''|netconsole=*) ;; *) exit 2 ;; esac

root=
case $name in
    pressure)
        slot=candidate
        ;;
    *[!0-9a-f]*|'')
        exit 2
        ;;
    *)
        [ "${#name}" -eq 64 ]
        path=/trial/visit/r/$name
        [ -f "/data$path" ]
        operand=$spec:$path
        [ "${#operand}" -le 95 ]
        root=rach2.rootimage=$operand
        slot=trialroot
        ;;
esac

# The verified release supplies its console, the network and ramoops settings.
# The kernel takes the first root and slot on its line.
words=$(awk -v trial="$slot" '{
    for (i = 1; i <= NF; i++) {
        if ($i ~ /^rach2\.(slot|generation)=/ || $i ~ /^netconsole=/)
            continue
        if (trial == "trialroot" && $i ~ /^rach2\.(root|rootimage|rootfstype|init|desktop)=/)
            continue
        printf " %s", $i
    }
}' /proc/cmdline)
line="rach2.slot=$slot ${root:+$root }${words# }${net:+ $net}"
[ "${#line}" -le 510 ]
# NixOS's bootctl is systemd's, and Rach2's is rach2-bootctl there.
bootctl=bootctl
if command -v rach2-bootctl > /dev/null; then bootctl=rach2-bootctl; fi
begin='# visit: one boot of a trial'
end='# visit: end'
menu='' mnt=''
cleanup()
{
    [ -z "$mnt" ] || { umount "$mnt"; rmdir "$mnt"; } 2> /dev/null
    [ -z "$menu" ] || rm -f "$menu" "$menu.old"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
menu=$(mktemp)
# The menu slot's text, less this block and the padding, `#` to the last byte.
part=$(awk '$2 == "/data" { d = $1 } END { print d }' /proc/mounts)
case $part in /dev/disk[0-9]*p[0-9]*) part=${part%p*}p1 ;; *) exit 1 ;; esac
cmp -s -n 65536 "$part" /dev/bootpart
at=$(awk -v d="$part" '$1 == d { print $2; exit }' /proc/mounts)
if [ -n "$at" ]; then
    cp "$at/boot/boot.cfg" "$menu.old"
else
    mnt=$(mktemp -d)
    mount -t vfat -o ro "$part" "$mnt"
    cp "$mnt/boot/boot.cfg" "$menu.old"
    umount "$mnt"
    rmdir "$mnt"
    mnt=
fi
sed '${/^##*$/d;}' "$menu.old" | awk -v b="$begin" -v e="$end" '
    $0 == b { skip = 1 }
    !skip { print }
    $0 == e { skip = 0 }
    END { exit skip }' > "$menu"
{
    printf '%s\n' "$begin"
    # GRUB expands next_entry when it reads the menu.
    # shellcheck disable=SC2016
    printf '%s\n' 'if [ "$next_entry" = candidate ]; then' \
        '  set next_entry=' '  save_env next_entry' \
        '  search --no-floppy --fs-uuid --set=root 1ACE-F00D'
    printf '  multiboot2 /boot/kernel %s\n' "$line"
    printf '%s\n' '  boot' 'fi' "$end"
} >> "$menu"
$bootctl kernel "$kernel"
$bootctl config "$menu"
