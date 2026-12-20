#!/bin/sh
# build.sh: build, from the repository's root, what the mouse-hub step runs
# on the Lenovo: in build/tmp/6638 the stall load with its camera reader held
# at 30 frames a second (../xhci-thread/camera.pl, rate.pl) and its names
# under /data/trial/6638, and camload; and the trial kernels that KERNELS
# names, all three when it is unset, none when it is empty, each in a
# worktree of build/worktrees: kusbd, the xHCI thread's at
# origin/task/6638-kusbd; ab, the comparison without it at origin/task/6621-ab;
# and head, the milestone branch's head as fetched, or the commit HEAD_REV
# names, with the thread and #6626's writeback fixes. Prints the commit head
# was built at and the SHA-256 of each.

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
git fetch -q origin task/6638-kusbd task/6621-ab milestone/92-apps-rdpfix
head=$(git rev-parse "${HEAD_REV-origin/milestone/92-apps-rdpfix}^{commit}")
built=
for k in kusbd:origin/task/6638-kusbd ab:origin/task/6621-ab head:$head; do
    case " ${KERNELS-kusbd ab head} " in *" ${k%%:*} "*) ;; *) continue ;; esac
    w=build/worktrees/$N-${k%%:*}
    [ -d "$w" ] || git worktree add -q --detach "$w" "${k#*:}"
    git -C "$w" checkout -q --detach "${k#*:}"
    make -s -C "$w" ARCH=x86_64 rach2
    cp "$w/build/x86_64/rach2/kernel" "$T/${k%%:*}.kernel"
    built="$built $T/${k%%:*}.kernel"
    if [ "${k%%:*}" = head ]; then echo "build: head at $head"; fi
done
sha256sum "$T/stall-load" "$T/camload" $built
