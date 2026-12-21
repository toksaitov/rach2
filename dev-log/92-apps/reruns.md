# What the release must run again after the full run at 30c72f4509

The release's full run on Ubuntu in WSL, `build/runs/full-1221-1819` in the testing host's preparation copy, ran at 30c72f4509 and failed. This list, made by reading only, names each case that failed there and each suite whose code or whose system under test changed between 30c72f4509 and origin/milestone/92-apps-rdpfix at c9599e4e8 (102 commits, 284 files), with the commits that changed it, and says how each is run again. Commits are short hashes on the milestone branch.

## How a suite or case is run again

* `release.sh -r` runs again nothing in WSL. While `tools/flow/machines` has `release full wsl`, the release starts no suite run of its own: the full step is done only by `-f DETAIL`, and `-r` keeps a record's `full done` line as a pass (`again`, `full`). The run that DETAIL names is the manager's, by hand, as the `milestone` skill says.
* `-r` also needs an earlier record of the same milestone, 30 on GitHub ("92 apps"); without one it refuses with `-r: the record has no earlier release of milestone 30`. The run at 30c72f4509 was the manager's own, by hand; if the record on the Mac, `build/flow/release/record`, holds no release of milestone 30, the next start is `release.sh -f DETAIL 30 SHA` without `-r`.
* The Lenovo runs again by itself on every start, with or without `-r`: the install, the trial boot's checks, the acceptance and the native cases of `lenovo system-cases` and `lenovo system-checks`. `-r` keeps no Lenovo pass, but for the GNU root's steps when a release failed after their commit and the build gives the same files. The Mac and Windows are left out by `-o`, which the machines file gives every release.
* So every suite and case below is named by the manager, in the preparation copy at the new head: `env ARCH='i686 x86_64' SUITES='ARCH:SUITE ...' RACH2_RERUN_CASES='CASE ...' ... sh tools/ci/run.sh full OUT`, with the other settings of the skill's full run. SUITES words are `i686:NAME`, `x86_64:NAME` or `ia32:NAME`; run.sh refuses a word for an architecture the suite does not run on (tests/registry's sixth field). With SUITES it builds incrementally, not from clean.
* RACH2_RERUN_CASES limits a set of tests/run (the main pool, `tools/ci/kvm-suites`, `tools/ci/gpu-suites`, `tools/ci/loaded-suites`, bigmem) to the cases it names only when it names a case of every suite of that set (`rerun_cases` in run.sh); a set with one suite it names no case of runs whole. The ia32 profile always runs its suites whole. To run failed suites by their cases and changed suites whole, use two runs, each in its own OUT.
* The DETAIL of `-f` then names every run that makes up the pass: the full run at 30c72f4509 for what passed there and did not change, and each rerun with its directory and head.

## The full run's failures

| Case | Arch | Card | Fix | State of the card |
|---|---|---|---|---|
| machine.mount.dirty | i686, x86_64 | #6722 | a2eecb6c3 (lagprobe dirty sized from MemAvailable), 3ac556839 (reclaim counts the heap's freed runs) | closed |
| host.nix-generations.cut-transfer | x86_64 | #6729 | f5cad935c (check.py records the cut archive) | closed |
| machine.selfbuild.kernel | x86_64 | #6735 | 527d9f42e (cputime_test counts a raised tick, kernel), 17738f81a (callsmusl's row) | closed |
| machine.cgroup2.reclaim-none | i686, x86_64 | #6741 | 37e36c546, d4fe89daa (reclaim.c sizing), bf6ceb3aa (memory.low retry, kernel) | closed |
| machine.fuse.io | i686, x86_64 | #6741 | 37e36c546, d4fe89daa (writeback.c sizing) | closed |
| machine.wifi.wpa2 | x86_64 | #6742 | c7daf3232 (wait for both networks in the BSS table) | closed |
| machine.bed-vtest.triangle-kvm | x86_64 | #6743 | 09cce4fbd (vtest-rach2.sh's progress marks) | closed |
| machine.webgl.firefox-webgl1-02 | x86_64 | #6744 | f3500a65e (webgl.sh reruns a page that timed out twice) | closed |
| machine.gnu.coreutils | i686 | #6745 | a6ca277b9 (boot epoch in the log, cmos.c and gnu_rows.sh) | closed |
| host.installed-rdp.idle | x86_64 | #6746 | d9c2d60bd, 1a72c43e8 | closed |
| host.installed-rdp.keyring | x86_64 | #6746 | d7a9b0f07 | closed |
| host.installed-tailscale.direct | x86_64 | #6747 | 0c8407b6a (drop the guest's queries to QEMU's name server) | closed |
| machine.wifi-gnu.joins | i686 | #6748 | none on the branch yet; wpa_cli lost its attach to wpa_supplicant after the join | open |
| machine.obs.sway | x86_64 | #6749 | 57bf9d9b7 (obs in tools/ci/gpu-suites, a case at a time) | closed |
| machine.kvm.selftests | x86_64 | #6750 | none on the branch: 0cc6eef71 was reverted by 5f2efbc59; 93570403c (Xen poll, kernel) waits on task/6750 | open |

The full run's own `OUT/failed` is in the testing user's home, which this account cannot read; the cards are the source of this table. Before the rerun, compare it with `failed` of full-1221-1819, which lists every failed `ARCH:SUITE`.

None of these is run again by `release.sh -r`. In SUITES and RACH2_RERUN_CASES words:

```
SUITES='i686:mount x86_64:mount i686:cgroup2 x86_64:cgroup2 i686:fuse x86_64:fuse
  i686:gnu x86_64:selfbuild x86_64:wifi i686:wifi-gnu x86_64:bed-vtest x86_64:webgl
  x86_64:obs x86_64:kvm x86_64:nix-generations x86_64:installed-rdp x86_64:installed-tailscale'
RACH2_RERUN_CASES='machine.mount.dirty machine.cgroup2.reclaim-none machine.fuse.io
  machine.gnu.coreutils machine.selfbuild.kernel machine.wifi.wpa2 machine.wifi-gnu.joins
  machine.bed-vtest.triangle-kvm machine.webgl.firefox-webgl1-02 machine.obs.sway
  machine.kvm.selftests host.nix-generations.cut-transfer host.installed-rdp.idle
  host.installed-rdp.keyring host.installed-tailscale.direct'
```

## Suites whose test code changed

Each runs again whole, since its own cases, programs or runner changed; none is run again by `-r`.

| Suite | Arch | What changed | Commits |
|---|---|---|---|
| default | both, and ia32 | callsmusl's ptimer-tick-at-arming row and its case text | 17738f81a |
| selfbuild | both | the kernel case runs callsmusl | 17738f81a |
| host | both | host tests of drmcon, etude_scenario, genetlink, kd, klog, mmnotify, netif, panic, procfs, syscall, timerfd, tty; power_supply_hosttest is new | e3f7929fd, 03eab9791, 519f79942, eb556320c, d052a72b3, 527d9f42e, 23e08fd53, debb8b69f, 3ac556839, ebaaa28f6 |
| mount | both | lagprobe dirty | a2eecb6c3 |
| fatwrite, exfat | both | they run lagprobe, rebuilt; only its dirty mode changed | a2eecb6c3 |
| cgroup2 | both | tests/system/limits/reclaim.c | 37e36c546, d4fe89daa |
| fuse | both | tests/system/fuse/io/writeback.c | 37e36c546, d4fe89daa |
| acpi | both | the battery case, psyprobe (new), acpi_battery.asl/.aml, acpi_scenario.c | f54b3a59d, f92ffbc39, 6b863c1fe |
| devbpf | both | devbpf_guest.c's socket filter rows, soleinit_scenario.c's `filters` | 519f79942 |
| wifi | both | wifi_scenario.c, the join step | c7daf3232 |
| wifi-gnu | both | shares wifi_scenario.c | c7daf3232 |
| gnu | both | gnu_rows.sh's coreutils row, machine.gnu.json | a6ca277b9 |
| camera | x86_64 | camera_scenario.c, tests/graphics/camera.py, machine.camera.json; tools/etude's etude_qemu_error_find | 564fb9d42, ebaaa28f6 |
| webgl, virgl | x86_64 | tests/graphics/runners/webgl.sh, which both run | f3500a65e |
| bed-vtest | x86_64 | bed/fixture/vtest-rach2.sh, bed_vtest_scenario.c, machine.bed-vtest.json | 09cce4fbd |
| obs | x86_64 | moved to tools/ci/gpu-suites; machine.obs.json | 57bf9d9b7 |
| nix-generations | x86_64 | tests/system/generations/check.py | f5cad935c |
| nix-release | x86_64 | nix/boot/release_check.py's Lenovo lock | 0bb85e077 |
| installed-rdp | x86_64 | tests/system/rdp/clients/check.py, idle.py | d7a9b0f07, d9c2d60bd, 1a72c43e8 |
| installed-tailscale | x86_64 | check.py, default.nix (the network trial), host.installed-tailscale.json | 0c8407b6a, de7740073, 651c44ed0, ea5786bf2, 3f717184a, ef9d9e9f4, and 82dd4e00f in nix/activation/network-trial.nix, which default.nix imports |
| style | the tree | every committed file the branch changed | all |

tools/etude/posix/scenario.c gained etude_qemu_error_find (ebaaa28f6), which every machine scenario links but only camera calls.

## Suites whose system under test changed

The kernel, the installed system's Nix modules and the Lenovo's system changed under these suites, whose own code did not. Each runs again whole.

| Part changed | Commits | Suites that exercise it |
|---|---|---|
| Reclaim, mm/pressure.c: short batches count toward memory.low's retry; the heap's freed runs count as reclaimable | bf6ceb3aa, 3ac556839 | memory, mempressure, stall, limits, pools, bigmem (x86_64), cgroup2, mount, fuse |
| Sockets and netlink: generic netlink's notify group, RTM_DELLINK, PACKET_AUXDATA, raw IPv6's family 0 and raw_echo_port, IPv6 sysctls (nd6.c, synthfs.c), SIOCETHTOOL's ETHTOOL_GLINK (netif.c, ia32_ioctl.c), the TCP listener's filter copy | debb8b69f, 23e08fd53, 71073b8d7, d5f13ad00, 1fde2edd3, 23b6f4e26, 0e9e26fe6, 519f79942 | socket, packet, dgram, netif, dhcp, ping, frag6, addressed, e1000, virtionet, tailscale, netguest (x86_64), wifi, wifi-gnu, containers, ia32 |
| A radio's DEVTYPE=wlan uevent, wiphy | d052a72b3 | wifi, wifi-gnu |
| bpf(2): hash maps, socket filters with BPF_LD_ABS, SO_ATTACH_BPF | 519f79942 | devbpf, socket, containers, nix-containers (x86_64) |
| ACPI: power_supply's batteries and adapters, started on every ACPI boot; ACPICA's timed works | fe7c4071d, 5874209c2 | acpi, acpid, procfiles |
| debugfs cputime_test counts a raised tick (timerfd.c, pit.c) | 527d9f42e | default, selfbuild, ia32 profile |
| The RTC logs the boot epoch | a6ca277b9 | gnu, clock (x86_64) |
| Quiet boot: klog, vga_text, drm_client, kd, tty, panic, reboot. Its code runs on every boot, and it holds the screen on a root image's boot with no `rach2.loglevel=` | e3f7929fd, 03eab9791 | console, screen, termconsole, conload, textbusy (x86_64), panic, crash, bootline, servicelog, login, hvc, shutdown, reset, netconsole, netconsole-e1000; the root-image boots datapart, nix-init, nix-boot, nix-systemd, nix-packages, nix-generations, nix-release, installed-desktop, installed-rdp, installed-tailscale |
| nix/system's man pages, nix/desktop (standard pieces, screensaver, no sleep, removable media, labwc's settings, panel items), nix/rdp-server/xfce.nix, nix/immutable | nix/system/default.nix: 031da3234, 6b1578858; nix/desktop: f3b43f6e0, 465a9f8b6, eb5b24160, 1d1653bff, 1bf3c6c42, c6ef4418d, 60b1006c5, c737effeb, 6b1578858, 76e64d15f, d70c77e8b, 7899949b9, 89c948463, 073a990f2, 2c4312ad3, 1dab78969, 9d9dcc59d; nix/rdp-server: d70c77e8b, 073a990f2, 2c4312ad3, 9d9dcc59d; nix/immutable: 1a99e34a4 | nix-boot, nix-packages, nix-systemd, nix-generations, nix-release, installed-desktop, installed-rdp, installed-tailscale (all x86_64) |
| The Lenovo's system: NetworkManager in place of rach2-wifi and dhcpcd, nm-import, the network trial, the battery on the panel, the desktop modules above | nix/system/lenovo.nix: b681534c8, be600e563, 82dd4e00f, 465a9f8b6, 60b1006c5, 6b1578858, d70c77e8b, 073a990f2, 9d9dcc59d; nix/network: b681534c8, 3527853cf, b6083ec49, 49fb36861, be600e563 | the release's own steps on the Lenovo, which run on every start |

tools/lenovo/installcheck changed (205ed9971), but no suite and no step of the release runs it.

## Every other suite

The kernel changed on paths that every boot takes: the quiet boot's code in klog and the console, power_supply's start in acpica_boot, syscall_net.c and the TCP listener. Every other suite that boots Rach2 therefore runs a changed system too, though no part it exercises directly changed. By the `milestone` skill's rule, a suite whose disk image a fix changed runs again, and the kernel is in every image, so by the letter of that rule the whole set of both architectures runs again. The choice between that and the lists above is the manager's; the lists above are the least that must run again.

## Summary of the reruns

* By `release.sh -r` alone: nothing in WSL; on the Lenovo, the install and its checks and native cases, as on every start.
* Named by the manager, by case: the fifteen failed cases above, once #6748 and #6750 have merged their fixes.
* Named by the manager, whole: the suites of the two tables above, on the architectures given.
* By the letter of the skill's rule: every suite of both architectures and the ia32 profile, since the kernel changed.
