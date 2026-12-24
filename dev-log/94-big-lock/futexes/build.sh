#!/bin/sh
# build.sh TREE TAG [hold.py]: the x86-64, the i686 and the lock checker's kernel
# of TREE into $W/k/TAG64, TAG32 and TAGdep. With hold.py, it is run in TREE
# first, which must be clean and is put back at the end.
W=${W:-/tmp/futexes}
S=$(cd "$(dirname "$0")" && pwd)
cd "$1" || exit 1
t=$2
mkdir -p "$W/k"
if [ -n "$3" ]; then
    [ -z "$(git status --short -uno)" ] || { echo "build: the tree has edits"; exit 1; }
    trap 'git checkout -q -- rach2' EXIT
    python3 -I "$S/$3" || exit 1
fi
make -j6 ARCH=x86_64 COMPONENT="rach2-$t" rach2 > "$W/k/$t.64.log" 2>&1 & a=$!
make -j6 ARCH=i686 COMPONENT="rach2-$t" rach2 > "$W/k/$t.32.log" 2>&1 & b=$!
make -j6 ARCH=x86_64 COMPONENT="rach2-$t-dep" KEXTRA=-DRACH2_LOCKDEP rach2 > "$W/k/$t.dep.log" 2>&1 & c=$!
wait $a; a=$?; wait $b; b=$?; wait $c; c=$?
echo "build: $t: x86_64 $a i686 $b checker $c"
grep -hE '(error|warning): ' "$W/k/$t.64.log" "$W/k/$t.32.log" "$W/k/$t.dep.log" | grep -v jobserver | sort -u | head
cp "build/x86_64/rach2-$t/kernel" "$W/k/${t}64"
cp "build/rach2-$t/kernel" "$W/k/${t}32"
cp "build/x86_64/rach2-$t-dep/kernel" "$W/k/${t}dep"
[ "$a$b$c" = 000 ]
