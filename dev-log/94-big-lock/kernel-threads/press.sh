#!/bin/sh
# press.sh KERNEL NAME: a desktop-check guest of 2 GB under KERNEL with its swap
# on an IDE disk, in which three programs fill memory past what it has and read it back
# for 20 s while a fourth writes files: kswapd, the swap's writer and the
# flusher at work together. Prints the pages each moved, the holds of the big
# lock by each and what the lock checker said; into $W/i/NAME.
W=${W:-/tmp/kernel-threads}
T=${TREE:?}
d=$W/i/$2
mkdir -p "$d"
export RACH2_DESKTOP="$d/desk" RACH2_DESKTOP_DISK="${DISK:-$T/build/nix/desktop-check.disk}"
export RACH2_DESKTOP_KERNEL="$1" RACH2_DESKTOP_MEMORY="${MEMORY:-2G}"
truncate -s 2G "$d/swap.img"
# An ordinary kernel writes no raw disk, so the area is made here.
PATH=$PATH:/sbin:/usr/sbin mkswap "$d/swap.img" > /dev/null || exit 1
export RACH2_DESKTOP_DEVICES="-drive file=$d/swap.img,format=raw,if=none,id=sw -device ide-hd,bus=ide.0,drive=sw"
r() { sh "$T/tests/system/installed-desktop/run.sh" "$@"; }
trap 'r stop > /dev/null 2>&1; [ -s "$d/desk/pid" ] && kill "$(cat "$d/desk/pid")" 2> /dev/null; rm -f "$d/desk/disk.qcow2" "$d/swap.img"' EXIT
trap 'exit 1' INT TERM HUP
r start || exit 1
r ssh "mount -t debugfs none /sys/kernel/debug 2> /dev/null
D=; for b in /sys/block/*; do [ \"\$(cat \$b/size)\" = 4194304 ] && D=/dev/\${b##*/}; done
echo swap: \$D; swapon \$D; cat /proc/swaps; free -m
echo 0 > /sys/kernel/debug/bkl/calls
grep '^pswp\|^pgsteal_kswapd\|^pageoutrun\|^oom_kill' /proc/vmstat > /tmp/v0
cat > /tmp/fill.awk <<'E'
BEGIN { srand(S); n = 0; t = systime() + 20
  while (systime() < t) { if (n < N) { a[n] = sprintf(\"%1000d\", n); n++ } else { i = int(rand() * n); if (a[i] + 0 != i) { print \"WRONG\", i; exit 1 } a[i] = sprintf(\"%1000d\", i) } }
  print \"filled\", n }
E
for s in 1 2 3; do awk -v S=\$s -v N=700000 -f /tmp/fill.awk & done
i=0; while [ \$i -lt 15 ]; do dd if=/dev/zero of=/f\$((i % 3)) bs=1M count=60 2> /dev/null; sync /f\$((i % 3)); i=\$((i + 1)); done
wait
cat /tmp/v0; echo; grep '^pswp\|^pgsteal_kswapd\|^pageoutrun\|^oom_kill' /proc/vmstat
grep 'kswapd\|swapwrite\|writeback' /sys/kernel/debug/bkl/calls
swapoff \$D && echo swapoff: done; rm -f /f0 /f1 /f2
dmesg | grep -i 'lockdep\|inversion\|panic\|oom: \|swap: \| ata: ' | head -20" < /dev/null | tr -d '\r' > "$d/all"
cat "$d/all"
