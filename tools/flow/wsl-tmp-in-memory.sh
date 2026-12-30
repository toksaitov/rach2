#!/bin/sh
#
# wsl-tmp-in-memory.sh: make build/tmp of a clone on the testing host, and of
# each of its worktrees, a link into /tmp, which is memory, since the push
# checks copy the whole tree there at each commit.
#
# Usage, as each account that has a clone, `testing` among them:
#     sh ~/rach2/tools/flow/wsl-tmp-in-memory.sh
#
# What lies in a build/tmp moves with it; one that a process stands in, or that
# holds more than 1500 MiB, stays and is named. A restart of WSL empties /tmp
# and leaves each link without its folder: run it again, and it makes the
# folders that the links name, before the loops start.

top=$HOME/rach2
n=0 l=0
for t in "$top" "$top"/build/worktrees/*; do
    [ -e "$t/.git" ] || continue
    b=$t/build/tmp
    # The whole build folder may be a link, as wsl-tree-in-memory.sh makes it.
    [ ! -L "$t/build" ] || mkdir -p "$(readlink -m "$t/build")/tmp"
    if [ "$(stat -f -L -c %T "$t/build" 2> /dev/null)" = tmpfs ]; then continue; fi
    to=/tmp/build-tmp-$(id -un)$b
    if [ -L "$b" ]; then
        mkdir -p "$(readlink -m "$b")"
        if [ "$(stat -f -L -c %T "$b")" = tmpfs ]; then
            l=$((l + 1))
        else
            echo "LINK TO DISK $b"
        fi
        continue
    fi
    busy=0
    for p in /proc/[0-9]*; do
        case $(readlink "$p/cwd" 2> /dev/null) in
            "$b" | "$b"/*) busy=1 ;;
        esac
        # shellcheck disable=SC2010 # a descriptor's target is in ls's line
        ls -l "$p/fd" 2> /dev/null | grep -qF -- "-> $b/" && busy=1
    done
    [ $busy = 0 ] || { echo "BUSY $b"; continue; }
    size=0
    [ ! -d "$b" ] || size=$(du -sm "$b" | cut -f1)
    if [ "$size" -gt 1500 ]; then
        echo "BIG $b $size MiB"
        continue
    fi
    mkdir -p "$(dirname "$b")" "$to"
    if [ -d "$b" ]; then
        { cp -a "$b/." "$to/" && mv "$b" "$b.disk"; } || { echo "FAILED $b"; continue; }
    fi
    if ln -s "$to" "$b"; then
        rm -rf "$b.disk"
        n=$((n + 1))
        echo "linked $b ($size MiB)"
    else
        echo "FAILED $b"
    fi
done
echo "$(id -un): $n linked now, $l before"
