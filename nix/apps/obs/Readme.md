# OBS Studio

The module installs nixpkgs' OBS Studio, at the pinned revision, in the installed system's desktop. It reads a user's `~/.config/obs-studio`, which an older version wrote on the GNU root, and brings it up to its own form at its first start. Its page is [obs(1)](../../../man/man1/obs.1).

## Use

Open OBS Studio from Multimedia in the menu, or run `obs` in a terminal of the session. The source "Screen Capture (PipeWire)" asks, through the desktop portal's ScreenCast and xdg-desktop-portal-wlr, which output to record: slurp tints the screen, and a click takes the output under the pointer; "Video Capture Device (V4L2)" takes the camera, `/dev/video0` on the Lenovo; "Desktop Audio" and "Mic/Aux" take PipeWire's PulseAudio sink and source. A recording goes to the home directory unless the user's settings name another.

## Tests

In the user's desktop session, start OBS Studio from the menu, add the screen through PipeWire, the camera and the microphone, record 10 s, and check the file with `ffprobe -show_streams -show_format`: one video and one audio stream and a length of about 10 s. In QEMU, `tests/system/installed-desktop/run.sh` boots the desktop with this module, `rach2.vtest=1` gives the camera, and `RACH2_DESKTOP_SOUND=none` the microphone; the test camera needs a link in `/dev/v4l/by-id`, made by hand, before its source is added.
