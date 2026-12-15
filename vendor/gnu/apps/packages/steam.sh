# shellcheck shell=sh disable=SC2034 # fetch_agents.sh -l apps reads them
# steam, Valve's launcher of Steam for Linux, the store and library of games:
# Valve's own Debian package steam-launcher for amd64. Its /usr/bin/steam,
# bin_steam.sh, unpacks the bootstrap the package carries into the user's
# Steam directory and starts its steam.sh, which downloads the client and
# its runtimes from Valve and updates them at each start; the package itself
# holds no client. Valve signs its apt repository's InRelease, whose Packages
# for amd64 gives the package's SHA-256; the pin is that digest, which
# package_verify checks against the control file's name, version and
# architecture as well. The package is unpacked unmodified with dpkg-deb -x,
# its /lib under /usr as on trixie's merged /usr, and its libraries are
# steam.list's packages, which the desktops closure takes when GNU_APPS
# selects steam, and ../games/i386.list's, which the i386 layer takes.
#
# The stage adds two things of Rach2's own: /usr/bin/rach2-steam, which
# checks the data partition and puts the user's Steam directory there before
# it runs Valve's script, and a desktop entry of the same name as Valve's in
# /usr/share/rach2-desktop/applications, which the session's XDG_DATA_DIRS
# names first, whose commands run rach2-steam --dialog in place of
# /usr/bin/steam. Valve's entry is Valve's, unchanged.
#
# The package's maintainer scripts are not run. What they do is done as
# follows:
#
# * postinst reloads udev's rules and triggers the uinput and hidraw devices
#   and Valve's USB devices, for the controllers' rules the package adds. The
#   root's udev reads the rules when it starts, at each boot.
# * postinst writes an update-notifier entry where /var/lib/update-notifier
#   exists. The root has no update-notifier.
# * The dpkg-maintscript-helper calls remove the conffiles of releases
#   before 1.0.0.76, which no root has had.
VERSION=1.0.0.87
LICENSE="Steam Subscriber Agreement"
FILES="steam-launcher_${VERSION}_amd64.deb https://repo.steampowered.com/steam/archive/stable/steam-launcher_${VERSION}_amd64.deb sha256:765aba9a0ed339a50226ceb614fcc9879a991ba184098bc8de920efb12c714a4"
NOTICES="usr/share/doc/steam-launcher/copyright usr/share/doc/steam/steam_subscriber_agreement.txt.gz"

# The digest pins the bytes; the control file must also name the package,
# version and architecture the recipe stages, so that a pin copied to the
# wrong recipe fails.
package_verify()
{
    deb=$(fetched "steam-launcher_${VERSION}_amd64.deb")
    got=$(dpkg-deb -f "$deb" Package Version Architecture | tr '\n' ' ')
    if [ "$got" != "Package: steam-launcher Version: 1:$VERSION Architecture: amd64 " ]; then
        echo "gnu: apps: steam: refused: the control file gives [$got], not steam-launcher 1:$VERSION for amd64" >&2
        return 1
    fi
}

package_stage()
{
    deb=$(fetched "steam-launcher_${VERSION}_amd64.deb")
    dpkg-deb -x "$deb" "$SCRATCH/deb"
    # The root's /lib is a directory of its own, and its udev reads the
    # rules in /usr/lib/udev/rules.d, where trixie's /lib link puts them.
    mkdir -p "$1/usr/lib"
    cp -a "$SCRATCH/deb/lib/." "$1/usr/lib/"
    rm -rf "$SCRATCH/deb/lib"
    cp -a "$SCRATCH/deb/." "$1/"
    install -m 0755 "$GNU/apps/steam/rach2-steam" "$1/usr/bin/rach2-steam"
    mkdir -p "$1/usr/share/rach2-desktop/applications"
    sed -e 's|^Exec=/usr/bin/steam |Exec=/usr/bin/rach2-steam --dialog |' \
        -e 's|^Exec=/usr/bin/steam$|Exec=/usr/bin/rach2-steam --dialog|' \
        "$1/usr/share/applications/steam.desktop" > "$1/usr/share/rach2-desktop/applications/steam.desktop"
}

# The client needs a display, a network and the user's directory to run, so
# the build host checks what the package says of itself: the launcher's
# version, the bootstrap's steam.sh and client, and the entry that takes the
# place of Valve's, every command of which runs rach2-steam.
package_check()
{
    out=$(sed -n 's/^export STEAMSCRIPT_VERSION=//p' "$1/usr/lib/steam/bin_steam.sh")
    if [ "$out" != "$VERSION" ]; then
        echo "steam: /usr/lib/steam/bin_steam.sh gives version [$out], not $VERSION" >&2
        return 1
    fi
    for f in steam.sh ubuntu12_32/steam; do
        if ! tar -tJf "$1/usr/lib/steam/bootstraplinux_ubuntu12_32.tar.xz" "$f" > /dev/null 2>&1; then
            echo "steam: the bootstrap has no $f" >&2
            return 1
        fi
    done
    entry=$1/usr/share/rach2-desktop/applications/steam.desktop
    if [ "$(grep -c '^Exec=' "$entry")" != "$(grep -c '^Exec=/usr/bin/rach2-steam --dialog' "$entry")" ]; then
        echo "steam: an Exec line of $entry does not run rach2-steam --dialog" >&2
        return 1
    fi
    if [ ! -f "$1/usr/lib/udev/rules.d/60-steam-input.rules" ] || [ -e "$1/lib" ]; then
        echo "steam: the udev rules are not in /usr/lib/udev/rules.d alone" >&2
        return 1
    fi
}
