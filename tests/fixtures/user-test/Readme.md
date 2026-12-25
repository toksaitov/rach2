# The user test's files

What the testers of a release's user test carry to the machine, as the test's plan under `dev-log/` says: one small project for each development tool, a container that counts visits, six changes of the system, a note to attach to a message, two lines to type, and a video that `make.sh` makes. `prepare.sh` puts them there and makes the rest of the machine ready, and `disk.py`, `qemu.sh` and `ext4.sh` make the machines that QEMU runs. Each project adds up the same bill, 5, 12 and 25, and prints 42, so that a tester who changes 25 to 26 and sees 43 has seen the edit, the build and the run.

## Use

    nix shell nixpkgs#git nixpkgs#ffmpeg-headless -c sh tests/fixtures/user-test/make.sh OUT

makes OUT in about five seconds.

    sh tests/fixtures/user-test/prepare.sh qemu|lenovo COMMAND...

does that itself, and readies a machine with the NixOS system for its half of the test: the programs, the accounts and their passwords, the files in the homes, and what the scenarios would download. COMMAND reaches root's shell there, as `ssh root@HOST` does. The script's header has the rest. The Lenovo's half runs on a trial root, which boots once and cannot switch, so its programs are built into the root by the row `user-test` of `tests/system/lenovo-visit/build.sh`, whose `user-test.nix` imports `machine/lenovo.nix` and names the half in `/etc/user-test`; the script then adds no program, and arms the root again for its restart. It can be tried on the Linux reference, which takes about four minutes once the store holds the programs:

    cd tests/fixtures/user-test
    sh ../../../nix/reference/run.sh start machine/reference.nix machine/qemu.nix
    sh prepare.sh qemu sh ../../../nix/reference/run.sh ssh

On Rach2 the machine is an installed one in QEMU, whose disk `disk.py` makes:

    python3 -I tests/fixtures/user-test/disk.py DIR [PATH...]

`-s SYSTEM` puts another system than `make nix-system`'s on it, and `-m MIB` gives its data partition another size. DIR/installed.disk has GRUB's menu, the recovery system, the small root as the fallback, and a data partition of 21.5 GiB with the system of `make nix-system`, started once, judged and kept. Each PATH is a path of this computer's store that the machine is to have too, so that it has not to download or build it: `nix-build tests/fixtures/user-test/machine/systems.nix` makes the system with the half's programs and those of U3 and U4. `tests/system/installed-desktop/run.sh` starts such a disk when `RACH2_DESKTOP_INSTALLED` names it. The test's plan gives the commands in their order.

    sh tests/fixtures/user-test/qemu.sh make|start|prepare

does all of that for the QEMU half, in `build/user-test/machine`: it builds what the disk needs, makes it with a second disk whose one partition is the swap area labelled `swap` that `nix/memory` names, as the Lenovo has, starts the machine with both and with the forwards of the plan's scenarios, and prepares it with `prepare.sh qemu`. Its other commands keep pictures of the machine's screen under `build/user-test/ROUND/qemu`, time SSH logins every 2 s, start the machine with a later kernel, and use its remote desktop from the host by FreeRDP's client on a screen of its own, with keys, pictures and `rdp-measure`. The header of the script has the rest.

    sh tests/fixtures/user-test/ext4.sh make|take DIR|start|prepare

does the same for the user test of ext4, which has three machines of its own: the installed system on ext4 with a USB port, a second one with an empty disk and the install stick, and a small Linux, `linux/`, that writes four USB disks of ext2, ext3 and ext4 and reads them back after Rach2 wrote to them. Its other commands plug and unplug the disks, pull either machine's plug, work both screens and keep the pictures under `build/user-test/ROUND/ext4`. The header of the script has the rest.

    python3 -I tests/fixtures/user-test/switch.py [-l LINUX | -k KERNEL] [-p] DIR DISK

times U3's switch, GNOME Mines added to the system, on a fresh overlay of DISK in DIR, which it makes and which must not exist, so that it stops and removes no machine but its own: on Rach2 through the disk's own GRUB, with `-k` on another Rach2 kernel, and with `-l` on NixOS's Linux kernel, whose directory `nix-build nix/reference/installed.nix -o LINUX` makes, so that one disk is set beside itself on the two kernels. DIR/result.json has the five intervals of the switch (to the build plan, to system-path's build, to the first build after its links, to the activation and to the end), the processors' time in the kernel, in programs and idle, and the disk's flushes and writes, for the whole switch and for each interval, and the host's load meanwhile, with how busy the host's disk was and its flushes a second; with `-p`, Rach2's kernel profile and counts of calls of each interval are DIR/profile.N. The header of the script has the rest.

| In OUT | For | What it shows |
|---|---|---|
| `c/` | VS Code | a git tree with one commit, built by `make run` |
| `cmake/` | CLion | the same in C++, built by CMake |
| `java-8/`, `java-25/` | Java, IDEA | each compiles with its own Java and not with the other |
| `dotnet/` | Rider | the same in C#, for .NET 10, with no package to download |
| `container/` | Docker | a two-stage image whose page counts its visits in the volume `/visits` |
| `system/accounts.nix` | the installed system | a second ordinary account, `second` |
| `system/remote.nix` | the installed system | the remote desktop of U8, on every address |
| `system/tailnet.nix` | the installed system, Tailscale | the daemon, which trusts a control server of the test's own |
| `system/mines.nix` | a new system | GNOME Mines in every user's menu |
| `system/memory.nix` | a system that forgets | the root in memory, with the passwords' hashes taken from `/root/user-test/`, where the plan has the tester put them |
| `system/broken.nix` | a system that fails | an SSH server that ends at once, so that the health check cannot pass |
| `clip.mp4`, `clip.ru.srt`, `clip.ky.srt` | VLC | two minutes whose picture shows the second, with a beep and a subtitle at each tenth |
| `note.txt` | Telegram, Slack, ChatGPT, Claude | a harmless file to attach |
| `text.utf8` | the keyboards, LibreOffice | a line of Kyrgyz, with its three letters that Russian lacks, and one of Russian, to type |

`machine/` and `linux/` are not in OUT. `ext4.nix` gives the system of the ext4 test what the Lenovo's has for removable disks, and `qemu.nix` lists the programs of its half, with the Lenovo's memory settings, and `lenovo.nix` takes the system that a release installs on the Lenovo, `nix/system/lenovo.nix`; `prepare.sh` adds them to the machine's configuration, `systems.nix` makes the systems that QEMU's half switches to on the tester's side, and `reference.nix` gives the Linux reference what it lacks of an installed system: the login window at boot, `/data`, and a configuration in `/etc/nixos`.

## Tests

On 2026-12-16, on the testing host, with the programs of `nix/lock`: the C, C++ and C# projects built and printed 42; the Java 8 one printed it with Temurin 8.0.504 and did not compile with 25.0.5.1, and the other the reverse; `nix/system` evaluated with each of the four changes; and a rootless builder made the image, took every step of a second build from its cache, and BusyBox's `httpd` counted three visits from its files. Docker 29.10.1 then built it and ran it in the NixOS reference guest with the configuration of `nix/containers/`: the page counted its visits in Firefox and from the host, through a restart of the daemon and into a new container on the same volume. In the same guest `desktop` logged in with its own password after a switch to a configuration that reads the hashes as `system/memory.nix` does; the root in memory itself is mounted by Rach2's nix-init alone.

On the same day `prepare.sh qemu` ran twice in a row in the reference guest at `4dc93b601`. After its restart each account had its password, files and tools, `desktop` reached `second` by key, and the switch to the system with GNOME Mines took 14 s and downloaded nothing. The reference has neither `rdp-cred` nor the root in memory, so the remote desktop's password and the system of `memory.nix` were left out there. The systems of `qemu.nix` evaluate for Rach2 with each change.

On the same day `disk.py` and `prepare.sh qemu` made the machine of the QEMU half on Rach2 itself, last at `b6da11186`, and the scenarios of the plan but U8 were done on it by hand (#6307). The disk took 93 to 101 s. The preparation took 16 min 20 s, and 23 min 50 s on a busy host: the switch 5 to 11 min, the catalogues 4 to 6 min, the three systems 4 to 6 min. It enrolled `second` for the remote desktop, and `rdpd` listened on port 3389 after its restart. Each of the systems of `mines.nix`, `broken.nix` and `memory.nix` was switched to there: the broken one was given up in 3 min 54 s with no key pressed, and the one in memory kept the passwords, the homes and the SSH host key over two restarts with no unit failed.

On 2026-12-17 the row `user-test` of `tests/system/lenovo-visit/rehearse.sh` ran on the testing host: `prepare.sh lenovo` on a trial root built with the Lenovo half, on the rehearsal disk of the released menu. It switched nothing and armed the root again. The restart started the same generation, with the login window, `rdpd` and Docker active and every password kept, and used up its trial. The row took 296 s, and the release's menu came back in 17 s.
