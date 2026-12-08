# Debian references on the Lenovo

The scripts of task 80-2's session: Linux's references for the graphics stack, taken in one boot of Debian 13.7 on the Lenovo's p5 with the IOMMU's translation off, and rehearsed first in a Debian 13 guest under QEMU on the Mac. The numbers and what they show are in `80-2.md` in the games milestone's directory under `dev-log/`. Nothing here is part of the product; the scripts serve later Debian sessions that need the same machinery, as the machine skill lists them.

## Use

The Mac runs `mac.sh`; every other script runs on Debian as root from `/root/ref80/`, writes under `/srv/ref80/out/STEP/` and sources `lib.sh`. The session needs run2's Debian on p5 as the second graphics run left it (`research/run2/lenovo-setup.md` in the graphics milestone's directory under `dev-log/`): its root with the game in `/srv/crysis/game`, step 9's GE-Proton11-12, prefix and clips under `/srv/run2/step9/`, and step 10's guest and scripts under `/srv/run2/step10/` and `/root/run2/step10/`. The Mac needs GRUB's pinned package from the Ubuntu snapshot that `vendor/grub/manifest.txt` names, which `mac.sh grubmods` unpacks into `build/cache/80-2/grub/`, the three pinned sources of `SHA256SUMS` in `build/cache/80-2/`.

In order, from the repository's root on the Mac:

| Step | Command | What passes |
|---|---|---|
| Rehearse | `sh tools/lenovo/debian-ref/mac.sh rehearse-up`, then `push` and the script steps below with `REHEARSE=1`, then `rehearse-down` | the guest's `/proc/cmdline` ends in `intel_iommu=off`; every script ends; steps that need the GPU, KVM or the game print why they skip |
| Take the machine | `mac.sh lock` | "lock taken for 2560" |
| Boot Debian | `mac.sh arm`, `mac.sh wait-debian` | `p1-before.sha256` saved; "staged" and "armed" from bootctl; Debian answers about 40 s after the reboot |
| Copy | `mac.sh push` | the private Wayland runtime directory exists for `gfx`; three "OK" lines from `sha256sum -c` |
| Facts | `mac.sh run facts boot` | `intel_iommu=off` on the command line, no IOMMU group, i915 with a `stolen-system` region |
| Packages | `mac.sh run setup` | Mesa, the kernel and the browsers unchanged in `packages-diff.txt` |
| KVM exits | `mac.sh run kvm-unit` | each `vmexit_*` case PASS, with its cycles, three rounds |
| Selftests | `mac.sh run selftests` | each timing case exits 0 or prints its own skip, three rounds |
| The fault | `mac.sh run efault` | at `never` the probe draws and the trace shows no refusal; at `always` QMP reports `internal-error` and the trace prints the refused page |
| eDP | `mac.sh run edp` | `intel_reg-dump.txt` and the named registers |
| WebGPU on Venus | `mac.sh run venus` | one result per switch set in `venus/ref80-webgpu/` |
| Venus's semaphores | `extsem.c` built with `cc -o extsem extsem.c -lvulkan` and run in step 10's guest (`qemu.sh start NAME headless`, then `g`) and on the host as gfx | each device's external memory extensions and its opaque-fd and sync-fd semaphore features |
| Notice | a "Lenovo notice:" comment on the issue | ten minutes pass before the next step |
| Games | `mac.sh run games record rec`, then `games stk stk-1`, `stk-2`, `games 0ad 0ad-1`, `0ad-2`; `SDLV=x11` runs a game on Xwayland | the replay in `/root/ref80/replays/0ad-mainland/`; `frames.txt` with percentiles for each run |
| The big lock's reference (80-41) | `mac.sh run locks stk locks-stk`, then `locks 0ad locks-0ad` | `calls.txt` with `@calls`, `@ns`, `@icalls`, `@ins` and `@prof` for the game's pid; `min-after` back at the clock's earlier minimum |
| Video | `mac.sh run video` | two results, each with no VA-API decoder in Firefox's log |
| Crysis | `mac.sh run crysis prep`, then `crysis flyby direct direct-1`, `crysis flyby umu umu-1` | the Dummy card in `aplay -l`; four loops each, with FMOD-EX on "Dummy PCM" in `Game.log` and each loop's frame times from `crysis-frames.py`, which cuts the loops at the load's last frame as `tests/system/games/crysis.py` cuts Rach2's, prints that frame apart, fails a run whose load mark cannot fix it or whose dump does not hold a loop whole and, as `end-cut`, 80-2's cut, the 2000 frames before the count a 0.5 s poll read at loop 0's end |
| The suit's reboot | `crysis start ROUTE NAME`, 60 s for the main menu, `crysis hud NAME`, `crysis stop` | the dialog's line times, Show's delay after the boot sequence and the save's `hudShow`, with screenshots of the HUD and of `sys_flash_info` |
| Fetch | `mac.sh fetch` | `build/runs/80-2/out/` |
| Leave | `mac.sh leave`, `mac.sh wait-rach2`, `mac.sh restore`, `mac.sh unlock` | p1's SHA-256 equal to `p1-before.sha256`; `bootctl status` as before |

`conformance.sh` serves the GPU conformance cases' Debian boot: from a stage of `lenovo.sh`, the runners and the IGT stage of Rach2's root, it runs IGT's buffer list as root, then Weston as gfx on the panel and on it glmark2's validations and benchmark, the WebGL probe and the WebGL suite, each case through `lenovo.sh` with `-` for the reference, and `conformance.sh collect` gathers the expectations and the gate's lines, as the graphics tests' Readme says ([the Lenovo's conformance](../../../tests/graphics/Readme.md#the-lenovos-conformance)). Its part `deqp` runs the WebGL suite's chunks 3 to 6, which hold the 793 `deqp/` pages that `webgl-lenovo.omit` leaves out of the cases, without that file, for task 84-34's run of them beside Rach2's, and writes each browser's lines to `deqp/BROWSER.pages`. It needs run2's Debian with step 9's WebGL suite under `/srv/run2/step9/web/webgl`.

`touchpad.sh` serves 76-10c's short session, which boots Debian only to read the touchpad: run from the Mac as `mac.sh sh 'sh -s' < tools/lenovo/debian-ref/touchpad.sh`, it prints the pad's block of `/proc/bus/input/devices`, psmouse's log and each axis's EVIOCGABS in the form `evprobe touchpad` prints Rach2's, and writes nothing. That session takes the lock in its own issue's name rather than with `mac.sh lock`.

`screencast.sh` serves task 88-9a's session, Linux's ScreenCast reference in Xfce on labwc on the panel. Its sources go to `/srv/ref80/screencast/src`, where gfx can read them: `tar -cf - -C tests/graphics/screencast . | mac.sh sh 'mkdir -p /srv/ref80/screencast/src && tar xf - -C /srv/ref80/screencast/src'`. Then `mac.sh run screencast prep` installs the Xfce half of the screencast check's Debian packages and its headers, holding what `setup.sh` holds and lifting the sound-server pin for trixie's PipeWire and WirePlumber alone, whose user units it masks, and builds the pattern client and the consumer; `mac.sh run screencast run NAME -f -n FRAMES -t SECONDS` runs the check through the screencast directory's `session.sh` as gfx, with the client full screen, into `/srv/ref80/out/screencast/NAME`, beside the panel's modes and the packages' versions. It takes the screen, so the notice comes first. That session too takes the lock in its own issue's name.

`obs.sh` serves task 91-2a's session, Linux's VA-API encode and OBS references, in Xfce on labwc on the panel. It needs the Xfce session, PipeWire, the portal and the pattern client in `/srv/ref80/screencast/bin` that 88-9a's `screencast.sh prep` left. Copy it and `obsctl.py` to `/root/ref80` with `mac.sh push` or a tar through `mac.sh sh`, then: `mac.sh run obs prep` installs vainfo, the free i965 VA driver, OBS Studio with its plugins and Qt's Wayland platform, holding what `setup.sh` holds and FFmpeg, PipeWire and labwc; `mac.sh run obs va NAME` prints vainfo and encodes 600 frames of a moving test source with FFmpeg's `h264_vaapi`, as gfx; `mac.sh run obs nonfree` replaces the free driver with `i965-va-driver-shaders` from trixie's non-free component; and `mac.sh run obs rec NAME ENCODER SECONDS` records SECONDS of the full-screen pattern with OBS's ENCODER, `ffmpeg_vaapi_tex` or `obs_x264`, driven through obs-websocket by `obsctl.py`, and writes OBS's statistics, its log, the recording's frames and the processor load to `/srv/ref80/out/obs/NAME`. `rec` takes the screen, so the notice comes first. That session too takes the lock in its own issue's name.

## Design

* One boot serves every step. The silent steps come first and the steps that take the screen last, after the notice, as the machine skill says.
* `arm` sends GRUB's three pinned modules, `boot.cfg` and the helper scripts over the installed release's pinned SSH host key. On the Lenovo, `bootpart.sh` reads `/dev/bootpart`, saves its original image and hash under `/data/trial/debian-ref`, and mounts a working copy's FAT through a loop device. It copies and verifies `linux.mod`, `ext2.mod` and `fshelp.mod` there, preserving the current files and allocation chains. The helper writes and verifies only changed sectors through `/dev/bootpart` before staging the menu and arming recovery with `bootctl`. The menu loads Debian's kernel and initrd from p5 because p1 has 31 MB free and those files take 49 MB. `restore` writes the original changed sectors, checks the hash and removes the saved image after verification. The Mac gets the hashes, the number of sector runs and `bootctl` output. If `arm` fails after saving the original, `restore` uses that same image. p5 is read-only from Rach2's side of the session.
* `setup.sh` holds Mesa, the kernel, the browsers and QEMU while it installs, so that no dependency moves the configuration the earlier references were taken in.
* Frame times come from Gallium's HUD dump (`GALLIUM_HUD_DUMP_DIR`), Mesa's own reading, which Rach2's runs of the same games take on the same driver.
* Crysis's two routes share step 9's prefix, profile and GE-Proton; umu runs with `GAMEID=0` and protonfixes off, so that the Steam Linux Runtime's container is the only difference. umu also gets `STEAM_COMPAT_INSTALL_PATH` set to the game's directory, since with its default GE-Proton maps drive `S:` to that directory and Crysis, run from the drive's root, finds no language; and the launch clears root's `DBUS_SESSION_BUS_ADDRESS`, which bwrap refuses to bind for gfx.
* The games run with `SDL_VIDEO_WAYLAND_ALLOW_LIBDECOR=0`: SDL 2.32 on Wayland under cage 0.2.0 waits forever on its libdecor path and draws nothing.
* `snd-dummy` is a sound card with no output: the game's sound runs and nothing is heard. `prep` waits for udev before opening the card's nodes to gfx.

## Limits

* The rehearsal guest has no GPU, no KVM and no game: it proves the boot path, the packages, the builds and that each script runs to its end, not the numbers.
* kvm-unit-tests' archive comes from GitLab's archive endpoint, which may pack the same commit differently later; the commit, `5a221342a025948fa7d84f0c404748f6ba57f3ad`, is the pin.
