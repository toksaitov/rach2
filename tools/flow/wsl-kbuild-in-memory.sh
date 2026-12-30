#!/bin/sh
#
# wsl-kbuild-in-memory.sh: move the kernel's build folders of a clone or a
# worktree on the testing host to /tmp, which is memory, so that a link of the
# kernel writes nothing to the SSD.
#
# Usage, in the clone or the worktree, with no build under way there:
#     sh ~/rach2/tools/flow/wsl-kbuild-in-memory.sh
#
# Nothing is built anew. A restart of WSL empties /tmp and leaves each link
# without its folder: run it again, and it makes the empty folders.

set -e
top=$(git rev-parse --show-toplevel)
cd "$top"
for p in $(pgrep -u "$(id -u)" -x 'make|cc1|ld|as|x86_64-elf-ld|i686-elf-ld|x86_64-elf-gcc|i686-elf-gcc' || true); do
    case $(readlink "/proc/$p/cwd" 2> /dev/null) in
        "$top" | "$top"/rach2*)
            echo "kbuild: a build runs in $top; later" >&2
            exit 1 ;;
    esac
done
for b in build/x86_64/rach2 build/rach2 build/x86_64/rach2-lockdep build/rach2-lockdep; do
    to=/tmp/build-tmp-$(id -un)$top/$b
    if [ -L "$b" ]; then
        mkdir -p "$(readlink "$b")"
        echo "kbuild: $b: in memory already"
        continue
    fi
    mkdir -p "$(dirname "$b")" "$to"
    if [ -d "$b" ]; then
        cp -a "$b/." "$to/"
        mv "$b" "$b.disk"
    fi
    ln -s "$to" "$b"
    rm -rf "$b.disk"
    echo "kbuild: $b: in memory, $(du -sm "$to" | cut -f1) MB"
done
