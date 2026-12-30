#!/bin/bash
#
# wsl-worktrees-in-memory.sh: lay a folder in /dev/shm over build/worktrees of
# each loop's clone, so that the 380 MiB of a new worktree's checkout go to
# memory at the same path.
#
# Usage: ssh testing 'wsl.exe -u root -- bash -s' \
#            < tools/flow/wsl-worktrees-in-memory.sh
#
# What lies there already stays on the disk and is seen. A clone is done only
# between two tasks, with nobody in the folder; the script looks again every
# twenty seconds, for four hours at most, and names the clones it left. A
# restart of WSL drops the layers: run it again before the loops start.

todo="a d m s v"
for _ in $(seq 720); do
    rest=
    for l in $todo; do
        c=/home/toksaitov-$l/rach2/build b=$c/worktrees t=/dev/shm/clones/$l/worktrees
        if mountpoint -q "$b"; then continue; fi
        if [ -s "$c/flow/claude/issue" ] ||
            [ -n "$(find /proc -maxdepth 2 -name cwd -lname "$b/*" 2> /dev/null | head -1)" ] ||
            pgrep -u "toksaitov-$l" -f 'claude --model' > /dev/null; then
            rest="$rest $l"
            continue
        fi
        if mkdir -p "$t/up" "$t/work" && chown --reference="$b" "$t/up" &&
            chmod --reference="$b" "$t/up" &&
            mount -t overlay "clone-$l" -o "lowerdir=$b,upperdir=$t/up,workdir=$t/work,redirect_dir=on,metacopy=on,xino=auto" "$b"; then
            echo "$(date +%T) $l: worktrees go to memory"
        else
            rest="$rest $l"
        fi
    done
    todo=$rest
    [ -n "$todo" ] || break
    sleep 20
done
echo "$(date +%T) done, left:$todo"
