#!/bin/bash
#
# wsl-clones-in-memory.sh: have the build products of the five loops' own
# clones go to memory, never to the testing host's SSD.
#
# Usage: ssh testing 'wsl.exe -u root -- bash -s' [ACCOUNT-LETTER...] \
#            < tools/flow/wsl-clones-in-memory.sh
#
# Over each product folder of a clone's build/ lies a layer in /dev/shm that
# takes every write, at the same path; the folder below stays on the disk and
# is only read. build/flow, build/cache and build/runs stay on the disk. A
# restart of WSL drops the layers: run it again before the loops start.

[ $# -gt 0 ] || set -- a d m s v
for l in "$@"; do
    u=toksaitov-$l c=/home/toksaitov-$l/rach2/build
    if pgrep -u "$u" -x 'make|cc1|ld|stageimage.krffs' > /dev/null; then
        echo "$l: a build runs; later"
        continue
    fi
    n=0
    for d in images rach2 tests krffs iso nix utils ish x86_64/images x86_64/rach2 \
        x86_64/tests x86_64/utils x86_64/ish x86_64/nix-init; do
        b=$c/$d
        [ -d "$b" ] && [ ! -L "$b" ] || continue
        if mountpoint -q "$b"; then
            n=$((n + 1))
            continue
        fi
        t=/dev/shm/clones/$l/$d
        if mkdir -p "$t/up" "$t/work" && chown --reference="$b" "$t/up" &&
            chmod --reference="$b" "$t/up" &&
            mount -t overlay "clone-$l" -o "lowerdir=$b,upperdir=$t/up,workdir=$t/work,redirect_dir=on,metacopy=on,xino=auto" "$b"; then
            n=$((n + 1))
        else
            echo "$l: $d: not mounted"
        fi
    done
    echo "$l: $n folders write to memory"
done
