#!/bin/sh
# build.sh TREE TAG [HOLDS]: the x86-64, the i686 and the lock checker's kernel
# of the commit TREE is at, as components of their own in its build, into
# $W/k/TAG64, TAG32 and TAGdep. HOLDS, hold.py, is applied first; TREE must be
# clean and is put back at the end.
W=${W:-/tmp/attributes}
cd "$1" || exit 1
[ -z "$(git status --short -uno)" ] || { echo "build: $1 has edits"; exit 1; }
mkdir -p "$W/k"
if [ -n "$3" ]; then
    trap 'git checkout -q -- rach2' EXIT
    python3 -I "$3" . || exit 1
fi
make -j6 ARCH=x86_64 COMPONENT="rach2-$2" rach2 > "$W/k/$2.64.log" 2>&1 & a=$!
make -j6 ARCH=i686 COMPONENT="rach2-$2" rach2 > "$W/k/$2.32.log" 2>&1 & b=$!
make -j6 ARCH=x86_64 COMPONENT="rach2-$2-dep" KEXTRA=-DRACH2_LOCKDEP rach2 \
    > "$W/k/$2.dep.log" 2>&1 & c=$!
wait $a; a=$?; wait $b; b=$?; wait $c; c=$?
echo "build: $2: x86_64 $a i686 $b checker $c"
cp "build/x86_64/rach2-$2/kernel" "$W/k/${2}64"
cp "build/rach2-$2/kernel" "$W/k/${2}32"
cp "build/x86_64/rach2-$2-dep/kernel" "$W/k/${2}dep"
[ "$a$b$c" = 000 ]
