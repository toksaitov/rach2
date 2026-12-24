#!/bin/sh
# endkinds.sh TAG [ROUNDS]: endkinds.py on TAG's three kernels of build.sh, and on
# the x86-64 one with an i386 program and with one processor, all at once. WORDS
# goes to the kernel's line, as off=1 of endoff.py; ONLY names some of 64 32 dep
# mix one. BUILT=1 takes the program and its roots from an earlier run.
S=$(cd "$(dirname "$0")" && pwd)
W=${W:-/tmp/last-reads}; export W
[ -n "$BUILT" ] || PROGS="$S" QUIET=1 LIMIT=10 WORDS="panic=-1" sh "$S/../last-reads/guest.sh" endkinds "$1" 64 32 > /dev/null || exit 1
for k in ${ONLY:-64 32 dep mix one}; do
    b=64 q=qemu-system-x86_64 n=$k c=4
    case $k in
    32) b=32 q=qemu-system-i386 ;;
    mix) b=32 n=64 ;;
    one) n=64 c=1 ;;
    esac
    echo "$k $WORDS: $(CPUS=$c QEMU=$q python3 -I "$S/endkinds.py" "$W/k/$1$n" "$W/r/endkinds-$b.root" "$W/r/endkinds-$1-$k-$(echo "$WORDS" | tr -c 'a-z0-9\n' _).log" "${2:-3}")" &
done
wait
