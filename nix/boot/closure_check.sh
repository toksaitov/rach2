#!/bin/sh
# closure_check.sh: run closure.sh, or SCRIPT, on store paths made in scratch,
# which a stand-in nix-store names: a walk that cannot read a directory below
# a path must fail, and a sparse file of 5 GiB must count its blocks with the
# triple indirect ones of an ext2 volume of 4 KiB blocks.
#
# Usage: sh nix/boot/closure_check.sh [SCRIPT], as a user that a mode of 000
# keeps out, with GNU find. Exit 0 when both cases pass.

script=$(realpath "${1:-nix/boot/closure.sh}") || exit 2
d=$(mktemp -d "${TMPDIR:-/tmp}/closure.XXXXXX") || exit 2
trap 'chmod -R u+rwx "$d" 2> /dev/null; rm -rf "$d"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

mkdir -p "$d/bin" "$d/store/a-shut/sub/deep" "$d/store/b-sparse" || exit 2
echo hi > "$d/store/a-shut/sub/deep/file"
truncate -s 5G "$d/store/b-sparse/big" || exit 2
head -c 4096 /dev/zero > "$d/image"
cat > "$d/bin/nix-store" << EOF
#!/bin/sh
case \$1 in
    -qR) cat "$d/paths" ;;
esac
EOF
chmod +x "$d/bin/nix-store"
status=0

echo "$d/store/a-shut" > "$d/paths"
chmod 000 "$d/store/a-shut/sub"
if PATH=$d/bin:$PATH sh "$script" top "$d/image" "$d/shut" > "$d/log" 2>&1; then
    echo "closure_check: shut: fail: the walk of an unreadable directory passed"
    status=1
else
    echo "closure_check: shut: pass"
fi
chmod 755 "$d/store/a-shut/sub"

# 1310720 blocks: 12 direct, 1024 through the single indirect block, 1048576
# through the double, which take 1 + 1024 blocks to map, and 261108 through
# the triple, which take 1 + 1 + 255.
echo "$d/store/b-sparse" > "$d/paths"
least=$((4 * (1310720 + 1 + 1025 + 257)))
if ! PATH=$d/bin:$PATH sh "$script" top "$d/image" "$d/sparse" > "$d/log" 2>&1; then
    echo "closure_check: sparse: fail: $(tail -n 1 "$d/log")"
    status=1
elif [ "$(cut -d ' ' -f 1 "$d/sparse.closure")" -lt "$least" ]; then
    echo "closure_check: sparse: fail: $(cut -d ' ' -f 1 "$d/sparse.closure") KiB, fewer than $least"
    status=1
else
    echo "closure_check: sparse: pass"
fi
exit $status
