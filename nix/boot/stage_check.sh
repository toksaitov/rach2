#!/bin/sh
# stage_check.sh: run stage.sh, or SCRIPT, on a data directory made in scratch,
# with a stand-in nix that copies nothing: stopped before the image's holes are
# filled, it must leave no root.ext2, and run again it must pass, with an image
# of no holes; and a system profile that is there must keep its links, which
# lead to a store that is not at /nix.
#
# Usage: sh nix/boot/stage_check.sh [SCRIPT], with what mkroot.sh needs. Exit 0
# when each case passes.

script=$(realpath "${1:-nix/boot/stage.sh}") || exit 2
d=$(mktemp -d "${TMPDIR:-/tmp}/stage.XXXXXX") || exit 2
trap 'rm -rf "$d"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

mkdir -p "$d/bin" "$d/cut" "$d/data/nix/store" "$d/data/nix/var/nix/profiles" || exit 2
echo init > "$d/init"
cat > "$d/bin/nix" << 'END'
#!/bin/sh
for a; do
    case $a in "local?root="*) mkdir -p "${a#*=}/nix/store" ;; esac
done
END
# In the first run, dd stops stage.sh as a loss of power does.
cat > "$d/cut/dd" << END
#!/bin/sh
kill -9 "\$(cat "$d/pid")"
END
chmod +x "$d/bin/nix" "$d/cut/dd"
new=/nix/store/00000000000000000000000000000000-new
old=/nix/store/11111111111111111111111111111111-old
profiles=$d/data/nix/var/nix/profiles
image=$d/data/nixos/root.ext2
ln -s "$old" "$profiles/system-1-link"
ln -s system-1-link "$profiles/system"
export NIX_ROOT_SIZE=2M NIX_ROOT_ZONE= TMPDIR="$d"
status=0

# stage PATH: run the script with the directories PATH before the others.
stage() {
    PATH=$1:$PATH sh -c 'echo $$ > "$1/pid"; exec sh "$2" "$1/init" "$3" "$1/data"' \
        sh "$d" "$script" "$new" > "$d/log" 2>&1
}

stage "$d/cut:$d/bin"
if [ -e "$image" ]; then
    echo "stage_check: cut: fail: an image with holes has the name root.ext2"
    status=1
    rm -f "$image"
else
    echo "stage_check: cut: pass"
fi

if ! stage "$d/bin"; then
    echo "stage_check: again: fail: $(tail -n 1 "$d/log")"
    status=1
elif [ "$(du -k "$image" | cut -f 1)" -lt 2048 ]; then
    echo "stage_check: again: fail: the image has holes"
    status=1
else
    echo "stage_check: again: pass"
fi

if [ "$(readlink "$profiles/system-1-link")" = "$old" ]; then
    echo "stage_check: profile: pass"
else
    echo "stage_check: profile: fail: system-1-link is $(readlink "$profiles/system-1-link")"
    status=1
fi
exit $status
