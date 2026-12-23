# Upstream faults of milestone 92

The format and the index of every milestone's faults are in [dev-log/upstream.md](../upstream.md).

## xfce4-panel drops launcher translations when it copies an application entry

* Project: xfce4-panel 4.20.8, nixpkgs' source at `39b5f66b5e5b`, SHA-256 `Q+QV0NFM3vL92o6ApPI9qmkkmZiqyjo/Q+lRHLudtGg=` in base64.
* Fails: a launcher keeps the hints of the language in which it was added. `launcher_plugin_item_duplicate` in `plugins/launcher/launcher.c:564` loads the entry without `G_KEY_FILE_KEEP_TRANSLATIONS` and writes out the result. The panel loads that copy on later starts.
* Found: 2026-12-16, QEMU, in the installed desktop's U5 user test at `c432b469e`, milestone 92.
* Reproduction: log in to a new account in English, choose Russian in Language, log out and log in again. Hold the pointer over the dock's terminal or file manager. Its hint is still English while the menu uses the new language. The same happens when choosing Kyrgyz.
* Evidence: issue #6332 and its picture, `build/user-test/round-1/qemu/faults/dock-hint-english.png` in the tester's copy.
* Rach2: `nix/desktop/panel-launcher-translations.patch` keeps translations in new copies and restores them to unchanged copies of system entries.
* Status: unreported.
* Next: try the change on Xfce's master and send the change that keeps the translations upstream.

## FreeRDP's AVC444 encoder leaves a chroma-only frame in the second stream

* Project: FreeRDP 3.34.2, `freerdp-3.34.2.tar.gz`, SHA-256 `190007b45a08cccc9a46cd1f792e7e67680a2c545398a3a9a3e99b142e64ba94`.
* Fails: when only the chroma view of a frame changed, `avc444_compress()` sets LC to 2 and writes the chroma stream through `ppAuxDstData`, the second stream, and leaves `ppDstData` as it was (`libfreerdp/codec/h264.c:661` and `:700`). [MS-RDPEGFX] 2.2.4.5 puts the only stream of an LC 2 frame first, the server's writer sends `bitstream[0]` alone for any LC but 0 (`channels/rdpgfx/server/rdpgfx_main.c:904` and `:919`), and the client decodes that first stream as chroma (`libfreerdp/codec/h264.c:875`). The shadow server passes `bitstream[0]` and `bitstream[1]` in that order (`server/shadow/shadow_client.c:1636`) from a zeroed structure (`:1617`), so its chroma-only frames go out with an empty stream and the client's colour lags until the next frame that changes the luma.
* Found: 2026-12-16 on the testing host, in milestone 92 (task 92-6), while writing the RDP server's GFX path on FreeRDP's encoder and reading the shadow server's for comparison.
* Reproduction: missing. A reproduction needs a source whose change is in chroma alone, such as a recoloured area of equal luma, sent through the shadow server to a client that logs its AVC444 streams' lengths.
* Evidence: `rdp/graphics/gfx.c`, `gfx_send()`, the swap of the two streams when LC is 2.
* Rach2: the server swaps `bitstream[0]` and `bitstream[1]` after `avc444_compress()` returns LC 2, in the commit that adds `rdp/graphics/gfx.c`.
* Status: unreported.
* Next: check FreeRDP's master for a change to `avc444_compress()` or the shadow server, write the reproduction above, then report it with the line references and the one-line fix of either side.

## FreeRDP's shadow server ends every frame as number 0

* Project: FreeRDP 3.34.0, nixpkgs' source at `39b5f66b5e5b`, SHA-256 `uTni9ds9Uom0mA8/uyTHMOtjxTtc8AH24fxQPrKCj6Y=` in base64.
* Fails: with the graphics pipeline the shadow server stops sending pictures after eight frames. `shadow_client_send_surface_gfx` copies the start's frame number, still 0, to the end (`server/shadow/shadow_client.c:2084`), and `wrapRdpgfxSurfaceFrameCommand` then gives a new number to its copy of the start alone (line 1501). The client acknowledges the number of the end, 0, so `shadow_encoder_inflight_frames` counts every frame sent as still under way, and the server waits once eight are.
* Found: 2026-12-16, on the testing host, by `rdp/measure/try.sh desktop`, while trying `rdp-measure`.
* Reproduction: start `freerdp-shadow-cli /port:3389 -auth -sec-nla` on an X display where something moves, and connect any client that acknowledges frames. The picture stands after eight frames.
* Evidence: with `WLOG_LEVEL=TRACE` the client logs `RecvEndFramePdu: frameId: 0` for each frame and the server `at most 8 of 8 frames in flight`. Seen with AVC444v2, progressive and RemoteFX in the pipeline.
* Rach2: nothing in Rach2's own server, which is built on the library and not on the shadow server. `try.sh` has the client suspend its acknowledgements, with `/gfx:AVC444,frame-ack:off`.
* Status: unreported.
* Next: check FreeRDP's current master, then send the one-line patch that sets the end's number after the start's.

## FreeRDP's shadow server sends a frame that its encoder skipped

* Project: FreeRDP 3.34.0, as above, with OpenH264 2.6.0.
* Fails: under its default rate control the shadow server sends surface commands whose H.264 stream is empty, so the client decodes nothing and shows the last picture again. `libfreerdp/codec/h264_openh264.c:285` lets OpenH264 skip frames to hold the bit rate, and the server sends what it gets for a skipped frame (`server/shadow/shadow_client.c:1638` and `:1697`) as if it held a picture.
* Found: 2026-12-16, on the testing host, by `rdp/measure/try.sh desktop`, whose clip of 6 frames a second showed 2.
* Reproduction: as above, with a moving picture of much detail, and the client's `/gfx:AVC444,frame-ack:off`.
* Evidence: of 122 surface commands in 20 s, two in three had a stream of length 0, with AVC444v2 and with AVC420. With `/codec:h264:rate-control:cqp`, under which the encoder skips nothing, all 121 frames of the clip were shown.
* Rach2: `try.sh` starts the shadow server with that option. What Rach2's own server does about a skipped frame is in the next entry.
* Status: unreported.
* Next: check FreeRDP's current master, and whether the change that a skipped frame held reaches the next one.

## FreeRDP's server asks a client without Soft-Sync for a UDP tunnel that it does not serve

* Project: FreeRDP 3.34.2, as in the first entry.
* Fails: a server set to offer a tunnel sends the multitransport request also to a client that has UDP but not Soft-Sync, and has made no tunnel for it. `multitransport_server_request_mode()` returns `MT_REQUEST_WAIT` there (`libfreerdp/core/multitransport_server.c:333`), under a comment that no tunnel is offered. The client sends its first datagrams to a port where nothing answers for it, and the connection sequence stands until the client gives up.
* Found: 2026-12-16 on the testing host, in milestone 92 (task 92-37), by reading, while writing the server's UDP transport.
* Reproduction: connect a client that announces `TRANSPORT_TYPE_UDP_FECR` and not `SOFTSYNC_TCP_TO_UDP` to a server with `FreeRDP_SupportMultitransport` on. FreeRDP's own client announces both.
* Evidence: the lines above. The case `udp_declined` of `tests/system/rdp/tcp/cases.sh` checks that Rach2's server does not ask.
* Rach2: `vendor/freerdp/udp-offer.patch` returns `MT_REQUEST_NONE` when the program has an `Offer` callback.
* Status: unreported.
* Next: check FreeRDP's current master, then send the one-line change for the library's own listener too.

## FreeRDP's client deletes a shared directory with what came into it meanwhile

* Project: FreeRDP 3.34.2, as in the first entry.
* Fails: a server that removes an empty directory of a shared drive can remove files with it. `drive_file_set_disposition_information()` looks whether the directory is empty when it is marked (`channels/drive/client/drive_file.c:789`), and `drive_file_free()` removes it at the close with `winpr_RemoveDirectory_RecursiveW()` (`:375`), so that a file made between the two is lost. With `FILE_DELETE_ON_CLOSE` (`:368`) nothing looks at all, and a directory that is full goes whole.
* Found: 2026-12-16 on the testing host, in milestone 92 (task 92-37), by reading, while writing the drives of the RDP server.
* Reproduction: missing. A server that opens a full directory of the drive with `FILE_DELETE_ON_CLOSE` and closes it shows the second case.
* Evidence: the lines above.
* Rach2: `rdp-files` removes a directory only when a list made for that shows it empty, and by the disposition, never by `FILE_DELETE_ON_CLOSE`. The window between the client's look and the close stays.
* Status: unreported.
* Next: check FreeRDP's current master, then send the change to `RemoveDirectoryW()`, which refuses a directory that is not empty.

## Claude Desktop stays blank after the keyring prompt of its first start

* Project: Claude Desktop 19.28495.1 for Debian amd64, `claude-desktop_19.28495.1_amd64.deb`, SHA-256 `ee0369ee509df6869a6181ea3cf25d0815a8fb802899ab5951b262e468f5b011`, with nixpkgs' gnome-keyring 50.0 and the prompter of gcr 3.41.2.
* Fails: when the account has no keyring, Claude's first start asks the secret service for its storage key, gnome-keyring has gcr's prompter open "Choose password for new keyring", and Claude's main thread waits in `ppoll` on one eventfd with no timeout. The window stays white, its own buttons do nothing and SIGTERM is not acted on. The window is focused a second after the prompt opens and covered it in one of two first starts. Answering the prompt creates the keyring, but a second prompt that gnome-keyring queued meanwhile is prepared and never performed, and the window stays white until the program is killed. Which project's code leaves the second prompt waiting is missing: Claude's sources are not public, and gnome-keyring's side was not traced.
* Found: 2026-12-16 on the testing host, in milestone 92 (task 92-14), in the Linux reference guest with its automatic login, while bringing Claude to its sign-in window.
* Reproduction: on a fresh disk, `sh nix/reference/run.sh start nix/apps/claude/default.nix` and `sh nix/reference/run.sh app claude-desktop`. With `--password-store=basic`, or once a keyring exists and is unlocked, the same build draws its welcome page.
* Evidence: not kept in the tree. The guest's user journal showed the prompter's `starting password prompt` for the first prompt and, after the answer, `preparing a prompt` and `returned from the PromptReady method` for the second with no `received PerformPrompt call`; Claude's `logs/main.log` showed `the cookie jar did not answer in time` after 5000 ms.
* Rach2: the login window unlocks the account's login keyring with the login password, or creates it, before the session starts, in the commit that adds `unlock_keyring` to `nix/desktop/login.py`; a session from the login window never meets the prompt. A session with no password still does.
* Status: unreported.
* Next: run the daemon with `G_MESSAGES_DEBUG=all` to see why it leaves the second prompt unperformed, and whether Claude asked for the collection twice; then report to the project at fault.

## FreeRDP's OpenH264 encoder passes off a skipped picture as a coded one

* Project: FreeRDP 3.34.2, as in the first entry, with OpenH264 2.7.0, `openh264-2.7.0.tar.gz`, SHA-256 `5178775c8b440073e70920e97d195efff721c0e56d0a78cc82c919e95d54924d`.
* Fails: what a skipped picture changed never reaches the client. `openh264_compress()` sets `bEnableFrameSkip` for a variable rate (`libfreerdp/codec/h264_openh264.c:285`) and returns 1 with a length of 0 for a picture that OpenH264 skipped (`:416`). It never sets `compressDropped`, so `avc420_compress()` does not return its 2, and it does not read `compressDropDisabled`, by which `avc444_compress()` asks that neither view be skipped (`libfreerdp/codec/h264.c:673`). Both functions then keep the skipped picture as the last one sent, so that a later call with the same damage finds no change. OpenH264 skips the picture after one that overran the rate, which in AVC444 is often the other view of the same frame: the client draws old luma with new chroma or the reverse.
* Found: 2026-12-16, on the testing host, in milestone 92, by typing over a line of 60 ms, 5 Mbit/s and 5% loss, where 48 of 120 letters never appeared.
* Reproduction: `tests/system/rdp/tcp/cases.sh skipped_frames` with FreeRDP built without `openh264-skip.patch`. It failed in each of six runs.
* Evidence: `dev-log/92-apps/rdp-results.md`, and `vendor/freerdp/openh264-skip.patch`.
* Rach2: the patch sets the one flag and obeys the other, and the server sends a skipped frame's damage again, in the commit that adds the patch.
* Status: unreported.
* Next: check FreeRDP's current master, then send the patch. The entry above is the same fault as the shadow server meets it.

## FreeRDP's server gives a channel's chunk its own length for the message's

* Project: FreeRDP 3.34.2, as in the first entry.
* Fails: a message of several chunks from the client ends the server's clipboard. `WTSProcessChannelData()` writes the chunk's length in each `CHANNEL_PDU_HEADER` (`libfreerdp/core/server.c:593`), while `ChannelPduTracker_poll()` takes the first one's for the whole message's and refuses a chunk whose length differs (`libfreerdp/utils/channel_pdu_tracker.c`), as the shorter last one's does. The clipboard's thread then ends, and the connection has no clipboard any more. The RAIL and device channels of the server read through the same function.
* Found: 2026-12-16, on the testing host, in milestone 92, by pasting 2004 characters in a case of the RDP server.
* Reproduction: `tests/system/rdp/tcp/cases.sh clipboard` with FreeRDP built without `channel-length.patch`.
* Evidence: the server logs `totalLength 1600 changed to 818 midway, discarding` and `CheckEventHandle failed with error 13!`; `vendor/freerdp/channel-length.patch`.
* Rach2: the patch writes the message's length, in the commit that adds it.
* Status: unreported.
* Next: check FreeRDP's current master, then send the patch.

## FreeRDP's AVC444v2 encoder puts V in the wrong columns at a width that is not a multiple of 32

* Project: FreeRDP 3.34.2, as in the first entry.
* Fails: the colours of an AVC444v2 frame whose width is not a multiple of 32 are wrong all over the screen. The second picture of a frame holds U in its left half and V in its right. `RGBToAVC444YUVv2()` starts V at half the frame's width (`libfreerdp/primitives/prim_YUV.c:2232`), while the client reads it from half the width rounded up to 32 (`yuv444_combine_work_callback()`, `libfreerdp/codec/yuv.c:503`), which is where Windows servers put it, by FreeRDP's commits `387fa0201a` and `e4fb0c7200`. At 1366 pixels a pixel in an odd column takes the V of one 10 columns to its right, and at 1360 of one 16 columns. A plain page shows it only in its last columns, at 1366 as a pink and green strip, where the client reads the encoder's padding, and at 1360 not at all.
* Found: 2026-12-16, on the Linux reference guest, in milestone 92, as the strip at 1366x768.
* Reproduction: `tests/system/rdp/tcp/cases.sh widths` with FreeRDP built without `avc444v2-width.patch`.
* Evidence: without the patch the page's colour 1D2B3A was D70037 at 12 pixels from the edge at 1366x768, and the red mark E03030 was FF1B2F at 1360x768. With it the page was 1C2B37 up to the last column at both widths, and the case passed.
* Rach2: `vendor/freerdp/avc444v2-width.patch`, which is the upstream commit without its tests.
* Status: fixed upstream after 3.34.2, in commit `e4fb0c7200`, merged on 2026-12-09 by <https://github.com/FreeRDP/FreeRDP/pull/14511>.
* Next: drop the patch with the first release that has the commit. Microsoft's client has not been tried.

## VLC crashes in native QML when a clip opens on the Linux reference

* Project: VideoLAN's Ubuntu 26.04 VLC 4.0.0 RC1, revision r113292, with Qt 6.10.2. The amd64 Qt plug-in's Debian package has SHA-256 `45b464746258db4b14621aab1ce3ceb153d18f5c0ba942af39288b6080c0e1e2`.
* Fails: the Qt interface draws its main window, then gets SIGSEGV when a local clip opens. Native code in `libqt_plugin.so` calls `QQmlPrivate::AOTCompiledContext::initCallValueLookup`, which reaches `QMetaObject::methodOffset` at the fault. The generated source line is missing.
* Found: 2026-12-16 on the Linux reference guest in milestone 92, while trying the local playback case.
* Reproduction: start the VLC module with its pinned Ubuntu Qt runtime. Set `QML_DISK_CACHE=aot,qmlc` in the launcher and open the clip generated by `nix/apps/vlc/prove.sh`. A launch with the clip on the command line also fails.
* Evidence: the guest's coredump showed `libqt_plugin.so+0x910153` immediately below `initCallValueLookup`. With `QML_DISK_CACHE=aot-bytecode,qmlc`, the same plugin decoded the clip and sent the 440 Hz tone to PipeWire.
* Rach2: `nix/apps/vlc/default.nix` chooses QML bytecode through Qt's environment setting and leaves the vendor files intact.
* Status: unreported.
* Next: reproduce with the matching Qt on Ubuntu and check a newer VideoLAN build before reporting the generated QML fault.

## VLC's Wayland shared-memory output leaves the window transparent beside the picture

* Project: VideoLAN's Ubuntu 26.04 VLC 4.0.0 RC1, revision r113292. The source tarball has SHA-256 `ec097f83b6c9c699bd522b0ac2abd4ef04efc38b90f2409c6d88173bebd9996a`.
* Fails: `modules/video_output/wayland/shm.c:174` sizes the Wayland viewport to the fitted picture and leaves the rest of the window's video area undrawn. It also discards the placement's offsets. The Qt interface's transparent surface puts the controls over whatever is behind the window in that area.
* Found: 2026-12-16 in the milestone 92 user test on the Linux reference guest in QEMU. Reproduced on the installed Rach2 desktop in QEMU.
* Reproduction: open the user test's `clip.mp4` in VLC with `--vout=wl_shm`, then resize the window to a different aspect ratio. A 4:3 picture exposes the same area in full screen on a widescreen display.
* Evidence: [issue #6303](https://github.com/toksaitov/rach2/issues/6303) records the first window, the maximized window and reopening the clip. The file manager and Firefox showed through the borders.
* Rach2: `nix/apps/vlc/letterbox.c` adds a video output that fills the whole window with the fitted picture and black borders, using the vendor's VLC binaries as supplied.
* Status: unreported.
* Next: check the current Wayland output before sending a report to VideoLAN.

## VLC draws no subtitle on a VA-API picture for a software video output

* Project: VideoLAN's Ubuntu 26.04 VLC 4.0.0 RC1, revision r113292. The source tarball has SHA-256 `ec097f83b6c9c699bd522b0ac2abd4ef04efc38b90f2409c6d88173bebd9996a`.
* Fails: a film that the GPU decodes plays without its subtitles when the video output is a software one. Such an output names no `subpicture_chromas`, so the core blends the subtitle into the decoder's picture before it converts the picture for the display (`src/video_output/video_output.c:1275-1295` and `:1344-1372`). The blend module has no routine for the VA-API chroma (`Open`, `modules/video_filter/blend.cpp:731-747`), and the core then shows the picture without the subtitle.
* Found: 2026-12-17 on the LENOVO, whose HD 4400 decodes H.264 through the i965 driver, in milestone 92 (task 6250). The guest in QEMU has no such decoder, and the subtitle showed there.
* Reproduction: on a machine with a VA-API decoder, run `vlc -vv --vout=wl_shm --hw-dec --sub-track=0 proof.mkv` with the clip of `nix/apps/vlc/prove.sh`. The run on the LENOVO used Rach2's own software output, `rach2_wl_shm`; the vendor's `wl_shm` was not tried.
* Evidence: that run's log has `no matching alpha blending routine (chroma: YUVA -> VAOP)` and `blending YUVA to VAOP failed` 262 times each. With `--no-hw-dec` it has neither, and the subtitle shows.
* Rach2: `nix/apps/vlc/default.nix` starts VLC with `--no-hw-dec`.
* Status: unreported.
* Next: repeat it with `wl_shm` on current master, and report it. Blending after the conversion when the decoder's chroma is opaque is one repair to propose.

## pam_systemd treats an empty default ambient set as none given

* Project: systemd 262.2, nixpkgs' source at `39b5f66b5e5b`, SHA-256 `BNL7ah1mtw4G94Sbuj9RL7/XDliI3lZFi0XBeQcMtqg=` in base64.
* Fails: `default-capability-ambient-set=` with an empty list leaves the set unset, so the built-in default, `CAP_WAKE_ALARM` for a regular user on a seat, still applies, and no value of the option asks for an empty set. `parse_caps()` changes the mask only for a capability it recognises (`src/login/pam_systemd.c:85` and `:90`), so an empty word, or none, leaves it at `CAP_MASK_UNSET`, which `pick_default_capability_ambient_set()` then fills (`:800` and `:1898`). pam_systemd(8) says the default applies when the option is not specified. A service with `PAMName=` raises the set that PAM left again after its change of user (`src/core/exec-invoke.c:6020` and `:6475`), so every process of such a session holds the capability; `login` and sshd lose it at their `setuid`.
* Found: 2026-12-16 on the testing host, in milestone 92 (task 6293), while taking `CAP_WAKE_ALARM` from the session that the login window starts.
* Reproduction: missing. A reproduction puts `default-capability-ambient-set=` on pam_systemd's line in the PAM stack of a service with `PAMName=`, `User=` a regular account and `XDG_SEAT=seat0`, and reads `CapAmb` of its main process, which the source above says is `0000000800000000`.
* Evidence: `nix/desktop/default.nix`, the comment on `desktop-session@`'s `ExecStart`.
* Rach2: `desktop-session@.service` runs its login shell through `setpriv --inh-caps=-all --ambient-caps=-all`, in the commit that adds it.
* Status: unreported.
* Next: check systemd's main for a change to `parse_caps()`, run the test above, and report it, with a patch that sets the mask to 0 for an empty list.

## bubblewrap takes an inherited ambient capability for file capabilities

* Project: bubblewrap 0.13.1, nixpkgs' source at `39b5f66b5e5b`, SHA-256 `sgIATYiBYbHaftA+ShIqfxS3OScz7VurjPciL2WB1oQ=` in base64.
* Fails: bubblewrap run by an ordinary user, not set-user-ID, ends with `Unexpected capabilities but not setuid, old file caps config?` when its caller passed it an ambient capability. `acquire_privs()` refuses any permitted capability of a caller that is not root (`bubblewrap.c:805` and `:810`), with `has_caps()` reading the permitted set (`:711`), and the comment there takes it for a binary given file capabilities. An ambient capability lands in the permitted set at `execve`, and systemd gives one, `CAP_WAKE_ALARM`, to every graphical session on a seat ([pam_systemd's entry above](#pam_systemd-treats-an-empty-default-ambient-set-as-none-given)), so every program in nixpkgs' FHS environment, which is bubblewrap, fails to start from such a session.
* Found: 2026-12-16 on the testing host, in milestone 92, by the user test's run on the Linux reference (task 6284), where IntelliJ IDEA, Rider, CLion, Steam and Claude did not open from the menu.
* Reproduction: as task 6284's tester reports it, in a session from the login window before the fix `grep CapAmb /proc/self/status` gave `0000000800000000`, each of the five logged the message above, and `setpriv --ambient-caps=-all idea` opened IDEA's window. After the fix each of the five opened its first window from the menu, its `bwrap` with `CapPrm` and `CapAmb` 0.
* Evidence: the tester's report on task 6293's issue on GitHub; the journal and pictures of the check, not kept in the tree.
* Rach2: the session holds no capability, as the entry above says, and the five programs open, in the same commit.
* Status: unreported.
* Next: check bubblewrap's main for a change to `acquire_privs()`, and propose that it lower an inherited ambient set, or name it in its message, in place of refusing.

## xfce4-panel's autohiding panel takes the keyboard each time it shows under labwc

* Project: xfce4-panel 4.20.8, nixpkgs' source at `39b5f66b5e5b`, SHA-256 `Q+QV0NFM3vL92o6ApPI9qmkkmZiqyjo/Q+lRHLudtGg=` in base64, under labwc 0.20.2 with gtk-layer-shell 0.10.1.
* Fails: a window that becomes active over a maximized one does not get the keys, which go to the dock. The panel asks for on-demand keyboard interactivity (`panel/panel-window.c:716`), and with intelligent autohide on Wayland it hides while the active window is maximized and shows when another becomes active (`:3130`); it hides by unmapping its window (`:1928`), so each showing maps a new layer surface. labwc gives the keyboard to an on-demand layer surface of the top or overlay layer as it maps (`src/layers.c:421` and `:426`). A program started from the menu, the dock or labwc's own key, a dialog such as Writer's Save, Impress's slide show and a window just unmaximized all lose the keyboard to the dock until a click.
* Found: 2026-12-16 on the testing host, in milestone 92, by task 6284's user test on the Linux reference, and traced in task 6285.
* Reproduction: `sh nix/reference/run.sh start` without `panel-keyboard.patch`; start Firefox from the menu, which opens maximized, then a terminal from the menu, and type a command four seconds later. With labwc's `--debug`, the log shows `new layer_surface` and `interactive-on-demand` for the dock 0.39 s after the terminal's `[map]`. A command was lost in 2 of 2 starts from the menu and 2 of 2 by Super+Enter; Writer's Save As over a maximized Writer lost the name in 2 of 2, and Impress's slide show over a maximized Impress missed its Esc in 2 of 2.
* Evidence: `nix/desktop/panel-keyboard.patch`. The logs and pictures of the check are not kept in the tree.
* Rach2: `nix/desktop/panel-keyboard.patch` keeps the keyboard with the active window when the panel maps or is clicked. Whisker Menu requests keyboard input on its own layer surface. With the first version of the patch, over a maximized window, 8 of 8 terminals started from the menu, 8 of 8 from the dock and 8 of 8 by Super+Enter ran their command, and Writer's Save As took its name, Impress's slide show ended at Esc and an unmaximized Writer took its text, 8 of 8 each.
* Status: unreported.
* Next: check xfce4-panel's master for a change to the panel window's keyboard mode, then send the patch. The GNU root runs Debian's xfce4-panel under labwc 0.8.3 with the same dock, and was not tried.

## NixOS's cache serves compressed listings without their encoding

* Project: <https://cache.nixos.org>, as it answered on 2026-12-16. The program that stored the files, and its version, are missing.
* Fails: a listing, `HASH.ls`, that is stored compressed with Zstandard comes as `application/json` with no `Content-Encoding`, so an HTTP client hands on the packed bytes as if they were the JSON. The code that does it is not known.
* Found: 2026-12-16, in the Linux reference guest and on the testing host, in milestone 92, when `tools/nix/space.sh` asked for 2352 MiB for TeX Live, whose archives unpack to 5990.
* Reproduction: `curl -s --compressed -D - https://cache.nixos.org/ldk0nd4rsrxccg85yfm54m4pghinjd8d.ls | head -c 1000`. The answer names no encoding, and its body begins with the bytes 28 B5 2F FD.
* Evidence: of the 5170 listings of TeX Live's paths, the 4470 without the header are all compressed and were last modified in June 2026; the 700 with `content-encoding: zstd` are of November and December.
* Rach2: `tools/nix/space.sh` knows such a listing by its first bytes and reads it with `zstd`, in the commit that adds this entry.
* Status: unreported.
* Next: find what stored the listings of June 2026, and whether it was corrected since, then ask the NixOS infrastructure team to set the header on the stored files.

## curl never ends a parallel transfer that it should retry

* Project: curl 8.18.0, Ubuntu 26.04's package 8.18.0-1ubuntu2.8.
* Fails: with `--parallel` and `--retry`, a transfer that has timed out is not made again, and curl does not exit. It polls its own event descriptor once a second with no socket in the set. The code that does it is not known.
* Found: 2026-12-16, on the testing host, in milestone 92, when `tools/nix/space.sh` stopped among the records of TeX Live's paths after NixOS's cache had left requests without an answer.
* Reproduction: serve a file with an HTTP server that leaves the first request without an answer, and run `curl --parallel --retry 4 --speed-limit 1 --speed-time 3 URL`. It was still running after 60 s. Without `--parallel` it had the file after 4 s.
* Evidence: with 51 such requests, of which every third had no answer the first time, curl was stopped after 60 s in each of four runs, with the files of the others there. curl 8.14.1 of macOS got the file in 4 s.
* Rach2: `tools/nix/space.sh` leaves out `--retry` and asks again itself, in the commit that adds this entry.
* Status: unreported.
* Next: try curl's current master, find the commit after 8.14.1 that brought it, then report it.

## LibreOffice shows the language of LC_MESSAGES and passes over LANGUAGE

* Project: LibreOffice 26.8.3 for Linux amd64, `LibreOffice_26.8.3_Linux_x86-64_deb.tar.gz`, SHA-256 `e7cd3538e85818ff9dd9bb65386769fde927011242aace5a144989f4000dcabf`, with its Russian interface pack, `LibreOffice_26.8.3_Linux_x86-64_deb_langpack_ru.tar.gz`, SHA-256 `bd272a153232dcfe7fadeffea235087939bce072458441d59285e70b0232b84e`.
* Fails: LibreOffice takes the language of its menus from the locale of LC_MESSAGES and reads no further. With `LANG=ky_KG.UTF-8` it opens in English, though its Russian pack is installed, whether `LANGUAGE` is `ky:ru`, as gettext's programs read it to show Russian, or `ru` alone; with `LC_MESSAGES=ru_RU.UTF-8` beside the same `LANG` it opens in Russian whatever `LANGUAGE` says. The code that chooses the language is missing: LibreOffice's source was not read.
* Found: 2026-12-16 on the testing host, in milestone 92 (#6291), in the Linux reference guest, while making LibreOffice follow a Kyrgyz session.
* Reproduction: `sh nix/reference/run.sh start nix/apps/libreoffice/default.nix`, then in the session `env LANG=ky_KG.UTF-8 LANGUAGE=ru .../opt/libreoffice26.8/program/soffice --writer` opens in English, and `env LANG=ky_KG.UTF-8 LANGUAGE=ky:ru LC_MESSAGES=ru_RU.UTF-8 .../soffice --writer` in Russian, with Kyrgyz as the document's language.
* Evidence: not kept in the tree; the environments were read from `/proc/PID/environ` of `soffice.bin` and the languages from pictures of the screen.
* Rach2: the launcher sets `LC_MESSAGES` to the locale of the first language in `LANGUAGE` that LibreOffice has, by `rach2.apps.libreoffice.locales`, in the commit that adds `locales` to `nix/compat/default.nix`.
* Status: unreported.
* Next: find in LibreOffice's source where the language of the menus is chosen, in `desktop/source/app/langselect.cxx` and the locale backend of `shell/`, and whether it means to read `LANGUAGE`; check master; then report.

## Firefox leaves its welcome page in English when it updates a language pack under it

* Project: Firefox 162.0, nixpkgs' `firefox-unwrapped-162.0` at nixpkgs `39b5f66b5e5b`, with Mozilla's Russian language pack for it, `ru.xpi` of release 162.0, SHA-256 `0z/zcZmxU94IRutISFBLoLumXbzZ7znTz1UB5niGoNo=` in base64.
* Fails: in a new profile whose Russian pack Firefox installed from its distribution directory as it started, the welcome page opens in Russian, and about a minute later its title and text turn English, and were still English half a minute after that, while the menus and the address bar stay Russian. In that minute the add-on update timer had replaced the pack in the profile with Mozilla's newer build of it for 162.0: the file grew from 638,089 to 638,158 bytes. With updates of the pack turned off, the page stayed Russian past two minutes. The code that leaves the page untranslated is missing: Firefox's source was not traced.
* Found: 2026-12-16 on the testing host, in milestone 92 (#6291), in the Linux reference guest, in a Russian and in a Kyrgyz session, with Firefox started from the dock.
* Reproduction: the reference with `nix/locales/default.nix` less its `updates_disabled` policy, a Russian session, no `~/.config/mozilla`; start Firefox and watch the welcome page for 90 s.
* Evidence: not kept in the tree; the pack's size and mode in the profile's `extensions/`, `app.update.lastUpdateTime.addon-background-update-timer` in `prefs.js`, and pictures of the screen at 30 and 90 s.
* Rach2: the system's policy turns off updates of the Russian pack, which changes with Firefox through Nix, in the commit that adds the pack to `nix/locales/default.nix`.
* Status: unreported.
* Next: reproduce on Mozilla's own build of the current release with a pack installed by hand and an update offered, and see whether the page follows the second `intl:app-locales-changed`; then report.

## Firefox forgets a request in its TLS handshake when the network changes, and then cannot quit

* Project: Firefox 162.0, nixpkgs' `firefox-unwrapped-162.0` at nixpkgs `39b5f66b5e5b`; the lines are of Mozilla's tag `FIREFOX_162_0_RELEASE`.
* Fails: a change of a network interface makes Firefox mark its active HTTP/1 connections (`nsHttpConnectionMgr::OnMsgVerifyTraffic`, `netwerk/protocol/http/nsHttpConnectionMgr.cpp:2708`), and 5 s later, `network.http.network-changed.timeout`, it closes each that moved no byte since. `ConnectionEntry::PruneNoTraffic` (`ConnectionEntry.cpp:823`) calls `nsHttpConnection::Close`, which closes the socket and, unlike `CloseTransaction`, does not tell the connection's request. A request that waits for its answer still gets an error, but one whose connection is in its TLS handshake gets no answer, no error and no timeout, since the handshake's own limit of 30 s (`nsHttpConnection.cpp:1403`) went with the connection. When that request is the add-on manager's, the task that awaits it blocks shutdown: the window closes, the process stays, and after 60 s `AsyncShutdown` ends it as a crash. The blockers seen are GMPProvider (`AddonManager.sys.mjs:620`, `GMPProvider.sys.mjs:825`) and `AddonRepository Background Updater` (`AddonRepository.sys.mjs:698`).
* Found: 2026-12-17 in milestone 92's user test on the LENOVO, where a Docker bridge came up, and the same day in QEMU on the testing host, on Rach2 and on Linux 6.18.67.
* Reproduction: start Firefox with a new profile; 9.5 s later drop all TCP input from port 443 but SYN-ACKs, so that connections open and their handshakes stall; 2.5 s later add a bridge with an address and remove it; quit 7 s after that. Six of six quits hung on Rach2, and both that were tried on Linux. Without a quit: a page that fetches an `https` address whose server accepts and says nothing, and a bridge that comes and goes, leave the fetch with no answer and no error 150 s later, where one that waits for its answer fails after 5 s.
* Evidence: [issue #6407](https://github.com/toksaitov/rach2/issues/6407); `firefox-network.md` beside this file, whose rounds 8 and 39 hung on Linux with a bridge that came and went, though their requests were not traced.
* Rach2: the system's policy sets the time to 60 s (`nix/desktop/default.nix`), past the handshake's 30, so a stalled handshake ends with an error. None of six forced quits hung with it. Firefox itself is not patched.
* Status: unreported.
* Next: reproduce on Mozilla's own build of the current release with the page above, then report it with a patch that closes the request with the connection.

## Telegram Desktop ends on a null pointer where no keymaps are installed

* Project: Telegram Desktop 7.5.3 for Linux, from telegram.org, SHA-256 `41e235af345d56fc4196c83710d7dc1fc1b3297a56731c04c26ff5599bc916a5`, with the libxkbcommon it carries, whose version is missing.
* Fails: the program ends on a null pointer as its first window opens when `/usr/share/X11/xkb` does not exist. Its own libxkbcommon looks for the keymaps there. The address, and the code that follows the null pointer, are missing.
* Found: 2026-12-15 on the testing host, in milestone 92 (task 6054), on the Linux reference.
* Reproduction: on a NixOS system with nix-ld and no `/usr/share/X11/xkb`, unpack the archive and start `Telegram` in a Wayland session.
* Evidence: `nix/compat/default.nix`, the comment on `/usr/share/X11/xkb`. The trace of the crash was not kept.
* Rach2: `nix/compat/default.nix` links `/usr/share/X11/xkb` to xkeyboard-config's keymaps, since `81dac8014` on the reference and `a8b3a1d90` in the system.
* Status: unreported.
* Next: take a backtrace with the link removed, try the current release, and report it with the failed load of the keymap named.

## NixOS's Docker module leaves nft out of dockerd's path

* Project: nixpkgs' source at `39b5f66b5e5b`, its module `nixos/modules/virtualisation/docker.nix`, with Docker 29.10.1.
* Fails: with `virtualisation.docker.daemon.settings."firewall-backend" = "nftables"`, dockerd ends at its start with "failed to find nft tool". The unit's `path` has `kmod`, ZFS where it is the storage driver, and `extraPackages` (`docker.nix:233`), so the program that the setting needs is not found.
* Found: 2026-12-15 on the testing host, in milestone 92 (task 6107), on the Linux reference.
* Reproduction: enable Docker in a NixOS configuration with that setting and no `extraPackages`, and read `journalctl -u docker`.
* Evidence: `nix/containers/default.nix`, and the module's lines above.
* Rach2: `nix/containers/default.nix` sets `virtualisation.docker.extraPackages = [ pkgs.nftables ]`, since `6befaee74`.
* Status: unreported.
* Next: check nixpkgs' master, then propose that the module add `nftables` to the path when the setting asks for it.

## Prism Launcher's AppImage looks for FUSE's helper in /usr/bin alone

* Project: the AppImage runtime inside `PrismLauncher-Linux-x86_64.AppImage` of Prism Launcher 12.0.0, SHA-256 `272c0a3278a8035dd3fcee9dc124783cc27d4c8b9f820684704034b0786b6863`. The runtime's own version is missing.
* Fails: the AppImage does not mount itself on a system whose `fusermount3` is not in `/usr/bin`. The FUSE library inside it tries `/usr/bin/fusermount3` and then `/usr/bin/fusermount`, and does not search `PATH`. It also opens the file for reading to see whether it is there, so a helper that users may execute but not read, as NixOS installs it, counts as missing.
* Found: 2026-12-16 on the testing host, in milestone 92 (task 6292), on the Linux reference.
* Reproduction: `sh nix/apps/prism/prove.sh appimage` on a system without the two links that `nix/compat/default.nix` makes; with them it passes.
* Evidence: `nix/apps/prism/prove.sh`, and the comment on `programs.fuse.enable` in `nix/compat/default.nix`.
* Rach2: `nix/compat/default.nix` links both names into `/usr/bin` and lets users read the helper, since `91f459c35`. `FUSERMOUNT_PROG` also names the helper to this runtime.
* Status: unreported.
* Next: find the runtime's version, check the AppImage project's current one, and propose a search of `PATH` with a test for execution in place of the open.

## ctr reports a failed resize when a command with a terminal ends at once

* Project: containerd 2.4.1, nixpkgs' source at `39b5f66b5e5b`, SHA-256 `wp4cP3kYm1k9ZPj9B37dQx8//1Ept8aIfZseob9Nyv0=` in base64.
* Fails: `ctr task exec -t` sometimes prints an error, "resize pty", after the output of a command that ran well. It starts the process and then sets the terminal's size (`cmd/ctr/commands/tasks/exec.go:180`, `tasks_unix.go:50`), and logs an error when the process has ended in between. The exit status is right.
* Found: 2026-12-16 on the testing host, in milestone 92 (task 6198).
* Reproduction: `script -qec 'ctr task exec -t --exec-id e1 TASK /bin/busybox tty' /dev/null`, repeated; the complaint depends on which comes first. How often it comes is missing.
* Evidence: `tests/system/containers/runtime/engine/guest.sh`, the comment on `ctr exec -t`. From the code, Linux has it too; it was not looked for there.
* Rach2: nothing in the system. The check reads the first line alone.
* Status: unreported.
* Next: count it on Linux, then propose that `HandleConsoleResize` pass over an error that says the process is gone.

## Parole shows a video in a second window on Wayland

* Project: Parole 4.20.0, nixpkgs' source at `39b5f66b5e5b`, SHA-256 `I1wZsuZ/NM5bH6QTJpwd5WL9cIGNtkAxA2j5vhhdaTE=` in base64, under labwc 0.20.2.
* Fails: a video opens in two windows, the bare picture in one and the controls in another behind it, whose own picture is black. Closing the picture says "GStreamer backend error: Output window was closed". Parole gives GStreamer's sink its window on X11 alone (`src/gst/parole-gst.c:429`), so on Wayland the sink opens a window of its own. The build option `ENABLE_WAYLAND` (`meson.build:90`) is used by no source file.
* Found: 2026-12-16 on the testing host, in milestone 92 (task 6290), by the user test on the Linux reference.
* Reproduction: open an MP4 file in Parole in a Wayland session.
* Evidence: the tester's table on task 6295's issue on GitHub. The pictures are not kept in the tree.
* Rach2: `nix/desktop/` opens a video in VLC, or in mpv where VLC is not installed, since `94cd26948`.
* Status: unreported.
* Next: check Parole's master for a sink that draws in a GTK widget, and otherwise report it.

## xfce4-panel's hidden strip maps again and again under a resting pointer

* Project: xfce4-panel 4.20.8, nixpkgs' source at `39b5f66b5e5b`, SHA-256 `Q+QV0NFM3vL92o6ApPI9qmkkmZiqyjo/Q+lRHLudtGg=` in base64, under labwc 0.20.2 with gtk-layer-shell 0.10.1.
* Fails: while the dock is hidden and the pointer rests on the screen's bottom edge, the thin strip that waits for the pointer maps again about every 229 ms. The cause is missing.
* Found: 2026-12-16 on the testing host, in milestone 92 (task 6285), with labwc's `--debug` log.
* Reproduction: `sh nix/reference/run.sh start`, with labwc run with `--debug`; maximize a window, so that the dock hides, leave the pointer on the bottom edge and watch the log for `new layer_surface`.
* Evidence: the tester's note on task 6285's issue on GitHub. It comes with and without `nix/desktop/panel-keyboard.patch`.
* Rach2: nothing. The strip takes no keyboard, so no key is lost.
* Status: unreported.
* Next: trace the panel's enter and leave events against the maps, and measure what it costs in processor time before reporting it.

## Prism Launcher's first start takes no language chosen in Quick Setup

* Project: Prism Launcher 12.0.0, the portable release `PrismLauncher-Linux-Qt6-Portable-12.0.0.tar.gz`, SHA-256 `2a3e849fa41c1b19721c13d8b9a4058eb883ba75bcd8986982811fbb5b4390bb`.
* Fails: with a fresh data directory, a language chosen in Quick Setup or in Settings is saved and its file downloaded, but the launcher stays in English until it starts again. `Language` is empty at the start, so `m_noLanguageSet` is still false when the index arrives (`launcher/translations/TranslationsModel.cpp:209`), and the change of the directory that the index's link raises comes after it and selects the empty language, which sets `m_noLanguageSet` for good (`:447`). From then on a change of the directory no longer reads it again (`:197`), so a downloaded `mmc_ru.qm` is never taken as the language's file and `selectLanguage` loads nothing. The order is Qt's: the poll after the link returns the inotify descriptor ready, and the queued success of the download is delivered first.
* Found: 2026-12-16 on the testing host, in milestone 92 (task 92-33), on Rach2's installed desktop in QEMU, while recording Prism's languages.
* Reproduction: start `prismlauncher --dir DIR` with DIR empty, choose Russian on Quick Setup's first page, and finish it. The pages and the main window stay English; the log has `Got translation: "ru"` and no `Loading Application Language File`. Start it again with the same DIR and it is Russian.
* Evidence: not kept in the tree. Under strace the index came by `openat(O_TMPFILE)` and `linkat`, then one `poll` returned the eventfd and the inotify descriptor both ready, and the log has `Got translations index!` before `Dir changed` and `Selected invalid language ""`.
* Rach2: nothing. The Readme of `nix/apps/prism` says the language takes effect at the next start.
* Status: unreported.
* Next: check Prism's develop branch for a change to `indexReceived` or `translationDirChanged`, try the same steps on Linux, then report it with the order of events above.

## portal-wlr can lose the left edge of merged screen damage

* Project: xdg-desktop-portal-wlr 0.7.1, `xdg-desktop-portal-wlr_0.7.1.orig.tar.xz`, SHA-256 `209a73a6973f749425596bd242e9d4064177562975ef4d535697eb6788fa252c`.
* Fails: `merge_damage` in `src/screencast/screencast_common.c:425` compares the first rectangle's x with the second rectangle's y when choosing the left edge. If the first begins at x=20 and the second at x=80, y=10, the merged rectangle starts at x=80 and misses the first rectangle.
* Found: December 16, 2026, during the source inspection recorded in task #6074.
* Reproduction: Start screen sharing on a wlroots compositor. Make more than four disjoint changes in one update so the fourth and fifth rectangles have the coordinates above. Compare the producer's video-damage metadata with the copied pixels.
* Evidence: `vendor/gnu/portal-wlr/sources.txt` pins the archive. Its `src/screencast/wlr_screencast.c:206-209` merges each rectangle after the fourth into the fourth.
* Rach2: `rdp/capture/pipewire.c` compares mapped frames with the preceding picture and marks DMA-BUF frames wholly changed. The direct compositor source receives the compositor's damage.
* Status: unreported.
* Next: Check the current upstream source and reproduce the metadata fault with a running compositor before reporting.

## gnome-keyring does not put a keyring made by PAM's unlock on the bus

* Project: gnome-keyring 50.0, nixpkgs' `gnome-keyring-50.0.tar.xz`.
* Fails: a login keyring that `pam_gnome_keyring` creates through the control socket of a running daemon is listed in the Secret Service's `Collections` but has no object on the bus, so `CreateItem` on it, and on the alias `default`, is `UnknownMethod: Object does not exist at path`. `gkd_secret_service_init_collections` registers the collections found as the service starts (`daemon/dbus/gkd-secret-service.c:944`), and `control_unlock_login` (`daemon/control/gkd-control-server.c:79`) creates one later without `gkd_secret_service_emit_collection_created`, which would register it.
* Found: 2026-12-16 on the testing host, in milestone 92 (task 92-30), after the first login of an account on Rach2, and then alike on NixOS's own Linux kernel.
* Reproduction: as an account with no `~/.local/share/keyrings`, have the session bus start `org.freedesktop.secrets`, authenticate through a PAM stack of `pam_unix` and `pam_gnome_keyring`, and ask `busctl --user get-property org.freedesktop.secrets /org/freedesktop/secrets/collection/login org.freedesktop.Secret.Collection Locked`.
* Evidence: the error above on both kernels, also after a log out and a login with the same daemon still running.
* Rach2: `nix/desktop/login.py` starts the daemon a second time when the keyring it has unlocked is not on the bus.
* Status: unreported.
* Next: check gnome-keyring's main branch, then report it with the two places above.

## alsa-lib's OSS plugin takes neither the buffer OSS grants nor the room its user waits for

* Project: alsa-plugins 1.2.12, `alsa-plugins-1.2.12.tar.bz2`, SHA-256 `7bd8a83d304e8e2d86a25895d8dcb0ef0245a8df32e271959cdbdc6af39b66f2`, its `oss/pcm_oss.c`.
* Fails: `oss_hw_params` asks for the fragments by `SNDCTL_DSP_SETFRAGMENT` and never reads with `SNDCTL_DSP_GETOSPACE` how many it was granted, so on a device that grants another count its positions wrap at the wrong place. The plugin also gives the device's descriptor to poll as it is and has no `poll_revents`: poll is ready with one fragment free, whatever `avail_min` is, and PipeWire in its interrupt mode, which waits until half the buffer is free, is woken again and again without writing.
* Found: 2026-12-16 on the testing host, in milestone 92 (task 92-30), with PipeWire 1.6.12 on Rach2's `/dev/dsp`.
* Reproduction: a PipeWire `api.alsa.pcm.sink` on `pcm.x { type oss }` with `api.alsa.disable-tsched = true` and 8 periods of 1024 frames; play 5 s of sound and read PipeWire's processor time, which was 4 to 5 s. With 3 periods, where Rach2 grants 5, the offsets disagree.
* Evidence: the two figures above and the plugin's source. Not tried on Linux's OSS emulation.
* Rach2: `nix/system/sound.nix` has PipeWire keep time by its own timers, and asks for 16 periods, which the kernel grants.
* Status: unreported.
* Next: check the project's master, try it on Linux's `snd-pcm-oss`, then report it.

## garcon does not see a directory of entries change when a link on its path is replaced

* Project: garcon 4.20.0, nixpkgs' source at `39b5f66b5e5b`, SHA-256 `MeZkDb2QgGMaloO6Nwlj9JmZByepd6ERqpAWqrVv1xw=` in base64.
* Fails: a menu does not load again when a directory of programs' entries becomes another directory. garcon watches each one with `g_file_monitor()` (`garcon/garcon-menu.c:1998`), which follows the links of the path to the directory they lead to at that moment. A change of a Nix profile or of a NixOS system replaces a link, `~/.local/state/nix/profiles/profile` or `/run/current-system`, and leaves the old directory as it is, so no event comes. The first program of an account does show, since its directory was not there before.
* Found: 2026-12-16 on the testing host, in milestone 92, by task 6300's user test on the Linux reference, and traced in task 6304.
* Reproduction: `sh nix/reference/run.sh start` without `garcon-links.patch`; as `desktop`, `nix profile add` one program with a menu entry, open the menu, add a second one and look for it in the menu. As task 6300's tester reports it, the second and the third were missing until the next login, and a removed one stayed.
* Evidence: `nix/desktop/garcon-links.patch`. The pictures of the check are not kept in the tree.
* Rach2: garcon watches each link on the path too, and when one is replaced it empties its cache of entries and asks for the menu to be loaded again, by `nix/desktop/garcon-links.patch` in the commit that adds it. With it, in an open session on the reference, a second and a third program came into the menu 5 s after the installation, the first went when it was removed, one that a switch of the system added came and went with it, an entry with the same name and other contents showed the new ones, and an account whose profile was there at its login saw the same.
* Status: unreported.
* Next: check garcon's master for a change to the monitors, then send the patch. nixpkgs has a patch of the same purpose for GLib, `glib-appinfo-watch.patch`, which names the profiles' directories; garcon's names none.

## GTK keeps an icon theme when a link leads to another directory of the same time

* Project: GTK 3.24.52.
* Fails: an icon that a newly installed program brings is not found by a program that is running. GTK looks every five seconds at most whether a theme's directory has changed, and compares only its modification time (`gtk/gtkicontheme.c:2768`). Every directory of a Nix store has the same time, so a profile's `share/icons/hicolor` that a link now leads to elsewhere passes for the old one.
* Found: 2026-12-16 on the testing host, in milestone 92, by task 6304 on the Linux reference.
* Reproduction: in the reference, with a program in the account's profile that has an icon, log in, `nix profile add` Geany, and open the menu of the desktop's background for the first time, with xfdesktop built on a garcon that does not refresh the icons then. Geany's entry had a blank icon.
* Evidence: `nix/desktop/garcon-links.patch` and `nix/desktop/whisker-icons.patch`. The picture is not kept in the tree.
* Rach2: garcon-gtk and the Whisker Menu set the icon theme's search path to what it is before a menu is loaded, which has GTK read the themes again, by the two patches in the commits that add them. Geany, Mines, Chess and Sudoku then had their icons in the Whisker Menu, and Geany and Sudoku in the desktop's.
* Status: unreported.
* Next: check the `gtk-3-24` branch, and propose that it compare the directory's device and inode with its time.

## nixpkgs' Steam leaves out the 32-bit libXrandr that the bootstrap's updater needs for its window

* Project: nixpkgs at `39b5f66b5e5b`, its `steam` 1.0.0.87 (`pkgs/by-name/st/steam/package.nix`), with Valve's `steam_1.0.0.87.tar.gz`, SHA-256 `649375d2f9377f8009aaf3e2ff09978041eb9114897d9c5a3886f1d82e27ba1f`, whose `bootstraplinux_ubuntu12_32.tar.xz`, SHA-256 `fba17e3c7550bfcd35bc7f60e04a0f7ba4dad21ce8c8a5704d257c37ce1c9c36`, holds the updater `ubuntu12_32/steam`, SHA-256 `edae4158ad600e1f2fff711cd2335dc377eb12afbfbbf0048f9485565c1c177b`, built on 24 June 2026.
* Fails: at Steam's first start the updater downloads and unpacks 505 MB with its progress printed to the journal and no window, so the screen shows nothing for minutes. The updater's child for its window opens it only when `dlopen` finds the 32-bit `libX11.so.6`, `libGLX.so` and `libXrandr.so.2`; otherwise it chooses the console without a message (the check at `0x2cadc0` of the updater, which returns false at `0x2cae1a`, `0x2cba8b` and `0x2cbb34`, and the child's choice at `0x2c4721`). The FHS environment's 32-bit libraries are `multiPkgs` (`package.nix:75`), which have no libXrandr, and the bootstrap's own runtime has none either. The second download, made by the client the first one installed, has the full runtime with its libXrandr and shows its window.
* Found: 2026-12-16 on the testing host, in milestone 92 (task 6294), first on the Linux reference by the user test's run (task 6284), then on Rach2 in QEMU, where `updateui_child.txt` says `Using update UI: console` and the child had mapped libX11 and libGLX but no libXrandr.
* Reproduction: start Steam of nixpkgs' module for an account that never had it, in a graphical session, and read `~/.local/share/Steam/logs/updateui_child.txt`, or the journal, for `Using update UI:`.
* Evidence: `nix/apps/steam/default.nix`, the comment on `extraLibraries`; `nix/apps/steam/Readme.md`, Results.
* Rach2: `nix/apps/steam` adds `libxrandr` to the environment's `extraLibraries`, with which the first download's window shows 11 s after the menu, in the commit that adds it.
* Status: unreported.
* Next: check nixpkgs' master for a 32-bit libXrandr in `multiPkgs`, then send that as a patch, with Valve's silent fallback to the console as the reason.

## VS Code acknowledges a maximized configure with a frame of its normal size

* Project: Visual Studio Code 1.150.0 for Linux amd64, `code_1.150.0-1796795979_amd64.deb`, SHA-256 `62f0f3444fd6da00b5cbb5112e35c32d974913be7d19aa9c3b42eafc20dd706e`, which is Electron 43.8.13 with Chromium 150.0.7871.250, under labwc 0.20.2 and wlroots 0.20.2 of nixpkgs at `39b5f66b5e5b`.
* Fails: a window that Code restores maximized can come back at its normal width, 1232 of the screen's 1366 pixels, at a later change of focus, and stays so until it is unmaximized and maximized again. When labwc handles Code's first commit before it reads Code's `set_maximized`, it sends two configures, 0 by 0 with no state and then 1366 by 741 maximized (labwc's `src/xdg.c:219` and `:522`). Code commits a frame of its normal size for the first, a 1232 by 783 buffer with the geometry 1200 by 741 at 16,10. It then acknowledges the configure of its activation, 1366 by 741, maximized and activated, with a buffer still 1232 by 783 and the geometry 1366 by 741 at 0,0. The effective geometry is the one set, clipped to the surface, 1232 by 741, and is recomputed only when the client sets a geometry again (wlroots' `types/xdg_shell/wlr_xdg_surface.c:261-265`, as xdg-shell says), which Code does not do, since its own geometry stays 1366 by 741 when its full frames follow. labwc takes each commit's geometry as the window's size and keeps it for its later configures (`src/xdg.c:337-360`), so at the next change of focus it sends 1232 by 741 with the maximized state, and Code draws that. Where Chromium attaches the old frame with the new geometry is missing: the source of this build is not kept.
* Found: 2026-12-16 on the testing host, in milestone 92, by task 6208's user test U10 in QEMU at `c432b469e`, after Code's Update opened Firefox over it and Firefox ended; traced in task 6331 on Rach2 and on the Linux reference.
* Reproduction: on Rach2, `make ARCH=x86_64 nix-desktop NIX_MODULES='[ /PATH/nix/apps/vscode ]'`, then `tests/system/installed-desktop/run.sh start` and `login`. Start Code in the account with `WAYLAND_DEBUG=1`, maximize it, close it and start it again; press Update in its title bar, or run Help: View License, either of which opens Firefox over it; in Firefox press Ctrl+Q and then Alt+F4. Code came back 1232 pixels wide in 1 of 1 tries at `7240a80ca`, with both configures in its trace. On the Linux reference, `sh nix/reference/run.sh start nix/apps/vscode/default.nix`, the same steps kept the full width in 2 of 2, one with Code held to a quarter of a processor: labwc read the commit and `set_maximized` together and sent one configure, maximized. Through a relay that passed Code's requests on in one write up to each `wl_surface.commit` and waited 20 ms after it, labwc sent the two configures and Code came back 1232 pixels wide in 1 of 1.
* Evidence: the traces and pictures of the check are not kept in the tree.
* Rach2: nothing. Rach2's stream sockets queue a small send whole and give a reader every queued write up to one with descriptors, as Linux's do (`rach2/sys/ipc/unix.c`, `send_conn` and `recv_stream`), so which of the two orders labwc sees depends only on when Code's requests reach it, and either is allowed.
* Status: unreported.
* Next: repeat the relay's steps with a current Chromium under labwc, find the code in Chromium's Wayland window that commits a frame of the old size with the new geometry, and report it to Chromium. A labwc that keeps the size it set for a maximized view, in place of the committed one at `src/xdg.c:359-360`, would hide the fault; it was not tried.

## e2fsck does not find a loop of directories that no path from the root reaches

* Project: e2fsprogs 1.47.4, `vendor/e2fsprogs/e2fsprogs-1.47.4.tar.gz`, SHA-256 `da274408bebbfd13a5a2fc3cfc66e3ffff17c48534673aa67f88d49b99123b96`.
* Fails: two directories that name each other, with each one's `..` naming the other and no entry outside them, pass pass 3 as connected, so neither `-p` nor `-y` reconnects them and their files stay out of reach. `check_directory` marks each directory it climbs through as done and stops at the first one marked already (`e2fsck/pass3.c:309`), on the assumption that a marked directory was found connected; a loop's own start is marked by the same climb, so the climb stops there. It offers `PR_3_LOOPED_DIR` only on its second try (`:322` and `:346`), which starts once a climb passes 2048 levels, and a loop never gets that deep. `e2fsck -fn` reports only the link count that the loop's `..` makes wrong.
* Found: 2026-12-16 on the testing host, in milestone 92 (task 6328), while proving that Rach2's ext2 check at the mount still stops on a directory named twice by damage rather than by a stopped rename.
* Reproduction: `mke2fs -t ext2 -b 4096 IMG 16M`; with `debugfs -w IMG`: `mkdir a`, `mkdir a/d`, `mkdir a/d/x`; set the inode number of `..` in `a/d`'s first block, at byte 12, to `a/d/x`'s; then `ln a/d a/d/x/d` and `unlink a/d`. `e2fsck -fn IMG` prints `Inode N ref count is 2, should be 3` and nothing of the loop, and `e2fsck -fy IMG` changes that count alone.
* Evidence: missing from the tree; the images and the outputs were scratch of the task.
* Rach2: nothing in e2fsck. The kernel's check at the mount stops at such a loop, `a directory with two parents`, and mounts the volume read-only; `bootctl` arms recovery's `e2fsck -p` once within the hour, so the machine does not restart for ever, but the volume stays read-only until a person removes an entry of the loop by hand.
* Status: unreported.
* Next: check e2fsprogs' master for a change to `check_directory`, then report it with the reproduction above. A fix keeps a second bitmap of the directories on the current climb, as the loop pass does, from its first step.

## QEMU's main loop on io_uring loses its wake-up when a processor thread polls

* Project: QEMU 10.2.1, Ubuntu's `qemu-system-x86` 1:10.2.1+ds-1ubuntu3.4.
* Fails: a guest's request to power off is taken and never carried out, and QEMU runs until it is killed. Since `ded29e64` (November 2025) the main loop waits in `ppoll` on an io_uring in which one-shot polls watch its descriptors, its own wake-up eventfd among them. A processor thread that holds QEMU's lock counts as the main context's own thread (`include/block/aio-wait.h:139-150`) and may run `aio_poll` on the same ring, as the drain of a virtio-blk disk's reset does (`hw/block/virtio-blk.c:1114`, `virtio_blk_reset`). `fdmon_io_uring_wait` submits before it takes the completions (`util/fdmon-io_uring.c:415`, `:421`); when it takes the completion of the wake-up's poll, `process_cqe_aio_handler` prepares the poll again (`:273`), but a prepared request is submitted only by the next `aio_poll` or by the main loop's next turn (`:334-342`). The main loop, finding the ring empty again, sleeps on in `ppoll` on the ring's descriptor (`:470`), with no timeout when no timer is set. From then on `aio_notify` writes to an eventfd that nothing watches.
* Found: 2026-12-16 on the testing host, in milestone 92 (tasks 6328 and 6342): machines that stayed on after the unmount, under a load of 16 to 40 QEMUs; and on 2026-12-17 in ext2cut's replays run by hand, whose guests mount eight volumes a cut left (tasks 6449 and 6461).
* Reproduction: boot a guest with two processors and one virtio-blk disk under KVM, which mounts the disk, unmounts it, resets it and powers off, 32 at a time on 12 processors, half of them with the serial port on a pipe. At `875a40e88`, 6 of 25,903 boots stood until they were killed at 300 s, 3 on each architecture, each with 27 to 55 requests taken. Or boot ext2cut's check of eight such volumes, `cut.check cut.disks=8`, with two processors under KVM, 6 at a time at `nice -n 10`: beside the truncation replays at a load of 110 to 150, 3 of 600 boots stood, and 2 of 400 under `strace -f`; as the replays ended and the load fell to 17, none of 600; on four processors beside eight busy loops of the same niceness, none of 600; beside four busy loops at nice 0, none of 300.
* Evidence: the state of a standing QEMU, read with gdb and `/proc/PID/fdinfo`: the main thread in `ppoll` on the two rings and GLib's eventfd, without a timeout; `notify_me` 1; the wake-up eventfd, descriptor 6, at a count of 17; and in the main context's ring one request prepared and not submitted (`sqe_head` 0x55, `sqe_tail` 0x56), with the opcode `IORING_OP_POLL_ADD`, the descriptor 6 and the events 0x19. `-trace qemu_system_shutdown_request` shows each request of the guest's arrive. On 2026-12-17 two of the eight-volume boots that stood under `strace -f` were read the same way, with liburing's `io_uring_sq` found in the heap through `/proc/PID/mem`: in the main context's ring `sqe_tail` was one past the kernel's tail, and that entry was the same poll of descriptor 6, with the eventfd at 5 and 3. The main thread's last call on the ring was a submission just before the `ppoll` it never left; the last of all, 3 to 4 ms later, was a processor thread's submission of one entry while the guest reset its eight disks, so the stranded entry was that thread's.
* Rach2: the kernel asks for the power-off again every ten seconds (`7240a80ca`), which helps a main loop that is late and not one that has lost its wake-up. `etude` refuses io_uring to every case and machine it starts (`posix_refuse_uring` in `tools/etude/posix/process.c`), and QEMU falls back to epoll without a message (`util/aio-posix.c`, `aio_context_setup`). ext2cut's `check.py` and `replay.py`, which are also run by hand, refuse it to themselves the same way (`refuse_uring` in `tests/system/ext2cut/replay.py`). The host's QEMU is unchanged. Under the same load, 42,667 boots started so, 21,334 on x86-64 and 21,333 on i686, all ended, the slowest 0.35 s after its first request. Of the eight-volume boots above, 2,100 started through `refuse_uring`, each beside one on io_uring, and none stood.
* Status: unreported.
* Next: repeat it on current master, whose `util/fdmon-io_uring.c`, `util/aio-posix.c` and `util/async.c` of 2026-12-16 have no change to this path, and report it. 10.2.2 notifies the main loop when a block request is queued from another thread (`2ae361ef`), which leaves the handlers' polls out; an `aio_notify` or a submission after a processor thread's `aio_poll` would cover them.

## xfdesktop's settings save a wallpaper where the desktop does not read it

* Project: xfdesktop 4.20.1, Debian's `4.20.1-1`; the source read is `xfdesktop-4.20.1.tar.bz2` with SHA-256 `acccde849265bbf4093925ba847977b7abf70bb2977e4f78216570e887c157b8`, under labwc 0.8.3 with GTK 3.24.49.
* Fails: on Wayland a wallpaper chosen in the Desktop settings does not reach the screen. The settings window names a monitor by `gdk_monitor_get_model` (`xfdesktop_get_monitor_name_from_gtk_widget`, `common/xfdesktop-common.c:112-123`) and saves under `/backdrop/screen0/monitorMODEL`, while the desktop names it by `xfw_monitor_get_connector` (`src/xfdesktop-backdrop-manager.c:169`) and reads `/backdrop/screen0/monitorCONNECTOR`.
* Found: 2026-12-15 on the LENOVO, during the fix-up of 2026-12-14, when the owner chose a painting; traced to the source on 2026-12-17 in milestone 92 (task 6110).
* Reproduction: in Debian 13, start labwc 0.8.3 with `WLR_BACKENDS=headless`, open `xfdesktop-settings` and click a picture. `xfconf-query -c xfce4-desktop -lv` shows it under `monitorUnknown` alone, and nothing under `monitorHEADLESS-1`.
* Evidence: the source lines above, and the script the fix-up left on the LENOVO, recorded in `dev-log/fixups/2026-12-14-demo.md`.
* Rach2: the GNU root's Xfce session runs `/usr/libexec/rach2-wallpaper-sync`, which copies each setting saved under a model to the connectors of that model's monitors. In the reproduction above with two outputs, a click on a painting then set it for both. The NixOS desktop has 4.20.3 and needs nothing.
* Status: fixed upstream in 4.20.3, by ed26b06adde9e6c80f9f33316760f6d65861ee21.
* Next: none; drop the script when the root's snapshot has 4.20.3 or later.

## QEMU writes row padding into PPM screen dumps

* Project: QEMU 10.2.1, Ubuntu's `qemu-system-x86` 1:10.2.1+ds-1ubuntu3.4.
* Fails: a PPM viewer shows a sheared image when the screen width is not a multiple of four. `ppm_save()` writes the full stride of each pixman row, including alignment bytes. The PPM header describes only the pixels. [QEMU 10.2.1 source](https://github.com/qemu/qemu/blob/v10.2.1/ui/ui-qmp-cmds.c#L292-L300).
* Found: 2026-12-17 on the testing host, in milestone 92 (task 6355), while checking the Lenovo visit payload's login window in QEMU.
* Reproduction: boot the payload's desktop root with `-device virtio-vga,xres=1366,yres=768`, wait for the login window and use QMP `screendump` in its default format. Read the P6 header and count the bytes that follow it.
* Evidence: the header's 1366 by 768 pixels give 4098 bytes per row. The dump had 3,148,800 bytes after the header, or 4100 per row. Reading the rows with that stride showed the login window without the shear.
* Rach2: the proof read the actual stride. The reference desktop's `shot` command in `nix/reference/run.sh` already requests PNG.
* Status: patch sent upstream. [QEMU development list](https://lore-kernel.gnuweeb.org/qemu-devel/20261116155409.300888-1-chris.bainbridge@canonical.com/).
* Next: check for the patch in the testing host's QEMU package when it is updated.

## Windows App disconnects when an H.264 sequence parameter set exceeds 39 bytes

* Project: Microsoft Windows App 11.4.5 (3151), macOS arm64.
* Fails: the client disconnects at the first picture. In `RDCAVCDecoder::DecodeFrame`, the search for the PPS ends 39 bytes after the SPS start code. A failed search leaves no decompression session, and VideoToolbox returns -12902 on the decode call.
* Found: 2026-12-17 on the Mac, in milestone 92, connecting to the LENOVO with its GPU encoder at a constant bit rate.
* Reproduction: send an Annex B stream whose SPS has HRD fields and occupies 43 bytes with its start code. The PPS starts outside the search window. VideoToolbox decodes the same stream when given its SPS and PPS directly.
* Evidence: [task 6383](https://github.com/toksaitov/rach2/issues/6383) records the client's error and the server's AVC444v2 streams at 1280x720 and 1496x827. The recorded stream from libx264 has a 31-byte SPS and decodes when each view is passed alone. The size of the sample Windows App submitted for libx264 also suggests it joined the two views, though the client's sample bytes were unavailable.
* Rach2: omit timing SEI and its HRD fields at constant bit rate, reject parameter sets that exceed the client's windows, and send a single picture per frame with AVC420.
* Status: unreported.
* Next: check the current app with the captured 43-byte SPS before reporting the fixed search window.

## Debian's FreeRDP 3.15 on arm64 steps to every second line of a YUV420 picture by its width and not its stride

* Project: FreeRDP 3.15 of Debian 13 on arm64, the library in a container on MAC. The package's exact version was not recorded.
* Fails: `YUV420ToRGB_8u_P3AC4R` moves every second line of the picture it converts by that line's padding, as if it stepped to the line by the width and not by the stride. Every AVC420 picture the client decodes shows it, whatever the server. The line of the source that does it was not looked for.
* Found: 2026-12-17 on MAC, in milestone 92 (task 6390), while `rdp-measure` on that library measured the LENOVO's remote desktop at 1496x846 and 2992x1692.
* Reproduction: give that library's `YUV420ToRGB_8u_P3AC4R` a made-up picture of 1496x846 with one vertical bar, at a stride of 1536 and again of 1504. The bar comes back moved in 423 of the 846 lines, by 40 pixels and by 8.
* Evidence: the manager's comments of 2026-12-17 04:44 and 04:52 on [task 6390](https://github.com/toksaitov/rach2/issues/6390). Through FreeRDP 3.34 on the LENOVO the same servers' pictures of three connections are straight.
* Rach2: nothing; the server's stream is right. `rdp-measure`'s markers were still read, and its Nix build takes FreeRDP 3.34.0.
* Status: unreported.
* Next: record the package's version, find the arm64 path of the function in 3.15, and check it against current FreeRDP before a report.

## wlroots ends on an assertion when an output without a fixed mode is enabled again

* Project: wlroots 0.20.2 under labwc 0.20.2, nixpkgs' source at `39b5f66b5e5b`, SHA-256 `VdYymvzYp6/R255AK20j4xTd+JbCZgNiRfgeRJD+UZY=` in base64.
* Fails: labwc aborts, and every program of the desktop loses its compositor. A client of the output manager that came while the output was disabled has no mode of it. When the output is enabled, `manager_update_head()` in `types/wlr_output_management_v1.c` sends the mode of an output without a fixed one only when no client at all has it (`head_has_custom_mode_resources`, line 102), so a client that came earlier keeps the new one from getting it, and `head_send_state()` ends on `assert(found)` (line 777).
* Found: 2026-12-17 on the testing host, in milestone 92 (task 6389), in the installed system in QEMU, while taking the headless output of a remote desktop away.
* Reproduction: in an Xfce session on labwc with `WLR_BACKENDS=headless`, `wlr-randr --output HEADLESS-1 --off`, then `wlr-randr --output HEADLESS-1 --custom-mode 1280x720 --on`. Xfce's settings daemon is the earlier client and the second `wlr-randr` the later one. labwc with no such earlier client survives.
* Evidence: `head_send_state: Assertion 'found' failed` in the guest's journal. The case `idle` of `tests/system/rdp/clients/check.py` removes the output under a client, which ended labwc until it had the patch.
* Rach2: `nix/desktop/wlroots-mode-clients.patch`, upstream's own change, which the overlay in `nix/desktop/default.nix` gives labwc.
* Status: fixed upstream in 0.20.3 of 2026-12-15, by 40640950a641.
* Next: drop the patch when nixpkgs' pin has wlroots 0.20.3.

## passt repeats fast retransmit without ACK progress

* Project: passt 2026_07_16.090d739, upstream tag `2026_07_16.090d739`, from the testing host's Nix store.
* Fails: repeated batches of duplicate ACKs can each cause another resend of the same data. In `tcp.c:2007-2012`, `tcp_data_from_tap()` checks for equal ACK and window values in an input batch. At `tcp.c:2085-2093` it rewinds to the last ACK it accepted and sends from there, without tracking whether it already fast retransmitted at that ACK. [Source at 090d739](https://passt.top/passt/tree/tcp.c?id=090d739#n2002).
* Found: 2026-12-17 on the testing host, in milestone 92, while tracing parallel HTTPS downloads from Rach2 and Linux on QEMU's e1000 card.
* Reproduction: attach passt to QEMU's stream backend with `e1000` and MSS 1,460. Run ten rounds of twenty concurrent downloads as in issue #6417. The card trace shows bursts starting at the same cumulative ACK, and data from these bursts still arriving after a newer ACK crossed the card.
* Evidence: `dev-log/92-apps/firefox-network.md` records the two captures and their first affected connections. The later copies and ACKs show the order at the card. The captures leave open the time at which passt processed each ACK and the path that queued each burst. [Rach2 comparison](https://github.com/toksaitov/rach2/issues/6417#issuecomment-7792817870), [upstream issue 224](https://bugs.passt.top/show_bug.cgi?id=224).
* Rach2: the Linux comparison reproduced the symptom, and the manager removed it from the release's blockers. The separate receive-ring change is tracked in [issue #6418](https://github.com/toksaitov/rach2/issues/6418).
* Status: fixed upstream in 2026_12_04.a39d958 by `2ac075a62864`, which limits fast retransmit to once without ACK progress. [Upstream fix](https://passt.top/passt/commit/?id=2ac075a62864822f109b766fd474eeb9274d7431).
* Next: measure the same workload with the fixed version when updating the testing host's passt.

## QEMU's e1000 keeps missed packets in the counter after a read

* Project: QEMU 10.2.1, testing host package `1:10.2.1+ds-1ubuntu3.4`.
* Fails: reading the missed-packet register `MPC` leaves its value in place. `hw/net/e1000.c` assigns it to `mac_readreg()` through the range `CRCERRS ... MPC`, so Linux adds the same missed packets again at each statistics update. [QEMU register reads](https://github.com/qemu/qemu/blob/v10.2.1/hw/net/e1000.c#L1157-L1166), [Linux's accumulation](https://github.com/torvalds/linux/blob/v6.18/drivers/net/ethernet/intel/e1000/e1000_main.c#L3395-L3398).
* Found: 2026-12-17 on the testing host, in milestone 92, while reading Linux's receive counters in the passt comparison.
* Reproduction: run the ten-round e1000 comparison on Linux as in issue #6417. The interface reported 289,008 additional `rx_missed_errors` while the capture held 88,937 frames in both directions.
* Evidence: `dev-log/92-apps/firefox-network.md` records the Linux run and the counter's source. A separate batch with overrun tracing saw zero overruns and no increase in the counter.
* Rach2: the comparison gives the captured TCP counts and the reported Linux counter. Rach2's driver counts the card's overrun notifications through `ICR`.
* Status: unreported.
* Next: check current QEMU and read `MPC` twice after an overrun with the network idle before reporting it.

## systemd-logind drops the manager session of an account that logs in within ten seconds of terminate-user

* Project: systemd 262.2, nixpkgs' source, SHA-256 `BNL7ah1mtw4G94Sbuj9RL7/XDliI3lZFi0XBeQcMtqg=` in base64.
* Fails: after `loginctl terminate-user`, a start of the account's `user@UID.service` within `UserStopDelaySec=`, 10 s by default, hangs until its start times out after 90 s, and a login that waits for it fails. The user's record stays for the delay, with `gc_mode` set to count only sessions that pin the user. `CreateSession` calls `session_set_user` (`src/login/logind-dbus.c:999`) before it sets the session's class (line 1007), so `user_update_last_session_timer` (`src/login/logind-user.c:980`) takes the manager's session for one that pins the user, since `SESSION_CLASS_PIN_USER` is true for a class not yet set, and clears `last_session_timestamp` and its timer. Once the class is `manager`, nothing pins the user and no delay protects the record, so `user_may_gc` lets `manager_gc` remove the user with the new session. The call is never answered, and `pam_systemd` waits for it in `user@UID.service`.
* Found: 2026-12-17 on the testing host, in milestone 92 (#6466), at a login that followed the release's check `desktop`, whose exit uses `terminate-user`, on Rach2, and then alike on NixOS's own Linux kernel 6.18.67.
* Reproduction: as root, `systemd-run --uid=ACCOUNT -p PAMName=login sleep 100`, `loginctl terminate-user ACCOUNT`, and four seconds later `systemctl start user@UID.service`, which does not return. The journal has `Failed to stop user service 'user-runtime-dir@UID.service', ignoring: Transaction for user-runtime-dir@UID.service/stop is destructive` and `Removed session` within 2 ms of `New session`.
* Evidence: the journals of both kernels in issue #6466. The order of the calls is read from the source; no repaired logind was tried. On Rach2, 15 logins 0 to 12 s after the session was stopped without `terminate-user` all worked.
* Rach2: nothing. `tools/flow/nixcheck.sh` uses `terminate-user` as it ends, and no login follows it in a release before the restart.
* Status: unreported.
* Next: check systemd's main branch, try `session_set_user` after the class is set, then report it.

## QEMU stops virtio-gpu's queue while it unmaps a blob

* Project: QEMU 10.2.1, Ubuntu's binary package on the testing host; Rach2 keeps no source.
* Fails: each `RESOURCE_UNMAP_BLOB` stops the device's control queue for 10 ms in the mean, for every context of the guest. `virtio_gpu_virgl_unmap_resource_blob` (`hw/display/virtio-gpu-virgl.c:143-188`) removes the blob's memory region, raises `renderer_blocked` and suspends the command, and goes on only once RCU has freed the region. A program that frees hundreds of mapped buffers waits for them one at a time, and so does every other program on the GPU.
* Found: 2026-12-17, the testing host, milestone 92, task 6479, when cases of the Venus dEQP-VK fraction passed dEQP's limit of 30 s.
* Reproduction: start QEMU with `virtio-vga-gl,venus=on,blob=on,hostmem=4G` and `-trace enable=virtio_gpu_cmd_res_unmap_blob`, and run the case A of the evidence on Venus in a guest; the trace gives each unmap twice, `finish_unmapping 0` and then 1, 2 to 33 ms apart.
* Evidence: [`dev-log/92-apps/venus-timeouts.md`](venus-timeouts.md), with the times on Debian's Linux and Rach2.
* Rach2: nothing in the kernel, which sends what Linux sends; `tests/graphics/runners/deqp.sh` no longer ends a case by the clock.
* Status: unreported.
* Next: read QEMU's master for a change to the unmap, and measure whether the wait is RCU's batching (`call_rcu_thread` in `util/rcu.c`) or a processor thread that is slow to pass a quiescent state.

## SuperTuxKart calls GL functions after it has unloaded GL

* Project: SuperTuxKart 1.4, `lib/irrlicht/source/Irrlicht/CIrrDeviceSDL.cpp` and `src/graphics/sp/sp_mesh_buffer.cpp` at the tag `1.4`; Debian's `supertuxkart` 1.4+dfsg-5+b1, with `libsdl2-2.0-0` 2.32.4+dfsg-1 and `libglvnd0` 1.7.0-1+b2.
* Fails: the game ends in a segmentation fault after its race, on Wayland. `~CIrrDeviceSDL` deletes the GL context, destroys the window and calls `SDL_Quit` (`CIrrDeviceSDL.cpp:232` to `:236`). SDL closes libEGL and libGL as the window goes, and the last close unmaps libGLdispatch. `~CIrrDeviceStub` runs next and drops the scene manager (`CIrrDeviceStub.cpp:69`), whose mesh cache frees each `SPMeshBuffer`; its destructor calls `glDeleteVertexArrays` and `glDeleteBuffers` (`sp_mesh_buffer.cpp:45` to `:60`) through pointers into libGLdispatch, whose code is no longer mapped. The comment at `CIrrDeviceSDL.cpp:217` knows of the late GL calls, but clears only the pointers of Irrlicht's own extension handler.
* Found: 2026-12-17, on the testing host, milestone 92, in the full run's cases `machine.games-native.supertuxkart` and `machine.games-native.supertuxkart-i386`.
* Reproduction: on Debian 13 under a headless Weston, with `SDL_VIDEODRIVER=wayland` and `SDL_VIDEO_WAYLAND_ALLOW_LIBDECOR=0`, run `supertuxkart --profile-time=10 --track=hacienda --numkarts=4 --seed=1 --fullscreen --screensize=640x400`. The table is printed and the program then dies of SIGSEGV, in four runs of four.
* Evidence: [`supertuxkart-exit.txt`](supertuxkart-exit.txt), the unmapped libraries and the stack on Rach2 and the kernel's lines and the stack on Debian. The i386 game passed the case on 2026-11-11 at `9f5f01d2b`; what kept the fault from showing then is not known. On 2026-12-22 ten short races of ten died at one address, libGLdispatch's base + 0x48000, by each race's own `/proc/PID/maps`: the stub of `glDeleteVertexArrays`, number 512, 32 bytes each from the page at 0x44000, and the first GL call of `~SPMeshBuffer`. The game also loses the end of its output there: it prints with `printf`, never flushes, and closes stdout only after the cleanup in which it dies, so up to 4095 bytes of a redirected log are missing. Its own `stdout.log`, written without a buffer, has them.
* Rach2: `tests/graphics/runners/games.sh` judges the race and the exit apart, and takes this fault, in 1.4 and after the whole table, which it reads in the game's `stdout.log`, for a known end. The game itself is Debian's, unchanged.
* Status: unreported.
* Next: run a build of master, whose destructor of 2026-12-17 still ends SDL's video before the scene manager is dropped, by reading; then send a patch that drops the scene manager before the context is deleted.

## KVM's set_memory_region_test unmaps the guest's memory while its vCPU thread still reads it

* Project: Linux 6.12.115, `tools/testing/selftests/kvm/set_memory_region_test.c`, from the tarball that `vendor/gnu/kvm/sources.txt` pins.
* Fails: the test can end in a segmentation fault in a DELETE round. Its main thread is to wait on the semaphore `vcpu_ready` for each message of the guest, but a MOVE round posts five (lines 149 to 172) and waits for three (139, 215, 217), and no round resets the semaphore, so two posts stay over from each. After two MOVE rounds every wait of a DELETE round returns at once and only `usleep(100000)` (line 107) is left between its steps. The last step deletes slot 0 (line 303), and `__vm_mem_region_delete` then unmaps the guest's memory (`lib/kvm_util.c:728`). A vCPU thread that has fallen behind still copies the guest's message from there (`lib/ucall_common.c:156`). The message is the first of the pool, after its bitmap of 64 bytes, so the address ends in 0x040. The same lateness can fail the check of the guest's last RIP (line 320) when KVM_RUN ends in KVM_EXIT_INTERNAL_ERROR.
* Found: 2026-12-17, on the testing host, milestone 92, in the full run's case `machine.kvm.selftests` on x86-64, beside the run's other guests.
* Reproduction: `strace -f -P anon_inode:kvm-vcpu:0 -e trace=ioctl -e inject=ioctl:delay_exit=30000 set_memory_region_test 2`, which died so in three runs of ten on Debian's Linux 6.12.107 and in three of ten on Rach2.
* Evidence: [`set-memory-region.txt`](set-memory-region.txt), the counts on both kernels and the calls before a fault. With the semaphore reset in each round no run of 36 on the two kernels had the fault; one of 20 on Rach2 still failed the RIP check, which the 100 ms alone guard.
* Rach2: `tests/kvm/corpus.sh` runs the test again, three runs at most, after one of these two ends in a DELETE round, and fails any other end at once. The program is Linux's, unchanged.
* Status: unreported.
* Next: send a patch that resets the semaphore in `spawn_vm`; master of 2026-12-17 has the same posts and waits, by reading.

## wpa_supplicant stops trying after it selects the access point that just failed

* Project: wpa_supplicant 2.12, `wpa_supplicant-2.12.tar.gz`, SHA-256 `08e23937e16d0155e55cab2b51f51fbe10d80a1aa91c4e15442645059b737ef6`.
* Fails: after a failed join the station stays disconnected and never scans again. When an access point fails for the first time, `wpas_connection_failed()` (`wpa_supplicant/wpa_supplicant.c:9151`) calls `wpa_supplicant_fast_associate()` and returns without a scan request when that gives 1. It gives 1 whenever it has selected an access point of the last scan, also the one that just failed: with more than one network enabled an access point is ignored only from its second failure (`wpa_supplicant/events.c:1676`). `wpa_supplicant_connect()` (`wpa_supplicant/events.c:2058`) then starts nothing: the state is still `AUTHENTICATING` and `pending_bssid` the same, which `sme_event_auth_timed_out()` clears only after the call. With two networks known, a network with two access points comes to this when both are silent, since the one tried last is the only one left. By the code, so does a network with one, at its first failure after the ignore list was cleared; that was not tried alone.
* Found: 2026-12-17 on the testing host, in milestone 92 (#6490), with the access points' guest frozen for 28 s while `machine.wifi.robust` ran.
* Reproduction: two hostapd of one name, and a station that is joined to one of them and knows a second network. Stop both without a deauthentication, as by stopping their virtual machine, until the station has failed to join each once, within 5 s of its last scan, and let them go on. With `wpa_cli log_level debug` the last lines are `Already associated or trying to connect with the selected AP` and `State: AUTHENTICATING -> DISCONNECTED`, and nothing follows. The row `stopped` of `machine.wifi.robust` does this.
* Evidence: [wifi-stalls.md](wifi-stalls.md) and issue #6490. The station was off for over 5 minutes in both tries while its own `iw dev wlan0 scan` listed the access points.
* Rach2: `vendor/hostap/connection-failed-rescan.patch` asks for a scan unless the quick retry has started an attempt; the musl build and the GNU root's port both apply it. `nix/network/default.nix` makes the same change to nixpkgs' 2.12.
* Status: unreported.
* Next: check the main branch, which was not read, then send the patch. The quick retry came with [a patch of August 2025](https://lists.infradead.org/pipermail/hostap/2025-August/043654.html), before which a failed join asked for a scan of the network's channels.

## wpa_supplicant's wait for a monitor records the monitor's address with bytes of an earlier sender's

* Project: wpa_supplicant 2.12, `wpa_supplicant-2.12.tar.gz`, SHA-256 `08e23937e16d0155e55cab2b51f51fbe10d80a1aa91c4e15442645059b737ef6`.
* Fails: with `-W`, a monitor whose control socket has a longer name than an earlier request's sender cannot attach, and the program it belongs to, such as `wpa_cli -a`, gives up. `wpa_supplicant_ctrl_iface_wait()` (`wpa_supplicant/ctrl_iface_unix.c:1038`) sets `fromlen = sizeof(from)` once (line 1043) and passes it to `recvfrom()` (line 1053) on each turn of its loop, which answers FAIL to every request but ATTACH. `recvfrom()` copies at most `fromlen` bytes of the sender's address and leaves the address's whole length in `fromlen`, as Linux's `move_addr_to_user()` does. A request from `/tmp/wpa_ctrl_99-1` leaves 21 there; the ATTACH of `/tmp/wpa_ctrl_107-1` that follows is copied up to its 21st byte and recorded (line 1064) with its whole length, 22, so that its NUL is a byte left in the buffer. The OK sent to that address (line 1067) fails with ENOENT, and the first event detaches the monitor (line 1007, `Detach monitor that cannot receive messages`). `wpa_cli -a` times out on the ATTACH and exits with `Warning: Failed to attach to wpa_supplicant.`, and the events it would have passed to its action script are lost. A sender whose name is two or more bytes shorter cuts the ATTACH's path itself. The main loop's receive, `wpa_supplicant_ctrl_iface_receive()`, sets the length on each call (line 137).
* Found: 2026-12-21 on the testing host, in milestone 92 (#6748): the release's full run at 30c72f4509, where `machine.wifi-gnu.joins` on i686 joined `rach2-net` but never took a lease, and was stopped at its gap bound.
* Reproduction: start `wpa_supplicant -W` on an interface, run `wpa_cli -i IFACE ping` from a socket with a short name, and then `wpa_cli -s DIR -i IFACE -a SCRIPT` from a socket with a longer one (a long `DIR` does it). The ping is answered FAIL, the ATTACH gets no OK, wpa_supplicant logs the monitor's detach with a cut or stale name, `wpa_cli` prints `Warning: Failed to attach to wpa_supplicant.` and exits, and SCRIPT never runs. On Rach2's GNU root this failed every time.
* Evidence: issue #6748, with the station's `/var/log/services` from the full run's kept overlay: `CTRL_IFACE: Detach monitor that cannot receive messages: /tmp/wpa_ctrl_107-1v` before the join, `CTRL-EVENT-CONNECTED` 0.95 s later, then `Warning: Failed to attach to wpa_supplicant.` and no `wpa_action` or `udhcpc` line.
* Rach2: `vendor/hostap/ctrl-iface-wait-fromlen.patch` sets `fromlen` before each `recvfrom()`; the musl build and the GNU root's port both apply it.
* Status: unreported.
* Next: check the main branch, which was not read, then send the patch.

## Proton's DXGI test ends in an allocator abort on Venus

* Project: GE-Proton11-12 with the Wine 11.0 Direct3D tests pinned in `tests/graphics/d3d/sources.txt`. The component that corrupted the heap is unknown.
* Fails: Debian's allocator detected an unaligned tcache chunk during thread shutdown after the DXGI test had printed 17 records. A Rach2 run reported a double free or corruption before the first test record.
* Found: 2026-12-18, on the testing host, in milestone 92's comparison of the full run's Direct3D failures with Debian.
* Reproduction: run `run.py -a venus wine proton/dxgi:dxgi OUT` in the eight-processor Debian guest with a fresh prefix each time. One of 15 runs ended with the allocator's diagnostic.
* Evidence: [d3d-wine.md](d3d-wine.md) gives the counts and the saved logs on both systems.
* Rach2: the test judge allows Debian's diagnostic and exit after the recorded checkpoint. The earlier Rach2 abort still fails.
* Status: unreported.
* Next: trace the allocation and free that precede each abort to find the responsible component and whether the two aborts share a cause.

## QEMU drops a guest's VGA write that it replays in virtio-gpu's command handler

* Project: QEMU 10.2.1, Ubuntu's binary package on the testing host; Rach2 keeps no source. Lines are from upstream's tag v10.2.1.
* Fails: a write of the guest's processor to the VGA memory is lost when QEMU replays it inside virtio-gpu's control handler, and QEMU warns of the first loss alone (`warn_report_once`). vga-lowmem is coalesced MMIO (`hw/display/vga.c:2342`), so KVM queues those writes in its ring and QEMU replays them at its next flush. `MAP_BLOB` and `UNMAP_BLOB` change the memory map (`hw/display/virtio-gpu-virgl.c:124`, `:188`), and the change's transaction flushes the ring first (`system/memory.c:1139`). The handler runs as a bottom half under the PCI proxy's re-entrancy guard (`hw/display/virtio-gpu.c:1529`, `hw/virtio/virtio.c:4469-4477`, `util/async.c:160-176`), vga-lowmem belongs to the same proxy (`hw/display/virtio-vga.c:113`), so the guard refuses the replayed write (`system/memory.c:545-551`) and the flush goes on without it (`accel/kvm/kvm-all.c:2904`). Nothing else of the device meets the guard there: virtio-vga has no ioeventfd, so its doorbell is a trapped write whose thread takes the big lock before the guard check (`system/physmem.c:3196-3208`), and the handler holds that lock for its whole run.
* Found: 2026-12-17, the testing host, milestone 92, task 6515. The stderr of the full run's case `machine.d3dvenus.vkd3d-4`, whose `test_discard_resource` stopped for good, held `Blocked re-entrant IO on MemoryRegion: vga-lowmem at addr: 0x1EC20`.
* Reproduction: boot Rach2 under `virtio-vga-gl,venus=on,blob=on,hostmem=4G` with KVM, write lines to `/dev/console` in a shell loop, and run the dEQP case A of [venus-timeouts.md](venus-timeouts.md) on Venus beside it. The warning came at 10 s, at 0x1DF00. Neither alone gave it in 90 s.
* Evidence: [vkd3d-stop.md](vkd3d-stop.md).
* Rach2: nothing. The lost write is a character cell of the text screen, which the console terminal writes as it scrolls; no program reads it back.
* Status: unreported.
* Next: read QEMU's master for a change to the coalesced flush or to the guard, then report with the reproduction.

## Venus leaves a ring asleep with commands in it under KVM too

* Project: Mesa 26.1.6-1~bpo13+1's Venus driver, Debian's binary package, whose `libvulkan_virtio.so` has build ID fa9f8f6c8928384734976402092ded7db1d96c6b, in the GNU root and in the Debian reference guest, `src/virtio/vulkan/vn_ring.c`, with virglrenderer 1.2.0-2ubuntu2's ring thread on the host, `src/venus/vkr_ring.c`; Rach2 keeps neither source. The race is the one of [milestone 84's entry](../84-locks/upstream.md#venus-leaves-a-ring-asleep-with-commands-in-it-when-the-guests-clock-read-is-slow), found there under TCG.
* Fails: under KVM, on Rach2 and on Linux, a late clock read in the driver's notify decision leaves the host's ring thread asleep with commands between head and tail, and the driver's wait for the ring's sequence number never ends. After it stores the tail, `vn_ring_submit_internal` loads the status and, when the IDLE bit is set, sends vkNotifyRingMESA only if its clock read lies 1 ms or more after the last notify's (`vn_ring.c:478-489`); a submission that finds IDLE inside that millisecond sends nothing, and the driver sends no notify while it waits. On Debian, loop s read 27 rings at nine stops, each with status 0x5, IDLE and ALIVE, and the tail ahead of the head; the host's `vkr-ring-N` and `vkr-ringmon-N` threads slept on a futex, no notify followed the last tail, and each notify sent had its response in the guest's trace (task 6519, loop s's figures).
* Found: 2026-12-17, the testing PC under QEMU 10.2.1's KVM with virtio-vga-gl's Venus, milestone 92, tasks 6515 and 6519, when the full run at 524fbbc73e stopped `machine.d3dvenus.vkd3d-4` on x86_64 at its 900 s gap bound: vkd3d-proton's `test_discard_resource` began at 50.0 s and stood until 1016.1 s, its main thread sleeping in `clock_nanosleep` and its second waiting on a futex, while the part's 81 other tests had ended by 114.9 s. That run kept no ring state, so its stop fits the race and is not shown to be it.
* Reproduction: forced, with a library preloaded under the test that spins 0.8 ms before one in N of the Venus driver's clock reads, at random, so that the notify decision may see a late time. On Debian with 4 processors and one read in 50, `test_discard_resource` 8 at once stopped 2 times in 160 runs, and a program that only starts Venus, an instance, a device and 24 images with their memory requirements, stopped 9 times in 2,517 starts (loop s's figures). On Rach2 at the full run's kernel with 8 processors, the test 8 at once stopped once in 720 runs under one read in 300, in `vn_ring_wait_seqno` for `vkGetImageMemoryRequirements2` at the test's start, its ring not read; it stopped in none of 240 runs under one read in 50, nor in 240 with every clock read of the notify decision delayed. Unforced, Rach2 stopped in none of 303 runs of the test and 13,628 starts; Debian in none of 283 runs, and of loop s's 4,370 runs and starts.
* Evidence: `dev-log/92-apps/vkd3d-stop.md`, with the full run's stop, the forced stop's frames and the counts; the cards of tasks 6515 and 6519 on GitHub, with loop s's rings and the start program's source.
* Rach2: nothing in the kernel. `tests/graphics/d3d/run.py` starts a unit of `vkd3d-4` on Venus once more when its wait for the main ring reaches step 32,768, Mesa's eighth `stuck in ring seqno wait` line, prints `d3d: again: NAME`, and fails a second such stop in the run (`AGAIN_ROW`, `RING_STOP`).
* Status: unreported.
* Next: read Mesa's main for a change to `vn_ring_submit_internal`. The change that ends the race in the driver sends the notify whenever the status read after the tail store has IDLE set, with no 1 ms throttle, so that a sleeping ring always gets its wake; milestone 84's entry gives the host's side. A report can carry the start program, `vkstart.c`, and the library that delays the driver's clock reads, `slowclock.c`, whose sources and build line are on task 6515's card.

## VTE drops the keys typed before its start of the shell has ended

* Project: VTE 0.80.1 with xfce4-terminal 1.1.4, Debian 13's packages in the GNU root's Xfce desktop; Rach2 keeps neither source. Lines are from upstream's tags `0.80.1` and `xfce4-terminal-1.1.4`. The new system's VTE and xfce4-terminal, from nixpkgs, were not read.
* Fails: a key typed into a new terminal before VTE has finished starting its shell is lost. `vte_terminal_spawn_with_fds_async` makes the pseudo-terminal (`src/vtegtk.cc:5199`) and gives it to the terminal only in `spawn_async_cb`, once the start has ended (`src/vtegtk.cc:5059`). Until then `Terminal::send_child` emits `commit` and queues the key for the child only `if (pty())` (`src/vte.cc:4711`, `:4726`), so the key goes nowhere. xfce4-terminal starts the shell with `vte_terminal_spawn_async` (`terminal/terminal-screen.c:2132`) and shows the window without waiting for it (`terminal/terminal-app.c:1132`, `:1185`), so the window can be on the screen and active while what is typed is dropped. The same programs do the same on Linux.
* Found: 2026-12-17, the testing host, milestone 92, task 6472. The case `machine.desktops.switch` of the full run at 524fbbc73e typed a line into Xfce's terminal of the GNU root as soon as the terminal was active, and the line never arrived. With the case waiting for the panel, the dock and the icons first (af6ecac8ec), one of ten runs under load still lost it, the desktop drawn before the terminal opened. Loop d found the cause in VTE's source.
* Reproduction: not reduced. A reproduction needs a way to hold the start of the shell while a key is typed into the new window.
* Evidence: issue #6472's comments, with loop d's reading and the manager's of 23:14 (UTC+6); `tests/graphics/desktops.py` and `tests/cases/machine/desktops_scenario.c`.
* Rach2: the case gives the account a `.bashrc` with Debian's prompt, whose escape sets the window's title, and types only once the active terminal's title shows it, which VTE sets only after it has read the shell's first prompt from the pseudo-terminal (adf593ec5). Nothing in the system.
* Status: unreported.
* Next: read VTE's main for a change to `send_child` or to the order of `spawn_async_cb`, try the newer VTE of the new system, then report it with a reduced reproduction. Two ways to mend it: VTE keeps what is typed before the pseudo-terminal is set and writes it once the pseudo-terminal is set, or xfce4-terminal shows the window from the start's callback.

## GTK 3's text paste acts on the keys that follow it before its text arrives

* Project: GTK 3.24.52, nixpkgs' `gtk+3` in the new system, under Mousepad 0.7.0 on labwc 0.20.2 and wlroots 0.20.2; Rach2 keeps no source. Lines are from upstream's tag `3.24.52`.
* Fails: keys typed after Ctrl+V in a GtkTextView are acted on before the pasted text is inserted, so Ctrl+A and Ctrl+C right after a paste copy the text that the paste was to replace, and the paste then inserts that copy. `gtk_text_buffer_paste_clipboard` asks for `GTK_TEXT_BUFFER_CONTENTS` with `gtk_clipboard_request_contents` and returns (`gtk/gtktextbuffer.c:3872`). When the selection offers no such target, `clipboard_clipboard_buffer_received` calls `gtk_clipboard_wait_is_rich_text_available` (`gtk/gtktextbuffer.c:3658`), whose `gtk_clipboard_wait_for_contents` runs a nested main loop that dispatches key events (`gtk/gtkclipboard.c:1436`), and only then asks for the text with `gtk_clipboard_request_text` (`gtk/gtktextbuffer.c:3670`). A copy handled in that loop makes the program the clipboard's owner, and the request for the text is answered from the copy.
* Found: 2026-12-18, the testing host, milestone 92, task 6542. The installed RDP case `xfce` stood still at its copy after a client's copy, in a full run and its repeat under load.
* Reproduction: in Mousepad on the RDP server's private desktop, with a text selected and the client's text on the clipboard, send Ctrl+V, Ctrl+A and Ctrl+C back to back. Mousepad's Wayland trace shows its `wl_data_device.set_selection` with no `wl_data_offer.receive` before it or after it; the clipboard then holds the old text and nothing is selected.
* Evidence: issue #6542's comments, with the trace's lines and the probe's.
* Rach2: the case waits, by the desktop's primary selection, until the paste has replaced the selected text, and again until Ctrl+A has selected the pasted text, before it sends Ctrl+C (facf02833). Nothing in the system.
* Status: unreported.
* Next: try GTK 3's main branch, and the same keys on X11, where the same nested loop runs. A report can carry the key sequence above. GTK 4's text widgets, which paste through `GdkClipboard`, were not read.

## FreeRDP's NTLM server refuses a client that does not ask for the server's name

* Project: FreeRDP 3.34.2, `freerdp-3.34.2.tar.gz`, SHA-256 `190007b45a08cccc9a46cd1f792e7e67680a2c545398a3a9a3e99b142e64ba94`.
* Fails: WinPR's NTLM server refuses a NEGOTIATE_MESSAGE without `NTLMSSP_REQUEST_TARGET`, which MS-NLMP 2.2.2.5 leaves to the client. `ntlm_read_NegotiateMessage()` requires that flag with `NTLMSSP_NEGOTIATE_NTLM` and `NTLMSSP_NEGOTIATE_UNICODE` (`winpr/libwinpr/sspi/NTLM/ntlm_message.c:582`), `ntlm_read_negotiate_flags()` fails the message when one is missing (`:491`), and AcceptSecurityContext returns `SEC_E_INTERNAL_ERROR`, upon which CredSSP ends the connection before any password is checked. Nothing else needs the flag: the CHALLENGE_MESSAGE carries the target info whatever the client asked (`:934`), and the target's name only when it asked (`:928`).
* Found: 2026-12-19, on the Lenovo, in milestone 92, when the owner's Jump Desktop could not sign in to the remote desktop with the right name and password while Windows App could. rdpd's log has `NTLM_NEGOTIATE_MESSAGE::NegotiateFlags invalid flags 0xe0080231, 0x00000205 required` at 11:21:52, 11:21:56, 11:22:11, 11:22:18 and 12:39 (UTC+6).
* Reproduction: give the server a NEGOTIATE_MESSAGE with Jump Desktop's flags, `0xe0080231`: UNICODE, SIGN, SEAL, NTLM, extended session security, 128, KEY_EXCH and 56. `build/rdp/ntlm-case` does, and against the library without the patch below its cases `jump-desktop` and `jump-desktop-no-mic` fail with the log line above.
* Evidence: task #6598, which holds rdpd's log lines; `tests/system/rdp/tcp/ntlm-case.c`, the case `ntlm_clients` of `tests/system/rdp/tcp/cases.sh`.
* Rach2: `vendor/freerdp/ntlm-negotiate-flags.patch` requires only `NTLMSSP_NEGOTIATE_NTLM` and `NTLMSSP_NEGOTIATE_UNICODE`, in the commit that adds it. It keeps Unicode, which MS-NLMP lets a client replace with OEM, since the server reads every name of the AUTHENTICATE_MESSAGE as UTF-16 (`:1166` to `:1187`) and would misread an OEM one.
* Status: unreported.
* Next: check FreeRDP's current master for the same check, then send the change, with OEM either refused or read as OEM.

## Unity's editor draws its Scene view's red in bands under URP on OpenGL with Mesa's Intel drivers

* Project: Unity Editor 6000.7.1f1 for Linux, as Unity Hub installs it, with the Universal Render Pipeline 17.7.0 of the owner's project, made from the URP Empty Template.
* Fails: under URP on OpenGL core, the Scene view's picture of the scene has its red channel alternating between about 190 and 6 in bands two rows high, while green and blue are smooth; the editor's UI, the gizmo and the grid draw right. On Vulkan, on the same GPU and project, the bands are gone. Unity's source is not public, so the code that does it is missing.
* Found: 2026-12-19, on the Lenovo's HD 4400 (crocus, Mesa 26.3.2), in milestone 92, by task #6605, which ran the editor through `nix/apps/unity/editor.sh`.
* Reproduction: open a URP project in the editor on OpenGL core with a Mesa Intel driver and look at the Scene view. Unity's UUM-44222 gives the same steps with a new 3D URP project on Ubuntu.
* Evidence: tasks #6605 and #6609 and their runs, `build/runs/unity-6605/` of the m3 worktree and `build/runs/unity-6609/` of the main checkout on the Mac. `tests/graphics/lenovo/tilecheck.c` read every tiled target back right on the HD 4400: 31 checks, 0 wrong, with the kernel's swizzle 9/10 for X tiles and 9 for Y found in the raw pages. `nix/apps/unity/bands.py` on one rectangle of the Scene view, 480 by 210 pixels at 600,360: on OpenGL, red's rows by y%4 were 188, 189, 6 and 6, with a mean difference of 182.1 between rows two apart, against 1.0 for green and 1.1 for blue; on Vulkan, `-force-vulkan` on Mesa's Intel driver for the HD 4400, they were 106, 106, 105 and 105, with 1.5 between rows two apart, against 1.7 for green and 1.8 for blue, from the 3rd to the 5th minute. The GPU's reset counts stayed at 0 in both runs.
* Rach2: nothing; `nix/apps/unity/Readme.md` names the two ways around it.
* Status: reported, by others: [UUM-44222](https://issuetracker.unity.com/issues/16678/scene-view-has-a-red-texture-overlay-when-the-project-is-using-urp-and-openglcore-graphics-api), closed Won't Fix; [UUM-139022](https://issuetracker.unity.com/issues/13400/scene-view-is-flickering-with-artifacts-and-redblue-color-when-graphics-api-is-set-to-openglcore-on-linux), red and blue in the Scene view on OpenGL core with Mesa on an Intel UHD 630, closed as not reproduced.
* Next: a report with a reproduction on a current 6000.x release, Mesa's version and the Vulkan comparison; the [Unity Discussions thread](https://discussions.unity.com/t/corruption-in-scene-view-when-using-urp-in-opengl-on-linux-2022-2-3f1-2022-2-5f1-2022-2-6f1/909019) has more cases, up to 6000.3.22f1.

## uutils' mkdir lets two processes make the same directory

* Project: uutils coreutils 0.10.0, Ubuntu 26.04's `rust-coreutils` 0.10.0-1ubuntu2~26.04.2, whose `/usr/bin/mkdir` links to `/usr/lib/cargo/bin/coreutils/mkdir`; Rach2 keeps no source.
* Fails: two processes that run `mkdir DIR` at once, with no `-p`, both exit 0 for one directory of one inode, where mkdir(2) lets one of them make it and POSIX's mkdir utility fails for the other. The code that does it was not read.
* Found: 2026-12-19, the testing host, milestone 92, task #6622, whose test of the Lenovo's lock races two takers of a lock that one mkdir makes.
* Reproduction: on ext4 or tmpfs, 300 rounds of two background shells that wait for one file, then run `mkdir DIR && stat -c %i DIR`, with DIR removed between rounds, gave both an inode in 40 rounds on ext4 and 18 on tmpfs, each time the same inode.
* Evidence: task #6622's comments; `tools/flow/test_lenovo_lock.sh` on a directory of the testing host.
* Rach2: `tools/flow/lenovo_lock.sh` makes the holder's file with the shell's noclobber, which opens it with O_EXCL, after the mkdir, so that two callers whose mkdir both succeed still make one holder, in commit 160169256. The lock lives on the Lenovo's NixOS, whose mkdir is GNU's, but its test races takers on the testing host too.
* Status: unreported.
* Next: read uutils' `src/uu/mkdir/src/mkdir.rs` at 0.10.0 and at its main branch for the step that takes an existing directory for one it made, then report it with the reproduction above.

## GTK 3 finds a queued key's binding in a keymap that came after the key

* Project: GTK 3.24.52, `gtk-3.24.52.tar.xz`, SHA-256 `80931fa472a77b9a164f6740e3c0b444fac6770054632d35a7ff9d679e5e7b9f`, nixpkgs' `gtk+3` in the new system, under Mousepad 0.7.0 on labwc 0.20.2 and wlroots 0.20.2.
* Fails: a key that the compositor sends before a new keymap loses its key binding when GTK reads both before it handles the key. `deliver_key_event` takes the key's symbol from the keymap of the moment and queues the event with its code (`gdk/wayland/gdkdevice-wayland.c:2316`, `:2332`, `:2339`; `gdk/wayland/gdkeventsource.c:158`). The next keymap replaces the old one at once and emits `keys-changed` (`gdk/wayland/gdkdevice-wayland.c:2053`), which empties the key hash (`gtk/gtkkeyhash.c:101`). When GTK then handles the queued key, `gtk_bindings_activate_event` looks its code up in a hash made from the new keymap (`gtk/gtkbindings.c:1595`), where the code may mean another key or none. A key that types text goes by its symbol and is kept; Home, End, Insert, Delete, Page Up and Page Down in a text view, which act only through bindings, are lost.
* Found: 2026-12-20, the testing host, milestone 92, task #6642, in the installed RDP case `xfce`. The remote desktop typed each character that came by its code on a second virtual keyboard with a keymap of that one key, so the keymap changed with every character, and a Mac's client in its Unicode mode sends the navigation keys by their codes between characters.
* Reproduction: on a Wayland compositor, have a GTK 3 text view hold focus while two keyboards of different keymaps type in turn: a character on one, then Home on the other, then a character on the first. Stop the program with SIGSTOP while the keys are sent and continue it after, so that it reads them all at once; Home does nothing. The same keys on one keyboard, or sent slowly, move the cursor.
* Evidence: task #6642's comments; `navigation()` in `tests/system/rdp/clients/check.py`, which stops Mousepad while it sends such keys. On the remote desktop's earlier keyboard, with Mousepad stopped, `bc`, Home, `a`, End, `d`, Home, Delete, Insert, `B`, Insert, End, the keypad's 7, 1, Enter, and so on came out as `bcadB71...` where `PBcd71...` was due, twice; the same keys by scan codes alone came out right, and wev, which reads each key's symbol as it comes, read every key right.
* Rach2: the remote desktop's second keyboard has the main keymap with the character on a key that keymap leaves empty, so a key's code means the same in both (`rdp/session/desktop.c`, 5d06e66ef). Nothing in GTK.
* Status: unreported.
* Next: try GTK 3's main branch and GTK 4, whose key handling was not read, and look for an existing report on GNOME's GitLab; a report can carry the two-keyboard reproduction above.

## labwc gives a locked pointer no motion from an absolute device

* Project: labwc 0.20.2 on wlroots 0.20.2, nixpkgs' source at `39b5f66b5e5b`, SHA-256 `gKix9UW4np6fMoMZgHN9G4opwbPkT6ax5G5ZWQCzYio=` in base64.
* Fails: a program that locks the pointer gets no motion while the pointer is an absolute device, such as a virtual pointer that gives positions or a virtual machine's tablet. labwc sends relative motion only for a relative device (`src/input/cursor.c:956`), and its handler of absolute motion (`:968`) passes the move to `preprocess_cursor_motion`, which returns at once while the cursor is locked (`:882`). Blender 4.5 on Wayland locks the pointer for G, R and S and reads only relative motion while it holds the lock, so the transform starts and the object stays where it was.
* Found: 2026-12-20, the testing host, milestone 92, task #6679, after the owner's report that G moved nothing in Blender over the remote desktop.
* Reproduction: `make ARCH=x86_64 nix-rdp-check NIX_CASES=blender` without `labwc-absolute.patch`. The RDP client presses G, waits until labwc has sent the lock's `locked` event, which Blender logs under `WAYLAND_DEBUG=client`, moves the pointer 200 pixels and clicks, and does the same with R and S. Each operator registers, Blender's header reads `Dx: 0 m Dy: 0 m Dz: 0 m` during G, and the cube stays at 0, 0, 0 with no rotation and a scale of 1. Motion that reaches Blender before the lock comes as positions and moves the cube, so a client that moves at once after the key passes most runs.
* Evidence: `nix/desktop/labwc-absolute.patch`; the case `blender` of `tests/system/rdp/clients/check.py`. The pictures of the check are not kept in the tree.
* Rach2: `nix/desktop/labwc-absolute.patch` sends, for each absolute motion of a pointer, relative motion equal to the change from where that device's last absolute motion put it, which a lock does not hold back. With it the same strokes moved the cube to 1.857, 4.205, 0, turned it by -0.41, 0.13 and -0.24 radians and scaled it by 1.41 to 1.54, over the remote desktop and with QEMU's tablet at the machine's own screen alike, in ten runs of ten; Blender's log showed ten relative motions under each lock of the remote desktop and no positions. Sway sends such a device's relative motion as the change from the cursor, which a lock keeps at its point, so that each event there repeats the motion since the lock.
* Status: unreported.
* Next: check labwc's master for a change to `handle_motion_absolute`, and look for an existing report; then send the patch, with the reproduction by any client that locks the pointer under wayvnc or QEMU's tablet.

## xfce4-panel's tray gives a program no activation token under Wayland

* Project: xfce4-panel 4.20.8, nixpkgs' source at `39b5f66b5e5b`, SHA-256 `Q+QV0NFM3vL92o6ApPI9qmkkmZiqyjo/Q+lRHLudtGg=` in base64, under labwc 0.20.2 on wlroots 0.20.2.
* Fails: a click on a tray icon, or on an item of its menu, does not bring back a Wayland program's minimized window. The tray calls the item's `Activate` with the pointer's position alone (`plugins/systray/sn-item.c:1073`, from the button's release at `plugins/systray/sn-button.c:313`), and the menu, which libdbusmenu-gtk builds (`sn-item.c:1046`), sends a click as the menu's `Event`; neither gives the program an xdg-activation token, which KDE's extension of the protocol passes by the item's `ProvideXdgActivationToken`. A program whose window has no focus then asks for a token of its own: Qt 6.12.1 asks with its own surface (`src/plugins/platforms/wayland/plugins/shellintegration/xdg-shell/qwaylandxdgshell.cpp:610`), and wlroots answers a request whose surface has neither the keyboard nor the pointer with a token it does not keep (`types/wlr_xdg_activation_v1.c:118` and `:147`), so the activation that follows is dropped as unknown (`:307`) and labwc never sees it. The task list raises windows through wlr-foreign-toplevel, which needs no token.
* Found: 2026-12-20, the testing host, milestone 92, by the QEMU half of the user test's fifth round (#6639, scenario U27), with Telegram Desktop 7.5.2 at the machine and in the remote session.
* Reproduction: on the installed system in QEMU without `panel-tray-activation.patch`, start Telegram Desktop, minimize its window with `wlrctl toplevel minimize app_id:org.telegram.desktop`, then click its tray icon, or open the icon's menu and choose Open Telegram: `wlrctl toplevel find app_id:org.telegram.desktop state:minimized` still finds the window after each.
* Evidence: `nix/desktop/panel-tray-activation.patch`. The pictures of the check are not kept in the tree.
* Rach2: `nix/desktop/panel-tray-activation.patch` has the tray ask GTK's launch context for a token, made with the seat and the serial of the click, and give it to the item by `ProvideXdgActivationToken` before `Activate` and `SecondaryActivate`, and before a menu item's click from an emission hook of `GtkMenuItem::activate`, which runs before libdbusmenu's handler. Qt keeps the token for the next window it raises (`src/gui/platform/unix/dbustray/qstatusnotifieritemadaptor.cpp:143`). With it, on Rach2 in QEMU, the icon's click and Open Telegram each brought the minimized window back and active, at the machine and over the remote desktop; on the same system without it neither did.
* Status: unreported.
* Next: xfce4-panel's master of 2026-12-20 has no `ProvideXdgActivationToken` either; look for an existing report on Xfce's GitLab, then send the patch.

## Rider starts a new solution's first form at a framework no installed SDK targets

* Project: JetBrains Rider 2026.3.1 for Linux x64, `rider/JetBrains.Rider-2026.3.1.tar.gz`, SHA-256 `2109cb6526e951fafd581f94ca5a1409f58623d52160fac77b3b86a19d8731f2`.
* Fails: with .NET SDK 10.0.404 the newest installed, the first New Solution form of a session shows Console with net11.0 from SDK 10.0, no Language row and a disabled Create. Read from the bytecode with javap, the source not being published: `ProjectTemplateTargetFramework` in `lib/intellij.rider.jar` names net11.0 its `latest`; `TargetFrameworkBasedProjectTemplateGenerator` starts the form's framework at `latest`; `NuGetProjectTemplateGenerator` sets the selector's `alwaysShowLatestPredefinedSdk`, which adds the predefined SDK 11.0 and so net11.0 to the list; and `TargetFrameworkSelector.getComponent` keeps a framework the list holds. No template of SDK 10.0 targets net11.0. A second opening of the form in the session, or another template and Console again, starts at net10.0 with C#; the code that makes that difference was not traced.
* Found: 2026-12-19 on the Lenovo, and traced on 2026-12-20, milestone 92, task #6684, proving Rider as the owner on a copy of the owner's settings with no network.
* Reproduction: start Rider 2026.3.1 with only SDK 10 on PATH and open New, New Solution once. Opened 3 minutes 50 seconds after the start, the form was the same, so it does not wait on the backend's start. Whether a Rider with a network offers to install SDK 11 there was not seen.
* Evidence: the Tests section of `nix/apps/rider/Readme.md`; the comments of task #6684. The pictures are not kept in the tree.
* Rach2: the system gives SDK 11.0.100 beside 10.0.404 (`nix/apps/rider/default.nix`), with which the first form shows net11.0 from SDK 11.0 with C#, and Create makes a solution that builds and runs.
* Status: unreported.
* Next: try a Rider older than 2026.3 and another platform with only SDK 10, find the code that gives the second opening net10.0, and search JetBrains' tracker for a report.

## nixpkgs' combined .NET SDKs look for packs only beside the SDK that runs

* Project: nixpkgs at `39b5f66b5e5b20ccd09f8bb68dfb44126068fe94`, `dotnetCorePackages.combinePackages [ sdk_11_0 sdk_10_0 ]`, SDKs 11.0.100 and 10.0.404.
* Fails: SDK 11.0.100, run from the combined root, restores a net10.0 project by downloading Microsoft.NETCore.App.Ref, Microsoft.AspNetCore.App.Ref and Microsoft.NETCore.App.Host.linux-x64 10.0.15, though the combined root's `share/dotnet/packs` holds all three; with no network the restore fails with NU1301. `pkgs/development/compilers/dotnet/combine-packages.nix:24` joins the SDKs with buildEnv, which makes each `share/dotnet/sdk/VERSION` a link to that SDK's own package, and MSBuild's `NetCoreRoot` and `NetCoreTargetingPackRoot` are then SDK 11's own `share/dotnet/` and its `packs`, which hold only 11.0.0.
* Found: 2026-12-20, the Lenovo and the testing host, milestone 92, task #6684, giving Rider SDK 11 beside SDK 10.
* Reproduction: with the combined `dotnet`, `dotnet msbuild -getProperty:NetCoreTargetingPackRoot` on a net10.0 project names SDK 11's own store path, and `unshare -rn dotnet build` fails with NU1301. With `NetCoreTargetingPackRoot` set to the combined root's `share/dotnet/packs`, the same build succeeds and the program prints 10.0.15.
* Evidence: `nix/apps/rider/default.nix`; the comments of task #6684.
* Rach2: `nix/apps/rider/default.nix` sets `NetCoreTargetingPackRoot` to the combined root's packs for the session and in Rider's launcher.
* Status: unreported.
* Next: check nixpkgs' master for a change to `combine-packages.nix`, and look for an existing report; a fix could copy the SDK directories, or set the property in the wrapper that `wrapper.nix` makes.

## Portal 2's OpenGL layer reads a null extension list under SDL's Wayland driver

* Project: Portal 2 for Linux, Steam's app 620, build 27196539 (`PatchVersion=2.0.0.1`), with `portal2_linux`, SHA-256 `c07135ba6066deaa5a01de7d5398ae402faf71957d78faf7cb466a5b73643606`, `bin/linux32/launcher.so`, `279807f46fe2c9cd62b1c1ff6c17118b9b81257f6aeb54874d89c74967c8757b`, and `bin/linux32/libtogl.so`, `5e38b76d098763a63b3f40d0f4d4f92818ea9a24918907166339feaa03282c8b`; run in the Steam Linux Runtime 2 (soldier) 2.0.20261110.268880, whose `sdl2-classic` SDL 2.32.10 it loaded, with Mesa 26.3.2's crocus for the HD 4400.
* Fails: with `SDL_VIDEODRIVER=wayland` the game ends on SIGSEGV, a read of address 0, before its menu. It prints `SDL video target is 'wayland'`, and then libtogl's check of the extension `GL_APPLE_fence`, called from the constructor that `GetOpenGLEntryPoints` runs, passes a null pointer as the extension list to libc's string search, which reads it (`mov (%eax),%ecx` with `eax` 0). SDL's Wayland driver had loaded `libEGL_mesa` and `libwayland-egl`. Why OpenGL gave no extension list, whether no context was current or SDL's creation of one failed, is missing; libtogl's source is not published.
* Found: 2026-12-20 on the LENOVO, in milestone 92 (task 6678), when the owner started the game from Steam in the desktop at the machine on the installed 12aa68c3a, whose launcher exported `SDL_VIDEODRIVER=wayland`; Steam gave the game `wayland,x11,windows`. The same game reached its menu and played from the same Steam on 19 December on labwc desktops that left the variable unset, where SDL took X11 through Xwayland: Steam's `logs/console-linux.txt` of the account has `SDL video target is 'x11'` at 16:56 and 18:07 (tasks 6597 and 6607), and `'wayland'` at the crash.
* Reproduction: in a labwc session with Xwayland, start Portal 2 from Steam with `SDL_VIDEODRIVER=wayland` in the session's environment, or with `SDL_VIDEODRIVER=wayland %command%` as its launch options. It has not been repeated on Linux.
* Evidence: task 6678's comments, with the journal's lines of the run and gdb's reading of the core that the game left in its directory on the LENOVO: its registers, frames, mapped libraries and the strings passed. The core holds the account's memory and was not copied off the machine.
* Rach2: the desktop at the machine leaves `SDL_VIDEODRIVER` unset (`nix/desktop/rach2-xfce`), as the remote desktop does, so that SDL 2 takes X11 through Xwayland, in the commit that adds this entry. Nothing in the game.
* Status: unreported.
* Next: repeat it on Linux, on the LENOVO's Debian with the same build and runtime; find why OpenGL gave no extension list, by SDL's error after its creation of the context or a trace of the game's OpenGL calls; look for an existing report in ValveSoftware/Source-1-Games.

## nixpkgs' FHS environment hides the time zone's name from Java

* Project: nixpkgs at `39b5f66b5e5b20ccd09f8bb68dfb44126068fe94`, `buildFHSEnv` of `pkgs/build-support/build-fhsenv-bubblewrap/default.nix`; nixpkgs' master of 2026-12-21 has the same lines.
* Fails: a Java program in the root that `buildFHSEnv` makes takes GMT for the time zone of a NixOS system that has another. The root's `/etc/localtime` is a link to `/.host-etc/localtime`, the host's `/etc` bound at `/.host-etc` (`default.nix:114` lists `localtime` among the host's entries, `:233` makes the link), and the root has no `/usr/share/zoneinfo`. Java names the zone by the text of the `/etc/localtime` link after `zoneinfo/`, and otherwise by the file under `/usr/share/zoneinfo` that is identical to it; it finds neither, and takes GMT. JBR 25.0.5.1's `lib/libjava.so` holds both paths and no `/etc/timezone`; the lines of OpenJDK's `TimeZone_md.c` were not read.
* Found: 2026-12-21 on the LENOVO, milestone 92, by the Lenovo half of the user test's fifth round (#6690, scenario U28): Rider 2026.3.1 gave every time in UTC, its notice of a build's end among them, and its log said `AppStarter - Timezone: GMT (Z)` in the zone Asia/Bishkek. The owner's CLion log has the same line from 2026-12-20.
* Reproduction: build a launcher of `rach2.apps` with `fhs` for Rider's own `jbr/bin/java`, with the libraries of `nix/apps/jetbrains/libraries.nix`, and run a program that prints `TimeZone.getDefault().getID()` under an `/etc` whose `localtime` is a link to `/etc/zoneinfo/Asia/Bishkek` and whose `zoneinfo` leads to tzdata's: it prints GMT. On the testing host, `unshare -rm` and a bind of such a directory over `/etc` give that `/etc`. On the LENOVO, the same program run with nsenter in Rider's namespaces printed GMT, and Asia/Bishkek with `TZ=Asia/Bishkek`.
* Evidence: the comments of task #6697; `nix/compat/default.nix`.
* Rach2: `nix/compat/default.nix` has each `fhs` program's bwrap script link the root's `/etc/localtime` to `/etc/zoneinfo/ZONE`, ZONE read from the system's own link, in place of nixpkgs' link, through `extraPreBwrapCmds`, in the commit that adds this entry. The same program then prints Asia/Bishkek.
* Status: unreported.
* Next: look for an existing report in NixOS/nixpkgs; a fix there could make the link from the host's link text, as Rach2 does, or give the root tzdata's `/usr/share/zoneinfo`.

## FFmpeg's v4l2 demuxer releases a frame through its freed context after close

* Project: FFmpeg 9.0.2, as mpv 0.42.0 of nixpkgs (`/nix/store/20fcxqk596pnfac7dw5bq0acnqm91njx-mpv-0.42.0`) reports it; the lines below are FFmpeg's master of 2026-12-21.
* Fails: a program that still holds a packet of the v4l2 demuxer when it closes the input ends on SIGSEGV, or calls ioctl on a closed descriptor, when it frees that packet. `v4l2_read_close` (`libavdevice/v4l2.c:1052`) only warns `Some buffers are still owned by the caller on close`, unmaps the buffers and closes the device, and the demuxer's context, `ctx->priv_data`, is freed with the input. The packet's free callback, `mmap_release_buffer` (`libavdevice/v4l2.c:466`), then reads `s = buf_descriptor->s`, that freed context, and `enqueue_buffer` calls `v4l2_ioctl`, which is `s->ioctl_f` (`libavdevice/v4l2.c:165`), a function pointer read from the freed memory.
* Found: 2026-12-21 on the LENOVO, milestone 92, task #6690, the user test's U32: `mpv av://v4l2:/dev/video0` showed the camera for 2 minutes in a headless desktop, and q ended it.
* Reproduction: mpv printed the warning, `Exiting... (Quit)` and `Segmentation fault (core dumped)`, and the kernel logged `vm: fault: killing pid 77190: bad read at 0x7e96a500abc8 (err 0x15)`, an instruction fetch from a present page that is not executable, as a call through a pointer into data makes. A second run of 6 seconds quit with `ioctl(VIDIOC_QBUF): Bad file descriptor` four times and no fault: the freed context still held the old function pointer and the closed descriptor. A clip played from a file quit cleanly.
* Evidence: the comments of task #6690. No core was kept: `coredumpctl` lists none.
* Rach2: nothing; the kernel's SIGSEGV for the fetch is Linux's.
* Status: unreported.
* Next: repeat it on Linux with the same mpv and a UVC camera, under valgrind or ASan for the read of the freed context; look for an existing report in FFmpeg's tracker; a fix could keep the context alive with a reference count while buffers are out, or have `mmap_release_buffer` drop a buffer whose demuxer has closed.

## logind drops an account in its stop delay with the session of its service manager

* Project: systemd 262.2, nixpkgs' source of the tag `v262.2` at `39b5f66b5e5b`, SHA-256 `BNL7ah1mtw4G94Sbuj9RL7/XDliI3lZFi0XBeQcMtqg=` in base64.
* Fails: `systemctl start user@UID.service` for an account in logind's stop delay after its last session leaves the manager in PAM until its start times out. pam_systemd in the manager's `(systemd)` asks for a session of class manager. `manager_create_session()` calls `session_set_user()` (`src/login/logind-dbus.c:999`) before it sets the session's class (`:1007`). The class is then still 0, `SESSION_USER`, which pins its user (`src/login/logind-session.h:48`), so `user_update_last_session_timer()` (`src/login/logind-user.c:980`) clears the account's `last_session_timestamp` and its stop timer. Once the class is manager, nothing pins the account, whose GC mode stays `pin` after its first pinning session (`src/login/logind-dbus.c:1015`), and with the timestamp cleared `user_may_gc()` skips the stop delay (`src/login/logind-user.c:805`). The account is collected as soon as the start job of its runtime directory ends: `user_finalize()` finalizes the manager's session (`:661`), and `session_free()` drops the pending CreateSession call without a reply (`src/login/logind-session.c:207`). pam_systemd waits 2 minutes for the reply (`src/login/pam_systemd.c:55`), longer than user@'s start timeout of 90 s. An account that logind tracks anew for the manager's session keeps the GC mode `any`, by which that session pins it, so the same start outside the delay works.
* Found: 2026-12-21, QEMU on the testing host, milestone 92: the run of task #6696 ended an account's sessions with `loginctl terminate-user`, and a login at the window within 10 s failed after 90 s, since `nix/desktop/login.py` started the account's manager before any session of it. Traced in task #6701.
* Reproduction: on the installed desktop in QEMU (`tests/system/installed-desktop/run.sh`) with `test` logged in and logind at debug level, `loginctl terminate-user test`, wait until `pgrep -u test` finds nothing, and `systemctl start --no-block user@1000.service`. 20 s later the unit is still `activating`. logind logs `Last session of user 'test' logged out, terminating user context in 10s.`, and 0.37 s later, within 2 ms of each other, `New session 'c135' of user 'test' with class 'manager'`, `Failed to stop user service 'user-runtime-dir@1000.service', ignoring: Transaction ... is destructive`, `User test exited.` and `Removed session c135.` Not yet tried on Linux, where the same code runs.
* Evidence: the comments of task #6701, and the lines above.
* Rach2: `nix/desktop/login.py` holds the account in a session of class background, through the PAM stack `desktop-keyring-session`, while the manager starts and the keyring is unlocked, in the commit "Hold the account in a background session while the login window starts its manager and keyring". A background session pins the account, and logind starts the manager for it.
* Status: unreported.
* Next: repeat it on Linux, in the reference guest of `nix/reference`, and read systemd's main; then report it with a patch that sets the session's class before `session_set_user()` and answers a pending creation with an error when its session is freed.

## dbclient waits forever when its channel closes after a held write to its output

* Project: Dropbear 2022.83, `vendor/dropbear/dropbear-2022.83.tar.bz2`, SHA-256 `bc5a121ffbc94b5171ad5ebe01be42746d50aa797c9549a4639894a16749443b`; the order below is unchanged in the master branch's `src/common-session.c` as read on 2026-12-21.
* Fails: dbclient sleeps in select for 8 hours after its session ends when the server's close comes while a write to its standard output is held back. `cli_init_stdpipe_sess` makes standard output nonblocking (`cli-chansession.c:337`), so a write to a full terminal or pipe leaves the data in the channel's buffer. `recv_msg_channel_close` then finds the write pending and keeps the channel (`common-channel.c:607`, `check_close` at `:309`). `session_loop` runs the loop handler before `channelio` (`common-session.c:266`, `:270`); `channelio` writes the data and removes the channel (`common-channel.c:314`), and the loop handler, where dbclient ends once no channel is left (`cli-session.c:316`), runs again only when select returns. The server has sent its close and waits for the client to end the connection, so nothing arrives, and select waits for `KEX_REKEY_TIMEOUT`, 8 hours (`sysoptions.h:16`).
* Found: 2026-12-21, QEMU under KVM on the testing host, milestone 92, task #6707: the mempressure suite's partition and file cases stopped after a few hundred logins, with dbclient and its server session both in select on an established connection. The cases log every login through dbclient on the serial console, which dbclient's flag makes nonblocking for every process sharing it, and bursts of the server's log lines filled it.
* Reproduction: `MODE=partition` of the hand boot this task used (QEMU with `-m 256`, `mempressure-test.krffs`, the swap disk and `pressure=partition`) stopped in three of four runs, at logins 270, 465 and 338, and the suite's run of 20 December failed both cases on both architectures. Over a pipe, `dbclient host 'cat big' | (sleep 5; cat)` with output past the pipe's size should show it on Linux too; not yet tried there.
* Evidence: the comments of task #6707. Read through QEMU's gdb stub at the stop: dbclient's channel record had both closes exchanged, its buffers freed and all its descriptors closed, which only `remove_channel` does; its last sent payload was SSH_MSG_CHANNEL_CLOSE; it had sent 1318 bytes where a client that ends sends 1282, the 36 more being that close, which a client ending in the loop handler leaves unsent. The server had freed its session record and held no channel.
* Rach2: a local patch, `vendor/dropbear/patches/0001-end-the-client-once-channelio-closes-its-last-channel.patch`, runs the loop handler again when `channelio` removed a channel, in the commit "Patch dbclient to end once channelio closes its last channel, since it waited 8 hours in select when the close followed a held write to its output". With it the partition case ran 519 logins to its end.
* Status: unreported.
* Next: show it on Linux with the pipe above; search Dropbear's issues and mailing list; send the patch, or one that wakes select when a channel is removed.

## QEMU's usb-redir drops isochronous packets without telling the guest

* Project: QEMU 10.2.1, Ubuntu's `1:10.2.1+ds-1ubuntu3.4` on the testing PC; the lines below are of the tag `v10.2.1`, `hw/usb/redirect.c` with SHA-256 `22ac1dd8...9711` and `hw/usb/hcd-xhci.c` with `70ff6ada...6546`.
* Fails: when the guest takes isochronous IN packets slower than the usbredir host sends them, `bufp_alloc` (`hw/usb/redirect.c:463`) frees each packet that arrives while the endpoint holds more than twice its target of 60 ms (`hw/usb/redirect.c:544`), 960 packets at 8,000 a second, until it holds 480, and the guest's next packets complete with success and later data. A real controller reports a Missed Service Error for the service intervals it could not run, so that a driver marks the frame; here the guest learns nothing, and only `debug=4` writes `bufpq overflow, dropping packets` to QEMU's standard error. The xHCI adds to the shortfall: with Start Isoch ASAP, `xhci_calc_iso_kick` (`hw/usb/hcd-xhci.c:1745`) makes up at most four late microframes (`hw/usb/hcd-xhci.c:1752`), so a ring found empty or a timer that fires later than that loses those microframes for good.
* Found: 2026-12-21 on the testing PC, milestone 92, task #6723: the release's full run with 20 workers under TCG failed `machine.camera.usb`'s usb-bad row with `counter or sequence jumps at frame 21: 4, 2`, three frames lost and one sequence number, as Linux's uvcvideo would number them.
* Reproduction: `ARCH=x86_64 RACH2_CASES=machine.camera.usb tests/run camera` pinned with `taskset -c 28-31` beside eight busy loops on the same CPUs, with `debug=4` on the camera's `usb-redir`: QEMU wrote the line 12 times in the first stream's 3 seconds, the guest took 30 of 95 frames sent, and uvcredir was never more than 20 ms late with nothing waiting in its send buffer.
* Evidence: the comments of task #6723.
* Rach2: the camera suite reads the line from QEMU's standard error through `etude_qemu_error_find` and judges a capture with drops by what the driver's numbering keeps across the loss, in the commit "Judge the camera suite's captures across the isochronous packets QEMU drops".
* Status: unreported.
* Next: check QEMU's master; a patch could give the first packet after a drop an error status, as a Missed Service Error would, so that the guest's driver marks the frame.

## NetworkManager's daemon saves a relative certificate path that it reads back as another

* Project: NetworkManager 1.58.1, nixpkgs' `NetworkManager-1.58.1.tar.xz`, SHA-256 `262864cfd198123d3e5dbe91937441b97ee9059d6d712e1a5bfbb1c54668d14d`.
* Fails: a certificate's path that is not absolute changes when the daemon saves the connection. The daemon's `cert_writer` (`src/core/settings/plugins/keyfile/nms-keyfile-writer.c:74`) writes such a path without `file://` whenever `nm_keyfile_detect_unqualified_path_scheme` accepts it. The reader's `cert_parser` (`src/libnm-core-impl/nm-keyfile.c:1737`) keeps a value with `file://` as it is (`:1760`), but resolves an unqualified one against the directory of keyfiles and keeps the result (`:1878`). A connection whose `ca-cert` was `file://hash://server/sha256/HASH` had, after `nmcli connection modify NAME connection.autoconnect-priority 7`, `ca-cert=hash://server/sha256/HASH` in its keyfile and `/etc/NetworkManager/system-connections/HASH` as its CA file, which does not exist, so the network no longer joined.
* Found: 2026-12-21, the reference, NixOS's Linux in QEMU on the testing host, milestone 92, task #6732, while proving the import of the saved Wi-Fi networks, which names the pin of `wifi connect` as a relative CA path.
* Reproduction: put a keyfile with `ca-cert=file://hash://server/sha256/HASH` in `/etc/NetworkManager/system-connections`, run `nmcli connection reload`, then `nmcli connection modify` on any property, and read the keyfile and `nmcli -g 802-1x.ca-cert connection show NAME`.
* Evidence: [nm-import.md](nm-import.md), and its check, `dev-log/92-apps/nm-import/check.sh`, whose case "a change saved by NetworkManager" this fault failed.
* Rach2: a local patch, `nix/network/networkmanager-keyfile-path.patch`, has the daemon write every relative path with `file://`, in the commit "Import the networks of the GNU root's and this system's wpa_supplicant files into NetworkManager's keyfiles once each, before NetworkManager starts, with the university's certificate pin kept through NetworkManager's own saves of the keyfile".
* Status: unreported.
* Next: check NetworkManager's main branch for a change to `cert_writer`, then report it with the reproduction and the patch.

## Xen's shared info selftest waits for unrelated runnable work

* Project: Linux 6.12.115, `linux-6.12.115.tar.xz`, SHA-256 `0ec90fe4b20422b1b664b77e6d2dde22b40bd41e7eb2cad8ac8739a4749cb1bb`.
* Fails: the steal time check, `tools/testing/selftests/kvm/x86_64/xen_shinfo_test.c:699-707`, yields until the thread's run delay has grown by 50 us. A yield alone on a processor adds no run delay, on Linux as on Rach2; the delay comes only from other threads that run on the same processor, and the test supplies none. On Linux the processor's bound kernel threads supply it, in at most 1.6 s in 26 runs; on a kernel with no thread bound to the processor the loop can wait for ever. Linux's `steal_time.c` supplies a competing thread on the same processor.
* Found: 2026-12-21, testing PC, milestone 92, task #6750, while reading the release's stopped selftests case on the max-svm profile.
* Reproduction: [xen-shinfo.md](xen-shinfo.md) boots Linux 6.12.107 and Rach2 under KVM with the unpatched test run from init, pinned to processor 1 or not, and reads the run delay of a yield loop on processor 1, alone and beside a busy thread.
* Evidence: the release's kept `machine.kvm.selftests.x86_64.r0` has 61 completed tests, then the start of `xen_shinfo_test` and its random seed, and nothing more until the gap bound of 2,400 s stopped it; the nested profile's case in the same run passed the test in 5 s. In [xen-shinfo.md](xen-shinfo.md), on Linux 6.12.107 the loop ended in all 26 runs, in 0.003 to 1.55 s, and a 10 s yield loop alone on processor 1 gained 147 to 1,320 us of run delay over 9 to 18 switches, to kworker/1:0, ksoftirqd/1 and migration/1 among others. On Rach2 the same loop gained 34 to 1,416 us over 2 switches and reached 50 us within the loop in one run of five, and the test, pinned, waited 9 to 30 s and once 120 s until stopped. Beside a busy thread both counted 9.5 to 9.9 s of the 10.
* Rach2: `vendor/gnu/kvm/xen-shinfo-steal-time.patch` supplies a competing thread for this check alone, keeps the run delay assertion and restores the affinity; the lists request line-buffered verbose output so that a later failure names its last check. The commit "Give the Xen shared info selftest its own runnable thread for the steal time check" added it. Rach2's run delay needs no change: it counts each wait as Linux does.
* Status: unreported.
* Next: mainline's `tools/testing/selftests/kvm/x86/xen_shinfo_test.c`, read on 2026-12-22, has the loop unchanged; report it with the readings of [xen-shinfo.md](xen-shinfo.md) and the patch.

## Xen's shared info selftest moves the shared info to frame 0 where it means to switch it off

* Project: Linux 6.12.115, `linux-6.12.115.tar.xz`, SHA-256 `0ec90fe4b20422b1b664b77e6d2dde22b40bd41e7eb2cad8ac8739a4749cb1bb`.
* Fails: `juggle_shinfo_state`'s `cache_deactivate_hva` (`tools/testing/selftests/kvm/x86_64/xen_shinfo_test.c:415-418`) has the type `KVM_XEN_ATTR_TYPE_SHARED_INFO` and `u.shared_info.hva = 0`. The gfn and the hva share a union (`arch/x86/include/uapi/asm/kvm.h:581-585`), so the call activates the shared info at guest frame 0. The poll race's guest polls port 0 (`xen_shinfo_test.c:368-377`), which the host set pending only in the test's own frame; at frame 0 the poll halts (`arch/x86/kvm/xen.c:1379-1415, 1492-1504`). Once the race's timer has fired with the page off and its event was dropped (`arch/x86/kvm/xen.c:108-150`), nothing ends that halt, and the test waits for ever.
* Found: 2026-12-22, testing PC, milestone 92, task #6750, while running the selftest on Linux beside Rach2 for the steal time fault.
* Reproduction: run the selftest with `-v` some 15 times under KVM with Xen, as [xen-shinfo/linuxref.sh](xen-shinfo/linuxref.sh) does on Linux 6.12.107; about one run in 13 stops after "Testing shinfo lock corruption (SCHEDOP_poll)".
* Evidence: [xen-shinfo.md](xen-shinfo.md). Linux 6.12.107 stood in 2 of 26 runs, its vCPU thread asleep in `kvm_vcpu_block` under `kvm_vcpu_halt` and `kvm_xen_hypercall`, KVM's exits fixed at 784 for 61 s; Rach2 stood in 2 of 40 in the same state. With the patch, Linux and Rach2 passed 30 of 30 runs each.
* Rach2: `vendor/gnu/kvm/xen-shinfo-deactivate-hva.patch` gives the attribute the type `KVM_XEN_ATTR_TYPE_SHARED_INFO_HVA`, in the commit "Switch the Xen shared info selftest's shared info off by address, as its juggler means to, where it moved the page to guest frame 0 and could halt the poll race for good".
* Status: unreported.
* Next: mainline's `tools/testing/selftests/kvm/x86/xen_shinfo_test.c`, read on 2026-12-22, still gives `cache_deactivate_hva` the type `KVM_XEN_ATTR_TYPE_SHARED_INFO` (lines 412-415); report it with the patch.

## libwlembed leaves an ended client's data device open in the compositor

* Project: libwlembed 0.0.0-unstable-2025-07-15, commit `4d37dc9da9a1f699b86d4e6b05f4619b8eee4ee8` of `kelnos/libwlembed` on Xfce's GitLab, `libwlembed-4d37dc9da9a1f699b86d4e6b05f4619b8eee4ee8.tar.bz2`, SHA-256 `de1fbbbd401dc5244e7bbb79b15865d07018ca9eb4b8177c38a9b6efaafe02ed`, through which Xfce Screensaver 4.20.2 shows its unlock dialog under Wayland; with labwc 0.20.2 and libwayland 1.26.0.
* Fails: when an embedded client's `wl_data_device` ends without `release`, as it does when the client exits, `local_data_device_destroy_impl` (`libwlembed/wle-data-device-manager.c:672`) frees its remote device with `wl_data_device_destroy`, which sends no request, since the interface's destructor is `release`. The compositor keeps the device and sends it each new selection, a `data_offer` event that makes a new object, then `selection`. libwayland-client discards the events of an unknown object without making the new one (`queue_event`, `src/wayland-client.c:1614`). When the discarded id was the next of the server's range, the server's next new object lies past the end of the client's map, `wl_map_insert_at` fails with EINVAL (`src/wayland-util.c:281`), and the client ends: "Error reading events from display: Invalid argument". The saver held the session lock, so the screen stayed locked and black, with no dialog to unlock it.
* Found: 2026-12-21, the testing host, the LENOVO's desktop in QEMU under KVM, milestone 92, task #6751, while rehearsing the combined checks of the screen lock, the settings dialogs, removable media and the small pieces: the saver ended at a copy made while the screen was locked.
* Reproduction: lock with `xflock4`, press a key for the unlock dialog and let the dialog end at its timeout, press a key again, type a wrong password, and copy with `wl-copy --foreground TEXT` a few times. Under `WAYLAND_DEBUG=1` the saver logs `discarded [unknown]#74.[event 0]` and the new offer's events for the ended dialog's device at each copy; it ended at the copy whose discarded offer took the next id of the server's range, after six copies whose discarded offers had reused freed ids.
* Evidence: [combined-trial.md](combined-trial.md), which has the trace's last lines.
* Rach2: a local patch, `nix/desktop/libwlembed-release-data-device.patch`, has `local_data_device_destroy_impl` send `release` when the remote device's version has it, in the commit "Have libwlembed release the clipboard's device of an unlock dialog that ended, since labwc went on sending it offers whose dropped ids ended the screen saver at a later copy and left the screen locked and black".
* Status: unreported.
* Next: check libwlembed's main branch for a change to `local_data_device_destroy_impl`, then report it with the trace and the patch. `libwlembed/wle-seat.c` drops its remote `wl_keyboard` and `wl_touch` with `_destroy` as well (`:461`, `:1196`, `:1207`), and destroys the remote touch at every capabilities event that keeps touch (`:1204`); neither is shown to fail here.

## Xfce Screensaver ends when the output's size changes under its Wayland lock

* Project: Xfce Screensaver 4.20.2, the tag `xfce4-screensaver-4.20.2` of `apps/xfce4-screensaver` on Xfce's GitLab, whose unpacked source Nixpkgs pins as `sha256-zNA43ZrREZB5D0fNa+mmvtA9tDPxIMVpQsHzx/r+hzk=`, built with `-Dwayland=enabled`; with GTK 3.24.52, labwc 0.20.2 and libwayland 1.26.0.
* Fails: a locked saver draws the old size after the compositor has given its lock surface a new one, and ends with a protocol error. `gs_window_init` makes the window fullscreen (`src/gs-window.c:2034`), a state a lock surface does not have, and GDK keeps a fullscreen window at its size (`gdk_window_wayland_move_resize`, `gdk/wayland/gdkwindow-wayland.c:3707`). So the `gdk_window_move_resize` of `surface_configure` (`src/gs-session-lock-manager.c:151`) does nothing, the next line acknowledges the new size, and the next frame has the old one, which ext-session-lock-v1 forbids: "Error 71 (Protocol error)". The compositor keeps the session locked when its locker ends, so the screen stays black with no prompt.
* Found: 2026-12-22, the testing host, the remote desktop of the installed system in QEMU under KVM, milestone 92, task #6788, when a client of another size took a locked session.
* Reproduction: start labwc with `WLR_BACKENDS=headless` and the saver in it, lock with the D-Bus method `Lock` of `org.xfce.ScreenSaver`, and give the output another size with `wlr-randr --output NAME --custom-mode 800x1400`.
* Evidence: [remote-lock.md](remote-lock.md); the case `lock` of `tests/run installed-rdp`.
* Rach2: a local patch, `nix/desktop/screensaver-resize.patch`, leaves the window out of the fullscreen state on Wayland, gives it the compositor's size, and acknowledges a new size while the first frame of that size is drawn, since the surface is also committed between frames for the embedded unlock dialog.
* Status: unreported.
* Next: the branch master, read on 2026-12-22, has the same lines; report it with the patch.

## Xfce Screensaver puts off a lock that is due when a program asks it to show the desktop

* Project: Xfce Screensaver 4.20.2, as in the entry above.
* Fails: on Wayland, `SimulateUserActivity` of `org.xfce.ScreenSaver` during the minutes between the saver's start and its lock puts the lock off. `manager_deactivated` (`src/gs-listener-wayland.c:166`) removes the alarm of the lock and starts the idle count again with a new notification, which the compositor counts from then, so that the whole idle time and the lock's delay pass once more. A program that calls the method in each such interval, with nobody at the machine, keeps the session open.
* Found: 2026-12-22, the testing host, a headless labwc, milestone 92, task #6788, before a new remote connection was made to call that method.
* Reproduction: set the saver's idle time and the lock's delay to a minute each, leave the desktop alone, and call the method once the saver is on. With the call at 65 s, `xfce4-screensaver --debug` had emitted no lock signal at 130 s; with the patch it had emitted one.
* Evidence: [remote-lock.md](remote-lock.md); the case `lock` of `tests/run installed-rdp`.
* Rach2: a local patch, `nix/desktop/screensaver-lock-due.patch`, keeps the lock's alarm when the saver was ended with no input since it started, and drops it at the first input.
* Status: unreported.
* Next: the branch master, read on 2026-12-22, has the same function; ask whether the method is meant to count as the user's input before a report, since its name says that it simulates it.

## Mesa draws a restarted triangle fan with indices it never wrote

* Project: Mesa 26.0.8, Ubuntu's 26.0.8-1ubuntu0.3, which `tests/graphics/host-mesa.list` pins with its SHA-256 for QEMU on the testing PC; the D3D12 gallium driver, by `src/gallium/auxiliary/indices/u_primconvert.c`. Rach2 keeps no copy of the source.
* Fails: a triangle fan drawn with a restart index comes out with stray triangles. `primconvert_init_draw` writes the triangles of each fan between restarts, 3(n - 2) indices for one of n, but sets the draw's count from the indices of all the fans together, 3(N - 2) ("step 7"). With k fans the draw reads 6(k - 1) indices past those written, from an upload buffer that a cache may have handed on with an earlier draw's data. Fresh buffers are zeros and hide it, so it comes and goes.
* Found: 2026-12-22, the testing PC's WSL with an NVIDIA GeForce RTX 4080 SUPER under NVIDIA's Windows driver 621.47, milestone 92, task #6794, when `machine.virgl.webgl-firefox-webgl2-04` failed six subtests of `deqp/functional/gles3/primitiverestart/07.html` in the release's graphics run.
* Reproduction: on the host with no guest, `dev-log/92-apps/webgl-fans/fanrestart.c` fills the upload buffers with the indices of one large triangle and draws the page's 16 fans; on 26.0.8's D3D12 driver byte and short fans were wrong in 10 rounds of 10, only inside that triangle, and in none with the buffers full of zeros. On Debian's 26.3.2-2 no round was wrong.
* Evidence: [webgl-fans.md](webgl-fans.md), and `dev-log/92-apps/webgl-fans/` with the program, its outputs and the pages' rounds in both guests.
* Rach2: `tests/graphics/host-mesa-build.sh` applies 2b62e93e250e to Ubuntu's pinned Mesa source and builds the Gallium library; `host-mesa.sh` puts it in the testing PC's pinned Mesa. The six subtests are judged again. `fanrestart` on the patched library had 0 wrong rounds of 150 on the testing PC, against 50 of 150 with the original library. `machine.virgl.webgl-firefox-webgl2-04` passed on x86-64 in 1679 s.
* Status: fixed upstream in 26.2.8 and 26.3.2, by 9e08235c91f2 in main, 2b62e93e250e in 26.2 and 0065441e7c09 in 26.3.
* Next: no report is needed. dEQP-GLES3's 72 `primitive_restart` fan cases and Chromium's chunk 4 of WebGL 2.0.1 have not run on the patched library.

## wlroots never shows an X11 window whose first picture comes before its pairing

* Project: wlroots 0.20.2 under labwc 0.20.2 with Xwayland 24.1.15, nixpkgs' source at `39b5f66b5e5b`, SHA-256 `VdYymvzYp6/R255AK20j4xTd+JbCZgNiRfgeRJD+UZY=` in base64.
* Fails: a window that draws once and then waits stays off the screen for good, while the X server has it mapped and visible. Xwayland sends the window's picture on its Wayland socket and the message that pairs the window with its surface on the window manager's X11 socket, and nothing orders the two. wlroots maps the surface at a commit (`xwayland/xwm.c:1130`), which it hears of only after the pairing (line 1197), and the pairing itself (up to line 1239) does not look for a picture already there. No other commit comes, since Xwayland waits for the frame callback of the first, which only a mapped surface gets.
* Found: 2026-12-23 on the testing host, in milestone 92 (task 6893), in Steam's start in the installed system in QEMU: its sign-in window was missing in 1 of 15 starts beside two busy threads.
* Reproduction: `sh dev-log/92-apps/x11-lost-window/check.sh LABWC` on Linux, with a labwc on the unpatched library. Its row `late` has labwc read the X11 socket 20 ms after it became readable, as a compositor does that was kept off the processor, and loses 4 of 4 windows; its row `plain` forces nothing and lost 1 to 3 of 4. `xmap.py` beside it needs neither delay and loses a window after 6 to 14.
* Evidence: [x11-lost-window](x11-lost-window), with the check, its client and its preload. With the change `xmap.py` found none missing in 8,136 windows. In labwc's `--debug` log of the lost start of Steam, Xwayland's presentation hint for the new surface comes before the reads of the window's properties that the pairing makes, and no `[map]` follows; a start with the same order and the change showed the window 8 ms after the pairing.
* Rach2: `nix/desktop/wlroots-first-buffer.patch`, upstream's own change, which the overlay in `nix/desktop/default.nix` gives labwc.
* Status: fixed upstream in 0.20.3 of 2026-12-15, by ee497c4c6999, which is 08a9f9f14fc8 of 2026-10-14 on master.
* Next: drop the patch when nixpkgs' pin has wlroots 0.20.3.

## wlroots leaves X11 events in libxcb's queue until the X server sends another

* Project: wlroots 0.20.2 under labwc 0.20.2 with Xwayland 24.1.15, nixpkgs' source at `39b5f66b5e5b`, SHA-256 `VdYymvzYp6/R255AK20j4xTd+JbCZgNiRfgeRJD+UZY=` in base64.
* Fails: an X11 window stays off the screen until something else happens on the X server. libxcb reads its socket also while it writes a request or waits for a reply, and keeps the events that it meets in a queue. `wl_event_source_check()` (`xwayland/xwm.c:2622`) has the event loop call `x11_event_handler()` with an empty mask after each round for these events, and the handler reads events only for `WL_EVENT_READABLE` (line 2091), which the emptied socket no longer gives. A window's request to be mapped, or the message that pairs it with its surface, then waits in the queue.
* Found: 2026-12-23 on the testing host, in milestone 92 (task 6893), by a small X11 client that connected while Xwayland started, in the search for the fault above.
* Reproduction: `check.sh` as above. Its row `queue` has labwc wait 20 ms after each read and then ask the X server for a reply, which takes what came meanwhile into the queue, and lost 3 or 4 of 4 windows; its row `fresh` forces nothing, starts a new Xwayland for each client and lost up to 2 of 4. An earlier run of `fresh` with eight desktops at once lost 7 of 16 windows without the change and none of 16 with a like one.
* Evidence: [x11-lost-window](x11-lost-window). With the change above alone, `queue` still lost 3 of 4 windows; with both, none.
* Rach2: `nix/desktop/wlroots-queued-events.patch`, upstream's own change, which the overlay in `nix/desktop/default.nix` gives labwc.
* Status: fixed upstream on master by 3ced153d8e7a of 2026-11-24, whose message dates the fault from 0.19; no release has it, 0.20.3 neither, as read on 2026-12-23.
* Next: drop the patch when nixpkgs' pin has a wlroots release with 3ced153d8e7a.
