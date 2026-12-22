#!/bin/sh
# Check the fixed menu and the trial's line as text, without a boot partition.
# Usage: sh tools/flow/test_bootwords.sh [BOOTWORDS.SH]
# shellcheck disable=SC2015 # an error in any assertion fails the case

script=${1:-$(dirname "$0")/bootwords.sh}
set -u
mkdir -p build/tmp || exit 1
w=$(mktemp -d build/tmp/bootwords.XXXXXX) || exit 1
trap 'rm -rf "$w"' EXIT
trap 'exit 1' HUP INT TERM

# The root lines of the 23 December menu, with synthetic identities and
# addresses. Include a legacy console entry and the image selection.
cat > "$w/menu" <<'MENU' || exit 1
menuentry "Xfce" --id candidate {
    multiboot2 /boot/kernel ${rach2_image} rach2.root=PARTUUID=1234,3 rach2.rootfstype=ext2 rach2.boot=PARTUUID=1234,1 rach2.slot=candidate rach2.desktop=xfce rach2.disk=ahci rach2.netconsole rach2.ip=none rach2.console=term rach2.i915 rach2.noncq rach2.noncq ramoops.ecc=1
    boot
}
menuentry "Sway" --id sway {
    multiboot2 /boot/kernel ${rach2_image} rach2.root=PARTUUID=1234,3 rach2.rootfstype=ext2 rach2.boot=PARTUUID=1234,1 rach2.slot=candidate rach2.desktop=sway rach2.unknown
    boot
}
menuentry "No desktop" --id console {
    multiboot2 /boot/kernel ${rach2_image} rach2.root=PARTUUID=1234,3 rach2.boot=PARTUUID=1234,1 rach2.slot=candidate rach2.i915 rach2.desktop=console
    boot
}
submenu "Advanced" --id advanced {
    menuentry "Previous kernel" --id fallback {
        multiboot2 /boot/fallback rach2.root=PARTUUID=1234,3 rach2.boot=PARTUUID=1234,1 rach2.slot=fallback rach2.rootimage=PARTUUID=1234,4:/root.ext2 rach2.generation=previous
        boot
    }
    menuentry "Recovery" --id recovery {
        multiboot2 /boot/recovery rach2.root=ram rach2.boot=PARTUUID=1234,1 rach2.slot=recovery rach2.noncq
        boot
    }
}
set timeout=3
MENU
words='rach2.disk=ahci rach2.netconsole rach2.ip=none ramoops.ecc=1 rach2.console=term rach2.i915 netconsole=6665@192.0.2.1/,6666@192.0.2.2/02:00:00:00:00:01'
trial="$words rach2.desktop=console"

# failed CASE: end the test with a reason.
failed()
{
    echo "test_bootwords: $1: failed" >&2
    cat "$w/log" >&2
    exit 1
}

# pass CASE: print the result of a case.
pass()
{
    echo "test_bootwords: $1: pass"
}

sh "$script" --render "$w/menu" "$trial" > "$w/rendered" 2> "$w/log" || failed render
[ "$(grep -c 'candidate: dropped rach2.noncq$' "$w/log")" -eq 2 ] &&
    grep -q 'sway: dropped rach2.unknown$' "$w/log" || failed obsolete
sh "$script" --check "$w/rendered" "$trial" || failed check
[ "$(grep -c 'rach2.noncq' "$w/rendered")" -eq 1 ] &&
    grep -q 'rach2.slot=candidate rach2.desktop=xfce' "$w/rendered" &&
    grep -q 'rach2.slot=candidate rach2.desktop=sway' "$w/rendered" &&
    grep -q 'rach2.rootimage=PARTUUID=1234,4:/root.ext2 rach2.generation=previous' "$w/rendered" &&
    [ "$(grep -F -c "rach2.slot=candidate rach2.desktop=console $words" "$w/rendered")" -eq 1 ] ||
    failed identities
pass obsolete

sh "$script" --render "$w/rendered" "$trial rach2.i915" > "$w/again" 2> "$w/log" &&
    cmp -s "$w/rendered" "$w/again" && [ ! -s "$w/log" ] || failed repeat
pass repeat

sh "$script" --render "$w/rendered" "$words" > "$w/desktop" 2> "$w/log" &&
    sh "$script" --check "$w/desktop" "$words" &&
    [ "$(grep -c 'rach2.desktop=console' "$w/desktop")" -eq 1 ] || failed desktops
pass desktops

# Compare the actual trial, where GRUB expanded the root image to nothing.
# shellcheck disable=SC2016 # the menu contains the literal GRUB variable
line=$(sed -n 's|^    multiboot2 /boot/kernel ${rach2_image} \(.*rach2.desktop=xfce.*\)$|\1|p' "$w/rendered") || failed trial
sh "$script" --trial "$w/rendered" "$line" || failed trial
bad=$(printf '%s\n' "$line" | sed 's/ rach2.i915 / /') || failed trial
if sh "$script" --trial "$w/rendered" "$bad rach2.noncq rach2.console=term" 2> "$w/log"; then
    failed trial
fi
grep -q 'missing rach2.i915$' "$w/log" &&
    grep -q 'extra rach2.noncq$' "$w/log" &&
    grep -q 'doubled rach2.console=term$' "$w/log" || failed trial
pass trial

sed 's/rach2.i915 netconsole=/rach2.console=term rach2.unknown netconsole=/' "$w/rendered" > "$w/bad" || failed menu
if sh "$script" --check "$w/bad" "$trial" 2> "$w/log"; then
    failed menu
fi
grep -q 'missing rach2.i915$' "$w/log" &&
    grep -q 'extra rach2.unknown$' "$w/log" &&
    grep -q 'doubled rach2.console=term$' "$w/log" || failed menu
sh "$script" --compare "$w/rendered" "$w/again" || failed menu
if sh "$script" --compare "$w/rendered" "$w/bad" 2> "$w/log"; then
    failed menu
fi
grep -q 'missing rach2.i915$' "$w/log" &&
    grep -q 'extra rach2.unknown$' "$w/log" &&
    grep -q 'doubled rach2.console=term$' "$w/log" || failed menu
pass menu

sed '/--id fallback/,$d' "$w/menu" > "$w/cut" || failed truncated
if sh "$script" --render "$w/cut" "$words" > "$w/again" 2> "$w/log"; then
    failed truncated
fi
grep -q 'incomplete fixed menu$' "$w/log" || failed truncated
pass truncated
