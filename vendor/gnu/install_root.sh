#!/usr/bin/env sh

#
# install_root.sh: install the GNU system over a staged root.
#
# Usage: install_root.sh TREE
#
# tools/image/mkext2.sh runs this over the tree it staged from
# krffs/manifests/os-real-gnu.manifest, before it formats the volume, so that
# the image is the os-real system with the GNU system installed over it, laid
# out as a Debian system is. From the GNU layer's build tree for the
# architecture RACH2_ARCH names (vendor/gnu/arch.sh) it copies in:
#
#   root      glibc's runtime, with its loader at /lib/ld-linux.so.2 on i686
#             and /lib64/ld-linux-x86-64.so.2 on x86-64, and the ports under
#             /usr, with their files in /etc
#   native    GCC and binutils
#   gdb       GDB and gdbserver
#   js        the SpiderMonkey shell
#   debian    the desktop closure, including chromium-headless-shell and
#             the Python interpreter selected by /usr/bin/python3
#   venus     Mesa 26.1.6's Venus driver, in place of the closure's Mesa
#             25.0.7 Venus driver
#   i386      the i386 layer, when GNU_I386 is 1, on x86-64: the Multi-Arch
#             `same` packages of debian/i386 and the i386 Venus driver of
#             venus-i386, with /lib/ld-linux.so.2, as dpkg installs a second
#             architecture, and vulkan-tools' i386 vulkaninfo as
#             /usr/bin/vulkaninfo.i386-linux-gnu
#   proton    GE-Proton under /opt/proton, on x86-64
#   webgl     the pinned conformance suite under /usr/share/webgl
#   igt       IGT's tests under /usr/libexec/igt-gpu-tools and its runner,
#             when GNU_IGT is 1, on x86-64
#   vk-gl-cts VK-GL-CTS 1.4.1.1 and 1.4.7.1 under /opt/vk-gl-cts-VERSION,
#             when GNU_VK_GL_CTS is 1, on x86-64
#   va        the video layer's Debian closure, libva, Intel's i965 VA
#             driver and vainfo (debian/Readme.md)
#   games     the games layer's Debian closure, which games/install_games.sh
#             installs (games/Readme.md), on x86-64 /usr/bin/rach2-game,
#             /usr/bin/crysis.sh with /usr/share/rach2/crysis, umu-launcher
#             and the Steam Linux Runtime's archive under /opt/umu, and, when
#             GNU_WESTON is 1, on x86-64, the rebuilt Weston of weston/ in
#             place of the desktop closure's
#   kvm       Debian's QEMU and the tests under /opt/kvm-unit-tests and
#             /opt/kvm-selftests, which kvm/install_kvm.sh installs on x86-64
#             (kvm/Readme.md), and /usr/sbin/ivshmemd, the ivshmem server of
#             the GPU test bed (bed/shm/Readme.md), built here
#   agents    the packages of the agents layer that GNU_AGENTS lists, each as
#             fetch_agents.sh staged it, on x86-64 only
#   desktops  the desktops layer's Debian closure that GNU_DESKTOPS names,
#             debian/desktops or another closure of that layer, after the
#             video layer's, and, when GNU_PORTAL_WLR is 1, on x86-64, the
#             rebuilt xdg-desktop-portal-wlr of portal-wlr/ in place of the
#             closure's, and when GNU_XFW is 1 the rebuilt libxfce4windowing
#             of libxfce4windowing/ in the same way
#   glib      libgio with the repair of a failed save, when GNU_GLIB is 1, in
#             place of Debian's, the i386 layer's too
#   apps      the packages of the apps layer that GNU_APPS lists, each staged
#             in apps/NAME as the agents' are, on x86-64 only
#
# From this directory it installs the desktop service's files: the four of
# desktop/ that it names, the tree desktop/root/, and each desktop of
# desktops/ (desktops/Readme.md): its session entry, desktops/NAME/session/
# SESSION.desktop, into /usr/share/wayland-sessions, or a file
# desktops/NAME/session naming a session entry Debian's packages installed,
# and its tree desktops/NAME/root/; then, when GNU_APPS names a package,
# apps/root/. Once every tree is in, it runs each desktop's
# desktops/NAME/install.sh, which makes the desktop's files that derive from
# what the root's packages installed, with the tree's path.
# It writes /usr/share/rach2/desktops/NAME, the line naming the desktop's
# session entry, for each desktop, and the image's choices of the desktop
# rach2-desktop starts, GNU_DESKTOP_DEFAULT, and of whether a boot starts it,
# GNU_DESKTOP_AUTOSTART (0 or 1), as /usr/share/rach2/desktop-default and
# desktop-autostart; mk/gnu-image.mk sets both.
#
# It builds the framed WebSocket fixture as /etude-wsclient and the
# testbed's vtest relay as /usr/bin/vtestrelay with the layer's compiler.
# Then it makes /usr/local and its directories, links
# /usr/bin/chromium-headless-shell, in place of Debian's script, to the
# browser, and links /bin/bash, /bin/sh, /bin/apropos, /bin/whatis,
# /usr/bin/cc, /usr/bin/vi, /bin/mkfs.ext2, /sbin/fsck.ext2, those of ext3 and
# ext4, /sbin/e2label,
# /etc/mtab and /run, links each BusyBox applet that no file of the path
# provides, gives each program of /bin and /usr/bin its name in the other, and
# of /sbin and /usr/sbin, puts the CA bundle in /etc/ssl and links Debian's
# OpenSSL directory, /usr/lib/ssl, into it, puts /etc/services,
# /etc/protocols, /etc/networks, /etc/localtime and /etc/timezone in place,
# compiles the console's terminfo entry, rach2.ti, checks that ncurses's
# database has term's xterm-256color, renders the ports' manual pages with
# render_man.sh, writes glibc's iconv module cache, gives every node its
# owner's write permission, takes the set-id bit off OpenSSH's ssh-keysign,
# sets the modes of the ports that are narrower than the store keeps, gives
# /etc/shadow a locked line for each system account of /etc/passwd, and has
# the root's own ldconfig write /etc/ld.so.cache from the /etc/ld.so.conf
# the manifest staged. A file the tree already has is refused rather than
# replaced, so that what the manifest staged is what the image has; the two
# files replaced and the one added to are named where they are, and /bin/sh,
# which the manifest does not stage, is a name of bash's file.
#

set -e

DIR="$(cd "$(dirname "$0")" && pwd)"
# shellcheck disable=SC2034 # arch.sh reads it
REPO="$(cd "$DIR/../.." && pwd)"
. "$DIR/arch.sh"
OUT="$GNU_OUT"
DEBIAN="$OUT/work/debian/desktop"

# Libraries and programs already supplied by the GNU ports or image manifest
# are kept out of Debian's search directory, which /etc/ld.so.conf puts
# before /usr/lib, so that Debian's copies there do not replace the ports'
# for every program: libcurl.so.4 of curl 8.14.1 the curl port's 8.22.0, and
# libnl 3.7 the 3.12 that wpa_supplicant was built against. Distinct sonames
# (OpenSSL 3, FFmpeg 7 and Python 3.13) stay beside the ports' newer ABI
# versions.
SKIP="libc6 libgcc-s1 libstdc++6 libatomic1 libgomp1 zlib1g liblzma5 libpcre2-8-0
libmount1 libblkid1 libuuid1 libsmartcols1 libfdisk1 libffi8 libsqlite3-0 libbz2-1.0
libzstd1 libcrypt1 libcap2 libcap2-bin libevent-2.1-7t64 libgcrypt20 libgpg-error0
libcurl4t64 libssh2-1t64
libreadline8t64 libncurses6 libncursesw6 libbrotli1 gcc-14-base debconf
lsb-base sysvinit-utils base-files dpkg debianutils init-system-helpers systemd
systemd-sysv dbus-user-session gawk mount procps tar tzdata netbase python3
python3-minimal libpython3-stdlib readline-common libpam-modules
libpam-modules-bin libpam-runtime libnl-3-200 libnl-genl-3-200 libnl-route-3-200"

TREE="$1"
if [ -z "$TREE" ] || [ ! -d "$TREE" ]; then
    echo "usage: install_root.sh TREE" >&2
    exit 2
fi
for part in root native gdb js debian/desktop venus proton webgl; do
    if [ ! -d "$OUT/$part" ]; then
        echo "gnu: install: no $OUT/$part; run make gnu-ports gnu-native gnu-gdb gnu-js gnu-desktop gnu-venus gnu-proton gnu-webgl" >&2
        exit 1
    fi
done
if [ ! -f "$DEBIAN/closure.txt" ]; then
    echo "gnu: install: no $DEBIAN/closure.txt; run make gnu-desktop" >&2
    exit 1
fi
if [ "${GNU_IGT:-}" = 1 ] && [ ! -d "$OUT/igt" ]; then
    echo "gnu: install: no $OUT/igt; run make ARCH=x86_64 gnu-igt" >&2
    exit 1
fi
if [ "${GNU_I386:-}" = 1 ]; then
    if [ "$RACH2_ARCH" != x86_64 ]; then
        echo "gnu: install: the i386 layer is the x86-64 root's" >&2
        exit 1
    fi
    if [ ! -f "$OUT/work/debian/i386/multiarch.txt" ] || [ ! -d "$OUT/venus-i386" ]; then
        echo "gnu: install: no i386 layer in $OUT; run make ARCH=x86_64 gnu-i386" >&2
        exit 1
    fi
fi
if [ "${GNU_WESTON:-}" = 1 ] && [ ! -d "$OUT/weston" ]; then
    echo "gnu: install: no $OUT/weston; run make ARCH=x86_64 gnu-weston" >&2
    exit 1
fi
if [ "${GNU_PORTAL_WLR:-}" = 1 ] && [ ! -d "$OUT/portal-wlr" ]; then
    echo "gnu: install: no $OUT/portal-wlr; run make ARCH=x86_64 gnu-portal-wlr" >&2
    exit 1
fi
if [ "${GNU_XFW:-}" = 1 ] && [ ! -d "$OUT/libxfce4windowing" ]; then
    echo "gnu: install: no $OUT/libxfce4windowing; run make ARCH=x86_64 gnu-libxfce4windowing" >&2
    exit 1
fi
if [ "${GNU_GLIB:-}" = 1 ] && [ ! -d "$OUT/glib" ]; then
    echo "gnu: install: no $OUT/glib; run make ARCH=$RACH2_ARCH gnu-glib" >&2
    exit 1
fi
if [ "${GNU_VK_GL_CTS:-}" = 1 ] && [ ! -d "$OUT/vk-gl-cts" ]; then
    echo "gnu: install: no $OUT/vk-gl-cts; run make ARCH=x86_64 gnu-vk-gl-cts" >&2
    exit 1
fi
for name in ${GNU_AGENTS:-}; do
    if [ "$RACH2_ARCH" != x86_64 ]; then
        echo "gnu: install: the agents layer's packages are for x86-64 only" >&2
        exit 1
    fi
    if [ ! -d "$OUT/agents/$name" ]; then
        echo "gnu: install: no $OUT/agents/$name; run make ARCH=x86_64 GNU_AGENTS=$name gnu-agents" >&2
        exit 1
    fi
done
case ${GNU_DESKTOPS:-} in
    '' | desktops | desktops-*) ;;
    *)
        echo "gnu: install: GNU_DESKTOPS='$GNU_DESKTOPS': not a closure of the desktops layer" >&2
        exit 1
        ;;
esac
if [ -n "${GNU_DESKTOPS:-}" ] && [ ! -f "$OUT/work/debian/$GNU_DESKTOPS/closure.txt" ]; then
    echo "gnu: install: no $GNU_DESKTOPS closure in $OUT; run make gnu-desktops" >&2
    exit 1
fi
for name in ${GNU_APPS:-}; do
    if [ "$RACH2_ARCH" != x86_64 ]; then
        echo "gnu: install: the apps layer's packages are for x86-64 only" >&2
        exit 1
    fi
    if [ ! -d "$OUT/apps/$name" ]; then
        echo "gnu: install: no $OUT/apps/$name; run make ARCH=x86_64 GNU_APPS=$name gnu-apps" >&2
        exit 1
    fi
done
case ${GNU_DESKTOP_DEFAULT:-} in
    '' | *[!a-z0-9-]* | -*)
        echo "gnu: install: GNU_DESKTOP_DEFAULT='${GNU_DESKTOP_DEFAULT:-}': not a desktop's name" >&2
        exit 1
        ;;
esac
case ${GNU_DESKTOP_AUTOSTART:-} in
    0 | 1) ;;
    *)
        echo "gnu: install: GNU_DESKTOP_AUTOSTART='${GNU_DESKTOP_AUTOSTART:-}': not 0 or 1" >&2
        exit 1
        ;;
esac

WORK="$(mktemp -d "$TREE.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT INT TERM

# skipped NAME: whether the package NAME is one of SKIP.
skipped()
{
    for s in $SKIP; do
        [ "$s" = "$1" ] && return 0
    done
    return 1
}

# nodes DIR: every path under DIR that is not a directory, sorted.
nodes()
{
    (cd "$1" && find . ! -type d) | LC_ALL=C sort
}

# fresh LIST: fail when a path of the sorted LIST is already in the tree.
fresh()
{
    nodes "$TREE" > "$WORK/have"
    LC_ALL=C comm -12 "$WORK/have" "$1" > "$WORK/both"
    if [ -s "$WORK/both" ]; then
        echo "gnu: install: these would replace files the root already has:" >&2
        head -n 20 "$WORK/both" >&2
        exit 1
    fi
}

# shared LIST: take out of the sorted LIST each path the tree already has
# with the same contents, or as a link to the same target, as dpkg lets two
# architectures' packages share a file, and fail when the tree has one with
# other contents. The paths taken out are added to WORK/shared.
shared()
{
    nodes "$TREE" > "$WORK/have"
    LC_ALL=C comm -12 "$WORK/have" "$1" > "$WORK/both"
    : > "$WORK/differ"
    while IFS= read -r p; do
        if [ -L "$TREE/$p" ] || [ -L "$SHARED_FROM/$p" ]; then
            [ -L "$TREE/$p" ] && [ -L "$SHARED_FROM/$p" ] &&
                [ "$(readlink "$TREE/$p")" = "$(readlink "$SHARED_FROM/$p")" ] && continue
        elif cmp -s "$TREE/$p" "$SHARED_FROM/$p"; then
            continue
        fi
        printf '%s\n' "$p" >> "$WORK/differ"
    done < "$WORK/both"
    if [ -s "$WORK/differ" ]; then
        echo "gnu: install: these would replace files the root has with others:" >&2
        head -n 20 "$WORK/differ" >&2
        exit 1
    fi
    cat "$WORK/both" >> "$WORK/shared"
    LC_ALL=C comm -23 "$1" "$WORK/both" > "$WORK/unshared"
    mv "$WORK/unshared" "$1"
}

# writable: give the owner write permission on every node of the tree. A
# part that comes from the host's store of step outputs is read-only, and the
# volume must not depend on where the layer was built, so every node is
# root's to write, whatever mode the build gave it, and the few narrower
# modes are set below.
writable()
{
    chmod -R u+w "$TREE"
}

# install_part PART [shared]: copy PART of the build tree over the tree. The
# Info directory index lists only the manuals of the part that wrote it, so
# none is kept, as build_port.sh keeps none. With `shared`, a file the tree
# has with the same contents is left as it is (shared above).
install_part()
{
    nodes "$OUT/$1" > "$WORK/new"
    if [ "${2:-}" = shared ]; then
        SHARED_FROM="$OUT/$1"
        shared "$WORK/new"
    fi
    fresh "$WORK/new"
    cp -a "$OUT/$1/." "$TREE/"
    writable
    rm -f "$TREE/usr/share/info/dir"
    echo "gnu: install: $1: $(wc -l < "$WORK/new" | tr -d ' ') files"
}

install_part root
if [ "${GNU_TEST_PRODUCTS:-}" = 1 ]; then
    # The manifest assigns this disk-backed workspace to the test account.
    mkdir -p "$TREE/host-work"
    chmod 0700 "$TREE/host-work"
    # The cases unpack the rest of the products here (mk/gnu-image.mk).
    mkdir "$TREE/host-products"
    make --no-print-directory -C "$REPO" -f tests/cases/host/products.mk \
        CC="$OUT/cross/bin/$GNU_TARGET-gcc --sysroot=$OUT/root" \
        PREFIX="$TREE/host-products" "$TREE/host-products/fstool"
    # Install only the isolated helper tools, without changing root/.
    for tool in mkfs.exfat fsck.exfat; do
        test -x "$OUT/fstools/usr/sbin/$tool"
        cp "$OUT/fstools/usr/sbin/$tool" "$TREE/usr/sbin/$tool"
    done
    # Independent filesystem commands are required prepared inputs.
    for tool in mkfs.exfat fsck.exfat fsck.fat; do
        test -x "$TREE/usr/sbin/$tool"
    done
    test -x "$TREE/host-products/fstool"
    writable
fi
# Build the framed WebSocket fixture against the same TLS libraries as the
# guest tools. This happens in the GNU build environment on every host.
make --no-print-directory -C "$REPO" -f tests/cases/host/products.mk \
    CC="$OUT/cross/bin/$GNU_TARGET-gcc --sysroot=$OUT/root" \
    PREFIX="$TREE" "$TREE/etude-wsclient"
# The testbed's vtest relay (bed/Readme.md), with the same compiler.
"$OUT/cross/bin/$GNU_TARGET-gcc" --sysroot="$OUT/root" -O2 -o "$TREE/usr/bin/vtestrelay" "$REPO/bed/vtestrelay.c"
# The runtime's libstdc++.so.6 is a copy of the cross compiler's library,
# and the native compiler has the same library of the same GCC with the links
# and archives a link against it needs, so its copy replaces the runtime's.
rm -f "$TREE/usr/lib/libstdc++.so.6"
install_part native
install_part gdb
install_part js
if [ "${GNU_TEST_PRODUCTS:-}" = 1 ]; then
    cp -a "$OUT/sanitizers/root/." "$TREE/"
    writable
fi

# install_debian LAYER: copy a named closure, refusing replaced root files.
# Of the i386 layer it takes the packages multiarch.txt calls `same`, whose
# files under /usr/share the amd64 packages of the same version may have too
# (shared above), less the Venus driver of Mesa 25.0.7 and its ICD, which
# venus-i386 replaces, as venus replaces amd64's; of any other layer, those
# SKIP does not name and no earlier such layer installed. A package an earlier
# layer of the build's architecture installed is left out of a later one when
# its version is the same and refused when it is not; WORK/debian.packages
# lists each package and version those layers installed. A later layer's
# package that the i386 layer installed at the same version, which
# WORK/i386.packages lists, shares its files with it as above.
install_debian()
{
    meta="$OUT/work/debian/$1"
    stage="$OUT/debian/$1"
    if [ ! -f "$meta/closure.txt" ] || [ ! -d "$stage" ]; then
        echo "gnu: install: no $1 closure in $OUT; run its make target" >&2
        exit 1
    fi
    : > "$WORK/shared"
    # Each package's list is the listing of its unpack, where /bin, /lib
    # and /sbin were links into /usr, as trixie has them; here
    # they are directories of the musl system, so those paths are taken under
    # /usr, where the unpack put their files. The archive is written whole
    # before it is read, so a failed write stops the install. Its list
    # has each directory's whole contents right after it, sorted with the slash
    # below every other byte, since tar gives a directory its mode once it has
    # left it, and a mode from the store has no write permission.
    : > "$WORK/debian"
    : > "$WORK/debian.same"
    touch "$WORK/debian.packages" "$WORK/i386.packages"
    while read -r name version _; do
        if [ "$1" = i386 ]; then
            [ "$(awk -v n="$name" '$1 == n { print $2 }' "$meta/multiarch.txt")" = same ] || continue
            echo "$name $version" >> "$WORK/i386.packages"
        else
            skipped "$name" && continue
            had=$(awk -v n="$name" '$1 == n { print $2 }' "$WORK/debian.packages")
            if [ -n "$had" ]; then
                [ "$had" = "$version" ] && continue
                echo "gnu: install: refused: the $1 closure has $name $version, where an earlier layer installed $had" >&2
                exit 1
            fi
            echo "$name $version" >> "$WORK/debian.packages"
        fi
        sed -e 's|^\./bin/|./usr/bin/|' -e 's|^\./lib/|./usr/lib/|' \
            -e 's|^\./sbin/|./usr/sbin/|' -e 's|/$||' "$meta/files/$name" > "$WORK/package"
        cat "$WORK/package" >> "$WORK/debian"
        if [ "$1" != i386 ] && grep -qxF "$name $version" "$WORK/i386.packages"; then
            cat "$WORK/package" >> "$WORK/debian.same"
        fi
    done < "$meta/closure.txt"
    grep -v '^\.$' "$WORK/debian" | LC_ALL=C sort -u > "$WORK/debian.list"
    nodes "$stage" > "$WORK/debian.have"
    LC_ALL=C comm -12 "$WORK/debian.list" "$WORK/debian.have" > "$WORK/new"
    if [ "$1" = i386 ]; then
        printf '%s\n' ./usr/lib/i386-linux-gnu/libvulkan_virtio.so \
            ./usr/share/vulkan/icd.d/virtio_icd.json > "$WORK/venus25"
        if [ "$(LC_ALL=C comm -12 "$WORK/new" "$WORK/venus25" | wc -l)" -ne 2 ]; then
            echo "gnu: install: refused: the i386 closure lacks the Venus files venus-i386 replaces" >&2
            exit 1
        fi
        LC_ALL=C comm -23 "$WORK/new" "$WORK/venus25" > "$WORK/new.i386"
        mv "$WORK/new.i386" "$WORK/new"
        SHARED_FROM="$stage"
        shared "$WORK/new"
        cat "$WORK/venus25" >> "$WORK/shared"
        LC_ALL=C sort -o "$WORK/shared" "$WORK/shared"
        LC_ALL=C comm -23 "$WORK/debian.list" "$WORK/shared" > "$WORK/debian.keep"
        mv "$WORK/debian.keep" "$WORK/debian.list"
    elif [ -s "$WORK/debian.same" ]; then
        # A package the i386 layer has at the same version is Multi-Arch:
        # same, and dpkg lets its two architectures share a file of equal
        # contents, such as its /usr/share/doc.
        LC_ALL=C sort -u "$WORK/debian.same" | LC_ALL=C comm -12 - "$WORK/new" > "$WORK/same"
        SHARED_FROM="$stage"
        shared "$WORK/same"
        LC_ALL=C sort -o "$WORK/shared" "$WORK/shared"
        LC_ALL=C comm -23 "$WORK/new" "$WORK/shared" > "$WORK/new.same"
        mv "$WORK/new.same" "$WORK/new"
        LC_ALL=C comm -23 "$WORK/debian.list" "$WORK/shared" > "$WORK/debian.keep"
        mv "$WORK/debian.keep" "$WORK/debian.list"
    fi
    fresh "$WORK/new"
    tr / '\001' < "$WORK/debian.list" | LC_ALL=C sort | tr '\001' / > "$WORK/debian.order"
    tar -cf "$WORK/debian.tar" -C "$stage" --no-recursion -T "$WORK/debian.order"
    tar -xpf "$WORK/debian.tar" -C "$TREE"
    writable
    echo "gnu: install: $1: $(wc -l < "$WORK/new" | tr -d ' ') files"

}

install_debian desktop

# Debian's scripts import extensions built for its Python. Give them the
# same interpreter for shebangs and for a python3 started by a shell.
debian_python=$(readlink "$OUT/debian/desktop/usr/bin/python3")
if [ -z "$debian_python" ] || [ ! -x "$TREE/usr/bin/$debian_python" ] ||
    [ ! -L "$TREE/usr/bin/python3" ]; then
    echo "gnu: install: refused: need Debian's python3 and the port's python3 link" >&2
    exit 1
fi
ln -sfn "$debian_python" "$TREE/usr/bin/python3"
# The manual's python3 alias points to Debian's page.
rm -f "$TREE/usr/share/man/man1/python3.1"
install_debian va
if [ -n "${GNU_DESKTOPS:-}" ]; then
    install_debian "$GNU_DESKTOPS"
fi

# The rebuilt packages of the desktops (portal-wlr/Readme.md and
# libxfce4windowing/Readme.md): every file the desktops closure's package
# installed goes, and the package built from the same source with Rach2's
# patches comes in whole. A closure without the package has nothing to
# replace.
# rebuilt PACKAGE VERSION PART: replace the closure's PACKAGE, which must be
# VERSION, with the stage PART.
rebuilt()
{
    have=$(awk -v p="$1" '$1 == p { print $2 }' "$OUT/work/debian/$GNU_DESKTOPS/closure.txt")
    case $have in
        '') echo "gnu: install: $3: the $GNU_DESKTOPS closure has no $1; nothing replaced" ;;
        "$2")
            while read -r path; do
                f="$TREE/$(printf '%s\n' "${path#./}" | sed -e 's|^bin/|usr/bin/|' -e 's|^lib/|usr/lib/|' -e 's|^sbin/|usr/sbin/|')"
                if [ -L "$f" ] || [ -f "$f" ]; then
                    rm "$f"
                fi
            done < "$OUT/work/debian/$GNU_DESKTOPS/files/$1"
            install_part "$3"
            ;;
        *)
            echo "gnu: install: refused: the $GNU_DESKTOPS closure has $1 $have; $3/ is rebuilt from $2" >&2
            exit 1
            ;;
    esac
}
if [ "${GNU_PORTAL_WLR:-}" = 1 ] && [ -n "${GNU_DESKTOPS:-}" ]; then
    rebuilt xdg-desktop-portal-wlr 0.7.1-2 portal-wlr
fi
if [ "${GNU_XFW:-}" = 1 ] && [ -n "${GNU_DESKTOPS:-}" ]; then
    rebuilt libxfce4windowing-0-0 4.20.2-1 libxfce4windowing
fi

# Debian's /usr/bin/chromium-headless-shell is a shell script that runs the
# browser as its child, so a signal to the process a caller started reaches
# only the shell, and the browser is left running. A link starts the browser
# as that process; the browser finds its data beside /proc/self/exe, which
# names the file in /usr/lib/chromium.
if [ ! -x "$TREE/usr/lib/chromium/chromium-headless-shell" ] ||
    ! grep -q '^/usr/lib/chromium/chromium-headless-shell "\$@"$' \
        "$TREE/usr/bin/chromium-headless-shell"; then
    echo "gnu: install: refused: /usr/bin/chromium-headless-shell is not the launcher this script replaces" >&2
    exit 1
fi
rm "$TREE/usr/bin/chromium-headless-shell"
ln -s ../lib/chromium/chromium-headless-shell "$TREE/usr/bin/chromium-headless-shell"

# The loader lists Venus from Mesa 26.1.6 and every other driver from the
# closure's 25.0.7 (Readme, Venus): 25.0.7's Venus ICD and library go, and
# the venus part, whose ICD names its library by path, comes in. The driver's
# libraries must all be in the root, since nothing resolved them against it.
for f in "usr/share/vulkan/icd.d/virtio_icd.json" "usr/lib/$GNU_MULTIARCH/libvulkan_virtio.so"; do
    if [ ! -f "$TREE/$f" ]; then
        echo "gnu: install: refused: the desktop closure has no /$f, which the venus part replaces" >&2
        exit 1
    fi
    rm "$TREE/$f"
done
install_part venus

# needs WHAT FILE DIR...: fail when a library that the ELF file FILE needs is
# in none of the tree's directories DIR. WHAT names FILE in the message.
needs()
{
    what=$1
    file=$2
    shift 2
    for lib in $(LC_ALL=C readelf -d "$file" | sed -n 's/.*(NEEDED).*\[\(.*\)\]$/\1/p'); do
        for d in "$@"; do
            if [ -e "$TREE/$d/$lib" ] || [ -L "$TREE/$d/$lib" ]; then continue 2; fi
        done
        echo "gnu: install: refused: $what needs $lib, which the root lacks" >&2
        exit 1
    done
}

needs "the venus driver" "$TREE/usr/lib/$GNU_MULTIARCH/venus/libvulkan_virtio.so" \
    lib usr/lib "usr/lib/$GNU_MULTIARCH"

# The i386 layer, after the desktop closure, whose packages of the same
# versions share its files under /usr/share. Its venus-i386 replaces the
# closure's i386 Venus driver as venus replaces amd64's. i386's glibc names
# its loader /lib/ld-linux.so.2, which libc6 puts in /usr/lib, where Debian's
# /lib is a link to; here /lib is a directory, so it gets a link of its own.
if [ "${GNU_I386:-}" = 1 ]; then
    install_debian i386
    install_part venus-i386 shared
    needs "the i386 venus driver" "$TREE/usr/lib/i386-linux-gnu/venus/libvulkan_virtio.so" \
        usr/lib/i386-linux-gnu
    if [ -e "$TREE/lib/ld-linux.so.2" ] || [ -L "$TREE/lib/ld-linux.so.2" ] ||
        [ ! -e "$TREE/usr/lib/i386-linux-gnu/ld-linux.so.2" ]; then
        echo "gnu: install: refused: /lib/ld-linux.so.2 is in the tree, or the i386 loader is not" >&2
        exit 1
    fi
    ln -s ../usr/lib/i386-linux-gnu/ld-linux.so.2 "$TREE/lib/ld-linux.so.2"
    # vulkan-tools is Multi-Arch foreign, so dpkg would keep amd64's
    # vulkaninfo alone; the i386 one goes beside it under the name
    # mesa-utils-bin gives its i386 programs.
    if [ ! -f "$OUT/debian/i386/usr/bin/vulkaninfo" ]; then
        echo "gnu: install: refused: the i386 closure has no vulkaninfo" >&2
        exit 1
    fi
    cp "$OUT/debian/i386/usr/bin/vulkaninfo" "$TREE/usr/bin/vulkaninfo.i386-linux-gnu"
    chmod 0755 "$TREE/usr/bin/vulkaninfo.i386-linux-gnu"
    needs "the i386 vulkaninfo" "$TREE/usr/bin/vulkaninfo.i386-linux-gnu" usr/lib/i386-linux-gnu
fi

install_part proton
install_part webgl
if [ "${GNU_IGT:-}" = 1 ]; then
    install_part igt
fi
if [ "${GNU_VK_GL_CTS:-}" = 1 ]; then
    install_part vk-gl-cts
fi

# These alternatives are made by Debian's postinst, which is not run here.
libdirs="usr/lib/$GNU_MULTIARCH"
[ "${GNU_I386:-}" != 1 ] || libdirs="$libdirs usr/lib/i386-linux-gnu"
for d in $libdirs; do
    for name in blas lapack; do
        libdir="$TREE/$d"
        if [ -f "$libdir/$name/lib$name.so.3" ]; then
            ln -s "$name/lib$name.so.3" "$libdir/lib$name.so.3"
        fi
    done
done

# GE-Proton's 32-bit Wine runs on the i386 layer: each library that its i386
# modules and its own i386 libraries need is the layer's or Proton's, whose
# directories Wine puts on the library path.
if [ "${GNU_I386:-}" = 1 ]; then
    i386s=0
    for f in "$TREE"/opt/proton/files/lib/wine/i386-unix/* "$TREE"/opt/proton/files/lib/i386-linux-gnu/*; do
        [ -f "$f" ] && [ ! -L "$f" ] || continue
        [ "$(head -c 5 "$f" | od -An -tx1 | tr -d ' \n')" = 7f454c4601 ] || continue
        needs "GE-Proton's ${f#"$TREE"}" "$f" usr/lib/i386-linux-gnu \
            opt/proton/files/lib/i386-linux-gnu opt/proton/files/lib/wine/i386-unix
        i386s=$((i386s + 1))
    done
    if [ "$i386s" -eq 0 ]; then
        echo "gnu: install: refused: GE-Proton has no i386 module to check" >&2
        exit 1
    fi
    echo "gnu: install: i386: the libraries of $i386s of GE-Proton's i386 files are in the root"
fi

. "$DIR/games/install_games.sh"
. "$DIR/kvm/install_kvm.sh"
"$OUT/cross/bin/$GNU_TARGET-gcc" --sysroot="$OUT/root" -std=c99 -O2 -o "$TREE/usr/sbin/ivshmemd" "$REPO/bed/ivshmemd.c"

for name in ${GNU_AGENTS:-}; do
    install_part "agents/$name"
done
for name in ${GNU_APPS:-}; do
    install_part "apps/$name"
done

# The rebuilt libgio (glib/Readme.md), of the version Debian's closures have,
# once every closure is in. The i386 one goes where the i386 layer is, or the
# root is i686's.
if [ "${GNU_GLIB:-}" = 1 ]; then
    lib=libgio-2.0.so.0.8400.4
    for d in $libdirs; do
        if [ ! -f "$TREE/$d/$lib" ] || [ "$(readlink "$TREE/$d/libgio-2.0.so.0")" != "$lib" ]; then
            echo "gnu: install: refused: the root's libgio in $d is not $lib, which glib/ is rebuilt from" >&2
            exit 1
        fi
        cp "$OUT/glib/$d/$lib" "$TREE/$d/$lib"
        echo "gnu: install: glib: $d/$lib"
    done
fi

# bash is /bin/bash, cc is GCC and vi is Vim, as on a Debian system. The
# links are relative, so they resolve wherever the volume is mounted. bash is
# /bin/sh too, a second name of its file, since the set-id guard requires the
# shell root runs to be a file: BusyBox's ash runs its own applet for a name
# before it searches the path, so a script, system(3) and a package's test
# suite would get BusyBox's sed where they name GNU's.
ln -s ../usr/bin/bash "$TREE/bin/bash"
ln "$TREE/usr/bin/bash" "$TREE/bin/sh"

# /usr/local, which the path searches first, for what a person installs
# beside the system's packages, laid out as Debian's base-files makes it.
for d in bin etc include lib sbin share src; do
    mkdir -p "$TREE/usr/local/$d"
done
chmod 0755 "$TREE/usr/local" "$TREE/usr/local"/*

# apropos and whatis are names of the system's man, which searches as each
# does when it is run by that name, as man-db's are.
ln -s man "$TREE/bin/apropos"
ln -s man "$TREE/bin/whatis"
ln -s gcc "$TREE/usr/bin/cc"
ln -s vim "$TREE/usr/bin/vi"

# mkfs.ext2, mkfs.ext3 and mkfs.ext4 are names of the manifest's mke2fs, which
# makes a volume of the type it is called by: util-linux's mkfs runs them for
# `mkfs -t TYPE`, and Debian's e2fsprogs links them. fsck.ext2 and the other two
# are names of e2fsck, which fsck runs by the type blkid finds, ext4 for an ext2
# volume with extra_isize. e2label is a name of tune2fs, which acts as e2label
# when it is run by it.
for type in ext2 ext3 ext4; do
    ln -s mke2fs "$TREE/bin/mkfs.$type"
    ln -s e2fsck "$TREE/sbin/fsck.$type"
done
ln -s tune2fs "$TREE/sbin/e2label"

# The mount table where glibc's getmntent and GNU df look for it, as a
# Debian system links it.
ln -s ../proc/self/mounts "$TREE/etc/mtab"

# /run, where D-Bus's programs look for the system bus's socket,
# /run/dbus/system_bus_socket: a link to /var/run, which init empties at
# boot as Linux keeps /run in memory. A port that installed into /run would
# turn the link into a link inside that directory.
if [ -e "$TREE/run" ] || [ -L "$TREE/run" ]; then
    echo "gnu: install: a port installed /run, where the link to /var/run goes" >&2
    exit 1
fi
ln -s var/run "$TREE/run"

# BusyBox's applets are not files: ash runs one for its name before it
# searches the path, and bash and every program that searches the path
# itself, as Git does for its editor, find only files. So each applet that
# no file in /usr/bin, /bin, /usr/sbin or /sbin provides, as ps, mount
# and which, is linked to /bin/busybox where BusyBox's own install puts it.
# The build host runs the BusyBox the manifest stages, which is static, for
# the list, from the architecture's build: the stager writes the tree's files
# without their modes, which mkext2.sh gives the volume afterwards.
"$REPO/build$ARCH_SUFFIX/vendor/busybox/busybox" --list-full > "$WORK/applets"
applets=0
while IFS= read -r applet; do
    name=${applet##*/}
    for d in usr/bin bin usr/sbin sbin; do
        if [ -e "$TREE/$d/$name" ] || [ -L "$TREE/$d/$name" ]; then
            continue 2
        fi
    done
    case $applet in
        usr/*) target=../../bin/busybox ;;
        sbin/*) target=../bin/busybox ;;
        *) target=busybox ;;
    esac
    ln -s "$target" "$TREE/$applet"
    applets=$((applets + 1))
done < "$WORK/applets"
echo "gnu: install: busybox: $applets applets linked"

# Debian's /bin and /sbin are links into /usr, so every program has both
# names, and a script that names /bin/true or /usr/sbin/ldconfig finds it.
# Here the four are directories, so each program one of a pair lacks is
# linked from the other. A name both have keeps its two programs.
links=0
for pair in bin:usr/bin usr/bin:bin sbin:usr/sbin usr/sbin:sbin; do
    from=${pair%%:*}
    to=${pair#*:}
    case $to in
        usr/*) up=../.. ;;
        *) up=.. ;;
    esac
    for f in "$TREE/$from"/*; do
        name=${f##*/}
        if [ ! -e "$TREE/$to/$name" ] && [ ! -L "$TREE/$to/$name" ]; then
            ln -s "$up/$from/$name" "$TREE/$to/$name"
            links=$((links + 1))
        fi
    done
done
echo "gnu: install: /bin and /usr/bin, /sbin and /usr/sbin: $links names linked"

# The port's OpenSSL looks in /etc/ssl and Debian's in /usr/lib/ssl, which
# links into /etc/ssl as Debian's openssl package makes it, so that both read
# one CA bundle and one openssl.cnf. GnuTLS, and through it GIO's TLS module
# and libcurl-gnutls, reads /etc/ssl/certs/ca-certificates.crt, the bundle's
# name on Debian.
cp "$("$DIR/fetch.sh" --path cacert)" "$TREE/etc/ssl/certs/ca-certificates.crt"
chmod 0644 "$TREE/etc/ssl/certs/ca-certificates.crt"
ln -s certs/ca-certificates.crt "$TREE/etc/ssl/cert.pem"
mkdir "$TREE/usr/lib/ssl"
ln -s /etc/ssl/certs/ca-certificates.crt "$TREE/usr/lib/ssl/cert.pem"
ln -s /etc/ssl/certs "$TREE/usr/lib/ssl/certs"
ln -s /etc/ssl/openssl.cnf "$TREE/usr/lib/ssl/openssl.cnf"
ln -s /etc/ssl/private "$TREE/usr/lib/ssl/private"

# The service, protocol and network names glibc's getservbyname,
# getprotobyname and getnetbyname read, which Debian's netbase gives, from
# IANA's numbers in vendor/gnu/etc; Git's configuration from there; and the
# zone the clocks show, Etc/UTC, as /etc/localtime and /etc/timezone name it on
# Debian, which rach2-install and tools/image/mkdisk_grub.sh replace with a
# machine's own.
for f in services protocols networks gitconfig timezone localtime; do
    if [ -e "$TREE/etc/$f" ] || [ -L "$TREE/etc/$f" ]; then
        echo "gnu: install: refused: /etc/$f is already in the tree" >&2
        exit 1
    fi
done
for f in services protocols networks gitconfig; do
    cp "$DIR/etc/$f" "$TREE/etc/$f"
    chmod 0644 "$TREE/etc/$f"
done
ln -s ../usr/share/zoneinfo/Etc/UTC "$TREE/etc/localtime"
printf 'Etc/UTC\n' > "$TREE/etc/timezone"

# The console's entry, for the TERM=rach2 the kernel gives its sessions. The
# build host runs the root's tic through the root's loader.
"$TREE$GNU_LOADER" --library-path "$TREE/lib:$TREE/usr/lib" \
    "$TREE/usr/bin/tic" -o "$TREE/usr/share/terminfo" "$DIR/rach2.ti"
# term gives its sessions TERM=xterm-256color, which ncurses's whole database
# has; a port that installed less would leave every program in term without
# its entry.
if [ ! -f "$TREE/usr/share/terminfo/x/xterm-256color" ]; then
    echo "gnu: install: refused: ncurses installed no xterm-256color, the terminal term names" >&2
    exit 1
fi

# Debian's cursor-theme alternative is normally made by a maintainer script.
mkdir -p "$TREE/usr/share/icons/default"
printf '[Icon Theme]\nInherits=Adwaita\n' > "$TREE/usr/share/icons/default/index.theme"
for pair in dnd-copy:copy dnd-none:no-drop; do
    ln -s "${pair#*:}" "$TREE/usr/share/icons/Adwaita/cursors/${pair%%:*}"
done

# Build the caches normally made by Debian's package maintainer scripts.
# Target programs run through the same loader as tic; no host libraries enter.
libpath="$TREE/lib:$TREE/usr/lib:$TREE/usr/lib/$GNU_MULTIARCH"
glib="$TREE/usr/lib/$GNU_MULTIARCH/glib-2.0/glib-compile-schemas"
"$TREE$GNU_LOADER" --library-path "$libpath" "$glib" \
    "$TREE/usr/share/glib-2.0/schemas"
pixbuf="$TREE/usr/lib/$GNU_MULTIARCH/gdk-pixbuf-2.0"
GDK_PIXBUF_MODULEDIR="$pixbuf/2.10.0/loaders" \
    "$TREE$GNU_LOADER" --library-path "$libpath" "$pixbuf/gdk-pixbuf-query-loaders" \
    > "$WORK/loaders.cache"
awk -v root="$TREE" '{
    while ((at = index($0, root)) != 0)
        $0 = substr($0, 1, at - 1) substr($0, at + length(root))
    print
}' "$WORK/loaders.cache" > "$pixbuf/2.10.0/loaders.cache"
"$TREE$GNU_LOADER" --library-path "$libpath" "$TREE/usr/bin/update-mime-database" \
    "$TREE/usr/share/mime"
# The desktop entries' MIME types and scheme handlers, such as Zoom's
# zoommtg:, which xdg-open reads, where a closure has desktop-file-utils.
if [ -f "$TREE/usr/bin/update-desktop-database" ]; then
    "$TREE$GNU_LOADER" --library-path "$libpath" "$TREE/usr/bin/update-desktop-database" \
        "$TREE/usr/share/applications"
fi
# glibc's install leaves out the iconv module cache when it cross-builds.
# Without it each iconv_open reads gconv-modules and searches the module
# graph in find_derivation, which allocates each step on the stack: IGT's
# start-up, through GLib's g_locale_to_utf8, then writes 20 KiB below main
# against 8 KiB with the cache, which Debian's libc6 ships.
"$TREE$GNU_LOADER" --library-path "$TREE/lib:$TREE/usr/lib" \
    "$TREE/usr/sbin/iconvconfig" --prefix="$TREE"

# Debian's D-Bus activation helper has no privileged activation on Rach2.
if [ -f "$TREE/usr/lib/dbus-1.0/dbus-daemon-launch-helper" ]; then
    chmod 0755 "$TREE/usr/lib/dbus-1.0/dbus-daemon-launch-helper"
fi

# The ports' manual pages, rendered to the plain text the system's man
# reads, which it looks in after the project's own pages.
sh "$DIR/render_man.sh" "$TREE/usr/share/man"

# Screen's private session sockets need no set-id privilege.
chmod 0755 "$TREE/usr/bin/screen"

# ssh-keysign is set-id root so that host-based authentication can read the
# host keys. The system uses no host-based authentication, and a set-id file
# the manifest does not declare fails the set-id guard, so it has no bit.
# It and sudo's directories have the modes their ports install, which the
# store, readable by every account, does not keep.
chmod 0711 "$TREE/usr/libexec/ssh-keysign" "$TREE/var/lib/sudo"
chmod 0700 "$TREE/var/lib/sudo/lectured"

# Install the desktop service and its sound configuration.
mkdir -p "$TREE/etc/pulse" "$TREE/usr/libexec"
install -m 0644 "$DIR/desktop/default.pa" "$TREE/etc/pulse/rach2.pa"
install -m 0644 "$DIR/desktop/asound.conf" "$TREE/etc/asound.conf"
install -m 0755 "$DIR/desktop/rach2-desktop" "$TREE/usr/libexec/rach2-desktop"
install -m 0755 "$DIR/desktop/rach2-session" "$TREE/usr/libexec/rach2-session"

# each_tree COMMAND: run COMMAND SOURCE DEST for each tree of this directory
# that the root takes, SOURCE a directory whose contents go under DEST in the
# root, DEST empty for the root itself.
each_tree()
{
    [ ! -d "$DIR/desktop/root" ] || "$1" "$DIR/desktop/root" ""
    for d in "$DIR"/desktops/*/; do
        [ -d "$d" ] || continue
        [ ! -d "${d}session" ] || "$1" "${d}session" /usr/share/wayland-sessions
        [ ! -d "${d}root" ] || "$1" "${d}root" ""
    done
    if [ -n "${GNU_APPS:-}" ] && [ -d "$DIR/apps/root" ]; then
        "$1" "$DIR/apps/root" ""
    fi
}

# list_tree SOURCE DEST: print each path that is not a directory under
# SOURCE as its path in the root, in the form nodes gives.
list_tree()
{
    (cd "$1" && find . ! -type d) | sed "s|^\.|.$2|"
}

# copy_tree SOURCE DEST: copy SOURCE's contents under DEST in the root: a
# directory the root lacks with mode 0755, a file with 0755 when the checkout
# has it executable and 0644 otherwise, and a link as a link, so that the
# volume does not depend on the checkout's umask.
copy_tree()
{
    (cd "$1" && find . -type d) | while IFS= read -r d; do
        if [ ! -d "$TREE$2/$d" ]; then
            mkdir -p "$TREE$2/$d"
            chmod 0755 "$TREE$2/$d"
        fi
    done
    (cd "$1" && find . ! -type d) | while IFS= read -r f; do
        if [ -L "$1/$f" ]; then
            cp -P "$1/$f" "$TREE$2/$f"
        elif [ -x "$1/$f" ]; then
            install -m 0755 "$1/$f" "$TREE$2/$f"
        else
            install -m 0644 "$1/$f" "$TREE$2/$f"
        fi
    done
}

# The desktops, each offered under its directory's name: a session entry of
# its own, the one file of its session/, or the entry of Debian's that its
# session file names, and its tree. No two trees, and no tree and the root,
# may have the same file.
for d in "$DIR"/desktops/*/; do
    [ -d "$d" ] || continue
    name=$(basename "$d")
    case $name in
        *[!a-z0-9-]* | -*)
            echo "gnu: install: refused: the desktop directory $name is not named in lowercase letters, digits and hyphens" >&2
            exit 1
            ;;
    esac
    if [ -d "${d}session" ]; then
        entry=$(cd "${d}session" && find . -mindepth 1)
        if [ "$(printf '%s\n' "$entry" | wc -l)" -ne 1 ] || [ ! -f "${d}session/${entry#./}" ]; then
            entry=
        fi
        case $entry in
            ./?*.desktop) entry=${entry#./}; entry=${entry%.desktop} ;;
            *) entry= ;;
        esac
        if [ -z "$entry" ]; then
            echo "gnu: install: refused: desktops/$name/session/ does not hold one SESSION.desktop alone" >&2
            exit 1
        fi
    elif [ -f "${d}session" ] && [ "$(wc -l < "${d}session")" -eq 1 ]; then
        entry=$(cat "${d}session")
    else
        echo "gnu: install: refused: desktops/$name has no session/ entry and no one-line session file" >&2
        exit 1
    fi
    case $entry in
        '' | *[!A-Za-z0-9._-]*)
            echo "gnu: install: refused: desktops/$name names the session entry '$entry'" >&2
            exit 1
            ;;
    esac
    printf '%s %s\n' "$name" "$entry" >> "$WORK/desktops"
done
each_tree list_tree | LC_ALL=C sort > "$WORK/trees"
LC_ALL=C uniq -d "$WORK/trees" > "$WORK/twice"
if [ -s "$WORK/twice" ]; then
    echo "gnu: install: refused: two of the desktop trees have these files:" >&2
    head -n 20 "$WORK/twice" >&2
    exit 1
fi
fresh "$WORK/trees"
each_tree copy_tree
echo "gnu: install: desktop trees: $(wc -l < "$WORK/trees" | tr -d ' ') files"
for d in "$DIR"/desktops/*/; do
    [ ! -f "${d}install.sh" ] || sh "${d}install.sh" "$TREE"
done

# /usr/share/rach2/desktops/NAME names each desktop's session entry, which
# must be in the root now; desktop-default and desktop-autostart are the
# image's choices.
mkdir -p "$TREE/usr/share/rach2/desktops"
chmod 0755 "$TREE/usr/share/rach2" "$TREE/usr/share/rach2/desktops"
desktops=
touch "$WORK/desktops"
while read -r name entry; do
    if [ ! -f "$TREE/usr/share/wayland-sessions/$entry.desktop" ]; then
        echo "gnu: install: refused: the desktop $name names the session entry $entry, which the root lacks" >&2
        exit 1
    fi
    printf '%s\n' "$entry" > "$TREE/usr/share/rach2/desktops/$name"
    chmod 0644 "$TREE/usr/share/rach2/desktops/$name"
    desktops="$desktops $name"
done < "$WORK/desktops"
for f in desktop-default desktop-autostart; do
    if [ -e "$TREE/usr/share/rach2/$f" ] || [ -L "$TREE/usr/share/rach2/$f" ]; then
        echo "gnu: install: refused: /usr/share/rach2/$f is already in the tree" >&2
        exit 1
    fi
done
printf '%s\n' "$GNU_DESKTOP_DEFAULT" > "$TREE/usr/share/rach2/desktop-default"
printf '%s\n' "$GNU_DESKTOP_AUTOSTART" > "$TREE/usr/share/rach2/desktop-autostart"
chmod 0644 "$TREE/usr/share/rach2/desktop-default" "$TREE/usr/share/rach2/desktop-autostart"
case "$desktops " in
    *" $GNU_DESKTOP_DEFAULT "*) ;;
    *) echo "gnu: install: desktops: the default, $GNU_DESKTOP_DEFAULT, is none of the desktops; rach2-desktop falls back to the first" ;;
esac
echo "gnu: install: desktops:${desktops:- none}; default $GNU_DESKTOP_DEFAULT, autostart $GNU_DESKTOP_AUTOSTART"

# The shadow file the manifest stages, krffs/shadow, has the lines of the
# accounts that log in, root's and test's, which every image shares. shadow's
# pwck reports an account of /etc/passwd that has no line, so the GNU root's
# system accounts, sshd, messagebus and nobody, get one with a locked
# password, as Debian's have.
locked=$(awk -F: 'NR == FNR { have[$1] = 1; next } !($1 in have) { print $1 ":!:::::::" }' \
    "$TREE/etc/shadow" "$TREE/etc/passwd")
[ -z "$locked" ] || printf '%s\n' "$locked" >>"$TREE/etc/shadow"

# ldconfig is linked statically, as glibc always links it, so the build host
# runs the root's own without its loader: -r reads the tree's ld.so.conf and
# writes the tree's cache, and -X leaves the links in the library
# directories as the packages made them.
"$TREE/sbin/ldconfig" -X -r "$TREE"
echo "gnu: install: ld.so.cache: $("$TREE/sbin/ldconfig" -r "$TREE" -p | sed -n 1p)"
