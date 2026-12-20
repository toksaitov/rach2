# Memory on the installed system

The installed system's memory settings, which `nix/system/lenovo.nix` imports for the Lenovo: swap on the partition labelled `swap`, behind zswap's pool of compressed pages, Linux's settings of reclaim, no killer in user space, and the services that the kernel's OOM killer spares or chooses late. The kernel decides when to reclaim, what to swap and which process to end; the module only sets what it reads.

## Use

The swap partition is made once, as root, with `mkswap -L swap` on another system or the recovery kernel, since the installed kernel writes no disk node ([swapon(2)](../../man/man2/swapon.2)); the Lenovo's is 16 GiB, between the system's partition and `/data`, made from its Debian ([the record](../../dev-log/92-apps/lenovo-swap.md)). The module names it by its label, through `/dev/disk/by-label/swap`, which the rule of `nix/system/rach2.nix` gives a partition of a disk. A machine without such a partition boots without swap, 90 s late: systemd waits that long for the device before it fails the swap unit and goes on.

`swapon --show` lists the partition at priority 10, `sysctl vm` shows the settings below, and `cat /proc/PID/oom_score_adj` the protection of a process.

`sh nix/reference/run.sh start nix/memory/reference.nix` boots the reference, Linux in QEMU, with the module, the remote desktop and Tailscale. Its second disk, of 2 GiB, becomes the swap area labelled `swap` at the first boot.

## Design

| Setting | Value | What it does |
|---|---|---|
| swap | the partition labelled `swap`, priority 10, `nofail` | takes the pages reclaim sends out of memory |
| zswap | LZ4, at most 20% of memory | compresses a page sent to swap into a pool in memory; the partition takes what the pool cannot |
| `vm.swappiness` | 100 | reclaim asks the anonymous lists for half of what it wants and the file lists for the rest, since a page in the pool costs no more to bring back than a file page |
| `vm.page-cluster` | 0 | a fault reads its own page and no neighbours |
| `vm.watermark_scale_factor` | 125 | kswapd wakes with 1.25% of memory free above the minimum, in place of 0.1%, and frees as much again |
| `vm.overcommit_memory` | 0 | Linux's heuristic: only a single charge larger than memory and swap together fails |
| systemd-oomd, earlyoom | off | the kernel alone ends a process, when memory runs out, a stall lasts or swap is 90% used |

NixOS writes zswap's parameters to `/sys/module/zswap/parameters` through path units, each of which waits for its file. The kernel's zswap has no `shrinker_enabled`, so that unit waits for good; a kernel without zswap leaves them all waiting and sends pages to the partition as they are.

The OOM killer never chooses a process at -1000, and takes half of memory off the score of one at -500, so that it goes before a process at 0 only when it holds half of memory more. A process at -500 or below is also never the one the kernel refuses its whole frame reserve, as it refuses the program the OOM rule of a sustained stall would end first of those that ask for memory ([memory(7)](../../man/man7/memory.7)), so that these services take their frames beside a runaway. journald, rdpd and tailscaled are at -1000, set by their units. sshd sets -1000 on its listener itself, and gives each login the value it started with, so its unit sets none, which every login would otherwise inherit. logind, the system bus, and each session's compositor, Xwayland and session manager are at -500, through `rach2.desktop.oomScoreAdjust`.

A process inherits its parent's value, so a program started from a session would inherit -500. labwc, for a key binding, a menu or its autostart ([`desktop/labwc-oom.patch`](../desktop/labwc-oom.patch)), and xfce4-session, for its autostart and its clients, the panel among them ([`desktop/session-oom.patch`](../desktop/session-oom.patch)), set a program they start to 0, and xfce4-session goes back to -500 itself once it has started one. Linux lets an unprivileged process go back down only to the lowest value root gave it, so the value is set by root: by `desktop-session@` at the machine, and over the remote desktop by rdpd's -1000, which the remote session's launcher, `rdp-xfce`, sets to 0 for the session's bus and sound and to -500 for the compositor, from `/etc/xdg/rach2-xfce/oom-score-adj`.

## Limits

* xfce4-session starts `ssh-agent` by another path, which keeps -500.
* The user's systemd and its services keep systemd's own values, 100 and 200.
