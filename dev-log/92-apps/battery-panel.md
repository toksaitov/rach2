# The battery on the panel, proved on the reference

The desktop half of the battery: xfce4-power-manager's plugin on the LENOVO's top panel, the panel's defaults, and the step `nix/desktop/panel-items` that puts the battery, and the network's tray in place of the Wi-Fi window's button, on a panel made before them. Proved on 2026-12-21 on the reference, NixOS's Linux in QEMU on the testing host, since the kernel half, Rach2's power_supply class, was being written beside it.

QEMU has no battery device, so [battery-panel/battery.asl](battery-panel/battery.asl) is a test SSDT: a PNP0C0A battery with _BIF, a design capacity of 50 Wh and a last full charge of 40 Wh, and a _BST that charges at 10 W with 30 Wh left, and an ACPI0003 adapter whose _PSR is 1. [battery.nix](battery-panel/battery.nix) gives it to QEMU with `-acpitable` and sets `rach2.desktop.battery`. Linux's acpi battery driver reads it, and upower gives what the plugin shows:

```
$ upower -i /org/freedesktop/UPower/devices/battery_BAT0
    state:               charging
    energy:              30 Wh
    energy-full:         40 Wh
    energy-full-design:  50 Wh
    energy-rate:         10 W
    time to full:        1.0 hours
    percentage:          75%
    capacity:            80%
```

## The plugin

* The top panel shows, after the volume, the battery's icon marked charging and `75%`, then the Wi-Fi button, EN and the clock.
* Its tooltip: `Computer` and `75% - 1 hour until full`.
* A click opens its menu: `RACH2 TEST01`, `75% - 1 hour until full`, Presentation mode and Settings. A click on the battery runs `xfce4-power-manager-settings -d /org/freedesktop/UPower/devices/battery_BAT0`, whose Devices page lists the battery and Line power, Plugged in, and gives Fully charged (design) 50.0 Wh and Fully charged 40.0 Wh (80%).
* The plugin links `rach2-xfce4-panel`'s libxfce4panel-2.0.so.4, and the system has `rach2-xfce4-power-manager` and not NixOS's package.

## The panels

Each row is a boot of one disk, whose account `desktop` logs in at boot; [panel.sh](battery-panel/panel.sh) read its panel's settings. Plugin 19 is the volume, 20 the Wi-Fi button and 21 the keyboard's mark. The last two rows ran the step as committed; the rows before them ran one that took the Wi-Fi window's launcher off every panel, not the top one alone, which changes none of them.

| Disk | System | Top panel's plugins | Notes |
|---|---|---|---|
| new | [plain.nix](battery-panel/plain.nix) | 1,2,3,4,5,6,19,20,21,7,8,9,10 | keyboard-mark, wifi-button |
| same | [wifibattery.nix](battery-panel/wifibattery.nix) | 1,2,3,4,5,6,19,22,20,21,7,8,9,10; 22 is power-manager-plugin | and battery-item |
| same | wifibattery.nix again | unchanged | unchanged |
| same | [both.nix](battery-panel/both.nix) | 1,2,3,4,5,6,19,22,21,7,8,9,10; plugin 20 and launcher-20/ removed | and network-item |
| same, tray taken off and network-item removed | both.nix | 1,2,3,4,5,23,19,22,21,7,8,9,10; 23 is a new systray | network-item |
| new | wifibattery.nix | 1,2,3,4,5,6,19,22,20,21,7,8,9,10, from the defaults | keyboard-mark, wifi-button, battery-item |
| same | wifibattery.nix again | unchanged | unchanged |
| new | both.nix | 1,2,3,4,5,6,19,22,20,7,8,9,10, from the defaults; 20 is the keyboard's mark | keyboard-mark, battery-item, network-item |
| same | both.nix again | unchanged | unchanged |
| new, then a launcher of rach2-wifi.desktop added to the dock as plugin 30 | plain.nix | 1,2,3,4,5,6,19,20,21,7,8,9,10 | keyboard-mark, wifi-button |
| same | both.nix | 1,2,3,4,5,6,19,31,21,7,8,9,10; 31 is power-manager-plugin; the dock keeps plugin 30, which runs rach2-wifi | and battery-item, network-item |

## To repeat

From the top of a clone on the testing host, as the rows above, with `reset` before each new disk:

```sh
r=nix/reference/run.sh
mkdir -p build/reference/shared && cp dev-log/92-apps/battery-panel/panel.sh build/reference/shared/
sh $r start dev-log/92-apps/battery-panel/plain.nix
sh $r ssh sh /tmp/shared/panel.sh
sh $r stop
sh $r start dev-log/92-apps/battery-panel/wifibattery.nix
sh $r ssh sh /tmp/shared/panel.sh
sh $r move 1160 13 && sh $r shot build/tmp/tip.png      # the tooltip
sh $r click 1160 13 && sh $r click 1130 50               # the Devices page
sh $r stop
```

The remote desktop was not run: its panel's defaults, `/etc/xdg/rach2-xfce-remote/xfce4/panel/default.xml`, were read from the build and hold neither the battery nor the Wi-Fi button, and `rdp-xfce` runs keyboard-mark alone. The Rach2 kernel's run of the same plugin is the kernel half's proof, with its own SSDT in `tests/cases/machine`.
