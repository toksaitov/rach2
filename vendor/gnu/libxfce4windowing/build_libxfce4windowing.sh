#!/bin/sh
#
# build_libxfce4windowing.sh: rebuild Debian's libxfce4windowing 4.20.2 with
# Rach2's patches in the Debian 13 builder guest, for the x86-64 GNU root's
# Xfce.
#
# Usage: build_libxfce4windowing.sh
#        build_libxfce4windowing.sh guest
#        build_libxfce4windowing.sh stage DIR
#
# On the host, the script fetches the source package that sources.txt pins
# and checks each file's SHA-256, prepares the builder guest of
# tests/graphics/debian-ref if this clone has none, and boots it with the
# source package, the patches that `series` lists and itself, which the guest
# runs as `build_libxfce4windowing.sh guest`. There dpkg-source unpacks the
# package, the patches join debian/patches, a changelog entry names the
# version VERSION and the patches, and dpkg-buildpackage builds the
# architecture's binary packages with Debian's own rules and flags. The
# changelog entry's date is fixed, so that the packages' timestamps, which
# SOURCE_DATE_EPOCH takes from it, do not change from build to build.
#
# The host checks the SHA-256 of the library's package, libxfce4windowing-0-0,
# against `debs.sha256` and unpacks its data into libxfce4windowing/ of the
# GNU build tree, which install_root.sh puts in place of the desktops
# closure's files of the same package. The package itself, in
# work/libxfce4windowing/debs, the build's log and the guest's record are in
# work/libxfce4windowing. GNU_XFW_CPUS and GNU_XFW_MIB give the guest's
# processors and memory, 2 and 4096, a light guest.
#
# `stage DIR` boots no guest: it checks the package that `debs.sha256` pins,
# in DIR, against its SHA-256 and unpacks it into libxfce4windowing/ as the
# build does, for a host where the builder guest does not run and for the
# tooling machine, which are given the package a build made.
#

set -e

VERSION=4.20.2-1+rach2.1
# The changelog entry's date, which every rebuild of VERSION keeps.
DATE='Thu, 10 Dec 2026 00:00:00 +0600'

if [ "${1:-}" = guest ]; then
    set -u
    say()
    {
        echo "libxfce4windowing: $*"
    }
    # The build path is fixed, since the package's debug links include it.
    work=/var/tmp/libxfce4windowing
    rm -rf "$work"
    mkdir -p "$work"
    cd "$work"
    say "unpacking libxfce4windowing 4.20.2-1"
    dpkg-source -x /tmp/libxfce4windowing_4.20.2-1.dsc src
    cd src
    mkdir -p debian/patches
    : > debian/patches/series
    while read -r patch; do
        case $patch in '' | '#'*) continue ;; esac
        cp "/tmp/$patch" debian/patches/
        echo "$patch" >> debian/patches/series
    done < /tmp/series
    {
        echo "libxfce4windowing ($VERSION) trixie; urgency=medium"
        echo
        echo "  * Rach2's rebuild for Xfce on labwc, with these patches:"
        sed -e '/^#/d' -e '/^$/d' -e 's/^/    - /' debian/patches/series
        echo
        # The trailer opens with a space and two hyphens (deb-changelog(5)).
        printf ' %s Rach2 <rach2@localhost>  %s\n' '-''-' "$DATE"
        echo
        cat debian/changelog
    } > debian/changelog.new
    mv debian/changelog.new debian/changelog
    say "installing the build dependencies"
    sudo DEBIAN_FRONTEND=noninteractive apt-get -q -y build-dep ./
    DEB_BUILD_OPTIONS="parallel=$(nproc) nocheck"
    export DEB_BUILD_OPTIONS
    say "building $VERSION"
    dpkg-buildpackage -B -uc -us
    cd "$work"
    for p in gcc libglib2.0-dev libgtk-3-dev libwayland-dev wayland-protocols libdisplay-info-dev; do
        say "version: $p $(dpkg-query -W -f '${Version}' "$p")"
    done
    say "flags: CFLAGS $(dpkg-buildflags --get CFLAGS)"
    mkdir out
    cp "libxfce4windowing-0-0_${VERSION}_amd64.deb" out/
    sha256sum out/*.deb | sed 's|out/||' | sed 's/^/libxfce4windowing: sha256: /'
    tar -c -f /tmp/libxfce4windowing.tar -C out .
    say "result: built $VERSION"
    exit 0
fi

GNU=$(cd "$(dirname "$0")/.." && pwd)
# shellcheck disable=SC2034 # arch.sh and fetch_asset.sh read REPO
REPO=$(cd "$GNU/../.." && pwd)
. "$GNU/arch.sh"
. "$GNU/debian/fetch_asset.sh"
if [ "$RACH2_ARCH" != x86_64 ]; then
    echo "gnu: libxfce4windowing: refused: the rebuilt library is the x86-64 root's" >&2
    exit 1
fi
HERE="$GNU/libxfce4windowing"
ROOT="$GNU_OUT/libxfce4windowing"
WORK="$GNU_OUT/work/libxfce4windowing"

# stage DIR: check each package that debs.sha256 pins, in DIR, against its
# SHA-256, and unpack its data into ROOT.
stage()
{
    make -s -C "$REPO" build/tools/verify/sha256
    while read -r want deb; do
        case $want in '' | '#'*) continue ;; esac
        [ -f "$1/$deb" ] || {
            echo "gnu: libxfce4windowing: no $1/$deb; build it with make ARCH=x86_64 gnu-libxfce4windowing where the builder guest runs" >&2
            exit 1
        }
        got=$("$REPO/build/tools/verify/sha256" "$1/$deb" | awk '{print $1}')
        if [ "$got" != "$want" ]; then
            echo "gnu: libxfce4windowing: refused: $deb: sha256 $got, debs.sha256 has $want" >&2
            exit 1
        fi
        member=$(ar t "$1/$deb" | grep '^data\.tar\.') || {
            echo "gnu: libxfce4windowing: $deb has no data archive" >&2
            exit 1
        }
        case $member in
            *.xz) ar p "$1/$deb" "$member" | xz -dc | tar -x -f - -C "$ROOT" ;;
            *.zst) ar p "$1/$deb" "$member" | zstd -dc | tar -x -f - -C "$ROOT" ;;
            *) echo "gnu: libxfce4windowing: $deb: $member: not a data archive this script reads" >&2; exit 1 ;;
        esac
        echo "gnu: libxfce4windowing: staged $deb"
    done < "$HERE/debs.sha256"
}

rm -rf "$ROOT" "$WORK"
mkdir -p "$ROOT" "$WORK/debs"
if [ "${1:-}" = stage ]; then
    stage "${2:?usage: build_libxfce4windowing.sh stage DIR}"
    echo "gnu: libxfce4windowing: result: staged the verified package from $2"
    exit 0
fi
pins="$HERE/sources.txt"
dsc=$(asset xfw-dsc "$pins")
orig=$(asset xfw-orig "$pins")
debian=$(asset xfw-debian "$pins")
set -- -i "$dsc" -i "$orig" -i "$debian" -i "$HERE/series" -i "$HERE/build_libxfce4windowing.sh"
while read -r patch; do
    case $patch in '' | '#'*) continue ;; esac
    set -- "$@" -i "$HERE/$patch"
done < "$HERE/series"
ref="$REPO/tests/graphics/debian-ref/debian-ref.sh"
sh "$ref" prepare -n
echo "gnu: libxfce4windowing: building in the builder guest; the log is $WORK/build.log"
if ! sh "$ref" run -l -c "${GNU_XFW_CPUS:-2}" -m "${GNU_XFW_MIB:-4096}" -r "$WORK/guest.record" \
    "$@" -o "$WORK/libxfce4windowing.tar" 'sh /tmp/build_libxfce4windowing.sh guest' > "$WORK/build.log" 2>&1; then
    tail -n 40 "$WORK/build.log" >&2
    echo "gnu: libxfce4windowing: the build in the builder guest failed; the log is $WORK/build.log" >&2
    exit 1
fi
tar -x -f "$WORK/libxfce4windowing.tar" -C "$WORK/debs"
rm -f "$WORK/libxfce4windowing.tar"
stage "$WORK/debs"
echo "gnu: libxfce4windowing: result: $(grep '^libxfce4windowing: result: ' "$WORK/build.log" | sed 's/^libxfce4windowing: result: //')"
