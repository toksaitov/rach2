# What milestone 92 leaves open, for the end's first batch

Card #6346 made this list at `a82fc0d78` on `milestone/92-apps` and brought it up to `2590bcb3e`, where #6342 merged. It draws on the 316 issues of GitHub milestone 30 and their comments, the 689 commits from `origin/master`, the files of `dev-log/92-apps/` and the remote branches. A point that a later card or commit settled is left out of the four parts and named under [Settled](#settled), with the commit. The list says where the milestone stands. It judges no code; that is the review's.

## Holds the release

* The steps that wait for the LENOVO, in `lenovo-visit.md`'s order: #6068 with #6075 to #6077, #6110 with #6144, #6073, #6074 with #6096, #6104 with #6186, #6220, #6248, #6232, #6258, #6250, #6252 and #6254. Outside the visit: #6228 within the release, #6209 and #6084.
* #6076: the release refuses to start until the test bed's four disks are in `/Volumes/storage/rach2-bed`, on MAC's 1 TB disk, from where it copies them to the LENOVO (4b52dff18 on master). That copy was tried with stand-ins only (#6204, #6260).
* #6208: round 2 of the user test in QEMU runs at dff0bbd96. It holds the reruns of U5, U8 and U9 for #6332, #6338 and #6333, and the files saved before a shutdown after the ext2 repairs.
* #6347: at each login and log out the console's text shows for about half a second between the login window and the desktop. Open, from round 2.
* #6209: the user test on the LENOVO has not run. It is also the first run of the LENOVO half of the user test's `prepare.sh` (#6267, #6300), whose system is built into the trial's own root image, since a one-boot trial cannot switch (#6378), and of VLC's output with a GPU (#6303). Its U17, Minecraft's demo without an account, with the saved world and the frame rate, holds the release with it.
* #6282, #6213, #6338: the plan's hold names Microsoft's clients. The only run with one is #6383's: Windows App 11.4.5 on MAC showed the LENOVO's desktop over TCP, by the GPU's AVC420 at `282e524e52`, for 50 s and 668 pictures until it was closed. The owner's try after the user test (U8) is the next.
* #6337: the encoder's passes that sharpen a still picture were not tried on the GPU's encoder, since VA-API does not start under WSL. #6258 on the LENOVO is their first run.
* #6345: the rehearsal of writing the demo system's copy back to a disk, on MAC in QEMU, has not run. Doubt: it guards the owner's demo system, and the plan names it nowhere.
* #6335, #6344: a change of the system that adds one program takes 127 to 135 s at the head on a busy host. On a quiet disk that is 2.5 to 2.8 times Linux's time, where the cards asked for about a minute or twice Linux's. Doubt: the switch works; its slowness was the user test's fault in U3.
* #6201: once, after a restart of the guest, the first login at the window did not finish in 5 minutes; the second worked at once. Not traced. Doubt: seen once.
* #6294: once, Steam's second updater window was never drawn after Xwayland had restarted, and the screen stayed empty for 9 minutes. 13 tries did not repeat it. Doubt: seen once.
* #6300: once, a title typed in Impress came out with its letters out of order, "S lide tofhe test". 16 more tries were right. Doubt: seen once.
* #6308: once in 20 runs an rmdir took 1844 ms and another process's `stat` waited as long. 18 more rounds with each slow rmdir's flushes logged did not show it. Doubt: seen once.
* #6283: over the poor line of `rdp-results.md` one letter took 4.4 s and one 1.6 s, and a clean run of the Xfce video had a gap of 5.88 s. None was traced. Doubt: each was seen once, and the remote desktop over TCP holds the release.

## Forces a rebuild or a new install

* #6035, #6048: the GNU root's Tailscale package (1e04f2e740) is in no GNU root image yet; that image was never built.
* #6193, #6328: recovery's and the GNU root's `/etc/e2fsck.conf` (9c1f4ed4d, c64334e91) and `rach2-recover`'s advice of `e2fsck -f -y` (aec9f24ac) reach the LENOVO only with a new recovery system and GNU root.
* #6204: a Debian download that goes silent is now given up and tried again, so every machine builds the Debian layers once more.
* #6336: GRUB's images were made again without the configurations' comment lines (711c80d76, 9eb617f76). An installed disk keeps its old core, and its ``Unknown command `#'`` lines before the menu, until the core is written again.
* #6193, #6228: the LENOVO's installed GRUB stub predates root images, so `bootctl image` and `bootctl generation` refuse there until this milestone's boot partition is installed. The release's last step (16734e8dd on master) installs it.

## Small, in the first batch

* Remote branches of 61 closed cards of this milestone remain on origin, with `land/6321`, `land/6341` and `later/6314-dir-names`. Their work is on the milestone under other hashes or was replaced there; `git cherry` with the subjects shows none missing.
* #6069: `/Volumes/storage/nix-cache-proof` on MAC, a scratch copy to remove by hand.
* #6201, #6202: the Nix roots `build/nix/t6201-apps` (26.5 GiB, loop m) and `build/nix/t6202-apps` (10.3 GiB, loop d) were kept until their tasks closed, and both are closed.
* #6191, #6199, #6203: the payloads `build/nix/6191`, `build/nix/6199` and `build/runs/6203/lenovo` of the testing copy. `build/nix/6194` stays until #6232, and #6318's one payload and rehearsal disk until the visit.
* #6324, #6328, #6341: `build/tmp/6324` (844 MiB), `build/tmp/6328-eight` and the worktrees `task-6341` and `task-6341-saves` in loop m's clone.

## Left for later

* #6071, #6084 with #6091 and #6092: open, for the owner's sign-ins. By the plan they hold nothing and move to the milestone that ends with the final sitting, with the real tailnet, the phone's remote desktop, the programs' sign-ins and agreements, the Unity Editor and Counter-Strike 2 (`user-test.md`). Minecraft's demo needs no account and is no part of them: U17 of the user test on the LENOVO plays it, with its saved world and its frame rate, and holds the release.
* #6203: the remote desktop's comparison with Windows' targets waits for Windows' figures (#6071). `rdp/measure` was not tried on Windows or MAC.
* #6348: a change of the system still sends about 4,000 flushes, against Linux's 27. Some 720 are removals of Nix's lock files by unlink, which can share only with a proof for every block that the device never had the name, which the cache does not keep; some 830 are creates and mkdirs that grow a directory behind a pointer block, written at once, since a pointer block's rules do not wait for a directory's entries.
* #6334: starting a container takes 5.4 s, waiting for containerd's and dockerd's own syncs at nearly three flushes each, and the first login takes 4.2 s.
* #6340, #6341: a rename over a file takes 1.44 times the flushes it took before the power-cut repairs, and a save with fsync 1.18 times. Sharing them across renames needs orders the cache does not keep.
* #6317: 2,000 package derivations take four flushes each where master takes two. A third slower on the installed system is reckoned from the count, not measured.
* #6308, #6321: small files are not within twice Linux's time. Each unlink and rmdir of a name the device has writes its directory block; the dirty limit is a share of the cache where Linux takes one of memory, with three stalls of about 5 s; and the order's lists cost processor time.
* #6344: the rest of a switch's kernel time: scans of the whole mount table for each mount, about 3.5 s, and virtio-blk's submit with interrupts off inside the queue's lock, about 1.6 s.
* #6319: `lint.py` assumes 4 KiB blocks and does not read what a pointer block names.
* #6328: e2fsck 1.47.4 does not find a loop of directories that no path from the root reaches, which only damage leaves; such a volume stays read-only for a person (`upstream.md`).
* #6327: ext2 volumes of 1 KiB and 2 KiB blocks mount read-only, since the cache writes 4 KiB buffers.
* #6099: the seven differences from Linux its closing comment lists, among them user and PID namespaces that nest 7 deep where Linux allows 32.
* #6098: no `open_tree_attr`, idmapped mounts, `MOVE_MOUNT_BENEATH` or `MOVE_MOUNT_SET_GROUP`; every proc mount has device 6; sysfs shows the reader's network namespace; registered `/proc/PID` files are not listed.
* #6314: `/proc/PID/cwd` keeps the path of the `chdir` after a directory above it is renamed.
* #6358: under `/proc/PID`, descriptors 64 apart share the inode of their `fd` link and of their `fdinfo` record, where Linux gives each its own. Numbers above 32 bits would break a 32-bit program's readdir and stat without large-file support, so a fix takes 32-bit numbers handed out as used, as Linux's `get_next_ino` does.
* #6108, `docker-results.md`: the eight differences of its list, from `ip netns` to `ss`, and STP, VLANs, `brctl`'s ioctls and the missing `RTM_DELLINK` notice.
* #6372: `docker pull`, `docker build` and pip ask for no space first, and `nix profile` and `nixos-rebuild` only through `rach2-profile`. Docker and pip name no size before they download, the final plan asks nothing of them, and rach2-containers(8) says what room to keep.
* #6235: FUSE's POLL and IOCTL never reach the daemon.
* #6379: FUSE's splice to and from `/dev/fuse` copies each message through the kernel's buffer, where Linux moves a reply's pages from the pipe. It works and costs only time (`rach2/sys/fs/fuse/device.c`).
* #6205: no overlay over a virtiofs share, and a writable shared mapping on FUSE waits for writeback.
* #6196, #6238: the proof of two accounts' guests on one store, `accounts.sh`, is no case of the suite: root runs it by hand on x86-64, and its accounts are bare user ids with no login. The collector's wait for the last guest is shown from one account. The end review's finding 43 (#6376) asks for a case of collection and the last root's release with guests of two accounts: a second account's guest needs root or `newuidmap`, and no account of the testing host has either, so no case of the suite can start one. The final plan asks only that test guests share one store, which `store.sh` proves.
* #6102: `snd_sml`, the end of the last small segment, starts at 0 where Linux starts it at the connection's first sequence number, so a small write may wait for one acknowledgement when the data in flight crosses number 0.
* #6412: a processor other than the boot one that a device's interrupt wakes from a stopped tick makes no pass of the clock, so the tick count it reads, which TCP's stamps and deadlines take (`TCP_NOW`), is as old as the last pass, until the boot processor, an interrupt between ticks or its own second tick makes one (`timer_pass_late` in `rach2/kernel.c`). Linux brings jiffies up to date on each interrupt that ends a stopped tick (`tick_nohz_irq_enter`, kernel/time/tick-sched.c). In QEMU a server on processor 1, which took virtio-net's receive interrupts, read the coarse clock some 50 ms further behind the fine one in 12 of 26 answers than in the rest, with the boot processor idle, and a deadline armed then comes that much early. No timeout was counted.
* #6211: FUSE over io_uring, writeback and passthrough hold nothing by the owner's decision, and the card's comparison with Linux and libfuse inventory did not run. The end review's finding 44 (#6376) asks for a target that runs the inventory's applicable cases; the final plan asks for no inventory, so the target waits with the comparison.
* #6131: the proof of libfuse 2 and 3, fusermount3 and sshfs ran from a scratch root that is not in the tree.
* #6292: an old AppImage that loads the system's `libfuse.so.2` does not mount, since nixpkgs dropped FUSE 2.
* #6172: sound is OSS, so `/sys/class/sound` has no ALSA `controlC0`.
* #6325: the kernel does not read the options of an IPv4 reply.
* #6379: a UDP or raw send that a full driver queue loses returns its length with `IP_RECVERR` or `IPV6_RECVERR` set too, where Linux fails it with `ENOBUFS` (`dgram_sent` in `rach2/sys/syscall_net.c`, send(2)).
* #6213: the remote desktop over UDP stays off until a Microsoft client has tried it, and two users at once holds nothing.
* #6282: AVC444's and AVC420's last columns are slightly off at a width of 1366, within tolerance, and `avc444v2-width.patch` goes with FreeRDP's next release.
* #6383: every client that offers H.264 gets AVC420, so AVC444v2, which gives coloured text its full sharpness, is left for the clients that take it. Of Windows App 11.4.5 on MAC, the manager's recording of `e9edab1f91` showed AVC444v2 commands whose lengths, LC bits and regions are as MS-RDPEGFX specifies (`rdp-results.md`), and with libx264's short SPS the app gave VideoToolbox one sample of 104,834 bytes for an IDR of 86,207. That the app joins a frame's two pictures into one sample, which VideoToolbox refuses, is inferred from those sizes; the sample's bytes were not kept.
* #6383: at a constant bit rate, intel-vaapi-driver 2.4.1 codes again inside the one call, a quantizer step finer each time until it reaches the finest, a picture too small for its buffer model, as a nearly still desktop gives, and prints `Unrepairable overflow!` once for each open of the encoder. Read from `gen6_mfc_common.c` and `gen75_mfc.c`, not measured. `rdp-encodebench -b` on a still source against a moving one would show whether the passes make pictures late; if they do, the driver's VBR mode caps the buffer without them, and needs FFmpeg's `sei` without `timing` too.
* #6412: in a remote desktop connection's first 20 s the picture shifts its shade faintly every four seconds or so, very likely since `encoder_rate()` (`rdp/vaapi/encoder.c`) opens VA-API's encoder again at each step of the rate, and `rdp-measure type` then counts a letter as some 250 ms late, since it compares the first picture with the one at rest (`answer_read()` in `rdp/measure/work.c`). Every letter was whole in the first picture. Neither is repaired in this milestone.
* #6367: the private Xfce desktop has no recording source for the client's microphone, which reaches only the memory desktop; the final plan does not ask for it.
* #6337: during heavy traffic over the poor line a few letters took 350 to 520 ms while TCP recovered.
* #6390: the remote desktop on the LENOVO shows some 20 pictures a second of a scrolled page at 2992x1692, where 30 were the aim, and 28.6 at 1496x846 (`rdp/Readme.md`). The way to 30 at the full size is the private session's labwc on GLES2 on the render node, captured by DMA-BUF and converted by the GPU, which takes the conversion and the upload off the CPU: the LENOVO's own desktop at 1366x768 was converted that way in 1.5 ms. That path must live through a reset of the chip, which the LENOVO's own desktop had during that run.
* #6331: VS Code's maximized window comes back narrow after a change of focus, Code's own fault; a labwc that keeps the size it set was not tried.
* #6285: the GNU root's Debian panel under labwc 0.8.3 was not tried for the dock's keyboard fault.
* #6329: the repeated power-off was not tried on the LENOVO, where it acts only when ACPICA's write fails.
* #6069, #6289: no client on MAC's network installed from MAC's server, the cache's own listings were not tried, and Rach2 has no package of its own in the cache.
* #6192, #6309: a nine-minute `nix profile upgrade` stall and one `Truncated tar archive detected` were not traced. A stalled download is now given up after 30 s (0faaebbe5) and asked for again (c0e9411e8).
* #6342: a QEMU started outside `tests/run`, by `make` or by hand, still runs its main loop on io_uring and may outlast a machine's power-off (`tools/etude/Readme.md`, `upstream.md`).
* #6200: the guest's stalls of 1 to 11 s on WSL lie below WSL, and `wtype`'s Return and Escape reach no program of the desktop.
* #6413: Rach2 has no tail loss probe, so a loopback connection whose guest the host stopped counts a retransmission timeout and sets its window to one segment, where Linux sends a probe; and in the same stalls of the host Rach2's guests' clocks woke 150 ms or more late three times as often as Linux's (`loopback-timeouts.md`).
* #6070: Zoom, OBS, the browsers and the games stay on the GNU root; no task brings them to the new system.
* `upstream.md`: the 35 faults of other projects, with what Rach2 works around, among them autologin's keyring prompt that leaves Claude Desktop blank (#6110), the RDP drives' race window and Prism's first-start language.
* #6366: the rule walk of a route for traffic this machine sends has no source, so a rule `from PREFIX` never chooses the table for a socket bound to an address in the prefix, where Linux's walk takes the bound address; the walk for forwarded traffic has its source.
* #6366: a send whose rule or route is unreachable, prohibit or blackhole fails with `ENETUNREACH` in both families, where Linux gives each its own error, `EACCES` for prohibit and `EINVAL` for blackhole among them. An IPv4 socket bound to a card goes on its link past such a result, as Linux's `ip_route_output_key_hash_rcu` does.
* #6366: ICMP errors of each family leave from one credit for the whole machine, a burst of six and then one a second, so a network namespace that spends it delays the errors of every other; Linux keeps a credit for each peer in each namespace.
* #6391: an io_uring entry's buffer, iovec or timeout's timespec is read as the entry runs, so a bad one ends no batch, where Linux 6.10 and later read them in the prep and end the batch there (`rach2/sys/io/uring/Readme.md`). An FSYNC entry with an offset or a length is refused with `EINVAL`, where Linux syncs that range.
* #6403: a release registers and verifies the store with the new system's own Nix, reached through the system's `sw` link, so a damaged `sw` link, or a damaged path of that Nix or of a library it loads, stops each release at the check with nothing changed, until a person removes the path (`tools/flow/nixstage.sh`). A system that lost its init is noted as damaged and copied anew.
* #6407: a crash of Firefox leaves no usable dump. Its crash helper refuses each content process, since `prctl` has no `PR_SET_PTRACER`; Breakpad cannot list the threads of the main process, since the older `getdents`, 78 on x86-64 and 141 on i686, is missing; and the user who made a user namespace may not trace a process in it, so a content process's dump would have no threads. The branch `later/firefox-crash-dump` has all three, 245a3aaba and cbb725252, with which both kinds of crash left a dump, and b0f3f9ca9 with two rows of `nsmusl` for what stays refused, which have not run. It changes who may look into another process, so it needs a review of its own.

## Settled

* #6098: `/proc/PID/environ` and `cmdline` are read whole, 6a101f0e6.
* #6103: udev's and logind's access lists work on devfs's device nodes too, which keep an access ACL until their removal, 86c8aff53.
* #6190, #6193: activation leaves `/dev` to the kernel, 3e58c3c47.
* #6294: a bind's making, move and unmount log nothing, 28bb37f6e.
* #6297: Thunar's Home and Recent icons draw in colour, 389767441.
* #6287: the release's stage gives the image the installed root's zone, `set_zone` in `tools/flow/nixstage.sh`, 16734e8dd on master.
* #6316: `user-test.md` has no workaround for the serial login.
* #6259, #6266: the remote desktop's three account cases passed at 8cccc5f376, as `rdp/Readme.md` says.
* #6190: DHCP, left out by c679e9c2a, runs in the console system, 8b92c4167.
* #6314: directories of `*at()` calls are named from the name cache, 8ef748fa3.
* #6320: a file whose table block reached the disk ahead of its data, seen on master, is closed by the order's repairs, 15c7d3fd6 and 2a6635e77, whose 49 judged runs refuse bytes that are not a file's own.
* #6324: recovery's `e2fsck -p` mends two names and a high attribute count, c64334e91, and `rach2-recover` names `-f -y`, aec9f24ac.
* #6320, #6324: what the kernel's check keeps for e2fsck after an unclean stop is mended by the next restart, which passes once through recovery's `e2fsck -p`, 5a166fea5 (#6350); the starts after it have no check.
* #6329: a power-off that QEMU outlasts is asked again every 10 s, 7240a80ca.
* #6342: every case and machine that `etude` starts runs QEMU's main loop on epoll, 5b818203e, and no machine was left standing in 42,667 boots, where 6 of 25,903 were before.
* #6343: an fsync shares its last flush with the end of the call, ff577a171, and a second order on a block takes the later count, c3faa3c58, without which a rename into a new directory lost the old name's removal at a cut. Its power-cut cases passed with both, and two host rows fail with either half of c3faa3c58 taken out.
* #6348: a rename to a free name of the same directory, as update-mime-database's thousand in a change of the system, leaves the old name's removal in the cache when the device never had the old name, 103c6fb89, and a write that finds the devices' shared list of unflushed writes full takes an entry of the device that holds the most, b1c5662b3. m counted the change's flushes at 3,998 and 4,071, where they were 7,345 and 10,689. Its power-cut cases passed on both architectures.
* #6315: `ext2cut` runs under KVM in WSL's full run, 70de4af35.
* #6102: the TCP rows that rest on a small write going out at once set TCP_NODELAY, e28d69659. Run alone, they pass; without the option 11 of their checks fail.
* #6196, #6238: guests of two accounts ran at once on one store and one tree, and the host refused each the other account's files, 1a279fefe.
* `task/6074`, `task/6102` and `task/6203`: the commits found on no milestone subject are there under others, `rdp/vaapi/` and the Tailscale copy of 16 MiB among them.
