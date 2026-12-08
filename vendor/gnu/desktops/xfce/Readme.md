# Xfce on labwc

The GNU root offers Xfce 4.20 on the labwc Wayland compositor as the `xfce` session. Its panel includes the Whisker Menu and the PulseAudio volume control.

## Use

`desktopctl switch xfce` starts Xfce and saves the choice for the next boot. Press and release the left Super key or click the Whisker Menu on the panel to find Foot, the Xfce terminal, the file manager, the browsers and the installed games. Super+Enter opens the Xfce terminal. The dock also has terminal and file manager launchers.

When a program asks to share the screen, select an output with the on-screen chooser. Esc cancels the choice.

## Design

The session entry starts `rach2-xfce` on the session supervisor's D-Bus. The launcher copies any missing labwc defaults into `${XDG_CONFIG_HOME:-$HOME/.config}/xfce4/labwc`. It runs Xfce as labwc's primary client so logging out of Xfce ends the compositor. The primary client publishes labwc's Wayland socket to D-Bus before starting Xfce, since labwc runs its autostart script asynchronously.

Xfce reads the panel default from `/etc/xdg/rach2-xfce/xfce4/panel/default.xml` when there is no saved panel. The portal sends ScreenCast and Screenshot requests to portal-wlr and uses portal-gtk for its other desktop backends. Portal-wlr uses slurp to choose the output for a screencast.
