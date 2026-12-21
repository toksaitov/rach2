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
  * Settled by #6711: it did. #6362, #6364 and #6373 carry that review's findings on the fix-up's files, `klog_boot_progress_end` and the login window, session and Wi-Fi window of `vendor/gnu/desktop/`, and master took their fixes on 17 December (6c91cd64e, 275b04c39, d1562a1b0, 0550359e4, 564c63059). The end's review needs no base earlier than `225f84568c` for it; [review-brief.md](review-brief.md) gives the range.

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
  * Done by #6709: install.py's ten commits and run 13's record are on the milestone as 64ff35af3 to 1b7521554, the record under [lenovo-swap.md](lenovo-swap.md)'s new section after the carve on the LENOVO. 24a821f13 has datacheck.py and [lenovo-install.md](lenovo-install.md) name install.py beside them, where they named task/6632's branch. task/6632 can go.
* `later/firefox-crash-dump` holds three commits on neither master nor the milestone (245a3aaba, cbb725252, b0f3f9ca9); its other two are on master as 41ccd8b6e and ac50fab5f. `later/kernel-stack-words` holds a25b1df74, a sentence for sched4's Readme. Decide each. No rebuild.
  * `later/kernel-stack-words`, done by #6709: a25b1df74 is on the milestone as 5c1730fe5. Its sentence still describes `schedsmpmusl`, which judges each span by the run queues' `clock_task` since 1033be6f0. The branch can go.
  * `later/firefox-crash-dump` stays out of this release, unmerged. #6407 left it out on purpose. cbb725252 lets the maker of a user namespace trace and read the processes in it, a change of who may look into another process, which needs a review of its own ([end-list.md](end-list.md)). b0f3f9ca9's two rows of `nsmusl` for what stays refused have never run. A crash dump is needed by no release case and by no program the owner uses. The branch stays for that later work; task/6407 holds two of its three commits and can go.
* 183 task branches on origin are not ancestors of the milestone; 30 hold subjects on neither master nor the milestone (6074, 6193, 6199, 6201 to 6203, 6206, 6328, 6341, 6363, 6407, 6478, 6490, 6496, 6497, 6506, 6541, 6584, 6586, 6616, 6621-ab, 6627, 6632, 6638-kusbd, 6639, 6665, 6673, 6682, 6698, 6699). The ones read were versions from before a rebase that renamed them, as task/6665's scan work is on the milestone as cd27bf528 and 4a7c83fd9. task/6621-ab's 391135010 builds the comparison kernel. `sweep.sh` removes the merged ones; the rest need reading before they go. No rebuild.
  * Read by #6709 at `d5ba64f3f`, as the table says. Each branch's commits whose subjects are on neither master nor the milestone were looked for at the head by their added lines, their identifiers and their cards' last comments. Only task/6632 held work this milestone lacked, now merged; task/6490 holds the one change still owed. The rest can go, task/6490 and `later/firefox-crash-dump` excepted.

| Branch | Outcome | Where, or why |
|---|---|---|
| 6074, 6203 | landed | The four commits of the desktop's capture and encoding (fcc15b480, c1ae607a8, 2c18b84cd, e05b92e1e) are 740e59933, df8f5a653 and those after them; nine tenths and more of their lines are at the head. |
| 6193 | landed | c529fc4bf's times of the generations check under TCG are in `nix/Readme.md`. |
| 6199 | landed | ab3f85966's `open_cut` slot is in nsfs's operations. |
| 6201 | obsolete | Its own IP_RECVERR queue, a825aeac4, taken back in ab237484d for the milestone's, f5d191e5d. |
| 6202 | obsolete | The same IP_RECVERR of its own (aa3ebf286, 6611a2d74, a63e402bd), left out at the merge, as the card's last comment says. fd51e3f3b's three stubs are in `syscall_hosttest.c`. |
| 6206 | landed | Versions from before a rebase of the release's step for the new system: 16734e8dd, 01d79a2b6, 8d14bed89 and the commits beside them. |
| 6328 | landed | The rename cases, 04602868b; ext2cut's `check.py` has the movein, nested and damage-below volumes. |
| 6341 | landed | 696edd6a3's rule, that a rename over a file may leave its source's removal in the cache, is in `name_unwritten` in a later form. |
| 6363 | obsolete | Its seven repairs were made again on task/6358, which merged: `IORING_SETUP_SUBMIT_ALL`, `/proc/devices`' own inode and the four backings that report `POLLPRI` are at the head. |
| 6407 | kept out | 245a3aaba and cbb725252, the crash dump's, as `later/firefox-crash-dump` above. |
| 6478 | obsolete | 68f85801d's wait in init was not taken; #6481's repair, 852c5614b, merged in its place. |
| 6490 | owed | 3063f2319 applies `vendor/hostap`'s patch in the GNU root's port of wpa_supplicant. It has never been built and goes in with the GNU root's next rebuild, which this release does not make. The branch is its only copy. |
| 6496 | obsolete | 4957a887b's count of the deepest use of a kernel stack, taken out again in dc72e71f4 and left out by the card. f10eb4d09's sentence is 9f64371e5. |
| 6497 | obsolete | The four commits the manager set aside (b1e157ba9, 9cce09ad6, 15b7ace4b, 48c068d69). c8b6685c0, 99dcf9b8c and 47fe4cbf1 fixed the fault, the last one's cap of four rounds in place of b1e157ba9. |
| 6506 | landed | 20b3acf9c is 92304a984, with the row of `ia32.md` that 8d8051b8a held back. |
| 6541 | landed | 77b8ad9c2 is edd72d28b and e6317a74a. |
| 6584 | landed | Versions from before a rebase, d54d3b54b, b385f9140 and the commits beside them. b7b8c796b's lockup panics were taken out again by 03be1e298. |
| 6586 | landed | f091edfff and bb892b82d. |
| 6616 | landed | 6cad5b98c's steal time in `mem_lock`'s rows, and the stubs of 9a8ed3de1, f0d3fddb6 and cdacd5e07, are at the head. |
| 6621-ab | obsolete | 391135010 built the comparison kernel without kusbd for the LENOVO's step, which has run. |
| 6627 | landed | 82b9d677b and 825cc0c30, as 48243eaa7 and the commits before it. |
| 6632 | merged | By #6709, as the first item says. |
| 6638-kusbd | landed | dbcdfc657's count of the stall load's windows is `window_record` in `stall_scenario.c`, its limit raised to 24 since. |
| 6639 | obsolete | 49df8309a's change of U23's expected kill; 60f15cb17 rewrote the same line for the `swap` rule. |
| 6665 | landed | cc927f653, 1ea07b2f9 and 80a20f4e0 are cd27bf528 and 4a7c83fd9. |
| 6673 | landed | bc1b4d516 is cefb6c7e2. |
| 6682 | landed | 86eea7402 and 6d22b7d58. |
| 6698 | landed | e04fd399a's line is in [owner-apps.md](owner-apps.md). |
| 6699 | obsolete | Its own modules, 1fbacedff and 09f01ec11, gave way to 5b91f170f's `nix/apps/tools`, which has the same programs. |

* `build/flow/lenovo` on MAC is no longer read by anything (#6622). Remove it. No rebuild.
  * Left to the manager by #6709: it is on MAC.
* The proof of the team keys' install, that a key from outside Tailscale is refused on the LENOVO, has not been shown (#6622). No rebuild.
  * Left to the manager by #6709: it needs the LENOVO.
* `desktop.sh -p` rewrites the owner's `~/.config/xfce4/xfce4-screenshooter` ([owner-apps.md](owner-apps.md)). It should leave the owner's files alone. No rebuild.
  * Done by #6709 in f213c0fad. xfce4-screenshooter reads its settings at its start and writes them back at its exit (`src/main.c`, 248 and 331), with the run's folder among them. `-p` now runs it with `XDG_CONFIG_HOME`, `XDG_DATA_HOME`, `XDG_CACHE_HOME` and `XDG_STATE_HOME` in a scratch directory under `/run`, which holds a copy of the account's settings made as the account, and removes it at the exit.
  * Proof in QEMU on 21 December, on the installed system and kernel built from the task's tree on `d5ba64f3f`, with no seat, with a desktop of `test` drawn by pixman and settings of three lines dated 1 January in `test`'s home. The milestone's `-p` kept a 1280x720 picture and rewrote the settings, nine lines with a new time, and made `~/.cache` and `~/.local/share`. The new `-p` kept the same picture, and the settings kept their bytes and time; nothing in `test`'s home was newer than the picture's start, with the settings there and without them, and no scratch directory was left. The run then ended with status 0.
* #6336: no card records whether the LENOVO's GRUB core has been written again since its images lost their comment lines. The release's install writes it; check its log. Install.
  * Left to the manager by #6709: the log is the release's install on the LENOVO.
* [end-list.md](end-list.md)'s small items have not been read again since 17 December. Read them against the head in this batch. No rebuild.
  * Read by #6709, each against the head and the machines this account can read:
    * The remote branches of closed cards: `land/6321`, `land/6341` and `later/6314-dir-names` hold no subject missing from master or the milestone, and can go. The other task branches are the item above.
    * #6069, `/Volumes/storage/nix-cache-proof` on MAC: still open, for the manager on MAC.
    * #6201, #6202: `build/nix/t6202-apps` is gone from loop d's clone, toksaitov-d's. `build/nix/t6201-apps` in loop m's: still open, for the manager; this account cannot read that clone.
    * #6191, #6199, #6203, the payloads in the testing copy, and #6324, #6328, #6341, the scratch and worktrees in loop m's clone: still open, for the manager; this account cannot read either.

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

## The end review's findings

* 1, a drain's queued commands failed after five seconds without a port reset (#6713): confirmed and fixed. `ahci_queued_lost` only stopped and started the engine, which ends no queued command, and then gave back every request and its buffer, so the device could still finish one through freed memory. The drain now ends them through `ahci_queued_reset`, which resets the port with COMRESET first, as libata resets a link whose command timed out. `ahci_hosttest`'s drain row checks the reset and that the polled command then runs with none in flight; the row fails on the driver without the fix.
* 12, `diskcmd.c` named `ahci_build_command` as where the AHCI driver judges a command (#6713): confirmed and fixed. It names `ahci_build_slot`, which builds every command the driver sends, queued or not.
* 3, `mem_oom_dying_in` read `mm->oom_next` of a space `oom_space_dying` could have freed (#6715): confirmed and fixed. With the reap refused by the regions' lock, `oom_space_dying` puts its use of the space and runs `mm_reap`, whose file release can sleep; the switch lets the big lock go (`sched.c`, `bkl_drop`), the space's last user can then free it, `mem_oom_freed` takes it off the list and `mm_put` frees the record, and the walk went on through the freed `oom_next`. The walk now holds the record across the call, and starts again from the list's head when the space left the list meanwhile, since a victim's space goes on the list once (`oom_victim` is never cleared).
* 8, swapoff answered EIO for a page unmapped or reaped during its read (#6715): confirmed and fixed. `swap_fault` lets the regions' lock go across `swap_read`, then finds no region or a changed entry and returns -1; the retry in `vm_resolve_forced` met no region, or a reaped space, and returned 0 with neither `frame_refused` nor `bus_fault`, which `paging_swap_unuse` answered with EIO. With no region the retry also went to `grow_fault`, which could grow a stack into the hole. `swap_unuse_page` now resolves only while the entry still names the area, as Linux's `unuse_pte` passes over an entry that changed, EIO comes only with `bus_fault`, and any other failure passes the page over for the next pass, which ends in EBUSY after 64 as before.
* No check ran for 3 and 8, as the Testing section of `AGENTS.md` says for the end's fixes: both kernels link, and the memory suite's OOM cases and `swapvmamusl`'s swapoff in the end's run are their proof. Neither path has a host test, and each needs a file release that sleeps, or an unmap, inside a window of the kernel's.
* 6, a swap file was taken on a read-only mount and did not hold off a remount read-only (#6717): confirmed and fixed. `take_file` reserved the file with `fd_ofd_access`'s executable kind, which checks no read-only flag, and `fd_mount_readonly_begin` counted only writers, so `swapon` took a file on a read-only ext2 mount and `mount -o remount,ro` went on under an active one while swap wrote its blocks. `swapon` now takes a swap reservation, an executable one that also counts as a writer of its mount (`access_writes`), as Linux's swapon opens its file for writing: EROFS through a mount that is read-only or that a remount is making so, and EBUSY for a remount read-only of its mount or its base while the area is on, both under `ofd_lock`, so that neither passes the other. [swapon(2)](../../man/man2/swapon.2), [mount(2)](../../man/man2/mount.2) and the swap section of `rach2/sys/mm/Readme.md` say so. A file system that goes read-only by itself on a failed write still takes swap's writes, as Linux's does.
* 9, `rdp/server/connection.c` wiped the delegated password with `memset` (#6717): confirmed for the copy on the stack in `attach`, `q.password`, which nothing reads after its wipe, so -O2 may drop it. The copies in `c` go back to FreeRDP, which the compiler cannot see through, but every wipe of a secret in the file is now `explicit_bzero`, as `login.c`'s are: the password in `c` and in FreeRDP's identity and settings, the NTLM request and rdpd's answer with the base key, and the private key's PEM, whose wipe at the end of `main` came just before its `free` and could be dropped the same way.
* 10, memory-pressure failed a login that took over forty times its unloaded baseline (#6717): confirmed and fixed. The bound judged the clock, which the Testing section of `AGENTS.md` forbids, and a stand of Hyper-V could fail it. Each login's time, the unloaded longest and the longest are still printed, and [tests/kvm/Readme.md](../../tests/kvm/Readme.md) says they are not judged.
* 11, stale prose of swap (#6717): confirmed and fixed. [process_mrelease(2)](../../man/man2/process_mrelease.2) said that swap takes no page of memory files; it now gives the reason `rach2/sys/mm/Readme.md` gives, that swap takes them only while an area is on. `zswap_write`'s comment in `rach2/sys/proc/controllers/memory.c` said there was no zswap; it now says that a group is charged no page in it.
* No check ran for 6, 9, 10 and 11, as the Testing section of `AGENTS.md` says for the end's fixes. Both kernels link, `connection.c` compiles with the RDP build's flags, and `fd_hosttest`'s new swap rows, which fail on the kernel without the fix, compile and run in the preparation's host tests; the mempressure cases in the end's run prove 10.
