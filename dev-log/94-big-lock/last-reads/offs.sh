#!/bin/sh
# offs.sh PROG TAG KIND...: PROG, where guest.sh finds it, on TAG's kernels with
# each protection of BITS left out, seven guests at a time for one KIND after
# another; a line for each.
# A BIT may name one family, as 4:close; MORE is added to the kernel's line, such
# as panic=-1, with which a guest ends at its panic.
W=${W:-/tmp/last-reads}; export W
S=$(cd "$(dirname "$0")" && pwd); cd "${PROGS:-$S}" || exit 1
prog=$1 tag=$2; shift 2

# leave BIT KIND: one guest, from a copy of the program under a name of its own
leave() {
    b=${1%%:*} k=$2 c=$prog-${1%%:*}-$2 only=
    [ "$b" = "$1" ] || only=only=${1#*:}
    cp "$prog.c" "$c.c"
    QUIET=1 CPUS=4 LIMIT=${LIMIT:-15} WORDS="rounds=${ROUNDS:-400} off=$b $only $MORE" sh "$S/guest.sh" "$c" "$tag" "$k" > "$W/r/offs-$b-$k" 2>&1
    o=$W/r/$c-$tag-$k
    tr -d '\r' < "$o.log" > "$o.t"
    echo "off=$b on $k: $(grep -c "^$prog: wrong:" "$o.t") wrong lines, the first: $(grep -m1 "^$prog: wrong:" "$o.t" | sed 's/.*wrong: //'); the last begun: $(grep '^begun' "$o.t" | tail -1); $(grep -oE "panic: stopped.*|$prog: [0-9]+ wrong in all|lockup.*|lockdep: .*" "$o.t" | head -2 | tr '\n' ';') $(grep -o 'qemu ended.*' "$W/r/offs-$b-$k")"
    rm -f "$c.c" "$W/r/$c-64" "$W/r/$c-32" "$W/r/$c"-*.root
}

for k in "$@"; do
    n=0
    for b in $BITS; do
        leave "$b" "$k" &
        n=$((n + 1))
        [ $((n % 7)) != 0 ] || wait
    done
    wait
done
