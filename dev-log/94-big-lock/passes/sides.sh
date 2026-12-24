#!/bin/sh
#
# sides.sh: boot passes.c on each kernel at once and print what it says.
#
# Usage: sides.sh OUT "WORD..." KERNEL...
#
# Each WORD goes on the kernel's line, as "ps.cases=lpo ps.seconds=4"
# (passes.c). KERNEL is a file of ours or a directory that holds a NixOS
# kernel's bzImage, for which MODULES names its modules' package. OUT, a
# directory, gets for the Nth kernel the text N.out, what run.sh says in N.run
# and the answers alone in N.answers, so that `diff` shows
# where two kernels differ. ARCH, QUIET, LIMIT and TREE are run.sh's
# (../../92-apps/unlink-cost).
set -eu
out=${1:?usage: sides.sh OUT WORDS KERNEL...} words=$2
shift 2
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$out"
export PROGRAM=../../94-big-lock/passes/passes
n=0
for kernel; do
    n=$((n + 1))
    kind=rach2
    [ ! -d "$kernel" ] || kind=linux
    # shellcheck disable=SC2086
    sh "$here/../../92-apps/unlink-cost/run.sh" $kind "$kernel" "$out/$n.out" $words > "$out/$n.run" 2>&1 &
done
wait
n=0 failed=0
for kernel; do
    n=$((n + 1))
    echo "== $n: $kernel: $(tail -n 1 "$out/$n.run")"
    tr -d '\r' < "$out/$n.out" > "$out/$n.text"
    grep -a '^A ' "$out/$n.text" > "$out/$n.answers" || :
    grep -a '^[B-Z] \|^passes: ' "$out/$n.text" || :
    grep -aq '^passes: .*: done, 0 faults' "$out/$n.text" || failed=1
    rm -f "$out/$n.text"
done
exit $failed
