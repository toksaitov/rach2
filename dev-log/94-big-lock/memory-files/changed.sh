#!/bin/sh
# changed.sh TREE TAG CHANGE: the x86-64 kernel of TREE with CHANGE, count.py or
# why.py, as the component rach2-TAG, into $W/k/TAG64 and its symbols into
# $W/k/TAG64.debug. TREE must be clean, staged edits too, and is put back.
W=${W:-/tmp/memory-files}
cd "$1" || exit 1
mkdir -p "$W/k"
[ -z "$(git status --short -uno)" ] || { echo "changed: $1 has edits"; exit 1; }
trap 'git checkout -q -- rach2' EXIT
python3 -I "$3" . || exit 1
make -j12 ARCH=x86_64 COMPONENT="rach2-$2" rach2 > "$W/k/$2.64.log" 2>&1 || { echo "changed: no build"; exit 1; }
cp "build/x86_64/rach2-$2/kernel" "$W/k/${2}64"
cp "build/x86_64/rach2-$2/kernel.debug" "$W/k/${2}64.debug"
