# The desktops

This directory holds the graphical desktops of the [GNU system](../Readme.md), one directory each, and the Debian packages they share. A desktop is added by its directory alone: [`install_root.sh`](../install_root.sh) installs every directory it finds, and the desktops layer's Debian closure, one closure of every desktop's packages, is made again when a directory or its package list is added, changed or removed. The supervisor `rach2-desktop` offers each directory's session under the directory's name ([`../desktop/Readme.md`](../desktop/Readme.md)).

## Use

`make gnu-desktops` makes the desktops layer's closure, `debian/desktops` of the layer's build tree with its file lists and closure under `work/debian/desktops`, which every GNU root installs after the video layer's. A root's make makes it when it is out of date, so a desktop needs no command of its own: add or change its directory and make the root.

`GNU_DESKTOP_DEFAULT` names the desktop the supervisor starts when nobody has chosen one, `xfce` unless given, and `GNU_DESKTOP_AUTOSTART`, 0 or 1, whether a boot starts it, 1 unless given ([`mk/gnu-image.mk`](../../../mk/gnu-image.mk)).

A session starts for the account that logs in at the login window, which the supervisor shows when nobody is logged in; root sets an automatic login with `desktopctl autologin`, and the build's images name none ([desktop(7)](../../../man/man7/desktop.7)). Every desktop has the screen's lock, `rach2-lock`, the Power window, `rach2-power`, with the session's idle timer, and the Wi-Fi window, `rach2-wifi`, from [`../desktop/root`](../desktop/root); the login window needs labwc, which Xfce's packages bring.

## Interfaces

A desktop is a directory `NAME/`, its name of lowercase letters, digits and hyphens, with:

* `packages.list`, Debian packages in the format of the Debian layer's lists ([`../debian/Readme.md`](../debian/Readme.md)), possibly empty or absent: one concrete trixie package a line, optionally `=VERSION`, and optionally `amd64` or `i386` to take it on one architecture alone.
* Its session entry: either `session/SESSION.desktop`, its own, which the root has in `/usr/share/wayland-sessions/`, or, when an entry a Debian package installs serves as it is, a one-line file `session` naming that entry without `.desktop`.
* `root/`, files copied into the root as they are: its launcher, its portal choice, its compositor's and panel's defaults.
* `install.sh`, optional, which `install_root.sh` runs with `sh` and the root's path once every desktop's tree is in, to make the desktop's files that derive from what its packages installed, as Sway's background from Debian's wallpaper. It refuses to replace a file, and makes nothing in a root without the desktop's packages.

No file may be in two desktops' trees, or in a tree and the root before it. The root has `/usr/share/rach2/desktops/NAME` for each desktop, one line naming its session entry.

[`common.list`](common.list) names what every desktop shares: PipeWire, WirePlumber and the desktop portal, which the session services start; Python's GObject bindings and the introspection data of GLib, GStreamer and GTK 3, by which `crysis.sh` shows its errors to the menu ([`../games/Readme.md`](../games/Readme.md)); GStreamer's PipeWire elements; the V4L2 tools; mpv, the video player, whose desktop entry is the only one in the root that claims the video and sound types, so that the file manager plays such a file in it with no question; and the headers and link libraries the ScreenCast consumer and its test client build against in the root ([`tests/graphics/screencast/`](../../../tests/graphics/screencast)).

## Design

The closure step, `gnu-desktops` in [`mk/gnu-desktops.mk`](../../../mk/gnu-desktops.mk), runs [`fetch_debs.sh desktops`](../debian/fetch_debs.sh) over `common.list`, each desktop's `packages.list` in sorted order of the directories, and the Debian list `apps/NAME.list` of each package of the [apps layer](../apps/Readme.md) that `GNU_APPS` selects, against the desktop closure's snapshot, so that a package both closures have is the same version. Both closures, `desktops` and the `desktops-all` of every app, leave out the packages `GNU_DESKTOPS_UNFOLLOWED` names, whose files the root already has: the C library's and the kernel's headers, which a `-dev` package may ask for, from the toolchain's sysroot; `sed`, `bubblewrap`, `cpp` and `perl`, which the portal's and Xfce's packages ask for, as ports; `libmagic1t64`, which Ristretto asks for, as the port of file; `ncurses-term`, Foot's terminfo entries among the rest, as the port of ncurses; and `zlib1g-dev`, `libpcre2-dev`, `libmount-dev`, `libblkid-dev`, `uuid-dev`, `pkgconf` and `pkgconf-bin`, which GLib's `-dev` packages ask for, as the ports of zlib, PCRE2, util-linux and pkgconf, whose headers and pkg-config files serve GLib's. Debian's would replace the ports' `/usr/bin/sed`, `/usr/bin/perl` and the rest, which `install_root.sh` refuses. `dictionaries-common` is left out too, since it holds only the helpers of Debian's maintainer scripts, which the image's build does not run, and Hunspell reads its dictionaries without them. `install_root.sh` passes over a package an earlier layer installed at the same version and refuses one at another.

The step's inputs are the fetcher, `mk/gnu-desktops.mk`, which names the packages left out, the lists, and `desktops.lists` of the layer's build tree, which names the lists and is rewritten only when that set changes; so a desktop added, changed or removed makes the closure and the roots again, and no port. With the host's step store the closure of each set of lists is kept, and a set made before is taken from the store. The roots also depend on every file of the desktops' directories, through the list of their files that `mk/gnu-image.mk` keeps.

A root with every package of the apps layer, as the `zoom` suite's, needs every app's Debian list. When `GNU_APPS` selects fewer than all, `debian/desktops-all` is that closure, made by the step `gnu-desktops-all` from the same lists with every app's, and the suite's root installs it in place of `debian/desktops`; otherwise `debian/desktops` is that closure, and no second one is made.

## Limits

* Once, in the first session of a fresh boot in QEMU, Xfce's dock started Firefox about 25 s after a click on its Web Browser launcher, and Firefox's window was up 40 s after the click; the next start in that session drew its window within 1.1 s. In 69 more fresh sessions whose first launch was the same click, Firefox's window was up within 5.0 s of it, its process within 0.84 s in the 67 timed so, and no call waited on the buses they recorded. 25 s is D-Bus's default limit on a reply, but xfce4-panel 4.20.4 starts a launcher's program with `g_spawn_async` and no bus call, and no record names a call, so the wait is not explained (the user test's record under `dev-log/`, QEMU's rounds 7 and 8).

## Tests

`tests/run desktops` boots each desktop of this directory in the GNU root and checks its session, its menu, its ScreenCast and its end, and that the source, the root and `desktopctl list` name the same desktops ([`tests/system/suites.md`](../../../tests/system/suites.md)).
