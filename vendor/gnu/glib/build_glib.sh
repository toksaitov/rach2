#!/bin/sh
#
# build_glib.sh: rebuild GLib's libgio from Debian's glib2.0 2.84.4 with
# failed-replace.patch, in the Debian 13 builder guest, for amd64 and i386.
#
# Usage: build_glib.sh
#        build_glib.sh guest ARCH...
#        build_glib.sh stage DIR
#
# On the host, the script fetches the source package that sources.txt pins,
# prepares the builder guest of tests/graphics/debian-ref if this clone has
# none, and boots it with the source, the patch and itself, which the guest
# runs as `build_glib.sh guest`. There the patch joins debian/patches, and
# dpkg-buildpackage builds the packages with Debian's own rules and flags, i386
# as a cross build. The profiles leave out the tests, the documents and the
# introspection data, which none of the library's code comes from. The
# changelog entry's date is fixed, so that a build gives the same bytes again.
#
# The host takes from each package only the library that the patch changes,
# checks it against `libs.sha256` and puts it in glib/ of the GNU build tree at
# its place in the root. The i686 tree has i386's, the x86-64 tree both, the
# second for its i386 layer. install_root.sh puts them in the place of
# Debian's. The libraries under the names libs.sha256 gives, the build's log
# and the guest's record are in work/glib. GNU_GLIB_CPUS and GNU_GLIB_MIB give
# the guest's processors and memory, 2 and 4096, a light guest.
#
# `stage DIR` boots no guest: it takes the libraries from DIR, for a host where
# the builder guest does not run, which is given what a build made.
#

set -e

VERSION=2.84.4-3~deb13u5
LIB=libgio-2.0.so.0.8400.4
# The changelog entry's date, which every rebuild of VERSION keeps.
DATE='Sat, 26 Dec 2026 00:00:00 +0600'

if [ "${1:-}" = guest ]; then
    shift
    set -u
    say()
    {
        echo "glib: $*"
    }
    # The build path is fixed, since the package's debug links include it.
    work=/var/tmp/glib
    DEB_BUILD_PROFILES='nocheck nodoc nogir noinsttest noudeb'
    DEB_BUILD_OPTIONS="parallel=$(nproc) nocheck nodoc"
    export DEB_BUILD_PROFILES DEB_BUILD_OPTIONS
    mkdir -p /tmp/glib-out
    for arch in "$@"; do
        rm -rf "$work"
        mkdir -p "$work"
        cd "$work"
        dpkg-source -x "/tmp/glib2.0_$VERSION.dsc" src
        cd src
        cp /tmp/failed-replace.patch debian/patches/
        echo failed-replace.patch >> debian/patches/series
        patch -s -p1 < debian/patches/failed-replace.patch
        {
            echo "glib2.0 ($VERSION+rach2.1) trixie; urgency=medium"
            echo
            echo "  * Rach2's rebuild with failed-replace.patch."
            echo
            # The trailer opens with a space and two hyphens (deb-changelog(5)).
            printf ' %s Rach2 <rach2@localhost>  %s\n' '-''-' "$DATE"
            echo
            cat debian/changelog
        } > debian/changelog.new
        mv debian/changelog.new debian/changelog
        # The profiles leave out the tests' package, and this their programs.
        sed -i 's/^DEB_CONFIGURE_EXTRA_FLAGS =$/& -Dtests=false/' debian/rules
        grep -q -e -Dtests=false debian/rules
        say "$arch: installing the build dependencies"
        [ "$arch" = "$(dpkg --print-architecture)" ] || {
            sudo dpkg --add-architecture "$arch"
            sudo apt-get -q update
            # dpkg-shlibdeps looks for GCC's libatomic among the target's own.
            sudo DEBIAN_FRONTEND=noninteractive apt-get -q -y install \
                "crossbuild-essential-$arch" "libatomic1:$arch"
            export DEB_BUILD_PROFILES="$DEB_BUILD_PROFILES cross"
        }
        sudo DEBIAN_FRONTEND=noninteractive apt-get -q -y build-dep \
            --host-architecture "$arch" -P "$(echo "$DEB_BUILD_PROFILES" | tr ' ' ',')" ./
        say "$arch: building $VERSION"
        dpkg-buildpackage -B -a "$arch" -uc -us
        dpkg-deb -x "$work/libglib2.0-0t64_$VERSION+rach2.1_$arch.deb" "$work/deb"
        cp "$work/deb/usr/lib/$(dpkg-architecture -a "$arch" -qDEB_HOST_MULTIARCH)/$LIB" \
            "/tmp/glib-out/$LIB.$arch"
    done
    (cd /tmp/glib-out && sha256sum "$LIB".* | sed 's/^/glib: sha256: /')
    tar -c -f /tmp/glib.tar -C /tmp/glib-out .
    say "result: built $VERSION for $*"
    exit 0
fi

GNU=$(cd "$(dirname "$0")/.." && pwd)
# shellcheck disable=SC2034 # arch.sh and fetch_asset.sh read REPO
REPO=$(cd "$GNU/../.." && pwd)
. "$GNU/arch.sh"
. "$GNU/debian/fetch_asset.sh"
HERE="$GNU/glib"
ROOT="$GNU_OUT/glib"
WORK="$GNU_OUT/work/glib"
archs=i386
[ "$RACH2_ARCH" != x86_64 ] || archs="amd64 i386"

# stage DIR: check the library of each architecture in DIR against
# libs.sha256, and put it into ROOT.
stage()
{
    make -s -C "$REPO" build/tools/verify/sha256
    for arch in $archs; do
        file="$1/$LIB.$arch"
        [ -f "$file" ] || {
            echo "gnu: glib: no $file; build it with make gnu-glib where the builder guest runs" >&2
            exit 1
        }
        want=$(awk -v f="$LIB.$arch" '$2 == f { print $1 }' "$HERE/libs.sha256")
        got=$("$REPO/build/tools/verify/sha256" "$file" | awk '{print $1}')
        if [ "$got" != "$want" ]; then
            echo "gnu: glib: refused: $LIB.$arch: sha256 $got, libs.sha256 has $want" >&2
            exit 1
        fi
        dir=usr/lib/x86_64-linux-gnu
        [ "$arch" = amd64 ] || dir=usr/lib/i386-linux-gnu
        mkdir -p "$ROOT/$dir"
        cp "$file" "$ROOT/$dir/$LIB"
        chmod 0644 "$ROOT/$dir/$LIB"
        echo "gnu: glib: staged $dir/$LIB"
    done
}

rm -rf "$ROOT" "$WORK"
mkdir -p "$ROOT" "$WORK/libs"
if [ "${1:-}" = stage ]; then
    stage "${2:?usage: build_glib.sh stage DIR}"
    exit 0
fi
set --
for pin in glib-dsc glib-orig glib-unicode glib-debian; do
    file=$(asset "$pin" "$HERE/sources.txt")
    set -- "$@" -i "$file"
done
ref="$REPO/tests/graphics/debian-ref/debian-ref.sh"
sh "$ref" prepare -n
echo "gnu: glib: building in the builder guest; the log is $WORK/build.log"
if ! sh "$ref" run -l -c "${GNU_GLIB_CPUS:-2}" -m "${GNU_GLIB_MIB:-4096}" -r "$WORK/guest.record" \
    "$@" -i "$HERE/failed-replace.patch" -i "$HERE/build_glib.sh" -o "$WORK/glib.tar" \
    "sh /tmp/build_glib.sh guest $archs" > "$WORK/build.log" 2>&1; then
    tail -n 40 "$WORK/build.log" >&2
    echo "gnu: glib: the build in the builder guest failed; the log is $WORK/build.log" >&2
    exit 1
fi
tar -x -f "$WORK/glib.tar" -C "$WORK/libs"
rm -f "$WORK/glib.tar"
stage "$WORK/libs"
echo "gnu: glib: result: $(sed -n 's/^glib: result: //p' "$WORK/build.log")"
