#!/bin/sh
# ends.sh TAG [N]: ends.py on TAG's three kernels of build.sh at once, N ends of
# init each. PROG=endsthread takes the init with a second thread.
S=$(cd "$(dirname "$0")" && pwd)
W=${W:-/tmp/last-reads}; export W
p=${PROG:-ends}
# guest.sh compiles the program and makes its roots; its own guest ends at once.
PROGS="$S" QUIET=1 LIMIT=10 WORDS="panic=-1" sh "$S/../last-reads/guest.sh" "$p" "$1" 64 32 > /dev/null || exit 1
for k in 64 32 dep; do
    b=64 q=qemu-system-x86_64
    [ $k != 32 ] || b=32 q=qemu-system-i386
    echo "$k: $(QEMU=$q python3 -I "$S/ends.py" "$W/k/$1$k" "$W/r/$p-$b.root" "$W/r/$p-$1-$k.log" "${2:-5}")" &
done
wait
