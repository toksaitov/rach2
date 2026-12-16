# One visit to the Lenovo

Start and end on the owner's demo system, the GNU release with the fix-up of [2026-12-14](../fixups/2026-12-14-demo.md), which the owner shows again after the visit. Nothing starts before a copy of that system has been made and proved, below. The first job renews the fallback and makes room. Two GPU checks use that release. The new kernel is tried alone before it starts a new root. A single registered Nix store serves the later boots, with a separate root and a clean home for each check that takes the screen. Each trial returns to the GNU fallback before the next. Keep results on the card that asked for them.

## Order and permission

| Order | Card | Boot and risk | Notice |
|---|---|---|---|
| 1 | #6068, #6075 to #6077 | GNU release. Correct the record, renew the fallback, verify the four files copied to MAC, then remove the approved images, once the copy of the demo system is proved. | No sound or additional screen use. |
| 2 | #6110 | Read the release's wallpaper links, digests, helper and autostart entries under the lock. Use the boot from #6068. Do the tree changes off the machine. | None. |
| 3 | #6073 | GNU release, GPU to itself. Test both direct GLES and the headless compositor. | Ten minutes for this GPU boot's panel or boot text. |
| 4 | #6074 and #6096 | GNU release, GPU to itself. Use the capture and encoder archive already on MAC. A reset of the live video ring needs its own evidence. | Ten minutes for the 1366x768 session. No sound. |
| 5 | #6104 and #6186 | New kernel, installed GNU root. Memory pressure alone. A failure here can stop SSH or the kernel. | Ten minutes if the reboot takes the panel. No sound. |
| 6 | #6220 | First trial of the systemd console root. It tests login and restart before any desktop or container starts. | Ten minutes for the console boot. No sound. |
| 7 | #6248 | A fresh console root with Docker, containerd and a signed-out Tailscale beside them. Docker's state is confined to the visit. | Ten minutes for the console boot. No sound. |
| 8 | #6232 | A fresh desktop root with a local login. The Mesa and labwc users of the GPU are new here. | Ten minutes for the screen, a five-second tone at volume 1 and a three-second microphone recording. |
| 9 | #6258 | A private RDP desktop with the local greeter idle. Try the installed i965 path with a still picture before motion. | Ten minutes for the boot and greeter. Use the private sink and mute the client. |
| 10 | #6250 | Local desktop with the five everyday programs. A separate home keeps the first windows and restarts meaningful. | Ten minutes for the screen and VLC's 440 Hz tone at volume 1. |
| 11 | #6252 | Local desktop with the three IDEs, Unity Hub and pip. Start one IDE at a time. | Ten minutes for the screen. No sound. |
| 12 | #6254 | Local desktop with both JDKs, Prism, Blender and the assistants. | Ten minutes for the screen. No sound. |
| 13 | Return | Clear the trial menu, restore and commit the demo's kernel, renew fallback, verify both slot digests, and start the demo system and check it against the copy, as above. Remove the disposable files only once the release is back. | Include this reboot in the notice of the last screen step. |

The manager gives a go on #6104, #6220, #6248, #6232, #6258, #6250, #6252 and #6254, in that order, one at a time. Before giving one, read the readiness notes on the parent card and the commits between its checked head and this payload's commit. Verify the device-facing changes and the first loop of the corresponding root on QEMU. #6073 and #6074 use the release's kernel. The latter's capture program is new to the machine but uses the installed GPU APIs. Let #6073 answer whether the private desktop can draw there. Use a memory compositor if it cannot. The original notes on #6074 and #6203 give the register, driver and encoder boundaries. If the boot hangs, preserve the trace, let the saved fallback take the next boot, and wait for a new go if a repair reaches hardware. Do not reclaim the lock after a hang until the released system is back in both slots.

#6228 is the release's install, #6209 is the user test, and #6084 needs the owner's Steam sign-in. All three stay outside the visit. Sign-ins and licence acceptance stay in the sitting. The Minecraft demo needs no account and is played in the user test, U17. Record a passed trial on its own card. The package generations in steps 10 to 12 are disposable copies of the installed configurations, with the program closures already present. The release and user-test preparation own the permanent installation. Keep the original notes on that installation and cache access on #6200, #6201 and #6202.

## The demo system

The owner needs the machine for a second demo, on the system it has now. These rules keep that system.

* The visit starts only when the owner's session says so in as many words. Before that, a copy of the demo system is made and started in QEMU on MAC, and `restore.sh`, the script that writes it back from the recovery system, has been rehearsed there on a disk with the LENOVO's layout, failures included. The copy has a manifest beside it, and the script takes the machine's address. Until then no session connects to the machine, and the eleven images of #6077 stay.
* Recovery reaches the network by cable alone, so the visit and a restore need the machine's cable in.
* The visit changes four things of that system: the installed record, which gets the demo's commit; the fallback slot, which gets the demo's kernel in place of the older release's; the reserve of the data partition; and the eleven images. Everything else it makes is under `/data/nix`, `/data/home` and `/data/trial/visit`, or is a one-shot menu entry, and goes at the return. A step that would write another file of the installed root or of the owner's home stops and asks first.
* The return ends with the demo system started normally, from the candidate slot and with no menu entry of the visit's. Compare the kernel in both slots, the init, the record and the files of the root and of the owner's home with the copy's manifest, and name each difference; only the four above and the logs may differ. The manifest lists the root alone, so compare the boot menu, the environment block, Crysis's saves and settings and the game's files by the commands under By hand in the README beside `restore.sh`, which also put back what differs; a save newer than the copy is the owner's and stays. Then look at what the demo shows: the login window, a login to the desktop with its wallpaper, which after a restore nobody has tried before, sound at volume 1, the network, and the first window of each program the demo record names. If a difference cannot be explained, put the copy back with `restore.sh` and start that.

The owner can ask for the demo system at any moment, so the visit works as if that were in five minutes. Between any two commands it must be able to come back with `restore.sh`, in the 12 to 16 minutes that script needs; a step that would break that stops and is named first. No row waits for an answer, and the next one is prepared while one runs. The release's install, #6228, replaces the demo system. It is no part of the visit, and the owner's session is told before it starts.

## Prepare off the machine

Read the [machine skill](../../.agents/skills/machine/SKILL.md) from master for the identity check, the lock, trial boots and the notice. On the testing host, in a checkout of the chosen milestone commit:

```sh
sh tests/system/lenovo-visit/build.sh COMMIT
```

The command writes `build/nix/lenovo-visit/COMMIT`, with the commit, the kernel, the registered closure archive, sparse root images named by their full digests, the seven generation paths, the scripts and `SHA256SUMS`. Keep the archive private because it contains vendors' applications. Fetch the payload only when the visit is ready. Use `tools/dev/testing.sh get` and verify the manifest locally before streaming each archive. Get #6074's small archive from MAC at the location in its comment; check its SHA-256 there. It is for the released GNU system, which is a different userland from the new store. Stage `headless.py` and `headless-session.sh` from this checkout beside that archive. If the GNU system lacks `wlr-randr`, download Debian 13's `wlr-randr` package on the testing host with `apt download wlr-randr` in a scratch directory, extract it with `dpkg-deb -x`, and add its `usr/bin/wlr-randr` to the staged archive's `bin`. Rebuild it from the commit and dependencies in #6074 if the saved copy has gone. `build.sh COMMIT ROW...` builds the rows named alone, in `build/nix/lenovo-visit/COMMIT+ROW...`; the user test on the LENOVO, #6209, builds the row `user-test`, the half's system of `user-test.md`, and arms it as below, outside the visit.

Space admission uses `required.kib`, which counts the occupied blocks of the deduplicated registered store and sparse images with 3 GiB for Docker. Add 1 GiB for filesystem overhead and changing home contents. Compare the total with the Available column of `df -Pk /data`, which already excludes the ext2 reserve. Keep the Docker reserve of 5% or 1 GiB, whichever is larger, after the copy. Run this check from MAC before making the directory or transferring the payload. It also compares the manifest's inode count with `df -Pi /data`.

```sh
L "sh -s -- $(cat "$out/required.kib") $(cat "$out/required.inodes")" < tests/system/lenovo-visit/space.sh
```
Recheck the 19 GiB Unity admission during #6252. The first assembly at `1fda1b3dec` measured 36,253,488 KiB for the store and 469,564 KiB for the root images, for 39,868,780 KiB with Docker work space. The plan measured 24 GiB free before cleanup. Its 121 GiB estimate also assumes the 20 GiB of active virtual machines are moved. #6068 keeps those originals, so count only the approved removals and the lowered reserve for this visit. Use the reading from #6077 for the decision. Stream the archives into /data so they take space once. Do not transfer the large archive to MAC until the operator has checked its own free space too.

## Check the release and stage the trials

`L` below is a shell function that uses the development SSH connection from [tools/Readme.md](../../tools/Readme.md). Use different known-host files for the GNU release and the disposable roots. The operator gets LENOVO and MAC from the machine skill, keeps the key's mode 0600 and supplies the addresses at run time.

1. Once the owner's session has said that the copy is proved and has given the machine back, take the lock as #6068. Check the disk identity and the mounted data device. Check the demo kernel's candidate digest and the installed init digest against the [demo record](../fixups/2026-12-14-demo.md). Correct the release record, run `bootctl fallback` from the committed candidate, and use `tools/dev/machine_identity.sh` to check the same kernel in both slots. Retain `build/flow/fixup-2026-12-14-demo/kernel-build9` from the main checkout on MAC for the return. Its digest and the saved `init-build9` digest agree with the demo record. Read the fix-up record before assigning its digest to a root built at another commit. Generate the corrected record on MAC, preserving its original root field and naming the installed kernel's full commit and `milestone fixup-2026-12-14-demo`. Publish it using the release's temporary-file and rename sequence, then read it back before refreshing fallback.
2. Check that `/Volumes/storage` is mounted before making `/Volumes/storage/rach2-bed`. Stream the four files named by `tests/kvm/ref/lenovo-bed.sha256` from `/data/native/bed` into that directory using the private SSH connection. Run `shasum -a 256 -c` there against the manifest. The bed key stays in that directory with mode 0600, and the digest checker reads it without printing the key. Keep the originals. List each of the eleven images in #6068 with size and date before deleting any. Compare the list and open descriptors with the card and remove only those files. Lower the reserve from the recovery system, since the running kernel refuses a raw write to a mounted partition ([disk(7)](../../man/man7/disk.7)): after a notice, `bootctl trial recovery` and a reboot, send the installed root's static `/sbin/tune2fs`, which recovery's image lacks, to `/tmp`, verify the label `Rach2 data`, run `tune2fs -m 1 /dev/disk0p6`, and reboot into the candidate. Record free bytes before and after. Close the three subtasks on their evidence before moving on.
3. Run #6110's read-only collection under the same released system. Check the six wallpapers in `/usr/share/backgrounds/xfce`, which are copies named `rach2-N-NAME.jpg` and not links, and compare their digests with the six tracked files. Save the script and autostart contents under MAC's build directory. Then run the two released GPU boots, with their own notices and logs, returning the desktop to its saved state after each.
4. Take the visit lock for the new-kernel steps under the manager's procedure. Verify the release and both slot digests again, and compare the new kernel's size with `bootctl status`. Set `SPEC` to the checked data partition's device node, as #6191 does, so the image operand fits in 95 bytes. Verify that the GNU root is the installed system and that `/data/nix`, `/data/home` and `/data/trial/visit` are absent, including dangling symlinks. If a permanent root or a store already exists, stop before copying. Save the existing extension menu from the verified boot partition mounted read-only and unmount it before changing a slot. Do not move or replace another step's store or home. A fresh visit owns both of these directories until the return.
5. Create the staging directory, stream the archives from the verified payload, then send the small files. Use the same archive ownership checks as for #6220. Check that the store registration is readable and every generation is valid, using `nix-store --store 'local?root=/data' --check-validity GENERATION` where the GNU release has Nix. Check the image digest in each payload row against the bytes of its staged image before the first boot of that row.

   ```sh
   T=/data/trial/visit
   L 'mkdir -p /data/trial && mkdir /data/trial/visit && mkdir /data/home'
   L 'tar -xpf - -C /data' < "$out/store.tar"
   L 'chmod 1775 /data/nix/store'
   L "mkdir '$T/boot' && mount -t vfat -o ro '$BOOT_PARTITION' '$T/boot'"
   L "cp '$T/boot/boot/boot.cfg' '$T/menu.before'"
   L "umount '$T/boot' && rmdir '$T/boot'"
   L 'tar -xpf - -C /data/trial/visit' < "$out/images.tar"
   L 'tar -xpf - -C /data/trial/visit' < "$out/checks.tar"
   L 'cat > /data/trial/visit/kernel' < "$out/kernel"
   L 'cp /bin/mixer /data/trial/visit/mixer && /data/trial/visit/mixer vol 1'
   for f in "$out/"*.generation "$out/"*.sha256; do
       L "cat > '$T/${f##*/}'" < "$f"
   done
   L 'sha256sum /data/trial/visit/kernel; df -Pk /data; sync'
   ```

6. On the GNU fallback, start the netconsole listener on MAC, with a new log for the card. Form the unicast `netconsole=` word per the machine skill. For each boot, set `row` in the order above to `pressure`, `console`, `services`, `desktop`, `rdp`, `everyday`, `ide`, or `graphics-apps`. For pressure set `root=pressure`. Otherwise read `root` from the corresponding payload's SHA file. Verify its digest over SSH, then arm and reboot.

   ```sh
   L "sh '$T/tests/system/lenovo-visit/arm.sh' '$SPEC' '$root' '$T/kernel' '$NETCONSOLE'"
   L 'reboot'
   ```

   Use the booted root's SSH settings: the GNU release's for pressure, the trial root's for the other rows. Confirm a new boot ID. For pressure, which boots the new kernel on the installed GNU root, confirm `rach2.slot=candidate` and no `rach2.rootimage=` word in `/proc/cmdline`, and that `/run/current-system` is absent, as `rehearse.sh` does. For every other row, confirm `rach2.slot=trialroot` and the `rach2.rootimage=` word that names the row's image, and `readlink -f /run/current-system` equal to the row's generation. Read the kernel banner and compare its commit to the payload. Set the mixer and the backlight to 1 at each boot. Run the saved Rach2 mixer as `/data/trial/visit/mixer vol 1` in the NixOS roots, which do not stage it. Stop before running the row if these checks fail. The boot control is `bootctl` on the GNU root and `rach2-bootctl` on the trial root.

7. After each row collect the output, independent SSH result, relevant journal or kernel records and the pictures before restarting. Remove the one-shot block by restoring the saved menu with `bootctl config "$T/menu.before"` or `rach2-bootctl config "$T/menu.before"`. Reboot and check the installed release record and the fallback digest; require `shutdown: root: unmounted` for the systemd return. Check boot ID again. From the verified fallback move only the visit-created `/data/home` into the row's visit directory and make another empty `/data/home` for the next row. Keep the store for the next boot. Stop the listener for the completed trial. If a trial is unreachable, the consumed one-shot `next_entry` will select fallback at the next power cycle. Clear the slot once SSH returns before arming anything else.
8. At the end, from the verified fallback, write the saved release kernel with `bootctl kernel`. Boot that candidate once without the temporary menu, verify the release record and its digest, `bootctl commit`, `bootctl fallback`, and verify both slot digests again. Collect final evidence. Remove the store, home and staging directory made in step 5 after checking their paths and the booted release. Do not delete anyone else's data. Check the demo system against the copy's manifest, as [above](#the-demo-system), and return the lock when it has started and passed.

## Evidence from the boots

Run `bash /data/trial/visit/tests/system/lenovo-visit/guest.sh CHECK /run/LOG` for each named check below. Use a new log directory under /run for each invocation, then copy it to the corresponding card's evidence directory on MAC, including its `status` file. A failure ends that check. Collect its output before proceeding to an independent check or return.

* #6073. The card requires a 1366x768 known-pattern draw, readback and renderer name both directly on the render node and through the headless compositor. Record whether it used the Intel GPU for each path and whether the result matched, even if one path reverts to software. As the ordinary desktop account, run `python3 headless.py /dev/dri/renderD128` and `sh headless-session.sh /dev/dri/renderD128 ./bin ./headless-results` from the private staging directory. Before rebooting, verify that the account can read the scripts and execute all three binaries from the archive, including `wlr-randr` if supplied separately. The first program draws into a renderbuffer through GBM, in a context with no surface, and checks all four colour rectangles; the second reads back the full-screen pattern on a private labwc. Keep the compositor's renderer and mode log and the capture's verifier output. Repeat the headless compositor in `software` mode if GLES cannot start, keeping the original result. Rehearse the direct program with `python3 headless.py software`. This mode gave a matching 1366x768 readback on the testing host through llvmpipe.
* #6074. Run its checked archive in the dedicated Xfce session following its comment, with GPU engine snapshots before and after. Keep its portal log, CPU and DMA-buffer rows, cursor and damage comparison, 30 and 60 fps at one and two views, percentile and copy counts, decoder edge marks and B-picture check, unavailable-node software row, and recovered IDR from the established reset check. Keep the results from paths that refuse their buffers too. Report the path and rate that worked. The live client timing stays with #6258.
* #6104. On the GNU root end any Weston session as the trial procedure says. Mount cgroup2 if it has not already been mounted. Run `sh /data/trial/visit/tests/system/lenovo-visit/pressure.sh`. From MAC run #6104's independent three-minute SSH probe concurrently. Keep all 18 process-1 samples, each user's peak, limit and at least three tail kills, the SSH samples and the no-panic netconsole log. A kernel or SSH failure holds further trials.
* #6220. Run `console`. Use a second root connection with a TTY for `login test` using the development password, then log out. Use the test key for a fresh direct SSH connection and confirm `id -un` plus `loginctl show-session "$XDG_SESSION_ID" -p Remote -p Name`. The script requires systemd PID 1, console-getty, sshd, udev and logind active and two invocations in the journal. Retain the clean-restart evidence on return.
* #6248. Run `docker`. Keep the signed-out Tailscale status and routes, the ordinary fixture's removal result, limits and storage log, the 26 network rows, the namespace and rules cleanup, and the empty container, image and volume lists. The check uses the same synthetic tailnet as #6199 beside the signed-out daemon. It exercises the ordinary storage path with the physical-volume fill disabled as on #6199. Record both the space figures and the clean unmount.
* #6232. Run `desktop`, supplying the development password on stdin. Copy `/root/trial` and the kernel log. Check the Intel OpenGL and Vulkan names, over 300 GPU requests, H.264 decode and encode, the five-second tone with its period counters, at least 144000 recorded frames with nonzero input, the panel and wallpaper, portal and relogin checks, and the absence of GPU hangs or resets. Preserve the service, language, input, development login and console-fallback passes from #6194's installed desktop check.
* #6258. Forward the disposable listener's loopback port over SSH from MAC as #6203 says. Read the test certificate fingerprint and fixture password over that connection. Refuse a wrong password first and keep the local greeter up. Use the FreeRDP client on a still picture, then motion. Require VA-API in the journal and advancement of the VCS ring count. Leave an unsaved line in Mousepad, check the connection process's name before killing only that process, open fresh SSH, reconnect and find the same line. Try Progressive and bitmaps with AVC declined. Record the client version, codec, encoder, resolution and ring counts without the secret or addresses. Close the forward before the return. Microsoft's clients and the Windows comparison still go through the sitting.
* #6250. First run `capacity /run/space-refusal 9999999` and require refusal status 1 with no `INSTALLED` line, then run `capacity /run/space 1024` successfully. Log in at the window, start `bash /data/trial/visit/tests/system/lenovo-visit/everyday.sh ~/everyday-evidence` in an ordinary terminal, follow each unchanged proof's prompts, and save each first-window and result picture. Require their success lines. Record menu languages, the actual output sink and growth of `/proc/audio` while VLC plays. Restore volume to 1 with the saved mixer after VLC starts. Slack, Telegram and Code stop at their account boundary on #6200.
* #6252. Run `toolchains`. In the first graphical session run `ide_window` for `idea 'IntelliJ IDEA User Agreement'`, `clion 'CLion User Agreement'`, `rider 'JetBrains Rider User Agreement'` and `unityhub 'Unity Hub 4.0.3'`. Pass `60` after the title for the memory reading a minute from launch. Each invocation has its own evidence directory. Keep memory and window readings and use `unity` for the editor's space and OpenGL. Accept no terms and install no Editor. Record the installed package sizes, and time and space of the combined staging earlier in this visit.
* #6254. Run `java_and_blender` and use both disposable accounts as on #6202. Confirm the payload's kernel contains both FUSE fixes on #6202, then run `prism` from the local session. Use `eevee` for the startup scene and the HD 4400 renderer. Run `sh /data/trial/visit/tests/system/lenovo-visit/assistant.sh APP KEYBOARD /run/APP` for `chatgpt` and `claude-desktop`, using the keyboard node from #6202. The driver records each window before answering the proof's three prompts. End them at the sign-in screen and keep the window record and package sizes. Minecraft's saved world and frame rate are U17 of the Lenovo user test (#6209), which plays the demo without an account; only the real assistant sign-ins stay in the sitting.

## Rehearsal

Use the testing host. The rehearsal disk takes the visit archives and the installed-system fixture. It models the released boot menu, both slots and a separate data partition. It is sparse and starts QEMU from an overlay. UEFI, i915, the real media files, access to the owner's tailnet and graphical sign-in to vendors stay outside the fixture.

```sh
test -f build/x86_64/images/installer-test.disk ||
    make ARCH=x86_64 build/x86_64/images/installer-test.disk
tools=$(nix-build --no-out-link -E \
    '(import (import ./nix/lock) { system = "x86_64-linux"; }).callPackage ./nix/rdp-server/package.nix { }' \
    -A tools)
RACH2_VISIT_WORKLOADS=1 RACH2_VISIT_RDP_PROBE="$tools/bin/rdp-probe" \
    sh tests/system/lenovo-visit/rehearse.sh "$out" build/runs/lenovo-visit
```

The runner saves each boot's serial log and times the return. It exercises the pressure load and independent SSH probes, the systemd services and restart, Docker and its network check, the desktop's audio, portal and login, the software RDP client and reconnection, the ordinary space check, the toolchains, and the Java and Blender batch checks. The render engine and physical audio measurements belong to the Lenovo. Staging removes its expanded tree once ext2 has its copy. The runner discards its overlay when QEMU exits. To repeat selected rows against the same payload, name the existing run directory in `RACH2_VISIT_BASE`, give the new output directory as the second argument, then name the rows. Once the new payload and disk are ready, remove the superseded archives and disks when no run uses them and keep their logs.

Use the installed desktop driver's `ssh`, `login`, `shot` and `keys` commands for a manual rehearsal. Set `RACH2_DESKTOP_DISK` to the rehearsal's `installed.disk`, `RACH2_DESKTOP_GRUB=1`, and `RACH2_DESKTOP` to a new state directory, then start the driver. Repeat the same menu changes and checks with the fixture's data device and without netconsole. Use QEMU's serial log for the unmount, reboot and panic checks. In the desktop row give `RACH2_TRIAL_RENDERER=llvmpipe`. For RDP the rehearsal requires the software encoder and the same reconnect and SSH evidence. For EEVEE use `eevee /run/eevee llvmpipe`. Give each QEMU boot an explicit reboot or poweroff and save the serial log before starting the next.

The first WSL rehearsal used payload `1fda1b3dec`. Staging the disk took 328 s. The console checks passed, each of the eight trial boots returned to fallback, and the fixture's saved release kernel was restored to both slots and verified by digest. Every serial log of the trial shutdowns reported a clean root unmount. The first service reading caught Docker still activating, so the next run waits for systemd to settle and checks every unit individually.

| Boot | Seconds from preparation of the boot to fallback |
|---|---:|
| Pressure kernel, without the pressure workload | 17 |
| Console with the service restart and journal check | 45 |
| Docker and Tailscale startup | 35 |
| Desktop startup | 35 |
| Private RDP listener startup | 32 |
| Everyday programs' desktop startup | 31 |
| IDEs' desktop startup | 32 |
| Graphics programs' desktop startup | 33 |
| Final restore through poweroff | 16 |

The eight trial notices allow up to 80 minutes with the goes and notices in order. Post the two released GPU notices early during preparation. The 35 GiB transfer takes about six minutes at the plan's measured wire rate before filesystem writes are counted. Allow two to two and a half hours after the payload is on MAC for the released-system checks, the notices, the boots, the pressure and desktop checks, the application scripts and the return. The physical timing and GPU measurements must come from the visit itself.

### Workloads

The second assembly, `c7a5cc29be`, needed 39,873,396 KiB and 530,247 inodes before the extra working space and the reserve. At the plan's 137 GiB partition size, the available-space threshold is about 45.9 GiB. Staging and checking the WSL disk took 402 s.

* The corrected pressure check took 221 s through the fallback. All 18 samples had process 1 alive. All 20 SSH probes passed. Each group's peak and cap were 1,922,875,392 bytes, with 116, 118, 120 and 122 kills. All named `tail`. The fixture presents `tail` as a BusyBox applet, so the script gives the workload's executable its own name before measuring it.
* The console returned in 36 s with the service restart, two journal records and an independent SSH session of `test`.
* Docker and Tailscale returned in 224 s. The ordinary Docker fixture reached removal, the storage and limits check had 41 passes, the network check had 26, and Docker's containers, images and volumes were empty. Tailscale said `Logged out.`
* The desktop returned in 79 s. Login, OpenGL with llvmpipe, the portals and relogin passed. Playback used 216 periods with no short or missed ones. QEMU's silent input recorded 144,000 frames.
* RDP returned in 43 s. The client got the private desktop through the software encoder, refused a bad password, sent input, clipboard and sound, resized and reconnected to its unsaved text after the connection process was killed. A fresh SSH connection worked.
* The everyday programs' root returned in 64 s. Its generation needed zero paths imported. The space check refused the oversized reserve without running the install command, then accepted the 1 GiB reserve.
* The IDE boot returned in 204 s. IDEA, CLion, Rider and pip passed their batch proofs. All three JetBrains agreement windows and Unity Hub opened. Unity reported 25,512 MiB free and OpenGL 4.6 through llvmpipe. The first Rider attempt inherited root's runtime directory and was refused there. The batch launcher now drops root's session environment before switching accounts.
* Both JDKs passed as `test` and `desktop`, and Blender's save, reopen and CPU render passed. The graphical check added Prism's FUSE mount, unmount and AppImage launch, and an EEVEE frame saved by llvmpipe. That boot returned in 117 s.

The WSL evidence is in the testing copy's `build/runs/visit-6318-2`, `build/runs/visit-6318-3`, `build/runs/visit-6318-pressure`, `build/runs/visit-6318-apps` and `build/runs/visit-6318-ide-fixed`. The workload run restored both fixture slots by digest in 18 s. The pressure retry did so in 21 s, and the graphical application run took 28 s. The first application retry stalled after the batch checks reported success. The SDK's compiler server still held the SSH output descriptor in fd 3, so the graphical login command had not started. The final IDE run closed that descriptor before switching accounts and reached the desktop trial's keyboard login without intervention.
