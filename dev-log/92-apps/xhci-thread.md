# The xHCI thread on the Lenovo

[Issue #6621](https://github.com/toksaitov/rach2/issues/6621) takes the xHCI driver's event ring work out from under the big lock: the interrupt acknowledges the controller and wakes `kusbd`, a SCHED_FIFO 50 kernel thread, which drains the event rings under each controller's own lock and takes the big lock once a pass to step the devices. This is the trial of that driver on the LENOVO's Intel 8086:9c31 xHCI, on December 20 from 01:15 to 01:53 UTC+6 under the manager's go of 01:28, and from 02:03 to 02:13 under the go of 01:59.

* Release: af6bf17e5, the installed system, kernel SHA-256 b3f35e973a60, its interrupt on MSI vector 50 under the big lock.
* Trial: the task's driver with the split error's fix, below, over milestone/92-apps-rdpfix fc13754a3, kernel SHA-256 de04ead87632, booted once from the candidate slot through a staged block with the release's line. It answered ssh 35 s after the reboot; kusbd ran as pid 18 and the interrupt, on vector 50 too, took no hold of the big lock.
* Second trial: kernel SHA-256 6ff7fc495e96, the same driver with each hub connection change's status words logged and the rule below that kept a device, booted the same way for run 3.
* The trial kernel carries 288 commits of the milestone that the release does not, 98 of them in the block layer, memory and the file systems, so a figure of the whole system compares more than the driver.

## Method

`xhci-thread/measure.sh` runs on the testing host and reaches the LENOVO over Tailscale (`xhci-thread/L`). It runs the stall load, `tests/kvm/stall-load.c` with its paths under `/data/trial/6621`, its groups named `6621-*`, its workers as `nobody` and its USB readers on, built static with musl:

```
sed -e 's|/data/load|/data/trial/6621/load|g' -e 's|/stall-low|/6621-low|g' -e 's|/stall-high|/6621-high|g' \
    -e 's|/stall-load|/6621-load|g' -e 's|^#define LOAD_UID 1000$|#define LOAD_UID 65534|' \
    -e 's|^static unsigned usb_period;|static unsigned usb_period = 100;|' tests/kvm/stall-load.c |
    perl dev-log/92-apps/xhci-thread/camera.pl > build/tmp/6621-trial/stall-load.c
RACH2_ARCH=x86_64 vendor/musl/muslgcc -std=c99 -Os -static build/tmp/6621-trial/stall-load.c -o build/tmp/6621-trial/stall-load
```

The SanDisk stick was not in the machine, so `xhci-thread/camera.pl` makes the load's second USB reader stream the UVC camera (0bda:579a on root port 6, isochronous, MJPG 1280x720 at 30 frames a second) in place of the stick: each phase counts its frames, the frames its sequence skipped and those flagged in error, and the longest gap between two frames. The key reader waits on the Logitech USB keyboard behind the hub on root port 2; nobody pressed keys. During the load's 60 s hold the script takes four 2 s intervals of `bkl/trace`, which `rtl8168-poll/trace.py` reads, and it reads `/proc/stat`'s `bkl_hold_entry` and debugfs `usb/pump` at the start and the end.

## The keyboard under the camera

The first run on the release dropped the owner's USB keyboard 11 s after the camera began to stream: `usb: command: slot 6 refused with code 19`, `usb: device: port 2.1: its halted endpoint would not reset`, and the slot was given back. The refused command was Set TR Dequeue Pointer. A Split Transaction Error had halted the keyboard's interrupt endpoint, but `xhci.c` gave that error the code 17, which is Parameter Error in xHCI 1.2's table 6-90 and in Linux's `xhci.h`, so it took the failure for one that leaves the endpoint running, skipped Reset Endpoint, and the controller refused the Set TR Dequeue on the halted endpoint with a Context State Error.

The fix gives the error its code 36 and makes the recovery choose its commands by the EP State the controller wrote in the endpoint's output context, as Linux's `xhci_requires_manual_halt_cleanup` does. On the trial the camera's stream brought 867 split transaction errors on the keyboard's and the mouse's endpoints over 18 minutes, and one transaction error; each was recovered. The keyboard stayed in `/proc/usb` to the end. The mouse left twice, as the next section says. The release's runs after the drop had no keyboard.

## The mouse behind the hub

In run 2 the log had `usb: device: port 2.2: gone` at 671.3 s and 748.9 s of uptime, with nothing before it, and the mouse was enumerated again 1.2 and 1.7 s later. A drop by the halt recovery logs `its halted endpoint would not reset` or `its port is enumerated again` first, and the hub driver logs `enable lost` or `over-current`; none of these was there, and the mouse's last split error came 55 s before the first drop. That left the hub's own report: a status read with C_PORT_CONNECTION, or a status that read not connected. The kernel did not log the status words, so the second trial logs each connection change's.

In run 3, at 154.4 s of uptime, while the load wrote its files, the hub on root port 2 reported port 2's connection change with status 0x100: powered, not connected, not enabled. At 155.7 s it reported 0x301: connected, powered, low speed. The mouse was enumerated again at 156.0 s and stayed to the end. Its last split error had been at 99.4 s. The keyboard on port 2.1 of the same hub stayed throughout, with 264 split errors, each recovered.

So the mouse left the hub's port for 1.3 s, as the hub saw it, and the driver closed it and enumerated it again as Linux does. The second trial's kernel also kept a device whose port reports a connection change while it still reads connected and enabled, as Linux's `hub_port_connect_change` does. That rule did not apply to a port that read not connected and no fault here needed it, so the merged driver leaves it out and keeps the log line. The release's first run did not drop the mouse; its second run's log is in MAC's netconsole log alone.

## Under the stall load

The release's run had no keyboard, and its baseline was 40 s, since the key reader waited 30 s for one. Each trial run had the keyboard and its split errors throughout.

| | Release | Trial, run 1 | Trial, run 2 | Second trial, run 3 |
| --- | ---: | ---: | ---: | ---: |
| Holds of the big lock by vector 50 in the run | 219,816 | 0 | 0 | 0 |
| Their time, s | 2.0 | 0 | 0 | 0 |
| Holds per 2 s trace of the hold, by vector 50 or kusbd | 1,399 to 3,372 | 2,831 to 5,326 | 2,626 to 5,222 | 2,679 to 5,929 |
| Longest traced hold by vector 50 or kusbd, us | 120.9 | 97.1 | 286.7 | 112.5 |
| kusbd's longest hold, `usb/pump` in the hold, us | - | 406 | 217 | 243 |
| kusbd's longest wait for the big lock, `usb/pump` in the hold, ms | - | 325.9 | 305.2 | 291.3 |
| Longest hold of the big lock in a trace, ms | 238.8 | 166.6 | 305.4 | 204.4 |
| Big lock wait of all, the run, s | 126.1 | 136.3 | 141.4 | 137.3 |
| Camera, baseline: frames, longest gap, dropped | 1,202, 36.9 ms, 0 | 298, 36.4 ms, 0 | 298, 36.8 ms, 0 | 298, 36.1 ms, 0 |
| Camera, while the load writes its 7.6 GiB of files: seconds, frames, longest gap, dropped | 306, 5,593, 2.81 s, 2,148 | 281, 3,116, 6.11 s, 3,210 | 440, 4,776, 3.64 s, 4,189 | 279, 3,517, 2.83 s, 2,989 |
| Camera, hold: frames, longest gap, dropped | 1,710, 400.4 ms, 27 | 1,710, 354.7 ms, 33 | 1,757, 323.7 ms, 14 | 1,712, 308.5 ms, 38 |
| Frames in error | 0 | 0 | 0 | 0 |

* The interrupt no longer takes the big lock. On the release it took it some 220,000 times in the run, and the longest of its traced holds had waited 8.5 ms for the lock with interrupts off.
* kusbd's holds are as short as the interrupt's were. Its longest waits for the lock, 326, 305 and 291 ms, match the longest holds of the lock in the same runs by kernel threads (`nr -3` in the trace).
* In the hold the camera kept its rate on every kernel, about 28.5 frames a second, its longest gap 309 to 400 ms.
* While the load wrote its files, the trials delivered 11 to 13 frames a second against the release's 18, with longer gaps. These runs do not tell the thread's share of that from the milestone's 98 commits in the block layer, memory and the file systems, which set how the writing holds the big lock: the trials' writing took 281, 440 and 279 s against the release's 306. A boot of the milestone head with the split fix and without the thread would tell them apart.
* No soft lockup, no `pump: interrupts were enabled` and no frame in error on any kernel. The USB fallback count rose by 16,068 on the release in its run, and by 8,532, 11,313 and 7,859 on the trials.

## Afterwards

After each trial the release is back in both slots, b3f35e973a60, read back after `bootctl commit` and `bootctl fallback`, with the menu emptied first and the root image as it was. `/data/trial` is removed. The backlight was set to its lowest after each boot; nothing played sound, and this root has no `mixer`. No session of the owner's appeared. MAC's netconsole listener, which the manager ran, holds the first trial boot's kernel log.
