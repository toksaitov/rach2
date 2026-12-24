#!/bin/sh
# build.sh TREE TAG [CHANGE]: the x86-64, the i686 and the lock checker's kernel
# of TREE, as components of their own in its build, into $W/k/TAG64, TAG32 and
# TAGdep, with the symbols of the first in TAG64.debug. CHANGE, programs of
# this directory such as sites.py, are run in TREE first; TREE must then be clean
# and is put back at the end. ONLY=64 builds the first alone.
W=${W:-/tmp/last-reads}
cd "$1" || exit 1
mkdir -p "$W/k"
if [ -n "$3" ]; then
    [ -z "$(git status --short -uno)" ] || { echo "build: $1 has edits"; exit 1; }
    trap 'git checkout -q -- rach2' EXIT
    for change in $3; do python3 -I "$change" . || exit 1; done
fi
make -j12 ARCH=x86_64 COMPONENT="rach2-$2" rach2 > "$W/k/$2.64.log" 2>&1 & a=$!
if [ "$ONLY" != 64 ]; then
    make -j8 ARCH=i686 COMPONENT="rach2-$2" rach2 > "$W/k/$2.32.log" 2>&1 & b=$!
    make -j8 ARCH=x86_64 COMPONENT="rach2-$2-dep" KEXTRA=-DRACH2_LOCKDEP rach2 \
        > "$W/k/$2.dep.log" 2>&1 & c=$!
    wait $b; b=$?; wait $c; c=$?
    cp "build/rach2-$2/kernel" "$W/k/${2}32"
    cp "build/x86_64/rach2-$2-dep/kernel" "$W/k/${2}dep"
fi
wait $a; a=$?
echo "build: $2: x86_64 $a i686 ${b:--} checker ${c:--}"
cp "build/x86_64/rach2-$2/kernel" "$W/k/${2}64"
cp "build/x86_64/rach2-$2/kernel.debug" "$W/k/${2}64.debug"
[ "$a${b:-0}${c:-0}" = 000 ]
