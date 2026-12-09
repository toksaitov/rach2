# libxfce4windowing

Xfce's windowing library, which gives xfdesktop, the panel and their plugins the compositor's monitors, workspaces and windows: Debian's libxfce4windowing 4.20.2-1 rebuilt with two of upstream's fixes from 4.20.4, so that under labwc each workspace group lists its monitor and xfdesktop draws the desktop's backdrop. The x86-64 root takes it in place of the package the [desktops closure](../desktops/Readme.md) installs.

## Sources and license

[`sources.txt`](sources.txt) pins Debian's source package, `libxfce4windowing_4.20.2-1.dsc` with its upstream and Debian archives, from the snapshot of 2026-11-08, by SHA-256; the upstream archive is Xfce's own release. libxfce4windowing is under the LGPL 2.1 or later, its protocol files under the MIT licence; the patches are upstream's commits and the build script is in-house.

## Local changes

On Wayland, 4.20.2 adds a monitor to its screen once the compositor has described the output twice, by `wl_output` and again by `xdg_output`, and a workspace group takes a monitor only from the compositor's `output_enter` event, looking the output up among the screen's monitors (`group_output_enter` in `libxfce4windowing/xfw-workspace-group-wayland.c`). labwc 0.8.3 sends `output_enter` as soon as a client binds the output, before its `xdg_output` events, so the group finds no monitor and never takes one. xfdesktop then has no workspace for its monitor and never asks for a backdrop (`fetch_backdrop` in xfdesktop's `src/xfce-desktop.c`), and the desktop is black behind its icons; nothing is logged. Under X11, as Debian's Xfce runs by default, the workspace group comes from the X server and always has its monitors.

* [`null-monitor.patch`](null-monitor.patch), upstream's e59a1d51, refreshed for 4.20.2: the screen no longer emits `monitor-added` with a null monitor when an output it already has is described again, which the next patch would follow.
* [`monitor-added.patch`](monitor-added.patch), upstream's 6174eeb8: the group remembers each output the compositor gave it and takes the monitor when the screen adds it.

## Building

`make ARCH=x86_64 gnu-libxfce4windowing` runs [`build_libxfce4windowing.sh`](build_libxfce4windowing.sh), which fetches the source package that [`sources.txt`](sources.txt) pins from the snapshot the desktops closure comes from and checks each file's SHA-256, boots the Debian builder guest of [`tests/graphics/debian-ref`](../../../tests/graphics/debian-ref) as a light guest of 2 processors, adds the patches that [`series`](series) lists to the package, names the version 4.20.2-1+rach2.1 in a changelog entry of a fixed date, and builds the architecture's binary packages with Debian's rules and flags. The host checks the library's package, `libxfce4windowing-0-0`, against [`debs.sha256`](debs.sha256), so a build that gives other bytes stops, and unpacks it into `libxfce4windowing/` of the GNU build tree.

The library is staged as [`../portal-wlr`](../portal-wlr/Readme.md) is, under the setting `GNU_XFW` in place of `GNU_PORTAL_WLR`: every x86-64 root with the desktops closure takes it where the builder guest runs; [`install_root.sh`](../install_root.sh) removes every file the closure's `libxfce4windowing-0-0` installed and puts the rebuilt package's in their place, and refuses a closure with another version. Where the guest does not run, the root takes the package a build made, `work/libxfce4windowing/debs/libxfce4windowing-0-0_4.20.2-1+rach2.1_amd64.deb` of an x86-64 Linux host's GNU build tree, copied to `vendor/gnu/downloads/`, which `build_libxfce4windowing.sh stage DIR` checks and unpacks, as the tooling machine's job does. The i686 root keeps Debian's.

## Tests

No case judges the backdrop. A screen dump of Xfce's first screen in QEMU shows it, where Debian's library leaves every pixel below the panel and around the icons black; with `WAYLAND_DEBUG=1`, xfdesktop's trace shows the group's `output_enter` for libxfce4windowing's own `wl_output` before that output's `zxdg_output_v1` events.
