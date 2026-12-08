# shellcheck shell=sh disable=SC2034 # the apps fetcher reads the variables
# zoom, Zoom Workplace for Linux, Zoom's client for meetings, chat and screen
# sharing; a Qt 6 program with its own Qt, FFmpeg and an embedded Chromium
# (CEF) under /opt/zoom, Zoom's own Debian package for amd64. Zoom signs no
# file of the release and publishes no digest: the pin is the SHA-256 of the
# package as the plan measured it at Zoom's address for 7.2.5.6661, which
# package_verify checks against the control file's name and version as well.
# The package is unpacked unmodified with dpkg-deb -x, and its Depends are
# zoom.list's packages, which the desktops closure takes when GNU_APPS
# selects zoom. Zoom publishes no license file; its control file's License
# reads "see https://www.zoom.us/", and the client is used under Zoom's Terms
# of Service, which the stage's /usr/share/doc/zoom/copyright names.
#
# Zoom's postinst does three things, which the stage and the root do as
# follows:
#
# * update-mime-database and update-desktop-database index the package's
#   MIME type and its desktop entry's scheme handlers among every package's.
#   install_root.sh runs both over the whole root once every part is in it,
#   since an index of one stage would be wrong for the root.
# * chrome_sandbox is made set-uid root, for a Chromium that cannot make a
#   user namespace. Rach2 makes one for every account, so CEF takes its
#   namespace sandbox as Debian's Chromium does, and the image's set-id guard
#   refuses a set-id file its manifest does not declare: the helper keeps
#   the mode 0755 the package gives it.
# * An AppArmor profile is written only where /etc/apparmor.d/abi/4.0
#   exists. Rach2 has no AppArmor, so there is none.
VERSION=7.2.5.6661
LICENSE="Zoom Terms of Service"
FILES="zoom_amd64-$VERSION.deb https://cdn.zoom.us/prod/$VERSION/zoom_amd64.deb sha256:5cd7b9f1e6dc7226a44193df23d0664790496e8267f26152b0cbbd5888025444"
NOTICES=usr/share/doc/zoom/copyright

# The digest pins the bytes; the control file must also name the package and
# version the recipe stages, so that a pin copied to the wrong recipe fails.
package_verify()
{
    deb=$(fetched "zoom_amd64-$VERSION.deb")
    got=$(dpkg-deb -f "$deb" Package Version Architecture | tr '\n' ' ')
    if [ "$got" != "Package: zoom Version: $VERSION Architecture: amd64 " ]; then
        echo "gnu: apps: zoom: refused: the control file gives [$got], not zoom $VERSION for amd64" >&2
        return 1
    fi
}

package_stage()
{
    deb=$(fetched "zoom_amd64-$VERSION.deb")
    dpkg-deb -x "$deb" "$1"
    cat > "$1/usr/share/doc/zoom/copyright" <<EOF
Zoom Workplace $VERSION, /opt/zoom, is the software of Zoom Communications,
Inc., installed unmodified from Zoom's package zoom_amd64.deb. The package
gives no license file; its control file's License field reads
"see https://www.zoom.us/". Its use is governed by Zoom's Terms of Service:

    https://www.zoom.com/en/trust/terms/
EOF
}

# The client needs a display and the desktop session to run, so the build
# host checks what the package says of itself: the version file the image's
# check reads too, and the two programs the plan's library check names.
package_check()
{
    out=$(cat "$1/opt/zoom/version.txt")
    if [ "$out" != "$VERSION" ]; then
        echo "zoom: /opt/zoom/version.txt reads [$out], not $VERSION" >&2
        return 1
    fi
    for f in opt/zoom/zoom opt/zoom/ZoomWebviewHost opt/zoom/ZoomLauncher; do
        if [ ! -f "$1/$f" ] || [ ! -x "$1/$f" ]; then
            echo "zoom: the stage has no executable /$f" >&2
            return 1
        fi
    done
}
