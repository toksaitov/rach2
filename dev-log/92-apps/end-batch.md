# Milestone 92's open work, for the end's first batch

Card #6705 made this list at `1687f4b54` on `milestone/92-apps-rdpfix`, once the user test had passed: its LENOVO half (#6690) on the installed `6b767654d` on 21 December, and its QEMU half (#6639) at 04:14 (UTC+6) the same night, with round 7's U23 at `5307583df` and at `1687f4b54`. It draws on the four open cards of GitHub milestone 30, the comments since 18 December on its 167 closed cards, the files of `dev-log/92-apps/`, and the remote branches. It takes over from [end-list.md](end-list.md): that list's holds are settled as the last section says, and its "Left for later" stands as written there. Each line says where it was found, whether it forces a rebuild or an install, and whether it holds the release or goes to the list for later.

## Forces a rebuild or an install, first

* The LENOVO runs `6b767654d`. Since then the branch has changed 73 files outside `dev-log/`, 18 in `rach2/`, 19 in `nix/`, 6 in `rdp/`, 9 in `tools/` and 7 in `man/`, and none in `vendor/` or the GNU root. The kernel, rdpd and rdp-login, and the NixOS system are rebuilt; the GNU root and the vendored projects are not. All of it reaches the LENOVO only with the release's install: #6663's NCQ (acb3be0fd, e052b882d, b3cec616a, d473b83f9), #6665's reclaim scan (85e040b41, 984af2c9a, 957ee9eb6), #6676, #6693's `swap` kill rule (109f3deee, 60f15cb17, 735349b4e), #6695's make (292e8696d), #6697's time zone (3a6fc7d43), #6699's commands (2e2e4e7c3, 5b91f170f, 108c9ad28), #6700's RDP keyring (7ab610e77, 7644433c1) and #6701 (b64a219ca). Install. Holds the release, which carries it.
* Every fix this list asks of the kernel (the reverse map, bwrap's bind, the NCQ outcome) rebuilds it and goes with that same install, so those land before the release's preparation run.

## Holds the release

* The memory suite fails at the head on both architectures: memprobe-64, memprobe-4096, framefail-64 and oom-two-users, and bigmem's memprobe-8192, "the frames did not come back". The reverse map's record pool keeps every block it takes ([end-list.md](end-list.md), [zap-holds.md](zap-holds.md), #6636). `rach2/sys/mm/rmap.c` has not changed since that reading (9e297e8d9 came before it). Release cases. Kernel rebuild.
* `tests/run mempressure` cannot pass. Its partition case runs `mkswap /dev/disk0p1` in the guest, which the kernel refuses with EPERM, and its zram case writes `/sys/block/zram0/disksize` on a kernel with no zram, since the owner chose zswap (#6629; `tests/kvm/memory-pressure-init.sh`, unchanged since 131435bc4). The stall suite had the same mkswap fault and writes the header on the host since aa68cabfc. The suite has no recorded run, so WSL's full run meets this first. A test fix; no rebuild of the system.
* stall, mempressure and ahcisafe are in `tests/registry` but not in `tools/ci/kvm-suites`, so a full run takes them under TCG. There stall's capacity, capacity-swap and usb fail on both architectures, with and without #6641's change: the holder grows about 5 MiB a second and is not ended within the hold (#6641). Under KVM all ten cases pass. Add the three to the KVM list before WSL's run, or the release fails on the emulator. No rebuild.
* bwrap's bind of a file on tmpfs is refused with ENOTDIR (#6700, worked around in 8a2f5a687). Claude from its menu fails wherever `/tmp` is tmpfs, and so does Steam's private `/tmp`; the LENOVO keeps `/tmp` on ext2, which hides it there. mount(2) binds of the same files work; the failing path names the file as `/proc/self/fd/N`. Not traced. A program the owner uses. Kernel rebuild.
* #6703: the NCQ trial on the LENOVO, prepared for the window of the next install, whose system boots with `rach2.noncq`. A trial boot without `rach2.noncq`, dmesg, ahcisafe and a soak, the way back, and recovery's `e2fsck -fn` of p6 and p3. Its outcome decides whether the release keeps `rach2.noncq` on the LENOVO. A file system's safety. Trial boot, then install.
* #6704: with `rach2.noncq`, SSH logins took 2.2 to 4 s in U23's second runaway, and 7 and 4 logins passed U23's 3 s bound; with NCQ none did ([noncq.md](noncq.md)). Seen in QEMU only; no branch yet. Holds the release while the LENOVO boots with `rach2.noncq`; settled with #6703's outcome. Kernel rebuild if fixed.
* #6628: the memory acceptance on the LENOVO (`tools/lenovo/memaccept`). Case 1 failed at a98409a8a only on Unity's missing fonts link, fixed in 0b4e945d4, which `6b767654d` holds. Case 2 passed at a98409a8a. Case 3 failed at 96d0cb52a on 42 of 82 SSH probes, the longest 266.64 s. Cases 4 and 5 and the next boot's check passed at 96d0cb52a. #6665's step (`trial.sh run -c 3,2 -s 6`: no failed SSH probe, no ping gap of 1 s, the runaway alone killed) and #6648's proof that i915 gives way ride on its next run. Release cases. Trial boot of the head.
* U25 has not run on the remote desktop's keyring change (7ab610e77, 7644433c1, f1a591a31, `nix/rdp-server`, `nix/rdp-sessions`): round 7 ran on `5307583df`'s system, and the LENOVO half on `6b767654d`, both before it (#6639, #6690). `installed-rdp`'s new case `keyring` covers it in WSL's run; U25 runs again in QEMU at the head. The remote desktop is a release case. Rebuild of the NixOS system.
* U33 (make) and U28 (Rider's time zone) run again on the LENOVO after the install, since #6695 and #6697 reach it only then (#6690). Programs the owner uses. Install.
* [owed.md](owed.md): Codex's review of `225f84568c..e9fa873865` and 4c5fbb5dd, which the end's review of the whole diff from master takes in ([review-brief.md](review-brief.md) suggests `225f84568c` as its base); WSL's full suites since `225f84568c`; and the GNU root's whole native run on the LENOVO, cut on 20 December at 304 cases with loopdevprobe's ext2 and vfat cases failing, since fixed in 3be25d5a4, and left to the release by `release.sh -i` (3e8538c9e on master). No rebuild.
* Whether the review of 16 and 17 December took in the fix-up of 14 December, as the plan said it would ([review-brief.md](review-brief.md), [../fixups/2026-12-14-demo.md](../fixups/2026-12-14-demo.md)). If not, the end's review covers it, since it reads the whole diff from master. No rebuild.

## Waits for the owner

These hold nothing; they wait for the sitting at the end of the open work, or for the owner's own step.

* The remote desktop from the owner's clients (#6690, #6598): U26 by Jump Desktop and by Windows App at MAC's screen size, the Fn and Command keys, a reconnect by the LENOVO's Tailscale name, U37's sound heard on MAC, and U32 by the owner's hands. Of Microsoft's clients only Windows App 11.4.5 on MAC has run (#6383); Windows, iPhone and Android were not tried. No rebuild.
* Unity in the owner's session: the Editor from the Hub with `-force-vulkan` and its `Editor.log`, and the Hub's stop on the keyring (#6614, #6586). No rebuild.
* #6071: the remote desktop of Windows as a reference. No milestone; labelled `owner`. No rebuild.
* The remote Xfce settings in `~/.config/rdp-xfce` were not copied into `~/.config`, which the remote session reads since #6677: Thunar's, gtk-3.0's, pulse's, dconf's and xfce4's copies there are newer ([owner-apps.md](owner-apps.md), #6682). The owner's choice. No rebuild.
* `rach2-steam-launcher` stays first in the owner's profile, ahead of the system's Steam entry, until `nix-env -e rach2-steam-launcher` (#6678, #6689). The owner's profile. No rebuild.
* Portal 2's menu with Steam online has not been seen since the fix; offline runs end about 2 s after `SteamAPI_Init` (#6678, #6689). Needs the owner's sign-in. No rebuild.

## Small, in the first batch

* task/6632's rehearsal tool, `install.py` (f9d3329b9 to e92aadc47), is on no branch but its own: `dev-log/92-apps/lenovo-swap/` holds only `datacheck.py` and `swappart.sh`, and [review-brief.md](review-brief.md) said it would merge with #6632. Merge it or say in [lenovo-swap.md](lenovo-swap.md) that it stays out. No rebuild.
* `later/firefox-crash-dump` holds three commits on neither master nor the milestone (245a3aaba, cbb725252, b0f3f9ca9); its other two are on master as 41ccd8b6e and ac50fab5f. `later/kernel-stack-words` holds a25b1df74, a sentence for sched4's Readme. Decide each. No rebuild.
* 183 task branches on origin are not ancestors of the milestone; 30 hold subjects on neither master nor the milestone (6074, 6193, 6199, 6201 to 6203, 6206, 6328, 6341, 6363, 6407, 6478, 6490, 6496, 6497, 6506, 6541, 6584, 6586, 6616, 6621-ab, 6627, 6632, 6638-kusbd, 6639, 6665, 6673, 6682, 6698, 6699). The ones read were versions from before a rebase that renamed them, as task/6665's scan work is on the milestone as cd27bf528 and 4a7c83fd9. task/6621-ab's 391135010 builds the comparison kernel. `sweep.sh` removes the merged ones; the rest need reading before they go. No rebuild.
* `build/flow/lenovo` on MAC is no longer read by anything (#6622). Remove it. No rebuild.
* The proof of the team keys' install, that a key from outside Tailscale is refused on the LENOVO, has not been shown (#6622). No rebuild.
* `desktop.sh -p` rewrites the owner's `~/.config/xfce4/xfce4-screenshooter` ([owner-apps.md](owner-apps.md)). It should leave the owner's files alone. No rebuild.
* #6336: no card records whether the LENOVO's GRUB core has been written again since its images lost their comment lines. The release's install writes it; check its log. Install.
* [end-list.md](end-list.md)'s small items have not been read again since 17 December. Read them against the head in this batch. No rebuild.

## Left for later

Differences from Linux that hold nothing, and faults seen once and not seen again.

* #6599: three differences of reclaim from Linux's. Kernel.
* #6654: tmpfs keeps its pages while file pages are read back. Kernel.
* #6620: krtl8168 runs at ordinary priority, where Linux would run its thread at SCHED_FIFO 50. Kernel.
* #6605: hung-task reports name threads parked for a core dump. Kernel.
* #6597: PT_GNU_STACK is ignored, and there is no READ_IMPLIES_EXEC. Kernel.
* #6549: a FUSE unmount takes 74 to 149 ms, against Linux's under 3 ms. Kernel.
* #6589: zswap has no shrinker, no memory cgroup limits and no compaction. Kernel.
* #6584: what the memory work's research left out: Multi-Gen LRU, KSM, compaction, NUMA balancing, more codecs, hibernation and remote swap. Kernel.
* #6613: holds of the big lock in reclaim over 16 ms remain on the testing host, each after as long a stretch without a tick, while the host had stopped the processor waited for ([reclaim-lock.md](reclaim-lock.md)). None.
* #6617: once, an i686 writer sat 6 minutes in D state in `bcache_wait_unheld` while the guest had no free frames. It came before the fix and has not been seen since. Kernel.
* Hyper-V's stands of every guest on the testing host ([host-stand.md](host-stand.md), #6692; the testing skill on master since 82971473b). Three of round 7's SSH probes over 3 s, 6.42, 9.56 and 17.55 s, fell in such stands (#6639). None.
* #6639: once, at `1687f4b54`, the period that ends Mousepad's line was lost, with no stand of the host then and no probe over 0.6 s. Not traced: QEMU's queue of 16 keyboard events or a hold in the guest. Trace it if it comes again. Kernel or none.
* From #6690, seen and not filed: Rider's New Solution dialog is too narrow; Zoom's output slider reads 0; OBS skipped 8.5% and 4.6% of its frames at the start; wlan0 reads DORMANT while it carries traffic; VS Code's calls to git take 180 to 830 ms through the GNU root. Kernel, NixOS system or none.
* mpv takes SIGSEGV at its exit from FFmpeg's v4l2 demuxer ([upstream.md](upstream.md)). None.
* [menu-starts.md](menu-starts.md): LibreOffice draws its light look under the dark theme; Mousepad's first start once took 30 s; the remote desktop's Power and Wi-Fi windows show their designed refusals. NixOS system or none.
* [owner-apps.md](owner-apps.md): programs of the GNU root in bwrap see other accounts as nobody; Unity Hub's own `.desktop` file names a fixed store path. GNU root or NixOS system.
* [install-proof.md](install-proof.md), #6690: xfsettingsd was killed for a bad read at a run's teardown, once in each, after the run had ended the session's bus before it, which a logout does not do. None.
* #6571: a rename over an existing file still writes at once; Steam's case is not traced. Kernel.
* #6541: the cause of the accounts case's hang was not found. None until seen again.
* #6511: d3d11 died once. None until seen again.
* #6698: 397 names were left out of the commands list. NixOS system.
* Doubts carried from [end-list.md](end-list.md), each seen once: #6335 and #6344 (a change of the system takes 2.5 to 2.8 times Linux's time), #6201, #6294, #6300, #6308 and #6283. None until seen again.
* [upstream.md](upstream.md) holds 66 entries. Those since [end-list.md](end-list.md): Unity URP's bands, uutils' mkdir, the GTK keymap, labwc's locked pointer, xfce4-panel's tray token, Rider's first form, the .NET packs, Portal 2 under SDL's Wayland, the FHS time zone, FFmpeg's v4l2 and logind's stop delay. Each is worked around or harmless here. None.

## Settled since end-list.md

* The cards of the steps that waited for the LENOVO are closed: the visit's (#6068 to #6254), #6228, #6209, #6208, #6347, #6282, #6213, #6338, #6337, #6345, and the doubts #6201, #6294, #6300, #6308, #6283 and #6203.
* #6084, #6091 and #6092, the CS2 cards, were closed as not planned on the owner's word.
* #6076: the test bed's disks were copied and releases have run with them.
* The GNU root's Tailscale package, `/etc/e2fsck.conf` and the `bootctl image` stub: installs have run since.
* `mmnotify_hosttest` and `thp64_hosttest`: repaired with #6636.
* `man/programs.md`: c342dc620.
* Case 2's early kill: #6693.
* #6590's step 9: ran in the fresh install, all 19 lines of installcheck.
* `/data`'s `e2fsck` after the power cut: status 0.
* The post on #6586 that asked its reader to run a program is gone.
