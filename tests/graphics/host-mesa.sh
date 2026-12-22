#!/bin/sh
# host-mesa.sh: unpack the Mesa that QEMU loads on the testing PC, the
# packages host-mesa.list pins, under the tree's build/cache/host-mesa.
#
# Usage: sh tests/graphics/host-mesa.sh
#
# Each package is kept in build/cache/host-mesa/debs/ for the next run, and
# used only when its SHA-256 is the pinned one. A package the tree lacks is
# copied from the directory the trees of a host share, RACH2_DOWNLOADS, or
# /var/cache/rach2-downloads where that exists, when the copy there has the
# pinned SHA-256; otherwise it is downloaded from its URL and added there, as
# tools/setup/build_host_tool.sh does with its tarballs. RACH2_DOWNLOADS set
# empty turns the shared directory off. dpkg-deb unpacks every package into
# root/, made under another name. The patched Gallium library replaces the
# package's copy there before the root is exchanged with the old one, and
# `stamp`, written last, names each package and its version. Etude gives QEMU
# root's libraries under a GL display (Readme.md, The host's Mesa).

set -eu

tree=$(cd "$(dirname "$0")/../.." && pwd)
list=$tree/tests/graphics/host-mesa.list
out=$tree/build/cache/host-mesa
debs=$out/debs
shared=${RACH2_DOWNLOADS-}
if [ -z "${RACH2_DOWNLOADS+set}" ] && [ -d /var/cache/rach2-downloads ]; then
    shared=/var/cache/rach2-downloads
fi

part=
new=
work=
trap '[ -z "$part" ] || rm -f "$part"; [ -z "$new" ] || rm -rf "$new"; [ -z "$work" ] || rm -rf "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

die() {
    echo "host-mesa: $*" >&2
    exit 1
}

# checked FILE SHA256: succeed when FILE has the SHA-256 SHA256.
checked() {
    [ "$(sha256sum "$1" | cut -c1-64)" = "$2" ]
}

# share FILE NAME: add the checked FILE to the shared directory as NAME,
# under a name of its own first, so that a tree reading the directory never
# sees part of it. Failing to add it is no error.
share() {
    [ -n "$shared" ] || return 0
    if t=$(mktemp "$shared/.$2.XXXXXX" 2>/dev/null); then
        if cp "$1" "$t" && chmod 664 "$t" && mv "$t" "$shared/$2"; then
            return 0
        fi
        rm -f "$t"
    fi
    echo "host-mesa: cannot add $2 to $shared" >&2
}

# fetch URL SHA256: put the package that URL names in debs/, checked against
# SHA256, from the shared directory when it has the package and otherwise
# from URL. A partial or wrong file never takes the package's name.
fetch() {
    f=$debs/${1##*/}
    if [ -f "$f" ]; then
        checked "$f" "$2" || die "refused: $f is not the pinned package; remove it and run again"
        return 0
    fi
    part=$(mktemp "$f.XXXXXX")
    if [ -n "$shared" ] && [ -f "$shared/${1##*/}" ] && checked "$shared/${1##*/}" "$2"; then
        cp "$shared/${1##*/}" "$part" || die "cannot copy $shared/${1##*/}"
    else
        echo "host-mesa: downloading ${1##*/}"
        # Ubuntu's snapshot service answers 500 to 503 now and then.
        curl -fsSL --retry 8 --retry-delay 5 -o "$part" "$1" || die "cannot download $1"
        checked "$part" "$2" || die "refused: $1 is not the pinned package"
        share "$part" "${1##*/}"
    fi
    mv "$part" "$f"
    part=
}

for tool in curl dpkg-deb sha256sum flock; do
    command -v "$tool" >/dev/null 2>&1 || die "$tool not found"
done
mkdir -p "$debs"
exec 9>"$out/unpack.lock"
flock 9

while read -r name _ url sum; do
    case $name in '' | '#'*) continue ;; esac
    [ -n "$sum" ] || die "refused: host-mesa.list: $name has no SHA-256"
    fetch "$url" "$sum"
done < "$list"

new=$(mktemp -d "$out/root.XXXXXX")
chmod 755 "$new"
while read -r name _ url sum; do
    case $name in '' | '#'*) continue ;; esac
    dpkg-deb -x "$debs/${url##*/}" "$new" || die "cannot unpack ${url##*/}"
done < "$list"
[ -f "$new/usr/lib/x86_64-linux-gnu/gbm/dri_gbm.so" ] || die "refused: the packages have no gbm backend"

# Ubuntu's packages are unchanged but for Gallium's fix for the count of
# restarted triangle fans. A checked copy of the tested build can be shared
# by the host's other trees. Build from the pinned source if it is absent.
lib=$new/usr/lib/x86_64-linux-gnu/libgallium-26.0.8-1ubuntu0.3.so
[ -f "$lib" ] || die "refused: the packages have no Gallium library"
name=libgallium-26.0.8-1ubuntu0.3-2b62e93e250e.so
sum=89ca74ab64761a2a04276bd1b3de23a0ae58eadaf5ca807d238c3561333bf73b
if [ -n "$shared" ] && [ -f "$shared/$name" ] && checked "$shared/$name" "$sum"; then
    cp "$shared/$name" "$lib"
    checked "$lib" "$sum" || die "refused: $name changed while copying it"
else
    work=$(mktemp -d "$out/build.XXXXXX")
    sh "$tree/tests/graphics/host-mesa-build.sh" "$lib" "$work"
    if checked "$lib" "$sum"; then
        share "$lib" "$name"
    fi
fi

# mv --exchange uses renameat2 on the WSL host. There is no interval in
# which an existing root is absent, and a failed build never touches it.
if [ -d "$out/root" ]; then
    mv -T --exchange --no-copy "$new" "$out/root"
else
    mv -T "$new" "$out/root"
    new=
fi
awk '$1 !~ /^#/ && NF == 4 { if ($1 == "mesa-libgallium") $2 = $2 "+2b62e93e250e"; print $1, $2 }' "$list" > "$out/stamp.new"
mv "$out/stamp.new" "$out/stamp"
echo "host-mesa: result: $(awk '{ printf "%s%s %s", (NR > 1 ? ", " : ""), $1, $2 }' "$out/stamp") in build/cache/host-mesa/root"
