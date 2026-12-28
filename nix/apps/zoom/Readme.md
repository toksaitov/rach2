# Zoom

The module installs nixpkgs' package of Zoom Workplace, Zoom's own build, in the installed system's desktop. It reads the `~/.zoom` and `~/.config/zoomus.conf` that Zoom wrote on the GNU root. Its page is [zoom(1)](../../../man/man1/zoom.1). Its use is governed by Zoom's Terms of Service.

## Use

Open Zoom Workplace from Internet in the menu, or run `zoom` in a terminal of the session. Its menu entry, `Zoom.desktop` handles `zoommtg:` and `zoomus:` links, so a meeting's link opened in Firefox or Chromium starts Zoom with that meeting, through the system's desktop database; a copy of Zoom's launcher in an account's own profile loses them ([Limits](../../Readme.md#limits)). With `enableWaylandShare=true` in `~/.config/zoomus.conf` Zoom shares the screen through the desktop portal's ScreenCast, whose xdg-desktop-portal-wlr chooses the output, and with `xwayland=false` it runs as a Wayland client; a home without the file gets one that says both at Zoom's first start, and a user's own file is kept as it is. Zoom plays and records through PipeWire's PulseAudio server and takes the camera through V4L2, `/dev/video0` on the Lenovo.

## Tests

In the user's desktop session, without signing in: start Zoom Workplace from the menu and see its sign-in window; in its Settings, Audio lists the speaker and the microphone and Video lists the camera and shows its picture; a share of the screen lists the screen in the portal's choice. A page with a link `zoommtg://zoom.us/join?action=join&confno=N` starts Zoom with that link when it is followed in Firefox, which first asks to open it with Zoom Workplace, and in Chromium, which asks to open `xdg-open`; so does the portal's OpenURI of the link, which `gdbus call --session --dest org.freedesktop.portal.Desktop --object-path /org/freedesktop/portal/desktop --method org.freedesktop.portal.OpenURI.OpenURI "" LINK {}` makes. Join no meeting.
