# Xfce on labwc

The GNU root offers Xfce 4.20 on the labwc Wayland compositor as the `xfce` session. Its panel includes the Whisker Menu and the PulseAudio volume control.

## Use

`desktopctl switch xfce` starts Xfce and saves the choice for the next boot. Press and release the left Super key or click the Whisker Menu on the panel to find Foot, the Xfce terminal, the file manager, the browsers, the mpv video player and the installed games. A double click on a video or sound file in the file manager plays it in mpv. Super+Enter opens the Xfce terminal. The menu's favorites Web Browser, File Manager and Terminal Emulator, and the dock's launchers of the same, start Firefox ESR, Thunar and the Xfce terminal; the Default Applications settings choose others.

When a program asks to share the screen, the chooser tints the output under the pointer blue and outlines it. A click shares that output; Esc cancels the choice.

## Design

The session entry starts `rach2-xfce` on the session supervisor's D-Bus. The launcher copies any missing labwc defaults into `${XDG_CONFIG_HOME:-$HOME/.config}/xfce4/labwc`. It runs Xfce as labwc's primary client so logging out of Xfce ends the compositor. The primary client publishes labwc's Wayland socket to D-Bus before starting Xfce, since labwc runs its autostart script asynchronously.

Xfce reads the panel default from `/etc/xdg/rach2-xfce/xfce4/panel/default.xml` when there is no saved panel. The default sets `/force-all-internal`, so the panel loads every plugin into its own process and draws it in the panel's surface, which labwc hides under a full-screen window. On Wayland, xfce4-panel 4.20 gives each external plugin, such as the Whisker Menu, the PulseAudio plugin and the action buttons, a layer-shell surface of its own above the panel, and leaves it over a window that is full screen when it becomes active ([the index of faults in other projects](../../../../dev-log/upstream.md#index)). A saved panel keeps its own setting. The launcher puts `/etc/xdg/rach2-xfce` first in `XDG_CONFIG_DIRS`, before the session's `/etc/xdg/rach2-desktop`, so its files come before those and Debian's in `/etc/xdg`. Its `xfce4/whiskermenu/defaults.rc` gives the Whisker Menu's default favorites, Whisker's own less the Mail Reader. The preferred terminal and browser, and the Mail Reader launcher hidden, are the session's for every desktop ([`../../desktop/Readme.md`](../../desktop/Readme.md)). The portal sends ScreenCast and Screenshot requests to portal-wlr and uses portal-gtk for its other desktop backends. Portal-wlr uses slurp to choose the output for a screencast, with a blue selection colour and border in place of slurp's own, a transparent fill and a thin black border, which leave a screen of one output looking unchanged, since that output is always the one under the pointer.
