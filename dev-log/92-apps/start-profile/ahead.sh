#!/bin/sh
#
# ahead.sh: what reading the programs' files ahead gains, on one installation
# and with nothing installed: starts with it and without it, in turn.
#
# Usage: ahead.sh [-r ROUNDS] free|short [PROGRAM...]
#
# ahead/ holds read-ahead.c, lists.py and lists/ of nix/read-ahead. A round
# drops the programs' files from memory and starts each PROGRAM once, or each
# of those below, then drops them again, runs the reader on all lists as its
# service does, as the account startbench with the idle classes and for 2 min
# at most, and starts them again; the next round has the two ways the other
# way round.
# `short` first has a process take memory until 3 GiB are free, or START_FREE
# MiB, and hold it. The records are out/PROGRAM-without-free1.json,
# PROGRAM-ahead-free1.json and so on, and the reader's lines
# out/ahead-free1.txt. Only this directory and the account's home are written.
set -u
cd "$(dirname "$0")" || exit 1
rounds=3
[ "${1:-}" != -r ] || { rounds=$2; shift 2; }
memory=${1:-}
case $memory in
free | short) shift ;;
*) sed -n 's/^# Usage: /usage: /p' "$0" >&2; exit 2 ;;
esac
programs=${*:-firefox chromium code idea blender}
holder=
trap '[ -z "$holder" ] || kill "$holder"' EXIT
trap 'exit 130' INT TERM HUP

chmod 755 . ahead # the reader runs as the account
if [ ! -x ahead/reader ]; then
    gcc -O2 -o ahead/reader ahead/read-ahead.c || exit 1
    mkdir -p ahead/here
    { nix-store -qR "$(readlink -f /run/current-system/sw)"
        nix-store -qR "$(readlink -f /run/opengl-driver)"; } | sort -u > ahead/paths
    python3 -B ahead/lists.py ahead/paths ahead/here ahead/lists/* || exit 1
fi

# drop: put out of memory the files that the lists name, the programs' whole
# directories and the account's home, since Rach2 has no drop_caches. Names
# and inodes stay in memory, so a start after it reads less than after a boot.
drop()
{
    sync
    python3 -B -c '
import glob, os
def drop(path):
    try:
        fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
        os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
        os.close(fd)
    except OSError:
        pass
seen = set()
for name in glob.glob("ahead/here/*"):
    for line in open(name):
        if line[0] != "#":
            seen.add(line.rstrip("\n").split(" ", 2)[2])
tops = {os.path.dirname(p) for p in seen if not p.startswith("/nix/store/")}
tops |= {"/".join(p.split("/")[:4]) for p in seen if p.startswith("/nix/store/")}
for top in list(tops) + ["/home/startbench"]:
    for at, _, names in os.walk(top):
        seen.update(os.path.join(at, n) for n in names if not os.path.islink(os.path.join(at, n)))
for path in seen:
    drop(path)
print("ahead: dropped %d files" % len(seen))'
}

if [ "$memory" = short ]; then
    drop
    python3 -c '
import signal, sys
free = int(next(l for l in open("/proc/meminfo") if l.startswith("MemFree")).split()[1]) // 1024
held = [bytearray(b"x") * (1 << 20) for _ in range(max(0, free - int(sys.argv[1])))]
open("ahead/held", "w").write("%d\n" % len(held))
signal.pause()' "${START_FREE:-3072}" &
    holder=$!
    rm -f ahead/held
    until [ -s ahead/held ]; do sleep 0.5; done
    echo "ahead: $(cat ahead/held) MiB held, $(awk '/^MemFree/ { print int($2 / 1024) }' /proc/meminfo) MiB free"
fi
# The lists in the order of the module's own.
lists=
for name in firefox chromium code idea steam blender; do lists="$lists ahead/here/$name"; done
round=1
while [ "$round" -le "$rounds" ]; do
    ways='without ahead'
    [ $((round % 2)) = 1 ] || ways='ahead without'
    for way in $ways; do
        drop
        if [ "$way" = ahead ]; then
            # shellcheck disable=SC2086 # a word for each list
            setpriv --reuid=startbench --regid=users --init-groups \
                timeout 120 chrt -i 0 ionice -c 3 ahead/reader $lists 2> "out/ahead-$memory$round.txt"
            cat "out/ahead-$memory$round.txt"
        fi
        # shellcheck disable=SC2086
        sh run.sh "$way-$memory$round" $programs || exit 1
    done
    round=$((round + 1))
done
