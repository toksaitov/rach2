# slots.sh: run on the Lenovo as `sh -s [SAVE OUT]`, the script on stdin;
# print `NAME SIZE SHA256` of the kernel in the candidate and fallback slots,
# its size read from its ELF header, and with SAVE copy that slot's kernel to
# OUT.
b=$(command -v rach2-bootctl || echo bootctl)
st=$($b status) || exit 1
save=${1:-} out=${2:-}
for name in candidate fallback; do
    runs=$(echo "$st" | awk -v n="$name:" '$2 == n && $3 == "runs:" { for (i = 4; i <= NF; i++) print $i }')
    [ -n "$runs" ] || runs=$(echo "$st" | awk -v n="$name:" '$2 == n && $3 == "first" { sub(",", "", $5); print $5 "+" $6 }')
    [ -n "$runs" ] || { echo "$name: no sectors"; exit 1; }
    bytes() { for r in $runs; do dd if=/dev/bootpart bs=512 skip="${r%+*}" count="${r#*+}" 2> /dev/null; done; }
    size=$(bytes | head -c 64 | od -An -tu1 -v | awk '
        { for (i = 1; i <= NF; i++) b[n++] = $i }
        function le(at, len,   v, i) { v = 0; for (i = len - 1; i >= 0; i--) v = v * 256 + b[at + i]; return v }
        END {
            if (n < 64 || b[0] != 127 || b[1] != 69 || b[2] != 76 || b[3] != 70 || b[5] != 1) exit 1
            if (b[4] == 2) print le(40, 8) + le(58, 2) * le(60, 2)
            else if (b[4] == 1) print le(32, 4) + le(46, 2) * le(48, 2)
            else exit 1
        }') || { echo "$name: no ELF kernel"; continue; }
    echo "$name $size $(bytes | head -c "$size" | sha256sum | cut -c 1-64)"
    if [ "$name" = "$save" ]; then
        bytes | head -c "$size" > "$out" && sha256sum "$out"
    fi
done
