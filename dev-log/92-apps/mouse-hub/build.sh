#!/bin/sh
# build.sh: build, from the repository's root, what the mouse-hub step runs
# on the Lenovo: in build/tmp/6638 the stall load with its camera reader held
# at 30 frames a second (../xhci-thread/camera.pl, rate.pl) and its names
# under /data/trial/6638, and camload; and the two trial kernels, the xHCI
# thread's at origin/task/6638-kusbd and the comparison without it at
# origin/task/6621-ab, each in a worktree of build/worktrees. Prints the
# SHA-256 of each.

set -eu
N=6638
T=build/tmp/$N
H=dev-log/92-apps/mouse-hub
mkdir -p "$T"
sed -e "s|/data/load|/data/trial/$N/load|g" -e "s|/stall-low|/$N-low|g" -e "s|/stall-high|/$N-high|g" \
    -e "s|/stall-load|/$N-load|g" -e 's|^#define LOAD_UID 1000$|#define LOAD_UID 65534|' \
    -e 's|^static unsigned usb_period;|static unsigned usb_period = 100;|' tests/kvm/stall-load.c |
    perl dev-log/92-apps/xhci-thread/camera.pl | perl "$H/rate.pl" > "$T/stall-load.c"
RACH2_ARCH=x86_64 vendor/musl/muslgcc -std=c99 -Os -static -I"$H" "$T/stall-load.c" -o "$T/stall-load"
RACH2_ARCH=x86_64 vendor/musl/muslgcc -std=c99 -Os -static -I"$H" "$H/camload.c" -o "$T/camload"
git fetch -q origin task/6638-kusbd task/6621-ab
for k in kusbd:task/6638-kusbd ab:task/6621-ab; do
    w=build/worktrees/$N-${k%%:*}
    [ -d "$w" ] || git worktree add -q --detach "$w" "origin/${k#*:}"
    git -C "$w" checkout -q --detach "origin/${k#*:}"
    make -s -C "$w" ARCH=x86_64 rach2
    cp "$w/build/x86_64/rach2/kernel" "$T/${k%%:*}.kernel"
done
sha256sum "$T/stall-load" "$T/camload" "$T/kusbd.kernel" "$T/ab.kernel"
