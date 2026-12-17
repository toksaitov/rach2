# VLC

The module installs VideoLAN's Ubuntu 26.04 amd64 build of VLC 4.0.0 RC1, revision r113292, with its notices and supplied plugins for local playback. It uses the binaries of VideoLAN's own PPA. VideoLAN distributes its Snap with strict confinement, which would require its Snap runtime. [VideoLAN Linux distributions](https://nightlies.videolan.org/)

The Qt interface uses Ubuntu's Qt 6.10.2. The launcher runs its precompiled QML as bytecode, which avoids a crash when the player opens a clip on the Linux reference. [Qt disk cache](https://doc.qt.io/qt-6.10/qmldiskcache.html)

## Use

Open VLC media player from Multimedia or run `vlc [FILE ...]`. Open File opens a clip. The picture and its controls share one window, under the desktop's title bar, which keeps its size when a clip opens and opens at the size it had when VLC last quit. The picture stays centered, with black borders where its shape differs from the window's. Move the pointer over the picture to show the controls, click the time bar to seek, and press F to enter or leave full screen. The speech bubble opens Languages and tracks, where you select a subtitle track. The vendor ships Russian and Kyrgyz catalogs. The launcher uses the desktop session's language.

## Results

On the Linux reference, VLC displayed moving video and the embedded subtitle, sought to another part of the clip, and played it again after quitting. The session's PipeWire monitor carried the 440 Hz audio. Russian menus were visible. The partial Kyrgyz catalog translated the Playback, Subtitle and Help labels and fell back to Russian for the window title.

On Rach2, on the installed system's desktop in QEMU, the script passed: the picture moved in its window and in full screen, the jump and the subtitle worked, the 440 Hz tone reached the session's sink and the clip played again after a restart. The menus were Russian, with Home and Discover in English, and partly Kyrgyz in a Kyrgyz session.

On the Lenovo, on 2026-12-17, the script passed with hardware decoding turned off in VLC's settings, as the launcher now does. The subtitle showed in the window and maximized, the 4:3 picture stayed between black borders in the window and in full screen, and the tone reached the session's sink. The sound chip had played 228 periods at the last reading, none short or missed. With hardware decoding on, the film played there without its subtitle.

On the Linux reference, on 2026-12-17, five starts after the first start's questions, each ended by Ctrl+Q, left the window at 720x540, 840x660, 960x780, 1080x861 and 1200x861 with VLC's own title bar, and at 600x420 each time with the desktop's. A profile that held 1200x861 opened at 600x420, centered, with the bar and its buttons on the 1366x768 screen. A size of 760x480 made by dragging the window's corner came back at the next two starts.

## Design

The launcher adds `rach2_wl_shm`, a software video output built against the same VLC source revision as the vendor's binaries. VLC scales the picture and supplies its placement. The output copies the picture at that placement into a window-sized Wayland shared-memory buffer and fills the exposed pixels with black. The vendor's outputs are available as fallbacks.

The launcher turns hardware decoding off with `--no-hw-dec`. VLC draws a subtitle on the decoded picture before it converts it for a software output, and it cannot draw on a picture in VA-API's memory: the film plays and the subtitle is missing. On the Lenovo's four processor threads a 1920x1080 H.264 film at 30 frames a second takes 1.4 threads decoded in software and 1.0 on the GPU, since the output reads the picture back from the GPU either way. The option overrides the setting in VLC's preferences.

The launcher asks for the desktop's title bar with `--qt-titlebar`, which overrides the layout chosen at the first start and in the preferences. With its own title bar on Wayland, VLC draws a shadow 60 pixels wide around the window, inside the window's surface, saves the window's size with the shadow, and adds the shadow again at the next start: the window grew by 120 pixels each way at each start, until its controls were below the screen. Before VLC starts, [geometry.py](geometry.py) removes a saved size that is larger than the screen it was saved on, so that a profile saved that way opens at VLC's default size, centered.

## Tests

Run `sh nix/apps/vlc/prove.sh` from the desktop with FFmpeg, PulseAudio client tools and Python 3 available. The script generates 16:9 and 4:3 clips with test video, a 440 Hz tone and an embedded subtitle that comes up every five seconds. It checks the tone in the session's sink monitor during playback. Check that the picture and controls share one window and that the borders stay black when it resizes. Press F to enter and leave full screen, seek, read the subtitle, quit and open the clip again. The script then starts VLC five times, each to be quit with Ctrl+Q, and fails when the size VLC saves changes from one start to the next or is larger than the screen.
