# Zoom

The module installs Zoom Workplace 7.2.5.6661 in the installed system's desktop as the GNU root's own program: Zoom's Debian package of the [apps layer](../../../vendor/gnu/apps/Readme.md#zoom), unpacked under `/opt/zoom` of the machine's GNU root, run from there through [the GNU root's programs](../gnu/Readme.md). It is the build that `tests/run zoom` starts on Rach2, and the version that wrote a user's `~/.zoom` and `~/.config/zoomus.conf` on the GNU root, which it reads as they are. Its page is [zoom(1)](../../../man/man1/zoom.1). Its use is governed by Zoom's Terms of Service.

## Use

Open Zoom Workplace from Internet in the menu, or run `zoom` in a terminal of the session. Its menu entry, `Zoom.desktop` as on the GNU root, handles `zoommtg:` and `zoomus:` links, so a meeting's link opened in Firefox starts Zoom with that meeting. With `enableWaylandShare=true` in `~/.config/zoomus.conf` Zoom shares the screen through the desktop portal's ScreenCast, whose xdg-desktop-portal-wlr chooses the output, and with `xwayland=false` it runs as a Wayland client; a home without the file gets the GNU root's, `/etc/skel/.config/zoomus.conf`, which says both, at Zoom's first start, as on the GNU root, and a user's own file is kept as it is. Zoom plays and records through PipeWire's PulseAudio server and takes the camera through V4L2, `/dev/video0` on the Lenovo.

## Tests

In the user's desktop session, without signing in: start Zoom Workplace from the menu and see its sign-in window; in its Settings, Audio lists the speaker and the microphone and Video lists the camera and shows its picture; a share of the screen lists the screen in the portal's choice.
