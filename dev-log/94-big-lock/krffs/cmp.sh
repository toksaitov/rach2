#!/bin/sh
# cmp.sh OLD NEW: the lines of answers.c on two kernels' guests beside each other
W=${W:-/tmp/krffs}
for k in "$1" "$2"; do grep -a '^answers' "$W/r/answers$ROOT-$k/text" > "$W/r/$k.txt"; done
diff "$W/r/$1.txt" "$W/r/$2.txt"
