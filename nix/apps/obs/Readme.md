# OBS Studio

The module installs OBS Studio 30.2.3 in the installed system's desktop as the GNU root's own program: Debian 13's `obs-studio` and `obs-plugins` of the [apps layer](../../../vendor/gnu/apps/Readme.md#obs), run from the machine's GNU root through [the GNU root's programs](../gnu/Readme.md). It is the build that `tests/run obs` records with on Rach2, and the version that wrote a user's `~/.config/obs-studio` on the GNU root, so the user's profiles, scenes and settings are read as they are. Its page is [obs(1)](../../../man/man1/obs.1).

## Use

Open OBS Studio from Multimedia in the menu, or run `obs` in a terminal of the session. The source "Screen Capture (PipeWire)" asks, through the desktop portal's ScreenCast and xdg-desktop-portal-wlr, which output to record: slurp tints the screen, and a click takes the output under the pointer; "Video Capture Device (V4L2)" takes the camera, `/dev/video0` on the Lenovo; "Desktop Audio" and "Mic/Aux" take PipeWire's PulseAudio sink and source. A recording goes to the home directory unless the user's settings name another.

## Limits

* Debian's OBS aborts when the source "Video Capture Device (V4L2)" is added or its properties open while the camera lacks a link in `/dev/v4l/by-id` or in `/dev/v4l/by-path`, since a patch of Debian's frees an unset list when it cannot read either directory ([dev-log/91-obs/upstream.md](../../../dev-log/91-obs/upstream.md)). udev gives the Lenovo's camera both; QEMU's test camera has only the second.

## Tests

In the user's desktop session, start OBS Studio from the menu, add the screen through PipeWire, the camera and the microphone, record 10 s, and check the file with `ffprobe -show_streams -show_format`: one video and one audio stream and a length of about 10 s. In QEMU, `tests/system/installed-desktop/run.sh` boots the desktop with this module and the GNU root's image as a second disk, `rach2.vtest=1` gives the camera, and `RACH2_DESKTOP_SOUND=none` the microphone; the test camera needs a link in `/dev/v4l/by-id`, made by hand, before its source is added.
