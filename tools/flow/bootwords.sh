#!/bin/sh
# bootwords.sh: give the installed root's boot lines release.sh's words.
# Usage: sh -s BOOT WORDS, the script on stdin on the machine.
#        sh -s -- --read BOOT, read the installed menu without writing it.
#        sh bootwords.sh --render FILE WORDS, render a menu as text.
#        sh bootwords.sh --check FILE WORDS, check its words.
#        sh bootwords.sh --trial FILE CMDLINE, check the GNU trial boot.
#        sh bootwords.sh --compare FILE ACTUAL, compare two menus.
#
# Keep the identities of the root and boot partition, the slot, the image
# and generation selection, and each entry's desktop (the word after the
# slot). Replace the rest with WORDS, reporting the words removed. A trial
# adds rach2.desktop=console last, once; the legacy console entry keeps its
# own console word too. Recovery and the rest of the menu keep their bytes.
# Refuse an incomplete fixed menu and check its rendered lines with bootctl
# while the partition is read-only. Publish the menu beside its old copy in
# the order rach2-install uses, and read it back while read-only. Print the
# verified menu on stdout for the release to compare again on the trial.

say()
{
    echo "bootwords: $*" >&2
}

# lines MODE FILE WORDS: render the fixed menu or check its words. In trial
# mode WORDS is /proc/cmdline, and the candidate's root image variable is
# empty, as the installer clears it for an update of the GNU root.
lines()
{
    line_mode=$1 line_file=$2 line_words=$3
    shift 3
    BOOTWORDS=$line_words awk -v mode="$line_mode" '
        function error(msg) {
            print "bootwords: " msg | "cat >&2"
            bad = 1
        }
        function key(w) { sub(/=.*/, "", w); return w }
        function identity(w) {
            return w == "${rach2_image}" || w ~ /^rach2\.(root|rootfstype|boot|slot|rootimage|generation)=/
        }
        # Add each distinct word once, retaining its order.
        function add(w) {
            if (!(w in kept)) {
                out = out " " w
                kept[w] = 1
            }
        }
        # Compare the words and their order. Report every count difference.
        function compare(want, got, where,    a,b,i,n,m,w,x,y) {
            n = split(want, a, " ")
            m = split(got, b, " ")
            for (i = 1; i <= n; i++) x[a[i]]++
            for (i = 1; i <= m; i++) y[b[i]]++
            for (w in x)
                if (y[w] < x[w]) error(where ": missing " w)
            for (w in y) {
                if (!(w in x)) error(where ": extra " w)
                if (y[w] > 1 && y[w] > x[w]) error(where ": doubled " w)
            }
            if (want != got && !bad) error(where ": words out of order")
        }
        BEGIN { nw = split(ENVIRON["BOOTWORDS"], words, " ") }
        mode == "compare" {
            if ($0 ~ /^[ \t]*menuentry[ \t]/ && match($0, /--id [^ \t{]+/))
                entry = substr($0, RSTART + 5, RLENGTH - 5)
            if ($0 ~ /^[ \t]*(multiboot|multiboot2)[ \t]/) {
                line = $0
                sub(/^[ \t]+/, "", line); sub(/[ \t]+$/, "", line)
                gsub(/[ \t]+/, " ", line)
                if (FILENAME == ARGV[1]) expected[entry] = line
                else if (!(entry in expected)) error("extra entry " entry)
                else {
                    compare(expected[entry], line, entry)
                    delete expected[entry]
                }
            }
            next
        }
        {
            t = $0
            sub(/^[ \t]+/, "", t)
            sub(/[ \t]+$/, "", t)
            if (t != "" && t !~ /^#/) last = t
        }
        t ~ /^menuentry[ \t]/ {
            if (id != "") error(id ": entry not closed")
            id = match(t, /--id [^ \t{]+/) ? substr(t, RSTART + 5, RLENGTH - 5) : ""
            if (id == "" || ids[id]++) error("missing or repeated menu entry id")
            boots = lines = 0
        }
        id != "" && t == "boot" { boots++ }
        id != "" && t == "}" {
            if (lines != 1 || boots != 1) error(id ": incomplete entry")
            id = ""
        }
        t ~ /^(multiboot|multiboot2)[ \t]/ {
            lines++
            n = split(t, f, /[ \t]+/)
            if (id == "") error("boot command outside an entry")
            if (id == "recovery") {
                if (f[2] != "/boot/recovery") error(id ": wrong kernel")
                if (mode == "render") print
                next
            }
            slot = id == "fallback" ? "fallback" : "candidate"
            if (f[2] != (slot == "fallback" ? "/boot/fallback" : "/boot/kernel"))
                error(id ": wrong kernel")
            for (w in kept) delete kept[w]
            for (w in identities) delete identities[w]
            out = own = ""
            for (i = 3; i <= n; i++) {
                w = f[i]
                if (!identity(w)) continue
                k = key(w)
                if (k in identities && identities[k] != w)
                    error(id ": conflicting " k)
                identities[k] = w
                add(w)
                if (k == "rach2.slot") {
                    if (id == "console" || id == "text") own = "rach2.desktop=console"
                    else if (f[i+1] ~ /^rach2\.desktop=/) own = f[i+1]
                    if (own != "") add(own)
                }
            }
            if (!(identities["rach2.root"] ~ /^rach2\.root=.+$/)) error(id ": missing rach2.root")
            if (!(identities["rach2.boot"] ~ /^rach2\.boot=.+$/)) error(id ": missing rach2.boot")
            if (identities["rach2.slot"] != "rach2.slot=" slot)
                error(id ": missing rach2.slot=" slot)
            if (mode == "trial") {
                if (id == "candidate") {
                    want = ""
                    for (i = 3; i <= n; i++)
                        if (f[i] != "${rach2_image}") want = want (want == "" ? "" : " ") f[i]
                    got = ENVIRON["BOOTWORDS"]
                    sub(/^[ \t]+/, "", got); sub(/[ \t]+$/, "", got)
                    gsub(/[ \t]+/, " ", got)
                    compare(want, got, "trial")
                }
                next
            }
            for (i = 1; i <= nw; i++) {
                w = words[i]
                if (w == "") continue
                if (identity(w)) error("release words include an entry identity: " w)
                add(w)
            }
            if (mode == "check") {
                got = f[3]
                for (i = 4; i <= n; i++) got = got " " f[i]
                compare(substr(out, 2), got, id)
            } else {
                for (w in seen) delete seen[w]
                for (i = 3; i <= n; i++) {
                    w = f[i]
                    if (!(w in kept) || seen[w]++)
                        print "bootwords: " id ": dropped " w | "cat >&2"
                }
                match($0, /^[ \t]*/)
                print substr($0, 1, RLENGTH) f[1] " " f[2] out
            }
            next
        }
        mode == "render" { print }
        END {
            if (mode == "compare") {
                for (entry in expected) error("missing entry " entry)
                exit bad
            }
            if (id != "" || !ids["candidate"] || !ids["fallback"] || !ids["recovery"] ||
                last !~ /^set timeout=[0-9]+$/)
                error("incomplete fixed menu")
            exit bad
        }
    ' "$line_file" "$@"
}

# put: give the menu its words, or fail.
put()
{
    if [ ! -e $f ] && [ -e $f.keep ]; then
        { rm -f $f.new && cp $f.keep $f.new && sync && cmp -s $f.keep $f.new &&
            mv $f.new $f && sync; } || return 1
        say "the menu, whose name a stop took while it was replaced, is put back from its kept copy"
    fi
    rm -f $f.new $f.keep && sync || return 1
    printf '%s' "${menu%.}" > "$f.new" || return 1
    if cmp -s $f $f.new; then
        rm -f $f.new && sync
        return
    fi
    sync && cp $f.new $f.keep && sync && cmp -s $f.new $f.keep &&
        mv -f $f.new $f && sync && rm -f $f.keep && sync
}

case $1 in
    --compare)
        [ "$#" -eq 3 ] || exit 1
        if ! lines compare "$2" "" "$3" || ! cmp -s "$2" "$3"; then
            say "the menu differs from the verified menu"
            exit 1
        fi
        exit 0 ;;
    --render | --check | --trial)
        [ "$#" -eq 3 ] || exit 1
        lines "${1#--}" "$2" "$3"
        exit $? ;;
esac
p=$1 words=$2 f=/mnt/p1/boot/grub/grub.cfg
if [ "$p" = --read ]; then
    p=$2
    mkdir -p /mnt/p1 && mount -t vfat -o ro "$p" /mnt/p1 || exit 1
    cat "$f"
    s=$?
    umount /mnt/p1 || exit 1
    exit "$s"
fi
[ -n "$p" ] && [ -n "$words" ] || { say "usage: sh -s BOOT WORDS"; exit 1; }
if ! mkdir -p /mnt/p1 || ! mount -t vfat -o ro "$p" /mnt/p1; then
    say "$p would not mount read-only"
    exit 1
fi
source=$f
if [ ! -e "$source" ] && [ -e "$f.keep" ]; then
    source=$f.keep
fi
if ! menu=$(lines render "$source" "$words" && printf .); then
    s=1
    say "the menu in $source could not be rendered"
elif ! printf '%s' "${menu%.}" | bootctl check-config -; then
    s=1
fi
umount /mnt/p1 || { say "$p would not unmount"; exit 1; }
[ "${s:-0}" -eq 0 ] || exit 1
if ! mount -t vfat "$p" /mnt/p1; then
    say "$p would not mount for writing"
    exit 1
fi
put || { s=1; say "the menu on $p could not be given its words"; }
umount /mnt/p1 || { s=1; say "$p would not unmount"; }
[ "${s:-0}" -ne 0 ] || bootctl --target "$p" status > /dev/null ||
    { s=1; say "$p, its words given, is not a boot partition bootctl reads"; }
[ "${s:-0}" -eq 0 ] || exit 1
mount -t vfat -o ro "$p" /mnt/p1 || { say "$p would not mount for read-back"; exit 1; }
lines check "$f" "$words" || s=1
if ! actual=$(cat "$f" && printf .) || [ "$actual" != "$menu" ]; then
    printf '%s' "${menu%.}" | lines compare - "" "$f" || :
    s=1
    say "the menu read back differs from the rendered menu"
fi
umount /mnt/p1 || exit 1
[ "${s:-0}" -eq 0 ] || exit 1
say "$p boots the root with $words"
printf '%s' "${actual%.}"
