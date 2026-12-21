# The battery in the kernel, proved on Rach2 in QEMU

The kernel half of the battery: `rach2/sys/acpi/power_supply.c`, the ACPI batteries and AC adapters as Linux's power_supply class, with its uevents ([power_supply(4)](../../man/man4/power_supply.4)). The desktop half, the panel's plugin, is [battery-panel.md](battery-panel.md). Proved on 2026-12-21 on the testing host with the suite's SSDT [acpi_battery.asl](../../tests/cases/machine/acpi_battery.asl), since QEMU has no battery: an `ACPI0003` adapter online and a `PNP0C0A` battery of `_BIX` in mWh, designed for 41440 and worn to 25000, charging at 5000 mW with 20000 left.

## The suite

`ARCH='i686 x86_64' RACH2_CASES=machine.acpi.battery tests/run acpi` passed each assertion on both, in 61 s each: ACPICA up with no error, psyprobe's reading of the files, and the uevents of an unplug, a plug of which the firmware notifies the battery alone, a worn battery, the battery taken out and put back, and a drain with no Notify, whose `change` the refresh of every minute sent, through the timed work of ACPICA's thread. `tests/host/power_supply_hosttest.c` passed alone under ASan and UBSan.

## The installed system on Rach2

`make ARCH=x86_64 nix-desktop` with a module that sets `rach2.desktop.battery`, then `tests/system/installed-desktop/run.sh start` with `RACH2_DESKTOP_DEVICES="-acpitable file=$PWD/tests/cases/machine/acpi_battery.aml"`, Rach2 at the task's head:

```
acpi: ac: AC: \_SB.AC: online 1
acpi: battery: BAT0: \_SB.BAT0: _BIX, mWh, design 41440, full 25000, Li-ion L13L4A61
```

`upower --dump` read the class as on Linux:

```
Device: /org/freedesktop/UPower/devices/line_power_AC
  native-path:          AC
    online:              yes
Device: /org/freedesktop/UPower/devices/battery_BAT0
  native-path:          BAT0
  vendor:               SANYO
  model:                L13L4A61
    state:               charging
    energy:              20 Wh
    energy-full:         25 Wh
    energy-full-design:  41.44 Wh
    energy-rate:         5 W
    voltage:             11.1 V
    charge-cycles:       342
    time to full:        1.0 hours
    percentage:          80%
    capacity:            60.3282%
```

`echo '\RUNP' > /proc/acpi/call`, the unplug, gave `udevadm monitor --kernel --udev` a `change` of `/devices/LNXSYSTM:00/LNXSYBUS:00/ACPI0003:00/power_supply/AC` with `POWER_SUPPLY_ONLINE=0` and one of `.../PNP0C0A:00/power_supply/BAT0` with `POWER_SUPPLY_STATUS=Discharging` and `POWER_SUPPLY_POWER_NOW=10000000`, each passed on by udev. upower then read the adapter offline and the battery discharging; it gave the rate as 0 W for its `UP_DAEMON_DISTRUST_RATE_TIMEOUT`, 10 seconds after a change of state, its own rule, and then 10 W and 2.0 hours to empty. `\RPLG`, which notifies the battery alone, gave the `change` of `AC` and then of `BAT0`, and upower read the adapter online and the battery charging.

The top panel's battery, after the volume, showed the icon with its bolt and `80%` while charging, the plain icon once unplugged, and the bolt again after the plug. A click opened its menu: `SANYO L13L4A61` and `80% - 1 hour until full`.

## Left for the LENOVO

The LENOVO's own battery, its `_BIX` or `_BIF` and its unit, are unread until a boot there: the step reads the kernel's records, the class's files and `upower -i` against the firmware's figures, as the card says.
