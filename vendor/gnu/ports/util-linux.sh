# shellcheck shell=sh disable=SC2034 # build_port.sh reads the variables
# util-linux: the system's tools a Debian machine has from it, of which
# BusyBox's applets have fewer options or none: last, lsblk, findmnt, flock,
# prlimit, ionice, column, script, newgrp, dmesg, fdisk, lscpu and the rest.
# The programs that log a user in or change one's identity are left to OpenSSH
# and BusyBox, and so are the ones that need a library the root does not have:
# the lastlog database's SQLite, libcap-ng's setpriv, readline, libudev,
# systemd, SELinux, the audit library, cryptsetup and Python. kill is
# procps-ng's. newgrp is set-id root, as Debian's is, and write and wall
# set-id to the group tty, whose pseudo-terminals they write to: the manifest
# installs them with those bits from setid/ of the layer's build tree, since a
# file the overlay adds has none, and the port keeps them out of the root.
# Nothing else is set-id, and the manual pages are the ones the release
# carries, so asciidoctor is not needed. For a prefix of /usr, util-linux
# would put its programs and libraries in /bin, /sbin and /lib, which are the
# musl system's; they go under /usr, as the other ports' do and Debian's
# merged /usr has them. The install runs serially: under parallel make it may
# link swapon again while libtool reinstalls libmount, whose library is then
# missing for a moment. configure asks ncursesw6-config for ncurses' flags
# before pkg-config, and in a cross build takes the build host's script when
# no prefixed one exists; a Debian or Ubuntu host's answers -ltinfo, which the
# root's ncurses does not have, since its terminfo layer is in libncursesw.
# The root's own script answers instead. The patch keeps findmnt --verify from
# warning of a line of /etc/fstab that names several types.
VERSION=2.42.4
DEPENDS=ncurses
CACHE="NCURSESW6_CONFIG=$ROOT/usr/bin/ncursesw6-config"
CONFIGURE_ARGS="--bindir=/usr/bin --sbindir=/usr/sbin --libdir=/usr/lib --disable-nls --disable-static --disable-asciidoc --disable-poman \
--disable-bash-completion --disable-makeinstall-chown --disable-makeinstall-setuid \
--enable-write --disable-liblastlog2 --disable-pam-lastlog2 --disable-login \
--disable-su --disable-runuser --disable-chfn-chsh --disable-sulogin --disable-nologin \
--disable-setpriv --disable-kill --disable-uuidd --without-python --without-systemd \
--without-udev --without-selinux --without-audit --without-readline --without-cap-ng \
--without-btrfs --without-cryptsetup --without-econf --without-libmagic --enable-newgrp"

port_build()
{
    patch -d "$SRC" -p1 -F 0 --forward --silent <"$DIR/ports/util-linux-fstype-list.patch"
    configure_autoconf
    # shellcheck disable=SC2046 # one word or none
    make $(libtool_static)
}

port_install()
{
    make -j1 install DESTDIR="$DEST"
    mkdir -p "$OUT/setid"
    for p in newgrp write wall; do
        mv "$DEST/usr/bin/$p" "$OUT/setid/$p"
        "$TARGET-strip" --strip-debug "$OUT/setid/$p"
    done
}
