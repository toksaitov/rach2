# The owner's programs from the menu on the update of 6b767654d

Task 6696 started each program of [programs.list](menu-starts/programs.list) from its menu entry on the installed system of 6b767654d, the update the LENOVO took at 00:40 on 21 December (UTC+6), in QEMU, in the machine's session and in the remote one, as an account of the run's own with a fixture home. All 36 starts in each session reached a first window, and every program that the fixture gives settings found them. Two faults of the sessions became cards: over RDP the login keyring is never unlocked, so Slack shows only gnome-keyring's prompt and Claude stays black (task 6700); and a login at the window within 10 s of `loginctl terminate-user` fails after 90 s (task 6701).

## How the step ran

The system was built in a tree at 6b767654d with `make ARCH=x86_64 rach2 nix-init nix-system NIX_MODULES='[ TREE/nix/system/lenovo.nix ]'`, without nix/system/owner.nix, which removes the test accounts and the keys an SSH login here needs; the release's own generation has the same sources of nix/, rdp/ and utils/. tests/system/systemd/mkdisk.sh wrote the installed disk from that generation, and the machine booted 6b767654d's kernel with 16 GiB of memory, 4 processors and an 8 GiB swap disk, as the LENOVO has. The GNU root was a read-only copy of the testing host's os-real-gnu.ext2 of 20 December, mounted at /run/rach2-gnu as rach2-gnu.service mounts the LENOVO's third partition. The machine's default routes were removed, so that no program reached beyond the machine; Steam, and Slack, ChatGPT and Claude in a second start each, had the route back, since their first windows with no network are pages that say so.

The account `apprun` had the groups of the system's desktop account and a password of the run's own, enrolled for the remote desktop. Its home was [menu-starts/home](menu-starts/home), the fixture, put back before each session: the settings the list names for VLC, LibreOffice, VS Code, Firefox, Chromium, Prism Launcher, OBS Studio, SuperTuxKart, htop, pavucontrol and Thunar, and Blender's preferences, which Blender saved in the background with its splash off. No account of a service was signed in.

[run.sh](menu-starts/run.sh) runs the machine; [start.sh](menu-starts/start.sh), in the machine, reads the entry's Exec as the menu does, runs it in the session of the account's panel with the panel's environment through [spawn.py](menu-starts/spawn.py), waits for a new window, takes a picture of it through wlr-screencopy and closes it; [programs.list](menu-starts/programs.list) is the list in order. A start's time is the whole seconds from the command to its first window, read once a second. The machine session's list ran from 01:59 to 02:10, the remote one's from 02:25 to 02:40, through FreeRDP's client at 1366x768.

lenovo.nix names the LENOVO's render node for the remote session, its HD 4400. In QEMU that node is virtio-gpu with no 3D: Mesa falls back to kms_swrast, whose dumb buffers a render node refuses, as Linux refuses them, so the session's labwc has no output and rdpd ends the connection after 30 s with no first frame. `prepare` therefore gives rdpd `RDP_RENDER_NODE=/dev/null` in a drop-in under /run, which is what a machine whose module names no node gets: software drawing. On the LENOVO the node draws, as task 6689 saw.

Left out: what task 6689 proved on the LENOVO the same night, Telegram's tray, OBS Studio's screen capture, Rider and Steam's entry to Portal 2; `rach2-game`, a command the list does not run; Vim, which the installed system does not have, only the owner's profile (task 6683), so that it has no menu entry; and IBus Preferences, which the list leaves out.

## Results

Pictures and each start's output are in build/user-test/menu-6696 on the testing host, account toksaitov-v, by the paths in the table; `rach2-xfce` is the machine's session and `rdp-xfce` the remote one, and the `-net` directories hold the starts with the network.

| Program | Session | Menu entry | First window | Settings | Picture |
|---|---|---|---|---|---|
| pavucontrol | machine | `org.pulseaudio.pavucontrol.desktop` | 2 s, Volume Control | the fixture's `pavucontrol.ini`: a 700x420 window with no level meters | `rach2-xfce/pavucontrol.png` |
| pavucontrol | remote | `org.pulseaudio.pavucontrol.desktop` | 2 s, the same | the fixture's `pavucontrol.ini`: a 700x420 window with no level meters | `rdp-xfce/pavucontrol.png` |
| mpv | machine | `mpv.desktop` | 2 s, No file | none in the list | `rach2-xfce/mpv.png` |
| mpv | remote | `mpv.desktop` | 2 s, the same | none in the list | `rdp-xfce/mpv.png` |
| Mousepad | machine | `org.xfce.mousepad.desktop` | 0 s, Untitled 1 | none in the list | `rach2-xfce/mousepad.png` |
| Mousepad | remote | `org.xfce.mousepad.desktop` | 0 s, the same | none in the list | `rdp-xfce/mousepad.png` |
| Ristretto | machine | `org.xfce.ristretto.desktop` | 0 s, Image Viewer | none in the list | `rach2-xfce/ristretto.png` |
| Ristretto | remote | `org.xfce.ristretto.desktop` | 0 s, the same | none in the list | `rdp-xfce/ristretto.png` |
| Thunar | machine | `thunar.desktop` | 1 s, the home folder | the fixture's xfconf `thunar.xml`: the details view | `rach2-xfce/thunar.png` |
| Thunar | remote | `thunar.desktop` | 0 s, the same | the fixture's xfconf `thunar.xml`: the details view | `rdp-xfce/thunar.png` |
| File Roller | machine | `org.gnome.FileRoller.desktop` | 1 s, No Archive Opened | none in the list | `rach2-xfce/file-roller.png` |
| File Roller | remote | `org.gnome.FileRoller.desktop` | 2 s, the same | none in the list | `rdp-xfce/file-roller.png` |
| foot | machine | `foot.desktop` | 0 s, a prompt | none in the list | `rach2-xfce/foot.png` |
| foot | remote | `foot.desktop` | 1 s, the same | none in the list | `rdp-xfce/foot.png` |
| Xfce Terminal | machine | `xfce4-terminal.desktop` | 0 s, a prompt | none in the list | `rach2-xfce/terminal.png` |
| Xfce Terminal | remote | `xfce4-terminal.desktop` | 0 s, the same | none in the list | `rdp-xfce/terminal.png` |
| Screenshot | machine | `xfce4-screenshooter.desktop` | 0 s, its dialog | none in the list | `rach2-xfce/screenshot.png` |
| Screenshot | remote | `xfce4-screenshooter.desktop` | 0 s, the same | none in the list | `rdp-xfce/screenshot.png` |
| Xfce's settings | machine | `xfce-settings-manager.desktop` | 1 s, Settings | none in the list | `rach2-xfce/settings.png` |
| Xfce's settings | remote | `xfce-settings-manager.desktop` | 1 s, the same | none in the list | `rdp-xfce/settings.png` |
| top | machine | none; `exo-open --launch TerminalEmulator top`, as the menu runs a terminal entry | 0 s, top in Xfce Terminal | none in the list | `rach2-xfce/top.png` |
| top | remote | none; `exo-open --launch TerminalEmulator top`, as the menu runs a terminal entry | 0 s, the same | none in the list | `rdp-xfce/top.png` |
| htop | machine | `htop.desktop`, Terminal=true | 1 s, htop in Xfce Terminal | the fixture's `htoprc`: colour scheme 2, black on white | `rach2-xfce/htop.png` |
| htop | remote | `htop.desktop`, Terminal=true | 1 s, the same | the fixture's `htoprc`: colour scheme 2, black on white | `rdp-xfce/htop.png` |
| Lock Screen | machine | the menu's Lock Screen, `xflock4` | swaylock's screen, its ring on a key; the password unlocked it | none in the list | `lock/rach2-xfce-*.png` |
| Lock Screen | remote | the menu's Lock Screen, `xflock4` | the same, through the client | none in the list | `lock/rdp-xfce-*.png` |
| Power | machine | `xfce4-power-manager-settings.desktop` | 0 s, the Power Manager's settings | `~/.config/rach2/power` is not in the fixture | `rach2-xfce/power.png` |
| Power | remote | `xfce4-power-manager-settings.desktop` | 0 s, a question whether to start the power manager, which the remote session leaves out by design | `~/.config/rach2/power` is not in the fixture | `rdp-xfce/power.png` |
| Wi-Fi | machine | `rach2-wifi.desktop` | 1 s, the window, saying that wpa_supplicant does not answer: QEMU has no radio | none in the list | `rach2-xfce/wifi.png` |
| Wi-Fi | remote | `rach2-wifi.desktop` | 0 s, the window, with the helper's refusal shown as a raw GDBus error, "the caller is not at the screen"; Wi-Fi is changed at the machine alone by design | none in the list | `rdp-xfce/wifi.png` |
| Firefox | machine | `firefox.desktop` | 6 s, Fixture home page | the fixture's profile: its home page, no welcome page | `rach2-xfce/firefox.png` |
| Firefox | remote | `firefox.desktop` | 3 s, the same | the fixture's profile: its home page, no welcome page | `rdp-xfce/firefox.png` |
| VLC | machine | `vlc.desktop` | 3 s, the main window | the fixture's `vlcrc`: no privacy question | `rach2-xfce/vlc.png` |
| VLC | remote | `vlc.desktop` | 2 s, the same | the fixture's `vlcrc`: no privacy question | `rdp-xfce/vlc.png` |
| LibreOffice | machine | `libreoffice.desktop` | 0 s, Start Center | the fixture's profile: no first-start dialog and no tip of the day, and its entries kept; its light appearance did not show, the Start Center was dark | `rach2-xfce/libreoffice.png` |
| LibreOffice | remote | `libreoffice.desktop` | 0 s, the same | the fixture's profile: no first-start dialog and no tip of the day, and its entries kept; its light appearance did not show, the Start Center was dark | `rdp-xfce/libreoffice.png` |
| Visual Studio Code | machine | `code.desktop` | 4 s, the welcome page with Copilot's sign-in offer | the fixture's `settings.json`: the light theme | `rach2-xfce/code.png` |
| Visual Studio Code | remote | `code.desktop` | 4 s, the same, with gnome-keyring's prompt in front (task 6700) | the fixture's `settings.json`: the light theme | `rdp-xfce/code.png`, `rdp-xfce-keyring/code.png` |
| Prism Launcher | machine | `prismlauncher.desktop` | 3 s, Quick Setup at its Microsoft account page | the fixture's `prismlauncher.cfg`: the language and the setup's other pages skipped | `rach2-xfce/prism.png` |
| Prism Launcher | remote | `prismlauncher.desktop` | 3 s, the same | the fixture's `prismlauncher.cfg`: the language and the setup's other pages skipped | `rdp-xfce/prism.png` |
| Telegram | machine | `org.telegram.desktop.desktop` | 3 s, Start Messaging, reconnecting with no network | none in the fixture; the sign-in is the owner's | `rach2-xfce/telegram.png` |
| Telegram | remote | `org.telegram.desktop.desktop` | 3 s, the same | none in the fixture; the sign-in is the owner's | `rdp-xfce/telegram.png` |
| Slack | machine | `slack.desktop` | 4 s, "Slack cannot connect" with no network; 4 s, Sign in with it | none in the fixture | `rach2-xfce/slack.png`, `rach2-xfce-net/slack.png` |
| Slack | remote | `slack.desktop` | 3 s, only gnome-keyring's prompt, with the network or without it (task 6700) | none in the fixture | `rdp-xfce/slack.png`, `rdp-xfce-net/slack.png`, `rdp-xfce-keyring/slack.png` |
| ChatGPT | machine | `chatgpt.desktop` | 7 s, a black window with its mark with no network; 5 s, Sign in to ChatGPT with it | none in the fixture | `rach2-xfce/chatgpt.png`, `rach2-xfce-net/chatgpt.png` |
| ChatGPT | remote | `chatgpt.desktop` | 2 s, Sign in to ChatGPT, with gnome-keyring's prompt behind it, with the network or without it | none in the fixture | `rdp-xfce/chatgpt.png`, `rdp-xfce-net/chatgpt.png` |
| Claude | machine | `claude-desktop.desktop` | 3 s, "Couldn't connect to Claude" with no network; 3 s, Get started with it | none in the fixture | `rach2-xfce/claude.png`, `rach2-xfce-net/claude.png` |
| Claude | remote | `claude-desktop.desktop` | 1 to 2 s, a black window and gnome-keyring's prompt, with the network or without it (task 6700) | none in the fixture | `rdp-xfce/claude.png`, `rdp-xfce-net/claude.png`, `rdp-xfce-keyring/claude.png` |
| Unity Hub | machine | `unityhub.desktop` | 3 s, its licence terms | none in the fixture | `rach2-xfce/unityhub.png` |
| Unity Hub | remote | `unityhub.desktop` | 2 s, the same | none in the fixture | `rdp-xfce/unityhub.png` |
| Blender | machine | `blender.desktop` | 2 s, the default scene | preferences that Blender saved with its splash off: no splash | `rach2-xfce/blender.png` |
| Blender | remote | `blender.desktop` | 1 s, the same | preferences that Blender saved with its splash off: no splash | `rdp-xfce/blender.png` |
| CLion | machine | `clion.desktop` | 14 s, JetBrains' User Agreement | none in the fixture | `rach2-xfce/clion.png` |
| CLion | remote | `clion.desktop` | 10 s, the same | none in the fixture | `rdp-xfce/clion.png` |
| IntelliJ IDEA | machine | `idea.desktop` | 6 s, JetBrains' User Agreement | none in the fixture | `rach2-xfce/idea.png` |
| IntelliJ IDEA | remote | `idea.desktop` | 5 s, the same | none in the fixture | `rdp-xfce/idea.png` |
| OBS Studio | machine | `com.obsproject.Studio.desktop` | 4 s, Profile: Fixture - Scenes: Fixture | the fixture's profile and scene collection: no first-start wizard | `rach2-xfce/obs.png` |
| OBS Studio | remote | `com.obsproject.Studio.desktop` | 3 s, the same | the fixture's profile and scene collection: no first-start wizard | `rdp-xfce/obs.png` |
| Zoom | machine | `Zoom.desktop` | 11 s, Sign in, with "Something went wrong" with no network | none in the fixture | `rach2-xfce/zoom.png` |
| Zoom | remote | `Zoom.desktop` | 12 s, the same | none in the fixture | `rdp-xfce/zoom.png` |
| Chromium | machine | `chromium.desktop` | 4 s, Fixture home page | the fixture's `Preferences`: its start page | `rach2-xfce/chromium.png` |
| Chromium | remote | `chromium.desktop` | 3 s, the same, with gnome-keyring's prompt behind it | the fixture's `Preferences`: its start page | `rdp-xfce/chromium.png` |
| SuperTuxKart | machine | `supertuxkart.desktop` | 2 s, its question on the internet in front of the main menu | the fixture's `players.xml`: the player Fixture | `rach2-xfce/supertuxkart.png` |
| SuperTuxKart | remote | `supertuxkart.desktop` | 1 s, the same | the fixture's `players.xml`: the player Fixture | `rdp-xfce/supertuxkart.png` |
| 0 A.D. | machine | `0ad.desktop` | 2 s, its welcome | none in the list | `rach2-xfce/0ad.png` |
| 0 A.D. | remote | `0ad.desktop` | 1 s, the same | none in the list | `rdp-xfce/0ad.png` |
| glmark2 | machine | `glmark2-wayland.desktop` | 0 s, rendering | none in the list | `rach2-xfce/glmark2.png` |
| glmark2 | remote | `glmark2-wayland.desktop` | 0 s, the same | none in the list | `rdp-xfce/glmark2.png` |
| vkcube | machine | `vkcube.desktop` | 2 s, the cube | none in the list | `rach2-xfce/vkcube.png` |
| vkcube | remote | `vkcube.desktop` | 2 s, the same | none in the list | `rdp-xfce/vkcube.png` |
| Crysis | machine | `crysis.sh.desktop` | 2 s, "Crysis cannot start": the game's files are not in this machine | none in the list | `rach2-xfce/crysis.png` |
| Crysis | remote | `crysis.sh.desktop` | 2 s, the same | none in the list | `rdp-xfce/crysis.png` |
| Steam | machine | `steam.desktop` | 4 s, its updater with no network; 227 s, Sign in to Steam with it, after its download | none in the fixture; the QR code is covered in both pictures | `rach2-xfce/steam.png`, `rach2-xfce-net/steam.png` |
| Steam | remote | `steam.desktop` | 225 s, Sign in to Steam, with the network | none in the fixture; the QR code is covered in both pictures | `rdp-xfce/steam.png` |

## Faults and findings

* Over RDP no program finds the login keyring unlocked (task 6700). rdp/multisession/login.c opens the session with no password and nothing gives one to the remote session's gnome-keyring-daemon, which the login window's nix/desktop/login.py does at the machine. As an account with no keyring, VS Code and Slack brought up gnome-keyring's "Choose password for new keyring", and ChatGPT, Claude and Chromium a prompt of gnome-keyring's behind their windows; as one whose keyring the login window had made, VS Code, Slack and Claude brought up "Unlock Login Keyring". Slack's own window never came up and Claude's stayed black; at the machine none of them asked.
* A login at the window within 10 s of `loginctl terminate-user` fails (task 6701). logind keeps the user in State `closing` for UserStopDelaySec; login.py's `systemctl start user@UID` then makes a manager session that logind drops at once without answering its CreateSession, so user@UID hangs in PAM until its 90 s start timeout and the session ends before it is drawn. It failed on all 5 logins made while the State read `closing`, two of them by chance, and on none of the 4 made once the user was gone. run.sh's `reset` now waits for that.
* In the remote session Power's settings offer to start the power manager, which xfce.nix keeps out of that session, and Wi-Fi's window shows the helper's refusal as a raw GDBus error. Both are the designed refusals; neither became a card.
* In a trial before the runs, Mousepad's first start in a new session took 30 s to its window; its later starts took 0 to 2 s. No start in the runs took more than 14 s, Steam's download aside.
* LibreOffice read the fixture's profile, but its light appearance did not show under the system's dark theme.

## Running it

In a tree at the commit, after the build above, with installed.disk and gnu.ext2 in its build/menu, and the client of `nix-build rdp/measure -A desktop`:

    export MENU_TREE=TREE MENU_CLIENT=CLIENT MENU_PICTURES=DIR
    sh run.sh start; sh run.sh prepare
    sh run.sh machine; sh run.sh starts rach2-xfce
    sh run.sh reset; sh run.sh remote; sh run.sh starts rdp-xfce
    MENU_NET=1 sh run.sh starts rdp-xfce-net slack chatgpt claude
    sh run.sh in xflock4; sh run.sh shot locked.png
    sh run.sh stop
