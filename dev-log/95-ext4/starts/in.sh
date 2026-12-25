#!/bin/sh
# in.sh: in the guest, start each program once on a desktop that no screen
# shows (../../92-apps/start-profile), and print what the start took.
#
# Usage: in.sh TAG PROGRAM...
cd /data/bench || exit 1
PATH=$PWD/bin:$PATH START_SOFTWARE=1
export PATH START_SOFTWARE
tag=$1
shift
sh desk.sh up || exit 1

# one PROGRAM WORD...: time one start with start.py's WORDs.
one()
{
    program=$1
    shift
    python3 start.py -n "$@" "$tag-$program" "$program" > one.out 2>&1 || cat one.out
    python3 - "$program" "out/$tag-$program.json" << 'P'
import json
import sys
with open(sys.argv[2], encoding="ascii") as f:
    r = json.load(f)
counts = r["counts"]
print("%s: %.3f %.3f" % (sys.argv[1], r["window"] or -1, r["drawn"] or -1),
      *((counts.get("disk") or [0] * 5)[n] for n in (0, 1, 2, 4, 3)), "%.2f" % counts.get("usage", 0))
P
}

for p; do
    case $p in
        thunar) one "$p" -s 3 -t '[Tt]hunar' ;;
        firefox) one "$p" -s 3 -t Firefox ;;
        code) one "$p" -s 4 -t 'Visual|[Cc]ode' ;;
        idea) one "$p" -s 4 -w 120 ;;
        chromium) one "$p" -s 4 -t 'chromium$' ;;
        blender) one "$p" -s 4 ;;
        *) echo "in: $p: no such program" >&2 && exit 2 ;;
    esac
done
