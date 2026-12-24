#!/bin/sh
# races.sh TAG KIND [all | BIT...]: devrace.c on TAG's kernels, which build.sh
# makes with devoff.py as its change: for each BIT a guest with that protection
# left out and the family of calls it guards, five at a time, and a line of what
# went wrong. ON=1 leaves nothing out and holds the same windows open. `end` ends
# the machine while the firmware's method runs: `held 1` says that a stopped
# processor had the interpreter, and `off 1` that the guest powered off.
# W, TREE, SRC and LIMIT are guest.sh's. IASL names ACPICA's compiler.
S=$(cd "$(dirname "$0")" && pwd)
W=${W:-/tmp/small-devices}; export W PROGS="$W/p"
tag=$1 kind=$2; shift 2
[ $# -gt 0 ] || set -- all
mkdir -p "$PROGS" "$W/r"
cp "$S/../last-places/crew.h" "$PROGS/"
for t in battery firmware; do
    [ -s "$W/$t.aml" ] && continue
    cp "$S/$t.asl" "$W/$t-$$.asl" && "${IASL:-iasl}" "$W/$t-$$.asl" > /dev/null 2>&1 &&
        mv "$W/$t-$$.aml" "$W/$t.aml" || exit 1
    rm -f "$W/$t-$$.asl"
done

# leave BIT FAMILY ROUNDS CARD TABLE: one guest
leave() {
    c=devrace-$1-$2-$kind o=$W/r/devrace-$1-$2-$kind-$tag-$kind
    cp "$S/devrace.c" "$PROGS/$c.c"
    DEVICES="-device VGA -audiodev none,id=a $4 -acpitable file=$W/$5.aml" QUIET=1 CPUS=4 LIMIT=${LIMIT:-60} \
        WORDS="rounds=$3 off=$1 only=$2 rach2.wsim=1 rach2.framefail" \
        sh "$S/../last-reads/guest.sh" "$c" "$tag" "$kind" > "$o.out" 2>&1
    tr -d '\r' < "$o.log" > "$o.t"
    if [ "$2" = end ]; then
        echo "off=$1 $kind end: held $(sed -n 's/.*stopped processor: //p' "$o.t"), off $(grep -c 'powering off' "$o.t")"
    else
        echo "off=$1 $kind $2: $(grep -m2 'wrong: ' "$o.t" | sed 's/.*wrong: //' | tr '\n' ';')" \
            "$(grep -oE 'panic: .*|devrace: [0-9]+ wrong in all|lockup.*|lockdep: .*' "$o.t" | head -3 | tr '\n' ';')" \
            "$(grep -o 'qemu ended.*' "$o.out")"
    fi
    rm -f "$PROGS/$c.c" "$W/r/$c-64" "$W/r/$c-32" "$W/r/$c"-*.root
}

hda="-device intel-hda -device hda-duplex,audiodev=a"
i=0
while read -r bit family rounds card table; do
    case " $* " in *" all "* | *" $bit "*) ;; *) continue ;; esac
    [ "$card" = sb16 ] && card="-device sb16,audiodev=a" || card=$hda
    [ -z "$ON" ] || bit=1024
    leave "$bit" "$family" "$rounds" "$card" "$table" &
    i=$((i + 1))
    [ $((i % 5)) != 0 ] || wait
done << L
1 radio 400 hda battery
2 medium 200 hda battery
4 alarm 200 hda battery
8 frames 200 hda battery
16 keys 4 hda battery
32 picture 100 hda battery
64 layout 600 hda battery
128 opens 200 hda battery
256 drain 200 hda battery
512 mixer 200 hda battery
2048 play 200 sb16 battery
4096 stop 10 hda battery
8192 battery 400 hda battery
16384 end 1 hda firmware
L
wait
