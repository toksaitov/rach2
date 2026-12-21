# The battery in the kernel, proved in QEMU and on the LENOVO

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

## The LENOVO

A trial boot on 2026-12-21 at 23:17 (UTC+6), from the installed release at 1687f4b54 booted as the candidate: the kernel of the task rebased onto the milestone branch at 09cce4fbd, SHA-256 `c1aac075...`, which passed `machine.acpi.battery` in QEMU on x86_64 first, armed for one boot with the release's own line and its netconsole word. It answered SSH 42 s after the reboot. The battery was full, on AC.

```
acpi: ac: ADP0: \_SB.ADP0: online 1
acpi: battery: BAT0: \_SB.PCI0.LPCB.EC0.BAT0: _BIF, mWh, design 31680, full 23200, Unknown
acpi: acpica: 2872 objects, 0 errors
```

The firmware has no `_BIX`. Its own answers, through `/proc/acpi/call`:

```
\_SB.PCI0.LPCB.EC0.BAT0._STA => 0x1f
\_SB.PCI0.LPCB.EC0.BAT0._BIF => [0x0, 0x7bc0, 0x5aa0, 0x1, 0x3840, 0x0, 0x0, 0x64, 0x0, "", "BAT20101001", "", "Lenovo IdeaPad"]
\_SB.PCI0.LPCB.EC0.BAT0._BST => [0x0, 0x0, 0x5aa0, 0x3fcb]
\_SB.ADP0._PSR => 0x1
```

`/sys/class/power_supply` held `ADP0`, of `ACPI0003:00`, and `BAT0`, of `PNP0C0A:00`, and each figure was the firmware's times 1000 under the names of mWh:

| File | sysfs | Firmware |
|---|---|---|
| `ADP0/online` | 1 | `_PSR` 1 |
| `energy_full_design` | 31680000 | 0x7bc0, 31680 mWh |
| `energy_full` | 23200000 | 0x5aa0, 23200 mWh |
| `energy_now` | 23200000 | `_BST` 0x5aa0 |
| `power_now` | 0 | `_BST` rate 0 |
| `voltage_min_design` | 14400000 | 0x3840, 14400 mV |
| `voltage_now` | 16331000 | `_BST` 0x3fcb, 16331 mV |
| `status` | Full | state 0 on AC, the charge at the full charge |
| `capacity` | 100 | 23200 / 23200 |
| `capacity_level` | Full | |
| `manufacturer`, `serial_number`, `model_name` | Lenovo IdeaPad, BAT20101001, empty | `_BIF`'s strings |
| `technology` | Unknown | `_BIF`'s type is empty, as Linux takes it |
| `cycle_count` | ENODEV | `_BIF` has none |

`udevadm info` had `BAT0` in udev's database. `upower -i` of `battery_BAT0` agreed with sysfs: fully-charged, energy 23.2 Wh, energy-full 23.2 Wh, energy-full-design 31.68 Wh, voltage 16.33 V, charge-cycles N/A, percentage 100%, capacity 73.2323%, the battery's health. `line_power_ADP0` was online. After two minutes idle, two of the refreshes, the log had no line of a notify or a refusal and no fault, and ACPICA still counted 0 errors.

The machine then went back to the release: the menu emptied, the release's kernel put back in the candidate, a boot of it, `rach2-bootctl commit` and `fallback`, with both slots holding the release's kernel, `63649415...`, as before the trial. No plug or unplug was made, since that needs someone at the machine, and the panel's picture there waits for a root with the desktop half's panel, from the user test's trial of the stack's head or the release's install.
