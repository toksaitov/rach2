# 88 desktops, 89 camera, 90 Zoom, 91 OBS: the user test

The plan of the user test of the stack on `milestone/88-desktops`, as `AGENTS.md`'s Testing section asks before the review that ends a stack. Two loops that wrote none of the stack's features do it at the branch's head once every task is merged and the checkpoints have passed: a team loop in QEMU on WSL (#5955) and a loop of the owner's on a Lenovo trial boot (#5956). Each half takes an hour at most.

The test asks one thing of each feature: would the owner, meeting it for the first time, find the thing asked for, starting the way a user expects, working, and looking correct, reliable, safe and decently fast? A corner case no user would see is left to the review. The suites and the native cases already judge the figures; this test judges what a person sees.

## The owner's requests

Each scenario below answers one or more of these, quoted from the plans.

* R1, the desktop, 2026-12-08: "Next, we have Crysis, some other games, Firefox, Chromium, probably some other ported desktop apps. Starting them currently is a pain in the pooper as we only have the terminal interface. It is time to port some lightweight desktop environments with a Window Manager."
* R2, several desktops: "devise a plan for all that, but in such a way that later we may port, integrate, and switch between multiple DEs."
* R3, the boot: "Boot into Desktop, but through grub, we should be able to boot into just console".
* R4, the menu: "make, menu entries, so default is Desktop, but there are options of no desktop in addition, to the old recovery option or options".
* R5, Zoom: "I need Zoom from Linux ported without modifications (only os can be adjusted to make it work). I especially need accelerated screen sharing to work, the camera, and the microphone."
* R6, the share's scope: "always share whole desktop even on other oses".
* R7, the test meeting: Zoom may join `https://zoom.us/test` without an account, "QEMU and the Lenovo", and nothing more: no sign-in, no account, no credential, no other meeting.
* R8, OBS, 2026-12-08: "I also want OBS to record screen as part of this milestone. [...] For open source OBS, I really want hardware accelerated video encoding if our Lenovo's GPU can do that."

## How the test is done

### QEMU on WSL (#5955)

* The machine: the `zoom` suite's root at the head, `GNU_APPS=all`, under KVM, with four virtual CPUs, `virtio-vga-gl` with virgl, HD Audio, `qemu-xhci` with the suites' emulated camera (`tests/fixtures/uvcredir/`, attached by `usb-redir` as the `camera` suite attaches it) and user networking that reaches zoom.us. The kernel's line carries `rach2.audio.loopback`, so that a sound the desktop plays reaches the microphone's input, as the `zoom` suite's meeting does.
* For U1 alone, a GRUB disk of the same root, made by `tools/image/mkdisk_grub.sh` with `RACH2_DISK_EXT2_IMAGE` naming the suite's ext2 image, booted with no `-kernel`, so that GRUB's own menu shows.
* Keyboard and pointer through QMP's `input-send-event`, which goes through the machine's emulated keyboard and USB tablet as a person's keys and mouse do and reaches GRUB, the console and the desktop alike. The screen through QMP's `screendump`, which shows what a monitor would. Inside the session, `tests/graphics/zoom.py`'s keyboard, wlr-virtual-pointer and wlr-screencopy serve where QMP cannot, and the round's comment says where they were used.
* The desktop user's home starts as a new one has it: no `~/.config/xdg-desktop-portal-wlr/config` left by a suite, so that the portal asks the person which output to share, as the installed system does.

### The Lenovo (#5956)

* The trial boot of the head, which the checkpoints' Lenovo slice uses first; the user test runs after it in the same boot. The slice's boot line carries `rach2.desktop=console`, so the desktop is started with `desktopctl start` once the slice is done; that is what the supervisor does at a boot without the word. The trial root stays under `/data/trial/`, and the `bootctl` lines that arm it for the owner, without `rach2.desktop=console`, go in the round's comment, so that the owner's own boot starts the desktop.
* Announced on #5956 ten minutes before it starts, since it takes the screen, plays sound and turns on the camera and the microphone beside the owner. The volume stays at `mixer vol 1`.
* Keys by `tests/native/deskprobe.py keys` on the keyboard's event device, the pointer by wlr-virtual-pointer as `tests/graphics/zoom.py` drives it, the screen by wlr-screencopy. The console's screen cannot be copied that way, so U2's evidence there is `tests/graphics/bootscreen.sh -l`'s output.
* The same fresh portal setting as in QEMU.

### Pictures

* One picture at least for each scenario and half, named `build/user-test/ROUND/HALF/ID-what.png` (`HALF` is `qemu` or `lenovo`), never in the repository. Each holds the moment the "sees" line describes.
* A picture that shows the Lenovo camera's view (U8, U10, U11 on the Lenovo) stays under `build/` and is marked so in the round's comment; the chat sends the owner the others.

### What counts as a fault

* A fault is what the owner would see as wrong: a feature that is missing, starts in a way a user would not expect, does not work, looks broken (garbage, a black or frozen picture, a window off the screen, text that cannot be read), loses the user's data or settings, captures the screen, camera or microphone without the user's choice, or is so slow that a user would think it failed: no window and no sign of progress 30 s after a start, or input that visibly lags the keys.
* A slow start that ends well is recorded with its time, not filed. Each scenario writes down the time a user waits where it says so.
* Each fault becomes a card at once, as the half's issue says, and the test goes on to the end.

## Scenarios

`Q` runs in QEMU, `L` on the Lenovo. The minutes are each half's budget.

| ID | Scenario | Requests | Q min | L min |
|---|---|---|---|---|
| U1 | The boot menu and the default boot | R3, R4, R1 | 6 | 3 |
| U2 | The entry with no desktop | R3, R4 | 3 | 2 |
| U3 | Xfce: panel, menu, windows | R1 | 7 | 6 |
| U4 | Logging out and back in | R1 | 3 | 2 |
| U5 | Switching desktops | R2 | 8 | 6 |
| U6 | The browsers | R1 | 4 | 4 |
| U7 | The games | R1 | 4 | 8 |
| U8 | The camera in an application | R5 | 3 | 3 |
| U9 | Zoom: start, settings, camera, microphone | R5 | 6 | 6 |
| U10 | Zoom: the test meeting and the share | R5, R6, R7 | 8 | 8 |
| U11 | OBS: recording the screen with sound | R8 | 8 | 12 |
| | Total | | 60 | 60 |

### U1: the boot menu and the default boot

Q, on the GRUB disk; L, from `desktopctl start`, since the trial boot's line chooses the console.

* Steps, Q: boot the disk and stop GRUB's countdown with a key. Read the menu. Then let the default entry, "Start Rach2", boot, touching nothing.
* Sees, Q: the menu holds "Start Rach2", "Start Rach2 with the previous kernel", the recovery entry, "Start Rach2 in text mode" and "Start Rach2 with no desktop", in that order, the old entries where they were. The default boot goes from GRUB to Xfce's panel and desktop with no login prompt and no console text left on the screen, as the user `desktop`.
* Steps, L: after the checkpoints' slice, `desktopctl start` as root over SSH.
* Sees, L: Xfce on the panel's native mode, 1366x768, sharp, the panel at the screen's edge, the keyboard and the touchpad answering.
* Time: GRUB's choice to the panel drawn (Q), and `desktopctl start` to the panel drawn (both halves).
* Pictures: the menu (Q); the desktop as it first appears (both).

### U2: the entry with no desktop

Q, on the GRUB disk; L, after U11, by `desktopctl stop`, as the boot's own word already proves the entry.

* Steps, Q: reboot, choose "Start Rach2 with no desktop" with the arrow keys and Enter, log in at the console as root, run `desktopctl current`, then `desktopctl start`.
* Sees: the console's login on the screen, lit, and the keyboard typing into it; no desktop starts by itself; `desktopctl current` names the chosen desktop and no running session; `desktopctl start` brings Xfce up on request. Back to the default entry at the next reboot, which starts the desktop again (Q).
* Pictures: the console's login (Q); on L the output of `bootscreen.sh -l` after the stop.

### U3: Xfce: panel, menu, windows

Q and L.

* Steps: press the Super key, which opens the Whisker menu; browse its categories with the pointer; type `term` and press Enter to start the terminal. Start the file manager and the text editor from the menu by pointer alone. Move a window by its title bar, resize it by its corner, maximize and restore it, minimize it and bring it back from the panel's window buttons, close it by its close button. Type a line in the editor, save it to `~/user-test.txt`, open the file from the file manager. Turn the volume with the panel's sound icon.
* Sees: the menu lists the programs the root has, the browsers, the games, Zoom and OBS among them, each with a readable name and an icon; windows draw with title bars and borders, follow the pointer without visible lag and redraw cleanly; the panel shows each open window; the saved file opens with its line.
* Time: menu to window, for the terminal and the file manager.
* Pictures: the open menu; three windows on the desktop at once.

### U4: logging out and back in

Q and L.

* Steps: Whisker menu, Log Out, confirm. At the console's login, log in as root and run `desktopctl start`. Reopen the editor.
* Sees: the session ends cleanly to the console's login, lit and taking keys, with no hang; the new session comes up as it did; `~/user-test.txt` is still there and Xfce's settings are as the user left them.
* Pictures: the console after the logout; the desktop after the return.

### U5: switching desktops

Q and L.

* Steps: in Xfce's terminal, `desktopctl list`, then `desktopctl switch sway`. In Sway, Super+Enter for its terminal, Super+d for the menu of programs, type `fire` and start Firefox, Super+Shift+q to close it. `desktopctl switch kiosk`. From the console over SSH (L) or the serial console (Q), as the kiosk has no terminal, `desktopctl switch sway`, `desktopctl enable` and reboot (Q) or `desktopctl stop` and `desktopctl start` (L, which must not reboot the trial). Then `desktopctl switch xfce` from Sway's terminal.
* Sees: the list names `xfce`, `sway` and `kiosk` with readable names; each switch prints `accepted` and the new desktop draws within seconds, with no frozen frame of the old one and no console text in between; Sway's menu lists the same programs by their names, not the commands of the path; the kiosk shows its one surface and nothing a user could break out of; the choice of Sway holds over the reboot (Q) or the restart (L); the switch back brings Xfce back as the user left it.
* Time: `switch` to the new desktop drawn, each time.
* Pictures: Sway with its menu open; the kiosk; Xfce after the return.

### U6: the browsers

Q and L, in Xfce.

* Steps: start Firefox ESR from the menu, type a site's address, follow a link, scroll, type into a search field. Close it and do the same in Chromium.
* Sees: each window opens at a usable size, the page draws correctly, scrolls smoothly and takes typed text; the browser closes without a crash report.
* Time: menu to the first page.
* Pictures: one page in each browser.

### U7: the games

Q: SuperTuxKart and 0 A.D. L: those and Crysis.

* Steps: start each game from the menu, reach its main menu, start a game (a single race; a skirmish; Crysis's first level from the saved game or a new one), play for half a minute by keyboard and pointer, quit by the game's own menu.
* Sees: each starts full screen or in a window as it chooses, draws correctly, plays at a rate a player accepts (on L, Crysis as its native case measured it), its sound plays at `mixer vol 1` (L), and quitting returns to the desktop intact. In QEMU, Crysis's entry is there; with no copy installed, what it shows is recorded, and a hang or a session lost is a fault.
* Time: menu to the game's main menu.
* Pictures: each game in play.

### U8: the camera in an application

Q, the emulated camera; L, the EasyCamera.

* Steps: start OBS from the menu; in Sources, add "Video Capture Device (V4L2)", choose the camera by its name in the list, keep the default format. Remove the source.
* Sees: the camera is listed by a readable name, not only a device path; its picture shows in OBS's preview and moves (in QEMU, the counter blocks changing; on the Lenovo, the room); removing the source turns the camera off (on the Lenovo, its light).
* Pictures: OBS's preview with the camera (on L, kept under `build/` only).

### U9: Zoom: start, settings, camera, microphone

Q and L, in Xfce.

* Steps: start Zoom from the menu by typing `zoom`. In the sign-in window press Settings, without signing in. Open Video: see the camera's preview. Open Audio: test the speaker, test the microphone while a sound plays (in Q, a tone with `paplay` from the terminal, which the loopback carries to the input; on L, speech in the room). Change one setting, close Zoom, start it again.
* Sees: Zoom's window opens with its sign-in screen and readable text; Settings opens without an account; the preview shows the camera's frames, moving; the input level moves with the sound; the changed setting is kept.
* Time: menu to Zoom's window.
* Pictures: the sign-in window; Settings' Video page; Settings' Audio page with the level moving.

### U10: Zoom: the test meeting and the share

Q and L, in Xfce. Only `https://zoom.us/test`, without an account; no sign-in, no other meeting, no credential.

* Steps: open `https://zoom.us/test` in Firefox, press Join, let the browser hand the link to Zoom, enter the name `Rach2 Test`, accept the terms the join shows, join with computer audio. Read that the meeting holds one participant, the test client itself, before turning on video, as 88-9c did; leave at once if it holds anyone else. Turn on video, speak or play the tone, then Share Screen, choose the whole screen, pick the output when the portal asks, and move a window while sharing. Stop sharing, leave the meeting, quit Zoom.
* Sees: the browser opens Zoom without a manual step a user would not know; the self-view shows the camera, moving; the microphone's indicator moves; the share offers the whole screen, the portal asks which output before anything is captured, the share runs with its green frame or toolbar, and Zoom's statistics show a frame rate and the screen's resolution; stopping and leaving end cleanly, and the camera turns off.
* Records: the share's frame rate and resolution from Zoom's statistics.
* Pictures: the self-view; the share's chooser; the share running with its statistics (on L, those showing the camera stay under `build/`).

Round 1, QEMU (#5955), on the 2D `virtio-vga`, since a click in Zoom's settings stops QEMU on the virgl display over d3d12 (`dev-log/90-zoom/90-2.md`):

* The test meeting: Firefox handed the link to Zoom by its "Open Link" prompt naming Zoom Workplace, Zoom asked for the name, and the meeting held one participant before any video. The self-view showed the emulated camera, "UVC Camera (1209:0001)", and Zoom's speaker and microphone tests ended with "Your device is working properly!". Share was refused by the meeting: "Sharing is not turned on. The host isn't allowing sharing for this meeting."
* The share, in the owner's classroom, on the owner's permission of 03:30:07 UTC+6: notice at 03:52:37, joined at 03:55:54 as `Rach2 QEMU`, with no account, through the desktop's `zoommtg:` handler. No waiting room; two participants, the guest and the host; camera off and microphone muted by Zoom's join settings. Share offered the whole screen as "Use system desktop capture", and the portal's chooser, slurp, asked for the output before anything was captured. Zoom's statistics, Screen sharing, sent: 1280x800, 25 frames a second, latency 179 ms, jitter 2 ms, packet loss 0.0%; overall, Zoom at 14% CPU of 4 cores and 573 kb/s sent. portal-wlr could not allocate a DMA-BUF on the 2D display and served shared memory, `buffer_type: 0`. The share ran 65 s, and Leave ended the meeting 167 s after the join.
* The owner watched as the room's host: "There were a few vertical lines slightly darker on the left. Looks like compressions artefacts. Not sure though." Later: "During dark screens, the left side had two vertical lines, slightly darker than the background."
* The sender's side of those lines, on the same display: a full-screen page of grey (32, 32, 32) in Firefox's kiosk mode, with a ScreenCast of the output running, gave its consumer, GStreamer's `pipewiresrc` on the portal's PipeWire connection, RGBx frames of 1280x800 with a stride of 5120 bytes, 1280 pixels of 4 bytes. In each frame read, every column from 0 to 1279 below the panel read 32, the pointer's columns apart; so did QMP's screen dump of the same picture, taken before the cast and while it ran. The lines are not in the frames the portal gives; the Lenovo's share in hardware will show whether they come from Zoom's path.
* Clicks: the clicks of U9 and U10 were taken at once, the driver's pointer arriving from 6 px off, except one press of Test microphone that came 3 s after another press of the same toggle; the next single press started the test. Three clicks whose pointer jumped onto the button with no motion before the press, Settings in Zoom's home window and then Audio and Video in Settings, were also taken at once, through QEMU's USB tablet.
* Not of the share: Zoom's floating share toolbar stays under a window raised over it, and Alt+Q in Zoom's home window does not reach the meeting.

The share on L, in the owner's classroom on the same permission, in 90-4's second trial boot (kernel and root at `068676948a`), on 9 December from 05:37 to 05:41, Zoom 7.2.5.6661 joined it as `Rach2 Lenovo` with "Don't connect to audio" and "Turn off my video" ticked and the preview's microphone muted. No waiting room and no sign-in came. The meeting held two participants, the tester and the host. Zoom's share (Alt+S) offered "Use system desktop capture", portal-wlr's chooser being off, and the share ran for 2 min 3 s over the moving pattern client, with "You are screen sharing" and its toolbar shown. The tester left by ending Zoom, 3 min 25 s after joining.

| Figure | Value |
| --- | --- |
| Resolution sent | 1366x768 |
| Frames per second sent | 25 |
| Latency, jitter | 1 ms, 0 ms |
| Packet loss, average (max) | 0.0% (0.0%) |
| Bandwidth | 51 kb/s sent, 0 kb/s received |
| CPU | Zoom 29%, overall 38%, of the 2 cores Zoom counts |
| Memory | Zoom 848 MB, overall 1.71 GB of 15.87 GB |
| Buffer type portal-wlr gave Zoom | `buffer_type: 1 (8)`, then `selected buffertype 3` (DmaBuf) for all 8 buffers, modifier `0x0100000000000002` (I915_FORMAT_MOD_Y_TILED) |

Zoom took the screen as DMA-BUFs in the Y-tiled layout, as 88-9's consumer did. The camera stayed off throughout, and the microphone carried only a null sink's silence. The pictures were read on the Mac and deleted.

### U11: OBS: recording the screen with sound

Q in Xfce, and once in Sway; L in Xfce.

* Steps: start OBS from the menu; in Sources, add "Screen Capture (PipeWire)", pick the output when the portal asks; check that Desktop Audio moves while a sound plays (the tone with `paplay` in Q; a short sound at `mixer vol 1` on L). On L, before recording, open Settings, Output, Advanced, Recording, and choose the encoder "FFmpeg VAAPI H.264"; open View, Stats. Press Start Recording, move a window and play the sound for 30 s, press Stop Recording. Open the recording from the file manager with a program the root offers for it, Firefox or Chromium if nothing else, and play it.
* Sees: the portal asks before capturing; OBS's preview shows the desktop, live; the recording plays back with the moving window and the sound; on L the encoder list offers "FFmpeg VAAPI H.264" and the stats show at most 1% of frames skipped for encoding lag, with OBS's CPU use low, as under Linux (29% of one thread). If nothing in the root plays the recording, that is a fault: the owner's goal is a file that plays back.
* Records: the encoder, the frames skipped and OBS's CPU from the stats (L); the file's size and length.
* Pictures: OBS recording, with its preview; the stats (L); the recording playing.

## For the owner

After the test passes, the chat sends the owner the pictures and these four to try, in QEMU or on the Lenovo:

* Boot the default entry and start Firefox and a game from the Xfce menu (U1, U3, U6, U7).
* Switch to Sway and back with `desktopctl switch sway` and `desktopctl switch xfce` (U5).
* Open Zoom's Settings and see the camera and the microphone, then join `https://zoom.us/test` and share the whole screen (U9, U10).
* Record the screen with OBS on the GPU encoder and play the file back (U11).

## The owner's first look

On 9 December, between 03:14 and 03:24 (UTC+6), the owner watched the Lenovo's screen during 90-4's trial boot, while Zoom sat in the public test meeting with the EasyCamera's picture, and said: "Saw meself in the camera, pretty cool, camera fps looks very good, smooth, no hicups". The owner also said the camera may stay on in Zoom for more than a minute; the meeting case's limit of five minutes from the join guards only against a stuck run.

## Rounds

Each half's issue records each round: the scenarios that passed and failed, the fault cards, the pictures' paths and how the owner starts the tested build. A later round does again only what failed.

### Round 1, QEMU (#5955)

At `milestone/88-desktops` bc480b192, the zoom suite's root with `GNU_APPS=all`, under KVM with four CPUs, 6 GiB and `rach2.root=ext2 rach2.audio.loopback`. U1 and U2 ran on its GRUB disk with the 2D `virtio-vga` and no camera; U9 and U10 on the 2D `virtio-vga` with the emulated camera; U3 to U8 and U11 on `virtio-vga-gl` with virgl over llvmpipe and the camera. Keys and pointer went through QMP throughout; on the virgl boot, where QMP's screen dump has no surface, pictures came from `zoom.py`'s wlr-screencopy. Eight fault cards, all merged by the round's end.

| ID | Result | Cards | Measured |
|---|---|---|---|
| U1 | pass | | the five entries in the plan's order; GRUB's choice to Xfce drawn 5.7 s, as `desktop`, no login prompt left |
| U2 | fail | #5967 | the console's login lit and typing; `desktopctl current` gave `choice xfce`, `session none`; `desktopctl start` to Xfce drawn 0.7 s; the next default boot drew Xfce 4.7 s after GRUB's choice |
| U3 | fail | #5960, #5962, #5963 | menu click to window: terminal 0.16 s, Thunar 0.35 s, Mousepad 0.42 s; move, resize, maximize, minimize, close, save and reopen worked |
| U4 | pass | | logout to the console 0.2 s; `desktopctl start` brought Xfce back with the file and settings kept |
| U5 | fail | #5968 | to the new desktop's first frame: Xfce to Sway 0.96 s, the kiosk to Sway 1.42 s, Sway to Xfce 0.94 s; Sway held over a reboot; the kiosk is black, Weston's kiosk shell with no program started into it |
| U6 | pass | | menu to window: Firefox 1.29 s, Chromium 1.48 s; address, link, scroll and search worked in both |
| U7 | fail | #5964 | SuperTuxKart's window 0.29 s after the menu, a race played; 0 A.D. full screen in 0.93 s, a skirmish played; both quit to an intact desktop; Crysis's entry, with no copy installed, opens nothing and leaves the desktop intact |
| U8 | fail | #5965 | OBS aborted adding the V4L2 source and opening its properties |
| U9 | pass | #5960 | Zoom's window 2.5 s after the menu; Settings without an account; the camera's preview; the speaker test; the microphone's level moved with a speech-like signal, a steady tone being removed by Zoom's noise suppression; the join settings kept over a restart |
| U10 | pass | | under U10 above |
| U11 | fail | #5966 | the portal asked first; the preview live; Desktop Audio moved; a recording of 66.6 s: 22.1 MB, 1998 frames at 30 a second, 3 lagged in rendering (0.1%); Chromium played it with its sound when chosen by hand; in Sway OBS restored the capture by the portal's token from the Xfce session |

The cards: #5960, stale frames and black blocks on the 2D display until the pointer moves; #5962, four Whisker menu categories with a missing-image icon; #5963, the terminal and browser launchers asking for a preferred application; #5964, the panel's buttons over a full-screen game; #5965, OBS's double free on the V4L2 device list; #5966, no program for a recording's double click; #5967, init's "cannot remove" errors and the last boot's `/var/run` trees at every boot after the first; #5968, the text console between two desktops for 0.26 to 0.34 s.

### Round 2, QEMU (#5955)

At `milestone/88-desktops` 0a4263aea, which has round 1's eight fixes, on round 1's root and machine, doing again only what failed: U2 on the GRUB disk with the 2D `virtio-vga` and no camera; U3, U5, U7, U8 and U11 on `virtio-vga-gl` with virgl over llvmpipe and the camera; U9's display on the 2D `virtio-vga` with the camera, and U5's switches once more there, where QMP's screen dump reads every frame. One fault card, #5972. The two cards the chat added to the round from round 1's notes, the kiosk's black screen (#5969) and the Crysis entry that did nothing (#5970), were checked in round 3 with #5972's recheck, once all three were merged.

| ID | Result | Cards | Measured |
|---|---|---|---|
| U2 | pass | | GRUB's no-desktop entry chosen by the arrow keys and Enter; the console's login lit, with no "cannot remove" line at the second and third boots; `desktopctl current` gave `choice xfce`, `session none`; `/var/run/user/1001` empty and made at this boot; `desktopctl start` to Xfce drawn 0.90 s; the next untouched default boot back in Xfce |
| U3 | pass | | every Whisker menu category with its icon, mpv under Multimedia, no Mail Reader; menu to window: the search `term` to the terminal 0.21 s, the Web Browser favorite to Firefox 0.85 s, Thunar 0.42 s, Mousepad 0.41 s; the dock's browser to Firefox 2.01 s and its terminal a new terminal; move, resize, maximize, restore, minimize and restore from the panel; a file saved and reopened from Thunar in 0.45 s; the volume dragged to 38% |
| U5 | fail | #5972 | `desktopctl list` gave `kiosk`, `sway` and `xfce` with the names Weston kiosk, Sway and Xfce; `switch` to the new desktop drawn: Xfce to Sway 1.21 s, the kiosk to Sway 1.30 s, Sway to Xfce 1.43 s with the volume kept; Sway to the kiosk served 0.82 s, black as in round 1; Sway's terminal 0.06 s after Super+Enter, Firefox 0.60 s after Super+d and `fire`, closed by Super+Shift+q; Sway held over a reboot; no "taken back" line from the kernel at any switch; on the 2D display, no console text between any two desktops |
| U7 | pass | | 0 A.D. full screen in 0.69 s with no panel over it, a skirmish played; SuperTuxKart's window in 0.26 s, a race of 38 s played, quit by its menu in 0.30 s; both back to an intact desktop; Crysis's entry as in round 1 |
| U8 | pass | | OBS's window 1.63 s after the menu; the V4L2 source added with no abort, the camera listed as "UVC Camera (1209:0001)" with its USB id, and twice by its path; the preview moving; removing the source stopped the camera's stream and closed the device; `/dev/v4l/by-path` present |
| U9 | pass | | the display only, on the 2D `virtio-vga` with labwc on Pixman: a terminal's output and its next prompt drawn within 1 s with no pointer motion, and the frame at 4 s the same; the menu's search draws `zoom` whole, with no black block; Zoom's window 3.95 s after the menu, Settings 0.40 s; the speaker test played and its meter moved, the microphone's meter moved 4 to 5 segments with the voice; a setting turned off kept over Exit from the tray and a restart of 1.79 s; every click taken at once |
| U11 | pass | | in Xfce, slurp asked before any capture; Desktop Audio moved with the voice; a recording of 32.9 s, 10.9 MB, H.264 1024x640 at 30 frames a second and AAC at 48 kHz, mean level -13.9 dB; its double click in Thunar started mpv in 1.61 s, which played it with its sound; in Sway, a new Screen Capture source asked by slurp, a recording of 43.6 s, 14.0 MB in the same formats, mean level -17.5 dB, with the windows swapped and the terminal typed into during it, played by mpv started from foot |

The card: #5972, in Sway, the menu's Web Browser, Terminal Emulator and Mail Reader opening Xfce's "Choose Preferred Application", since #5963's fix set the XDG directories in Xfce's launcher alone.

Seen, and not filed:

* On the 2D display, between two desktops QEMU shows its own "Display output is not active." while no scanout is set: from 0.074 to 1.822 s after Sway to the kiosk, and from 0.225 to 0.791 s after the kiosk to Xfce, then black until the new desktop draws. Xfce to Sway kept Xfce's frame for 1.25 s, then black for 0.07 s. Rach2's console showed at no switch.
* slurp, the portal's chooser, shows only a crosshair on a screen of one output, with no words, since its selection colour is transparent: a user must know to click.
* Mousepad shows a file opened as a second tab with its line scrolled to the right; in a window of its own the same file shows whole.
* SuperTuxKart's window of 1024x768 runs past the bottom of the 800-line screen, and Xfce's dock covers its bottom, as in round 1.
* The root's `ffprobe` is the project's audio-only FFmpeg, with no Matroska demuxer, and says "Invalid data found" for OBS's recording; mpv, on Debian's libavformat, plays it.
* Once, in the boot's first playback in Sway, with mpv's window narrower than the video, a picture showed a grid of black lines over the shrunk video. Sixteen later pictures of the same file, played from its start and from 3 s, with mpv's default and bilinear shrinking, and one paused, showed none. The file's own frames have no lines.
* The owner's darker lines were not looked at again: round 1 read every column of a dark full-screen share on the sender's side as the background, and round 2 joined no meeting.

Pictures: `build/user-test/2/qemu/` in toksaitov-v's clone on the testing host, under Ubuntu in WSL, named by scenario, `U2-...` to `U11-...`, `F9-...` for #5972, and `O-...` and `o-...` for what is seen above.

### Round 3, QEMU (#5955)

At `milestone/88-desktops` 168818cc5, which has the fixes of #5969, #5970 and #5972, on the zoom suite's root rebuilt there, on the 2D `virtio-vga` with the camera, where QMP's screen dump also reads the kiosk: #5972's recheck in Sway, and in Xfce, from whose launcher its fix moved the preferred programs to every session, and the checks of #5969 and #5970 that round 2's order added. One fault card, #5974.

| Check | Result | Cards | Measured |
|---|---|---|---|
| #5972, Sway | pass | | Super+d and `web browser` list Web Browser first, which starts Firefox in 0.73 s; Terminal Emulator starts the Xfce terminal in 0.20 s; `mail` lists nothing |
| #5972, Xfce | pass | | the Web Browser favorite starts Firefox in 1.45 s, and the dock's terminal the Xfce terminal in 0.43 s; `mail` lists only Default Applications |
| #5969 | pass | | `desktopctl switch kiosk` from Sway: the kiosk's terminal with its help, its first line white on blue, drawn 2.46 s after the switch, QEMU's "Display output is not active." showing from 0.06 to 2.23 s before it; `desktopctl switch xfce`, the way out the help names, typed into that terminal, brought Xfce back |
| #5970 | fail | #5974 | the menu's search `crysis` finds the entry, and Enter shows nothing; run by hand as the desktop user, `crysis.sh run --dialog` prints its error, then Python's `ModuleNotFoundError: No module named 'gi'`, since the root's `python3` is Python 3.14 and GTK's bindings are built for Debian's Python 3.13, with which the same script draws the dialog |

The card: #5974, the Crysis entry still showing no dialog when no copy is installed.

Seen, and not filed: Xfce's dock, hidden once a maximized Firefox covered it, stayed hidden after Firefox quit, until the pointer reached the screen's bottom edge.

Pictures: `build/user-test/3/qemu/` in the same clone: `F9-...` for #5972 in Sway, `U3-...` for it in Xfce, `K-...` for #5969 and `C-...` for #5970.

### Round 4, QEMU (#5955)

At `milestone/88-desktops` f7edaced2, which has #5974's fix, on the zoom suite's root rebuilt there, on the 2D `virtio-vga` with the camera: the Crysis entry again. No fault card; the round found nothing.

| Check | Result | Cards | Measured |
|---|---|---|---|
| #5974 | pass | | the menu's search `crysis` and Enter: GTK's dialog "Crysis cannot start" 0.45 s after Enter, saying that the copy goes in `/data/crysis/game`, which `crysis.sh install` makes from GOG's installer, and that `man crysis.sh` says how; Close removed it and left no process |

Pictures: `build/user-test/4/qemu/` in the same clone, `C-...`.

### Round 5, QEMU (#5955)

At `milestone/88-desktops` 9029dc48a, which has the fixes of #5975, #5976, #5978 and #5979, on the zoom suite's root rebuilt there, on `virtio-vga-gl` with virgl over llvmpipe and the camera, where labwc and Sway render with GLES2 as on the Lenovo: OBS's checkboxes and Open Selector, IBus Preferences, the Crysis entry, and the portal's chooser as Zoom asks for it, the checks the manager added to the round. Keys and pointer went through QMP, pictures through `zoom.py`'s wlr-screencopy. One fault card, #5980.

| Check | Result | Cards | Measured |
|---|---|---|---|
| #5976, OBS's checkboxes | pass | | OBS's window 2.79 s after the menu, its first-run wizard's radio buttons drawn; Settings 0.56 s, every checkbox of General drawn, ticked or not; "Open stats dialog on startup" ticked and "Snap Sources to other sources" unticked by one click each; the screen source's "Show Cursor" drawn and toggled off and on; OBS mapped `libqsvg.so`, `libqsvgicon.so` and, with `XDG_CURRENT_DESKTOP=XFCE`, `libqgtk3.so`; Output's Browse opened GTK's "Select Recording Directory" in 0.32 s |
| #5978, OBS | pass | | OK on a new Screen Capture (PipeWire) source: the chooser's blue tint over the whole screen, (21, 53, 91) over black, and its border, (53, 132, 228), in the picture taken 2.5 s after, with no pointer motion; a click picked Virtual-1 and the preview showed the live desktop. Open Selector showed the veil again, Esc took it away with nothing captured, and Open Selector and a click picked again |
| #5978, Zoom | pass | | in the test meeting, joined at 07:51 (UTC+6) by the desktop's `zoommtg:` handler as `Rach2 Test`, with one participant and no video, Zoom's Share said "Sharing is not turned on. The host isn't allowing sharing for this meeting." and started no chooser, the meeting's limit as in round 1; the speaker and microphone tests ended "Your device is working properly!"; Leave meeting ended it at 07:52. The portal's request as Zoom makes it, CreateSession, SelectSources for one monitor and Start, run as the desktop user: in Xfce the veil showed while SelectSources waited, a click picked, and Start gave one monitor stream of 1280x800; in Sway the same, with the veil as noted below |
| #5975, IBus Preferences | pass | | the menu's search `ibus` and Enter: "The IBus daemon is not running. Do you wish to start it?" 0.46 s after Enter; Yes: IBus's notice of its start 0.37 s after; OK: the IBus Preferences window 0.38 s after, its four tabs and its checkboxes drawn |
| #5979, Crysis | pass | | the menu's search `crysis` and Enter: "Crysis cannot start", saying that the copy goes in `/data/crysis/game`, 0.48 s after Enter; Close left no process |
| `python3` and HTTPS | fail | #5980 | `zoom.py`'s `meeting_link()` stopped on `CERTIFICATE_VERIFY_FAILED`: Debian's Python 3.13, `python3` since #5975, loads Debian's OpenSSL, which looks for certificates in `/usr/lib/ssl`, absent from the root, while `python3.14` opened the same page. The Zoom check above ran after `/usr/lib/ssl/cert.pem` and `/usr/lib/ssl/certs` were linked to the root's bundle by hand in the machine's overlay |

The card: #5980, `python3` refusing every HTTPS certificate, which also stopped the Zoom meeting cases, whose `zoom.py` runs with `python3`.

Seen, and not filed:

* In Sway the chooser draws its dark veil, 40% black, at once, but over Sway's black background it shows only on the bar, whose grey goes from 50 to 30; the blue tint and border come at the first pointer motion, since Sway gives slurp's new surface the pointer only then. labwc gives it at once.
* IBus Preferences, with no IBus daemon in the session, asks to start one, and the daemon it starts shows IBus's own notices: that the Wayland session should start IBus, and which variables to export. The preferences window follows.
* Zoom's meeting window grew past the screen's right edge when its participants panel opened, until it was maximized.

Pictures: `build/user-test/5/qemu/` in the same clone: `O-...` for OBS, `P-...` for the portal's request in Xfce, `S-...` in Sway, `Z-...` for Zoom, `I-...` for IBus and `C-...` for Crysis.

### Round 6, QEMU (#5955)

At `milestone/88-desktops` 505298143, which has #5980's fix, on the zoom suite's root rebuilt there, on `virtio-vga-gl` with virgl over llvmpipe and the camera: #5980 again. No fault card; the round found nothing.

| Check | Result | Cards | Measured |
|---|---|---|---|
| #5980 | pass | | `/usr/lib/ssl/cert.pem` and `/usr/lib/ssl/certs` link to the root's bundle; as the desktop user, `python3` opened `https://zoom.us/test` with status 200 through `/usr/lib/ssl/cert.pem`, from a script and in the desktop's terminal; `zoom.py`'s `meeting_link()` gave the test meeting's number and password |

Pictures: `build/user-test/6/qemu/` in the same clone: `H-...` for the terminal and `G-...` for the tested GRUB disk's menu.

The tested build, at 505298143, is linked into `build/user-test/tree/` of that clone: the kernel, `zoom-test.disk` and the GRUB disk `user-test-grub.disk` made from the same root, and the emulated camera. The owner starts it on the testing host as toksaitov-v with

```
sh ~/rach2/build/user-test/tools/boot.sh -l -v 1 ~/rach2/build/user-test/tree ~/rach2/build/user-test/run/owner
```

and watches and drives it by VNC on 127.0.0.1:5901. `-l` is the virgl display over llvmpipe, which OBS needs; `-2` in its place gives the 2D display, on which Zoom is used, since a click in Zoom's settings stops QEMU on virgl over d3d12; `-g -2` boots the GRUB disk and shows GRUB's menu. The machine logs the desktop user in by itself; root's password on the serial console is the demo image's. `poweroff`, or a reboot, ends QEMU, and `-k` keeps the machine's disk for the next boot.

### Round 7, QEMU (#5955)

At `milestone/88-desktops` 47f81443b, which has #5981's fix, on the zoom suite's root built there from the shared store's steps, under KVM with four CPUs, 6 GiB, `rach2.root=ext2 rach2.audio.loopback` and the emulated USB camera: what round 6 left for #5981's root, an HTTPS fetch from `python3` and from a GTK program and Zoom's test meeting with its Share, and two changes made since round 5, Sway's chooser (1c91c34cf) and Crysis's first start (d77b3256c). It ran in toksaitov-s's account, since toksaitov-v's build and tools are in a home no other account reads. That account wrote the first fixes of the chooser (#5978) and of the Crysis entry (#5970), and none of the TLS links, Zoom's port or the meeting's path. The first boot used `virtio-vga-gl` with virgl over llvmpipe; a second, on the 2D `virtio-vga`, and a third, on virgl again, rechecked what the first found. Keys and pointer went through QMP; pictures through QMP's screen dump on the 2D display and through QEMU's VNC server on the GL display, where the screen dump has no surface. One fault card, #5986.

| Check | Result | Cards | Measured |
|---|---|---|---|
| `python3` and HTTPS | pass | | in the desktop's terminal, started from the menu: Python 3.13.5 on OpenSSL 3.5.7, `ssl.get_default_verify_paths().cafile` `/usr/lib/ssl/cert.pem`, `https://zoom.us/test` status 200; as the desktop user, `https://self-signed.badssl.com/` refused with `CERTIFICATE_VERIFY_FAILED: self-signed certificate` |
| GTK and HTTPS | pass | | a GTK 3 window in PyGObject that fetches `https://zoom.us/test` through GIO's TLS showed `HTTP/1.1 200 OK`, backend `GTlsBackendGnutls`, database `GTlsDatabaseGnutls` |
| Zoom's test meeting | fail | #5986 | Firefox's "Open Link" handed the meeting to Zoom Workplace 7.2.5, which asked the name, `Rach2 Test`; joined at 09:00:50 (UTC+6) with "Turn off my video", one participant; Start video and Zoom's device test with "UVC Camera (1209:0001)" ended "Your device is working properly!", but the self-view stayed a grey tile, and so did it at 09:09 on the 2D display, and Settings' camera preview there; Leave meeting at 09:03, and the camera's stream stopped with no process holding it |
| Zoom's Share | pass | | "Sharing is not turned on. The host isn't allowing sharing for this meeting.", the meeting's limit, as in rounds 1 and 5 |
| Sway's chooser | pass | | OK by Enter on a new Screen Capture (PipeWire) source in OBS, with no pointer motion: the whole screen veiled white in the picture 2.5 s after, OBS's dark grey (19, 20, 26) reading (78, 79, 83), a quarter white; the first motion brought the blue tint and border, and a click picked the screen, OBS's preview live |
| Crysis | pass | | the menu's search `crysis` and Enter: "Crysis cannot start", with the copy's place and `man crysis.sh`, within 0.77 s; Close left no process |

The card: #5986, Zoom showing a grey tile for the camera in QEMU while it dequeues every frame. strace counted 197 `VIDIOC_DQBUF` of 614400 bytes, flagged done, in about 6 s, and `v4l2-ctl` captured the camera's moving counter from the same device in the same boot. Round 1 saw the self-view on the 2D display, when labwc rendered there with GLES2; the zoom suite's preview row last passed before 4f84131c2 put the 2D display on Pixman, and it reads the kernel's test camera.

Seen, and not filed: once, in the first boot, the dock's Web Browser launcher started Firefox some 25 s after the click. `exo-open` logged its start about 25 s after the click, Firefox's window was up in the picture 40 s after it, and the panel showed no hover or tooltip in between. The next start in that session drew the window within 1.1 s, and the dock's file manager opened within 1.6 s. Two fresh sessions, with the browser as the first launch on the 2D display and after the first boot's terminal, fetches and GTK window on the GL display, drew Firefox within 4.7 s and 5.0 s of the click, with the panel under strace and the session bus recorded; neither shows a call that waits. 25 s is D-Bus's default reply timeout, and no log line of the first boot names a call.

The card for it, #5987, tried to force the wait on the same tested build at 47f81443b, on fresh overlays of `zoom-test.disk` under KVM, four machines at once, with `dbus-monitor --system` and `--session` recording from the console's login, a few seconds after the panel came up. 56 fresh sessions clicked the dock's Web Browser as their first launch of Firefox: 20 with nothing before the click, 3 to 90 s after the panel, and 36 after round 7's first-boot sequence (the terminal from the Whisker menu, a `python3` HTTPS fetch and the GTK HTTPS window), half on the 2D display and half on virgl, 5 to 60 s after the panel. Firefox's process started 0.45 to 0.82 s after the click in every one, and in the last 20, which also timed the window from screen captures, the window was up 2.04 to 3.23 s after it. Two more started 0.83 s and 0.84 s after the click while the host wrote 16 GiB to its disk. No session shows a call that waits: the one `NoReply` on either bus, in 55 of the 56, is xdg-desktop-portal's `GetAll` to xdg-document-portal, answered at once as "recipient disconnected" when the document portal exits for want of `/dev/fuse`, and xdg-desktop-portal took its name within 0.11 s of Firefox's first call in every session. The host ran nothing else during the first boot's launch, by the files the five accounts wrote from 07:54 to 07:58 of its clock. The wait is not reproduced and no call is named; the panel starts the launcher with `g_spawn_async` and no D-Bus call (xfce4-panel 4.20.4, `launcher_plugin_item_exec_on_screen`), so a 25 s wait before `exo-open` started would have to be outside the launcher's own path.

Pictures: `build/user-test/7/qemu/` in toksaitov-s's clone on the testing host: `H-...` the terminal, `G-...` the GTK window and the tested GRUB disk, `Z-...` Zoom on the GL display, `b-...` the second boot, on the 2D display, `S-...` Sway and OBS, `C-...` Crysis, and `t-...` and `c-...` the dock's launch times. The meeting's pictures show the test meeting's link with its number and password, Zoom's public meeting.

The tested build, at 47f81443b, replaces round 6's. It is in `build/user-test/tree/` of toksaitov-s's clone: the kernel, `zoom-test.disk`, the GRUB disk `user-test-grub.disk` made from the same root, checked to show GRUB's five entries and to boot its default entry to Xfce, and the emulated camera. The owner starts it on the testing host as toksaitov-s with

```
sh ~/rach2/build/user-test/tools/boot.sh -l -v 1 ~/rach2/build/user-test/tree ~/rach2/build/user-test/run/owner
```

and drives it by VNC on 127.0.0.1:5901. `-l` is the virgl display over llvmpipe, on which OBS and Zoom both run; `-2` in its place gives the 2D display; `-g -2` boots the GRUB disk and shows GRUB's menu; `-k` keeps the machine's disk for the next boot. Zoom shows no camera picture on either display until #5986 is fixed. Root's password on the serial console is the demo image's; `poweroff`, or a reboot, ends QEMU.

### Round 8, QEMU (#5955)

On round 7's build at 47f81443b, whose root and kernel the head leaves unchanged, with the emulated camera of the head's `tests/fixtures/uvcredir` (ca28e902e, grey bands that move one block with each frame): what failed in round 7, Zoom's self-view and Settings' camera preview, and the watch on the dock's first launch that #5987 asks for. It ran in toksaitov-s's account on the testing host, under KVM with four CPUs, 6 GiB and `rach2.root=ext2 rach2.audio.loopback`, between 10:01 and 10:23 (UTC+6). Nothing failed, and no card was filed.

Both buses were recorded from the session's start. Each of the nine sessions that time the dock booted a fresh disk overlay with `rach2.desktop=console` added, so that the supervisor started its device services and waited. Root on the serial console then started `dbus-monitor --system`, wrote the session fragment `/usr/lib/rach2/session.d/00-ut-monitor`, which runs `dbus-monitor --session` as the session's first service, and started the session by SIGHUP to `rach2-desktop`, the start a boot without the word makes by itself. In session A the system bus was recorded from 2.5 s of uptime, the session bus from its first message at 5.26 s, and the panel started at 6.66 s. Keys and pointer went through QMP; pictures through QMP's screen dump on the 2D display and through QEMU's VNC server on the GL display.

| Check | Result | Measured |
|---|---|---|
| Zoom's self-view | pass | session A, on `virtio-vga-gl` with virgl over llvmpipe, after round 7's sequence and the dock's Firefox: Firefox's "Open Link" on `https://zoom.us/test` handed the meeting to Zoom Workplace 7.2.5, which asked the name, `Rach2 Test`; joined at 10:06:05 with "Turn off my video", one participant; Start video at 10:06:25, and "Do you see yourself?" with "UVC Camera (1209:0001)" showed the camera's bands moving in the meeting's video area: of 129,940 pixels sampled outside the dialog, 123,488 and then 127,118 changed between pictures a second apart, and the last held 548 colours; the device test ended "Your device is working properly!"; End test left the meeting at 10:07:12, and the camera's stream stopped after frame 1904 |
| Settings' camera preview | pass | session A, Zoom's Settings, Video & effects, HD off: the camera committed YUYV 640x480, and the preview showed the bands moving with the pointer still; of its 128,313 pixels, between 124,445 and 127,568 changed from each of six pictures 0.85 s apart to the next, and the last held 285 colours |
| The dock's first launch | pass | nine fresh sessions, A to I: Firefox's process started 0.44 to 0.81 s after the click on the dock's Web Browser, and its window was up in the third picture, 2 to 3 s after the click, in each; no call on either bus waited |

| Session | Display | Before the click | Firefox's process after the click |
|---|---|---|---|
| A | GL | round 7's sequence | 0.80 s |
| B | 2D | nothing | 0.47 s |
| C | GL | round 7's sequence | 0.81 s |
| D | 2D | round 7's sequence | 0.44 s |
| E | GL | nothing | 0.79 s |
| F | GL | round 7's sequence | 0.80 s |
| G | 2D | round 7's sequence | 0.51 s |
| H | GL | round 7's sequence | 0.80 s |
| I | 2D | round 7's sequence | 0.55 s |

Round 7's sequence is the terminal from the menu by typing `terminal`, `python3` fetching `https://zoom.us/test`, which printed 200 in each session, and the GTK window fetching it through GIO's TLS, which showed `HTTP/1.1 200 OK` in each. In D, the first SIGHUP reached the supervisor before it had written its pid file, so the session started by a second one at 156.9 s of uptime, still the boot's first session. In every recording, the only method calls with no reply are `AddMatch` and `RemoveMatch` to the bus, which GDBus sends expecting none, and the only replies that took over a second are Zoom's tray answering the panel's `GetAll` on `/StatusNotifierItem`, in 4.13 s once in session A as Zoom started and in 1.9 s twice as it joined the meeting. The wait #5987 describes did not come in these nine sessions; their recordings are kept for the end's list.

Seen once, and not filed: in session A, right after End test, Zoom's Settings did not show in the pictures 4.1 s and 12.7 s after a click on the home window's Settings at 10:07:29, nor 4.1 s after a second click on its gear at 10:07:45. It was up in the next picture, at 10:08:08 after a pointer motion, 39.4 s after the first click and 22.8 s after the second. Closed and opened again, it showed within 0.8 s. Session J, a normal boot on the GL display, showed Settings 0.23 s after one click from a newly started Zoom, and, once it had been opened and closed, 0.15 s after one click following the same test meeting, End test and Zoom's window raised from the taskbar. Whether the first click was taken, and when between those pictures the window came, is not known.

Pictures and recordings: `build/user-test/8/qemu/` in toksaitov-s's clone: `A-...` session A, with `A-Z-...` Zoom; `t-X-dock.png`, `t-X-firefox.png` and `t-X-sequence.png` each session's dock, Firefox's window and round 7's sequence; `X-bus/` each session's `sess.log`, `sys.log`, `services.log` and the driver's `r8.log`, with uptimes; `J-...` session J. The meeting's pictures show the test meeting's link with its number and password, Zoom's public meeting.

The tested build is round 7's at 47f81443b with the head's camera, in `build/user-test/tree/` of toksaitov-s's clone. The owner starts it on the testing host as toksaitov-s with

```
sh ~/rach2/build/user-test/tools/boot.sh -l -v 1 ~/rach2/build/user-test/tree ~/rach2/build/user-test/run/owner
```

and drives it by VNC on 127.0.0.1:5901. `-l` is the virgl display over llvmpipe, on which OBS and Zoom both run, the camera's picture included; `-2` in its place gives the 2D display; `-g -2` boots the GRUB disk and shows GRUB's menu; `-k` keeps the machine's disk for the next boot; `-a rach2.desktop=console` boots to the console and leaves the desktop to `desktopctl start`. Root's password on the serial console is the demo image's; `poweroff`, or a reboot, ends QEMU.

### Round 1, the Lenovo (#5956)

On 9 December, from 06:28 to 07:23 (UTC+6), in two trial boots of the candidate slot's kernel built at `1f11b43b1d`. The first boot ran the root built at `1f11b43b1d`, with `rach2.desktop=console`: first the checkpoints' slice (88's `desktops/xfce` and 91's `obs`, both passed and recorded in their plans), then U1, U3, U4, U6 and U8 to U11. The second ran the root built at `2401f250e8`, which adds the kiosk's help terminal, Crysis's error dialog and Sway's direct launchers, without the console word, so the desktop started by itself: U5, U7 and U2. Keys went to the keyboard's event device, the pointer through wlr-virtual-pointer and pictures through wlr-screencopy. Weston has no screencopy, so the kiosk's picture and the console's came from the panel's own scanout, read with GETFB2 by a scratch copy of `tests/graphics/capture/drmcapture.c` that de-tiles labwc's X-tiled buffers. The volume stayed at `mixer vol 1` and the backlight at 1. Times include about a second of SSH.

| ID | Result | Cards | Measured |
|---|---|---|---|
| U1 | pass | | `desktopctl start` to serving 0.51 s; Xfce at 1366x768, the panel at the top edge; at the second boot Xfce started by itself as `desktop` |
| U2 | pass | | `desktopctl stop`, then `bootscreen.sh -l`: no Weston, no desktop session, `term -l` and its `login` on the console; `bootscreen: result: pass` |
| U3 | pass | | the Whisker menu with readable icons, games among them; terminal, Thunar and Mousepad drawn with their panel buttons; move, resize (grabbed just outside the corner), maximize, minimize, restore, close, save and reopen from Thunar worked; the panel's volume and mute drove the sink |
| U4 | pass | | Log Out to the console's login 2.1 s, `bootscreen.sh -l` passed; `desktopctl start` back to Xfce 1.0 s with the file and settings kept |
| U5 | pass | | `desktopctl list` named Weston kiosk, Sway and Xfce; switch to serving: Xfce to Sway 2.7 s, Sway to the kiosk 2.9 s, Sway to Xfce 2.8 s; Sway's menu lists programs by name and started Firefox in 5.7 s; the kiosk showed its help terminal and the way out; Sway held over `desktopctl stop` and `start` |
| U6 | pass | | first start, new profiles: Firefox maximized 6.4 s, Chromium 6.2 s; a page, a link, scrolling and search worked in both; no crash dump |
| U7 | fail | #5979 | SuperTuxKart's window 2.1 s, then its first-run privacy, account and tutorial prompts, a race played with its sound stream on the OSS sink, quit by its menu; 0 A.D. full screen 3.8 s, a skirmish loaded in about 20 s and played at 49 to 54 frames a second by its counter, with sound, quit by its menu; Crysis's entry opened nothing and showed no dialog |
| U8 | pass | | OBS 5.8 s to its first-run wizard; the V4L2 source listed "UVC Camera (0bda:579a)", the EasyCamera, its picture live; removing the source released the camera |
| U9 | pass | | Zoom's window 13.4 s at its first start; Settings without an account; the camera's preview; the speaker test's level moved at `mixer vol 1`; the join setting kept over a restart. The microphone test's bar stayed empty: the room was quiet, and the microphone captured the room at -42.7 dBFS, the signal played at `mixer vol 1` included. The bar moving with speech is left for the owner's look |
| U10 | pass | | Firefox's "Open Link" handed `https://zoom.us/test` to Zoom Workplace; joined as `Rach2 Test` at 06:51:37, one participant before video; the self-view live; "Your device is working properly!"; after the test meeting ended, a second join with video off and one participant: Share was refused, "Sharing is not turned on", the meeting's limit, as the owner asked; left and quit, the camera released. The share itself ran in the owner's classroom in 90-4's boot (above) |
| U11 | fail | #5976, #5978 | the portal's chooser gave no sign on the screen and a click anywhere picked the output; OBS's checkboxes are invisible; the preview live; Advanced output with FFmpeg VAAPI H.264 on the Haswell device; a recording of 40.1 s: 10.9 MB, h264 1092x614 (OBS's default output scale), 1204 frames output, 4 lagged in rendering (0.3%), 3 skipped by encoding (0.2%), AAC 48 kHz stereo at -18.1 dB RMS; Thunar's double click played it in mpv |

The cards: #5976, OBS's checkboxes invisible, since the root has no Qt SVG image format plugin; #5978, the portal's output chooser showing nothing on a screen of one output, where slurp fills the output under the pointer with its selection colour, transparent by default (the card's first evidence, an opaque `-b` background, is covered by that fill and proves nothing), fixed in `b7208b1489`; #5979, Crysis's entry silent when the copy on `/data` belongs to another account, here uid 1000 against the desktop's 1001, where Proton cannot write its log and exits after the launcher's checks.

Notes, not faults: the panel's clock shows UTC, the root having no time zone; a first Enter in GTK's Save dialog did nothing and the second saved; SuperTuxKart's window, 1024x768 with its title bar, is taller than the screen, its bottom row under the dock; the root's `ffprobe` is the audio-only FFmpeg of the base system, which reads no Matroska; the console's login by keyboard was not tried, since the test has no password for it.

### Round 2, the Lenovo (#5956)

On 9 December, from 07:55 to 08:13 (UTC+6), in one trial boot of the candidate slot's kernel built at `1f11b43b1d` (the kernel's sources are unchanged since, and its SHA-256 is round 1's) with the root built at `9029dc48ac`, without `rach2.desktop=console`, so Xfce started by itself. It did again what failed in round 1, U7's Crysis and U11, and the round-1 fixes: OBS's checkboxes (#5976), the portal's chooser (#5978) and IBus Preferences (#5975). Keys, pointer and pictures as in round 1; the volume stayed at `mixer vol 1` and the backlight at 1.

| Check | Result | Cards | Measured |
|---|---|---|---|
| U7 | fail | #5984 | the menu's Crysis entry on the owner's copy as it is, owned by uid 1000 while the desktop is uid 1001: the main menu, but on the account's first start the screen stayed bare for 63 s while the launcher made the account's Proton prefix, past the plan's 30 s; Load Game empty, since saves are per account; a new game on Normal, its intro films and the level's load (about 150 s) with a progress bar, the opening scene, then the beach played by keyboard at 24 to 30 frames a second by the game's own counter (DX9, medium spec), with sound; Back to Menu and Quit back to an intact desktop with no process left; the second start's window 6.2 s after Enter |
| U11 | pass | | OBS's window 4.1 s; checkboxes in Settings and in the screen source's properties; Advanced output with FFmpeg VAAPI H.264 on the Haswell device; the chooser tinted the screen blue with a border, and a click picked the output, also through Open Selector; the preview live; Desktop Audio moved with the sound; a recording of 39.8 s: 11.2 MiB, h264 1092x614 (OBS's default output scale), 1193 frames, 1 of 1196 skipped by encoding (0.1%), 4 of 5819 lagged in rendering (0.1%), OBS at 3 to 4% CPU by its stats, AAC 48 kHz stereo at -18.0 dB mean; Thunar's double click played it in mpv with its sound |
| #5975 | pass | | the menu's IBus Preferences 2.0 s to its window; it asked to start the IBus daemon, started it on Yes, showed IBus's own note on environment variables and its notification for Wayland, as upstream does, and then the Preferences window with its four tabs |

The card: #5984, Crysis's first start in an account showing nothing while Proton makes the prefix.

Notes, not faults: the recording shows OBS's source dragged within the canvas, since the test's drags meant for the Stats window landed on OBS's preview; OBS's Stats and Thunar report 1.7 GiB free in the trial root's home, a root image made with little room; Zoom's screen sharing chooser was not reached, since the public test meeting refuses Share and the test has no account's meeting, and the chooser is the portal's, the one OBS showed. The data partition has carried one orphan inode and one lost block, kept for e2fsck, since at least the 04:51 boot of 90-4; the counts did not change in this round.

Pictures: `build/user-test/2/lenovo/` in the m2 loop's clone on MAC, with the recording `u11-recording.mkv`; none shows the camera.

### Round 3, the Lenovo (#5956)

On 9 December, from 09:05 to 09:27 (UTC+6), in one trial boot of the candidate slot's kernel built at `1f11b43b1d` (its sources are unchanged at the head, and its SHA-256 is rounds 1 and 2's) with the root built at the branch's head `47f81443b7`, on the data partition that #5985 had repaired, without `rach2.desktop=console`, so Xfce started by itself on a new account. It did again what failed in round 2, U7's Crysis on a first start, and the later fixes: Sway's chooser (#5982), python3's certificates (#5980), and a short look that OBS, IBus Preferences and Xfce still open; and, for #5986, Zoom's camera preview. Keys, pointer and pictures as in round 1; the volume stayed at `mixer vol 1` and the backlight at 1.

| Check | Result | Cards | Measured |
|---|---|---|---|
| U7 | pass | | the menu's Crysis entry on the owner's copy as it is, with no prefix in the account: the "Preparing Crysis" window 2.6 s after Enter (the figure includes the measuring loop's own polls), closed with the prefix about 35 s later; the main menu about 53 s after Enter, Crysis's window following `Crysis.exe` by under 16 s with nothing on the screen in between; a new game on Normal, its films and the level's load in about 3 minutes with a progress bar, the opening scene, then the beach played by keyboard at 27.4 frames a second (24 to 30) by the game's own counter (DX9, medium spec), with sound; Back to Menu and Quit back to an intact desktop with no process left |
| #5982 | pass | | Sway, OBS, a new Screen Capture (PipeWire) source confirmed by Enter with the pointer still: slurp's white veil over the whole screen at once; blue with its border at the first motion; a click picked the output and the source's preview showed the screen |
| #5980 | pass | | as `desktop`, Debian's python3 3.13.5 with OpenSSL 3.5.7 opened `https://zoom.us/test`: status 200, 526519 bytes; the same typed in Xfce's terminal |
| OBS | pass | | 4.0 s to its window and first-run wizard, radio buttons drawn; cancelled and exited, no process left |
| #5975 | pass | | IBus Preferences 1.9 s to IBus's prompt to start its daemon, then its note and the Preferences window with its four tabs and checkboxes, as in round 2 |
| Xfce | pass | | Thunar, Mousepad and the terminal opened and closed; `desktopctl switch` to Sway and back to Xfce |
| #5986 | pass | | Zoom Workplace's Settings, Video & effects, without an account: the preview shows the EasyCamera's picture, "UVC Camera (0bda:579a)", which differs between two pictures 6 s apart, not a grey tile; the camera was on from 09:27:00 to 09:27:25 and released when Zoom quit |

No card. The round found no fault.

Notes, not faults: IBus's notification for Wayland stays on the screen until clicked, as upstream's does; OBS's Mic/Aux meter moves with the room from OBS's start, its default capture of the microphone. Later the same day, at 11:16 (UTC+6), the same root in QEMU showed that the notification closes by itself 60 s after it shows, as IBus 1.5.32 asks of xfce4-notifyd, which holds it only while the pointer is over it; the dialog that names the variables to export is the one that waits for a click ([ibus(1)](../../man/man1/ibus.1)).

Pictures: 46 PNGs, `build/user-test/3/lenovo/` in the m1 loop's clone on MAC. Two of them, `u9-video-a` and `u9-video-b`, showed the camera's view and were deleted on 9 December at 09:32 (UTC+6), which leaves 44.
