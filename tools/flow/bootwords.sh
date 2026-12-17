#!/bin/sh
# bootwords.sh: give the installed root's boot lines release.sh's words; run on
# the Lenovo's recovery system as `sh -s BOOT WORDS`, the script on stdin.
#
# Each line of the menu on the boot partition BOOT that boots the root's
# candidate or fallback slot gets WORDS, in place of any ramoops, netconsole
# or rach2.desktop word it had but the entry's own, the rach2.desktop word
# right after its rach2.slot word, which names the desktop the entry starts
# (tools/image/mkdisk_grub.sh). A release that runs again so replaces the
# words of the one before; WORDS with rach2.desktop=console start no desktop
# from any entry, since the supervisor takes the last such word, and WORDS
# without it give each entry its own desktop back. The entry with no desktop
# of a menu laid out before the desktops had entries, `--id console`, whose
# word may stand anywhere on its line, keeps rach2.desktop=console at its
# end. No bootctl verb rewrites the menu, so the words stay on the lines
# that a commit and a fallback copy select. Check the new lines with
# bootctl while the partition is read-only. The new menu is written beside
# the old one and put in place in the order rach2-install's finish_file and
# publish_file use, so that a stop leaves the old menu or the new one whole,
# or a kept copy that the next run puts back; then bootctl reads the
# partition. Exit 0 on success; otherwise exit 1, the reason on stderr.

p=$1 words=$2 f=/mnt/p1/boot/grub/grub.cfg

say()
{
    echo "bootwords: $*" >&2
}

# render: print the menu with its new words, or fail.
render()
{
    awk -v words="$words" '
        # drop: remove every whole word of the line that matches RE.
        function drop(re) {
            while (match($0, "[ \t]" re "([ \t]|$)"))
                $0 = substr($0, 1, RSTART - 1) " " substr($0, RSTART + RLENGTH)
        }
        /^[ \t]*menuentry[ \t]/ { console = /[ \t]--id console([ \t]|$)/ }
        /^[ \t]*(multiboot|multiboot2)[ \t]/ &&
        /[ \t]rach2\.slot=(candidate|fallback)([ \t]|$)/ {
            own = ""
            if (match($0, /[ \t]rach2\.slot=[^ \t]+[ \t]+rach2\.desktop=[^ \t]+/)) {
                own = substr($0, RSTART, RLENGTH)
                $0 = substr($0, 1, RSTART - 1) " RACH2_OWN_DESKTOP" substr($0, RSTART + RLENGTH)
            }
            drop("ramoops\\.[^ \t]+")
            drop("netconsole=[^ \t]+")
            drop("rach2\\.desktop=[^ \t]+")
            if (own != "")
                sub(/ RACH2_OWN_DESKTOP/, own)
            sub(/[ \t]+$/, "")
            $0 = $0 " " words
            if (console && own == "" && $0 !~ /[ \t]rach2\.desktop=console([ \t]|$)/)
                $0 = $0 " rach2.desktop=console"
            roots++
        }
        { print }
        END { if (roots == 0) exit 1 }
    ' "$1"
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

[ -n "$p" ] && [ -n "$words" ] || { say "usage: sh -s BOOT WORDS"; exit 1; }
if ! mkdir -p /mnt/p1 || ! mount -t vfat -o ro "$p" /mnt/p1; then
    say "$p would not mount read-only"
    exit 1
fi
source=$f
if [ ! -e "$source" ] && [ -e "$f.keep" ]; then
    source=$f.keep
fi
if ! menu=$(render "$source" && printf .); then
    s=1
    say "no line of $source boots the root"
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
[ "${s:-0}" -ne 0 ] || echo "bootwords: $p boots the root with $words"
exit "${s:-0}"
