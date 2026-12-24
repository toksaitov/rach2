#!/bin/sh
# start.sh KERNEL NAME: a start of a large Java program under KERNEL in the
# desktop-check guest: javac over 400 classes, whose threads compile, collect and
# read files at once, while a program closes buffers of the graphics card. Prints
# the holds of the big lock by the tick, by the kernel's threads and by the call
# that closes a buffer, and the rows of bkl/tick that ran under the lock; into
# $W/i/NAME. With a kernel of sites.py, where.py names the places.
W=${W:-/tmp/kernel-threads}
T=${TREE:?}
d=$W/i/$2
mkdir -p "$d"
export RACH2_DESKTOP="$d/desk" RACH2_DESKTOP_DISK="${DISK:-$T/build/nix/desktop-check.disk}"
export RACH2_DESKTOP_KERNEL="$1" RACH2_DESKTOP_MEMORY="${MEMORY:-4G}"
r() { sh "$T/tests/system/installed-desktop/run.sh" "$@"; }
trap 'r stop > /dev/null 2>&1; [ -s "$d/desk/pid" ] && kill "$(cat "$d/desk/pid")" 2> /dev/null; rm -f "$d/desk/disk.qcow2"' EXIT
trap 'exit 1' INT TERM HUP
r start || exit 1
r ssh "mount -t debugfs none /sys/kernel/debug 2> /dev/null
mkdir -p /tmp/j; cd /tmp/j
i=0; while [ \$i -lt 400 ]; do
echo \"class C\$i { long f(long x) { java.util.Map<Long,String> m = new java.util.HashMap<>(); for (long k = 0; k < x; k++) m.put(k, \\\"v\\\" + k); return m.size() + \$i; } }\" > C\$i.java
i=\$((i + 1)); done
cat > Main.java <<'E'
class Main { public static void main(String[] a) throws Exception {
  Thread[] t = new Thread[24];
  for (int i = 0; i < t.length; i++) { final int n = i; t[i] = new Thread(() -> { try {
    for (int k = 0; k < 200; k++) { byte[][] b = new byte[64][]; for (int j = 0; j < 64; j++) b[j] = new byte[65536]; Thread.sleep(0, 500000 + n); }
  } catch (Exception e) { System.out.println(\"WRONG \" + e); } }); t[i].start(); }
  for (Thread x : t) x.join(); System.out.println(\"done\"); } }
E
cd /sys/kernel/debug/bkl; echo 0 > tick; echo 0 > calls; cd /tmp/j
with-java25 javac *.java && with-java25 java -cp . Main
cat /sys/kernel/debug/bkl/tick > /tmp/tick; cat /sys/kernel/debug/bkl/calls > /tmp/calls
cat /tmp/calls; echo ==tick; cat /tmp/tick" < /dev/null 2>&1 | tr -d '\r' > "$d/all"
sed '/^==tick/,$d' "$d/all" > "$d/calls"
sed '1,/^==tick/d' "$d/all" > "$d/tick"
grep '^done\|WRONG\|rror' "$d/calls" | head -3
awk '$1 == "vector" && $5 > 0 || $1 == "kthread" || /0x40086409/' "$d/calls"
echo "== rows of the tick that ran with the lock"; awk '$1 != "site" && $6 > 0' "$d/tick"
