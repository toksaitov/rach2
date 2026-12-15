#!/usr/bin/env sh
#
# roots.sh: write nix/cache/roots, the store paths of the packages that
# nix/cache/roots.nix names at the locked nixpkgs, one `NAME PATH` a line.
#
# A machine without Nix has the testing host evaluate the file, through
# tools/nix/host.sh. Nothing is built or downloaded but nixpkgs itself.
#
# Usage: roots.sh
#
set -eu

repo=$(cd "$(dirname "$0")/../.." && pwd)
work='' finished=''
finish() {
    status=$?
    [ -z "$work" ] || rm -rf "$work"
    # bash 3.2 enters the trap of a failed command with status 0.
    [ -n "$finished" ] || [ "$status" -ne 0 ] || status=1
    exit "$status"
}
trap finish EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
work=$(mktemp -d "${TMPDIR:-/tmp}/rach2-nixroots.XXXXXX")

{
    cat << 'END'
set -eu
work=
trap '[ -z "$work" ] || rm -rf "$work"' EXIT
work=$(mktemp -d "${TMPDIR:-/tmp}/rach2-nixroots.XXXXXX")
cd "$work"
mkdir lock cache
END
    for file in lock/default.nix lock/flake.lock cache/roots.nix; do
        printf "cat > %s << 'END-OF-FILE'\n" "$file"
        cat "$repo/nix/$file"
        echo END-OF-FILE
    done
    cat << 'END'
nix eval --raw --impure --expr '
  let roots = import ./cache/roots.nix;
  in builtins.concatStringsSep "" (builtins.concatMap
       (name: map (path: "${name} ${path}\n") roots.${name}) (builtins.attrNames roots))'
echo end
END
} | sh "$repo/tools/nix/host.sh" > "$work/roots"

# The last line shows that the evaluation came whole.
if [ "$(tail -n 1 "$work/roots")" != end ]; then
    echo 'roots: the testing host did not evaluate nix/cache/roots.nix' >&2
    exit 1
fi
sed '$d' "$work/roots" > "$repo/nix/cache/roots"
echo "roots: wrote $(wc -l < "$repo/nix/cache/roots" | tr -d ' ') paths"
finished=1
