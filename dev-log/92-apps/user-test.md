# 92 everyday apps: the user test

The plan of the user test of `milestone/92-apps`, as `AGENTS.md`'s Testing section asks before the review. Two loops that wrote none of the features do it at the branch's head once every task that holds the release is merged: a team loop in QEMU on WSL (#6208) and a loop of the manager's on a Lenovo trial boot (#6209). Both halves run at the same time, and each takes an hour at most. [The round after the fresh install](#the-round-after-the-fresh-install), below, tests what the owner met on the Lenovo after rounds 1 to 4 and the work that followed.

The test asks one thing of each feature: would the owner, meeting it for the first time, find the thing asked for, starting the way a user expects, working, and looking correct, reliable, safe and decently fast? A corner case no user would see is left to the review. Each feature's own cases already judge the figures; this test judges what a person sees.

## The owner's requests

Each scenario below answers one or more of these, in the owner's words.

* R1, packages: "it is time to introduce a package manager. The OS will ship with only the core system software, and everything else will be installed, updated, and managed through the package manager so that we never run out of disk space."
* R2, the system from a configuration: "make a config-based OS definition a core, day-one feature, possibly with an optional immutable mode", "replacing our big, bloated images with a lean core plus packages that can be installed, removed, and updated independently."
* R3, FUSE: "We also need first-class, best-in-class kernel FUSE support. This is a must."
* R4, systemd: "I think, it is time for systemd too."
* R5, Docker: "Don't you think it is time to add Docker support too to the apps milestone?"
* R6, Tailscale: "add Tailscale support and port to our kernel (like Zoom, without modifications) to make it part of our net. In addition, it will help Lenovo to also become more portable, so I can transfer it to the uni's lab."
* R7, the remote desktop: "we need remote administration over RDP", "best-in-class streaming that rivals Windows", "silky smooth even on poor Internet connections. Streaming should be hardware-accelerated where possible, with a software fallback."
* R8, the programs: "this is what we have to run in a rock solid way in addition, to existing software." They are Tailscale, Steam with Counter-Strike 2, Telegram, Slack, VS Code, VLC, LibreOffice, Java 8, Java 25, IntelliJ IDEA, Rider, CLion, Blender, Unity, Prism Launcher, ChatGPT and Claude.
* R9, the languages: menus in Russian and Kyrgyz where the vendor has them.

## How the test is done

The testers work as a user does, by keyboard, pointer and screen. A terminal is used where a user would open one, and it is the desktop's own.

A command that this plan does not give is looked up where a user would look: the menu, then the manual page, then the Readme of the part, beginning with [nix/Readme.md](../../nix/Readme.md). This plan was written before some of them were. Nobody who wrote a feature is asked. What cannot be found so in two minutes is a fault of its own, "undocumented", and the tester then reads the source and goes on. Its steps have been tried once in the NixOS reference guest (#6281, #6284, #6290, #6300), but for what only Rach2 or the Lenovo has, and for the parts of U8 that its last line names.

Three accounts are used: `desktop` sits at the machine, `second` is another ordinary user, and `test` is the development login, the only one that may use Docker. "As the administrator" means as root.

### QEMU on WSL (#6208)

* The machine: the installed system of the branch's head on a disk of its own, which starts through its own GRUB, under KVM, with 4 processors, 8 GiB of memory, `virtio-vga`, sound, and user networking that reaches the outside and gives the machine's ports 22, 3389 and 8080 to 127.0.0.1 on the host and the test's control server of U7 to the machine. [disk.py](../../tests/fixtures/user-test/disk.py) makes the disk in some three minutes, with the half's programs and the systems of U3 and U4 in its store, and `run.sh` of `tests/system/installed-desktop/` starts and drives the machine:

```sh
make ARCH=x86_64 nix-system nix-init rach2 \
    build/x86_64/images/installer-test.disk build/x86_64/vendor/e2fsprogs/e2fsck \
    build/tests/system/tailscale/tailnet
nix-build tests/fixtures/user-test/machine/systems.nix -o build/user-test/system
export RACH2_DESKTOP=$PWD/build/user-test/machine
export RACH2_DESKTOP_INSTALLED=$RACH2_DESKTOP/installed.disk
tailnet=$PWD/build/tests/system/tailscale/tailnet
net=hostfwd=tcp:127.0.0.1:3389-:3389,hostfwd=tcp:127.0.0.1:8080-:8080
net="$net,guestfwd=tcp:10.0.2.100:443-cmd:$tailnet pipe 18443"
export RACH2_DESKTOP_NET="$net,guestfwd=tcp:10.0.2.100:8443-cmd:$tailnet pipe 18444"
python3 -I tests/fixtures/user-test/disk.py $RACH2_DESKTOP build/user-test/system*
sh tests/system/installed-desktop/run.sh start
```

* Its disk: once the programs are in, less than 4.6 GiB above the reserve is free, so that U2's last step asks for more than fits.
* Keys and pointer go through QMP, the screen comes by `screendump`. `nix/reference/run.sh` does both, with its `keys`, `type`, `click` and `shot`, for any QEMU whose QMP socket is the file `qmp` in the directory that `RACH2_REFERENCE` names (#6110). `type` takes ASCII alone: Russian and Kyrgyz are typed by `keys`, after Alt+Shift. Look before typing: the menu opens some seconds after the desktop is drawn, and a program takes keys once its window is there. The first click on an icon at the edge of a file manager's window scrolls it, so bring it into full view before a double click.
* Read a line before pressing Enter. The testing host now and then holds a whole guest for a second or more (#6200), and QEMU keeps only 16 events of the keyboard, so that keys typed meanwhile are lost. It comes most when another guest works hard, so nothing else of the tester's runs during the hour.
* A picture holds the machine for a quarter of a second: take none while something is timed. QMP serves one program at a time.
* The remote desktop's client runs on the host, as [rdp/measure](../../rdp/measure/Readme.md) describes under "A client to use by hand".

### The Lenovo (#6209)

* A trial root of the head, booted once, after the checks of its boot. The owner's data and the installed system stay as they are, and nothing is switched: a trial root starts from a word of its boot line, which no generation of a switch can arm, so its system is built with the half's programs. On the testing host, in a clean checkout of the head, `NIX_ROOT_ZONE=Asia/Bishkek sh tests/system/lenovo-visit/build.sh COMMIT user-test` makes the kernel, the root and the store that holds its programs in `build/nix/lenovo-visit/COMMIT+user-test`, in some minutes when the store has the programs. The zone is the Lenovo's, UTC+6: a root shows the time of the zone it was built with, and the testing host's own, Asia/Almaty, is UTC+5. The loop checks the space, stages the payload and arms the row `user-test` with `arm.sh` as steps 4 to 6 of [lenovo-visit.md](lenovo-visit.md) say, with that row for `row`, and returns as its steps 7 and 8 say once the rounds are over and the owner has had the look of the next section; the return comes before the release's install, #6228. `rehearse.sh PAYLOAD RUN user-test` rehearses all of it on a disk in QEMU.
* Announced on #6209 ten minutes before it starts, since it takes the screen and plays sound. The volume stays at `mixer vol 1`, and sound is judged by the stream's counters, not by ear.
* Keys by `tests/native/deskprobe.py keys`, the pointer by wlr-virtual-pointer as `tests/graphics/zoom.py` drives it, the screen by wlr-screencopy, where the desktop lets them; otherwise by the way #6194 used, which the round names. Blender's view and the player's eyes in Minecraft turn with the pointer's relative motion, and not when it is put at a place.
* The remote desktop's client is Microsoft's Windows App on the Mac, as #6203 drove it. Where that needs a hand, `rdp-measure look`, `type` and `video`, built on the Mac by `make -C rdp/measure`, take its place, and the look of the Windows App goes to the owner's list.

### Before the hour

The tester does this before the clock starts. [prepare.sh](../../tests/fixtures/user-test/prepare.sh) does all of it but what it names at its end, from the tester's side, in some four minutes in the reference where the programs are there already, and in 16 to 24 minutes on Rach2 in QEMU, most of them in the switch and the catalogues (#6321):

```sh
sh tests/fixtures/user-test/prepare.sh qemu sh tests/system/installed-desktop/run.sh ssh
sh tests/fixtures/user-test/prepare.sh lenovo ssh -i KEY root@LENOVO
```

Its header says what the machine must have. On the Lenovo it switches nothing, since the trial root has the half's programs, and it arms that root once more, so that the restart before the hour starts it again; the boot after that is the installed system's. A run that stops is repeated whole. What it prints at its end, the commit, the kernel, the running system, `df -h` and `free -m`, heads the round, and the tester adds the kernel's digest. Then the machine has:

* The half's programs, none of them started, the account `second` and Docker, in the system's configuration, which on the Lenovo the trial root was built with. QEMU: VS Code, LibreOffice, Java 8 and 25, Telegram, Slack and pip. The Lenovo: what a release installs there, `nix/system/lenovo.nix`, of which this half starts IDEA, Rider, CLion and what they build with, VLC, Blender, Prism, Unity Hub, ChatGPT, Claude and Steam. In `desktop`'s own profile: `sshfs`, and in QEMU `git`, `gcc` and `gnumake`.
* The test's files, which [make.sh](../../tests/fixtures/user-test/Readme.md) makes, in `~/user-test` of `desktop`, `container/` in `test`'s home, and `clip.mp4` in `second`'s.
* A password of this round for each of the three accounts, and another of `second`'s for the remote desktop, `second-rdp`, with which it is enrolled. They are in `build/flow/user-test/passwords` on the tester's side, and go nowhere else, least of all into a comment. Their hashes are in `/root/user-test` on the machine, for U4.
* A key with which `desktop` reaches `second` over SSH. The first connection still asks whether to trust `localhost`.
* What the scenarios would download: the two catalogues of U2 for `desktop`, and the second one for `second`, since each account keeps its own; the systems of U3 and U4, built and not switched to; BusyBox's image for Docker; and in QEMU Prism's AppImage in `~/user-test`.

By hand, on the Lenovo: the game's files, by an instance of Prism's that is started once in demo mode and deleted, and the restart, `systemctl reboot` with everybody logged out, after which the hour begins at the login window of the same trial root. Each later start of that root during the rounds is armed again with `rach2-bootctl trial candidate` before it. QEMU's machine restarts by itself.

### Order

* QEMU: U1, U2, U10, U11, U12, U18, U5, U6, U9, U7, then U3 and U4, which restart the machine, and U8 last, at the login window of U4's last restart.
* The Lenovo: U8 first, at the login window, then U1 and the rest by number. U5 comes before U13, so that the programs open in Russian. Start Steam for U21 at the beginning of U19: its first start downloads some 990 MB, 5 minutes in the reference, and U19 and U20 fit into the wait.
* While a program starts, indexes or downloads, the next one's window may be opened. A scenario that overruns its minutes by half is pictured where it stands, recorded and left.

### Pictures

Each scenario names its pictures. They are files `build/user-test/ROUND/HALF/NAME.png`, where `HALF` is `qemu` or `lenovo` and `NAME` is the name given, never in the repository. Each holds the moment that the "Sees" line describes. No picture shows a password, an account's name or address, or a QR code that signs somebody in: cover it, or take the picture before it appears.

### What counts as a fault

* A fault is what the owner would see as wrong: a feature that is missing, does not work, starts in a way a user would not expect, looks broken (garbage, a black or frozen picture, a window off the screen, text that cannot be read), loses the user's data or settings, shows one user's files or desktop to another, lets in somebody who gave a wrong password, or is so slow that a user would think it failed: no window and no sign of progress 30 s after a start, or input that visibly lags the keys.
* A program that ends by itself, or a kernel message of an oops, is a fault even when the work was saved.
* A slow start that ends well is recorded with its time, not filed.
* A step that only a sign-in, a licence or an agreement opens is not a fault. Nobody but the owner accepts one. The picture of its window is the scenario's result, and the rest is on the owner's list below.
* Each fault becomes a card at once, at the top of the board, with its picture, and the test goes on to the end.

## Scenarios

`Q` is QEMU, `L` the Lenovo. The minutes are each half's budget.

| ID | Scenario | Requests | Q min | L min |
|---|---|---|---:|---:|
| U1 | Starting and logging in | R1, R2, R4 | 3 | 2 |
| U2 | A program for one user: install, update, return, remove | R1 | 6 | |
| U3 | A new system, back to the old one, and one that fails | R2 | 6 | |
| U4 | A system that forgets what it was not told | R2 | 5 | |
| U5 | Russian, Kyrgyz and the keyboards | R9 | 4 | 2 |
| U6 | A directory of another account, mounted by a user | R3 | 4 | 2 |
| U7 | Into the machine over Tailscale and SSH | R4, R6 | 3 | 3 |
| U8 | The remote desktop | R7, R9 | 7 | 9 |
| U9 | A container | R5 | 5 | 3 |
| U10 | VS Code and pip | R8 | 5 | |
| U11 | LibreOffice | R8, R9 | 6 | |
| U12 | Java 8 and Java 25 | R8 | 3 | |
| U13 | IntelliJ IDEA | R8 | | 6 |
| U14 | Rider and CLion | R8 | | 7 |
| U15 | VLC | R8, R9 | | 4 |
| U16 | Blender | R8 | | 6 |
| U17 | Minecraft's demo in Prism | R8 | | 6 |
| U18 | Telegram and Slack | R8 | 3 | |
| U19 | ChatGPT and Claude | R8 | | 3 |
| U20 | Unity Hub | R8 | | 2 |
| U21 | Steam | R8 | | 5 |
| | Total | | 60 | 60 |

### U1: starting and logging in

* Steps: start the machine and touch nothing (Q: from GRUB's menu on; L: the trial boot). At the login window give `desktop` and its password. Open the menu and read its categories. Open the terminal from the menu: `systemctl --failed`, `df -h /nix /home`.
* Sees: GRUB's menu (Q) names the new system first, and still offers the old one and recovery. The new system starts by itself and reaches the login window with no text left on the screen. The desktop comes up at the screen's own size, with its wallpaper, panel and clock. The menu has the programs that were installed, each with a name and an icon, and no entry that does nothing. No service has failed.
* Time: GRUB's choice to the login window; Enter at the password to the panel drawn.
* Pictures: `u1-grub` (Q), `u1-login`, `u1-desktop`, `u1-menu`.

### U2: a program for one user

Q, as `desktop` in the desktop's terminal, by the steps of packages(7), the package manager's page. The old catalogue stands for the one a user had half a year ago.

* Steps:
  1. `nix registry add nixpkgs github:NixOS/nixpkgs/ac62194c3917d5f474c1a844b6fd6da2db95077d`, then `nix profile add nixpkgs#geany`. Start Geany from the menu and read Help, About; its first message at the bottom names the version too.
  2. With that window open, `nix registry remove nixpkgs` and `nix profile upgrade geany`. Click into the open window's text and type, then start Geany again from the menu and read About.
  3. `nix profile rollback`, and read About in a new window.
  4. As `second`, over `ssh second@localhost`, which asks once whether to trust the machine: `geany --version`, then `nix profile add nixpkgs#geany` and `geany --version`.
  5. As `desktop`, `nix profile remove geany`. As `second`, `geany --version` again.
  6. As `desktop`, `nix profile wipe-history`, since the earlier versions of a profile keep their programs. As the administrator, `nix-collect-garbage`, with `df -h /nix` before and after: once with the first window still open, and once after closing it.
  7. As `desktop`, `rach2-profile add nixpkgs#sage`, which takes 4.6 GiB.
* Sees: the installation shows its progress and ends without root's password. Geany is in the menu within seconds, with no new login, and is 2.0; after the update 2.1, while the old window goes on working; after the rollback 2.0. `second` has no Geany until that account installs it, in seconds and with nothing downloaded, and keeps it when `desktop` removes it. Collecting breaks no program in use: Geany 2.0 goes on while its window is open, and its space comes back once it is closed. The last request is refused within a minute and before anything is downloaded, with the volume, what is needed and what is free.
* Time: each command.
* Pictures: `u2-old`, `u2-updated` (both windows), `u2-refused`.

### U3: a new system, and back

Q. The administrator's configuration is `/etc/nixos/configuration.nix`, and the commands are in [nix/Readme.md](../../nix/Readme.md) under "On a machine". A change of the system goes into the file's `imports`, by its path, such as `/root/user-test/system/mines.nix`.

* Steps:
  1. As the administrator, add `system/mines.nix` to the configuration and `nixos-rebuild switch`, with `desktop`'s session open and a text editor in it with an unsaved line. Open the menu as `desktop`.
  2. Restart, log in, open Mines.
  3. Return to the previous system: `rach2-generation rollback && reboot`. Log in and open the menu.
  4. In the configuration, put `system/broken.nix` in the place of `system/mines.nix`, `nixos-rebuild boot && reboot`, and touch nothing for some four minutes: the new system shows its login window too while its checks run, which give it three minutes, and then the machine restarts by itself. At the login window after that log in and, as the administrator, read `rach2-generation status`. Then take `system/broken.nix` out of the configuration again.
* Sees: the switch says what it changes and ends in a plain success. Mines is in every user's menu, the open session and its unsaved line are untouched, and the choice holds over the restart. The return takes Mines out again and leaves the users' files and their own programs. The system that cannot be reached is given up without a hand at the keyboard: the machine is back at the login window of the system before it, and `rach2-generation status` says that the new one failed.
* Time: the switch; the return; the failed start to the old system's login window.
* Pictures: `u3-mines`, `u3-returned`, `u3-after-failure`.

### U4: a system that forgets what it was not told

Q. `rach2.root.inMemory` makes the root again at each start. `nix/Readme.md` says what lasts then, under "The root in memory". `system/memory.nix` turns it on and takes the passwords' hashes that were left before the hour.

* Steps: add `system/memory.nix` to the configuration, `nixos-rebuild boot && reboot`. As the administrator, write a file in `/etc`, one in `/var/lib` and one in `/root`. As `desktop`, save a text file in the home directory and change the wallpaper, which a search for `wallpaper` in the menu finds. Restart. Look for each, and connect by SSH from the host. As the administrator, `touch /nix/store/x`. Take `system/memory.nix` out again, `nixos-rebuild boot && reboot`, and log in.
* Sees: the files in `/etc` and `/var/lib` are gone, and the system is what its configuration says. The file in `/root`, the home's file, the wallpaper, each user's programs and the SSH host key are as they were, so that `ssh` gives no warning of a changed machine. Each account's password is the same at every one of the starts. The write into `/nix/store` is refused, as a read-only file system.
* Pictures: `u4-before`, `u4-after` (a terminal listing the places, both times).

### U5: Russian, Kyrgyz and the keyboards

* Steps: as `desktop`, choose Russian in the menu's Language, log out, log in. Open the panel's menu and the file manager. Open a text editor, switch the keyboards with Alt+Shift, which goes from English to Russian, to Kyrgyz and back to English, and type the two lines of `text.utf8`, Kyrgyz and Russian. Switch once more by a click on the keyboard's mark, EN, RU or KG between the volume and the clock of the top panel, and press Caps Lock twice between two words. Save under a Russian file name and open it again from the file manager. Q: then choose Kyrgyz and log in once more, and open LibreOffice and VS Code for a look at their menus. L: stay in Russian, in which U13 to U20 open.
* Sees: the desktop's own menus in the chosen language after the new login, with Russian where Kyrgyz is missing, and no boxes in place of letters. Of the desktop only GTK has Kyrgyz: a Kyrgyz session is Russian but for such words as the one for Name in a window that saves. The panel's mark shows EN, RU or KG, the keyboard that is on, and follows Alt+Shift and a click alike; Caps Lock leaves the language as it was. Both lines are right, the three letters that Kyrgyz adds among them. The file's name and text come back. Each program shows the languages that its page under `nix/apps/` records for it. LibreOffice follows a Russian session by itself; VS Code is English until the account installs the Russian extension that its page names.
* Pictures: `u5-ru-menu`, `u5-ky-menu` (Q), `u5-typed`.

### U6: a directory of another account, mounted by a user

* Steps: as `desktop`, in the terminal, `mkdir /tmp/second-files && sshfs second@localhost: /tmp/second-files`. Open the directory in the file manager, which shows the mount after a reload (F5) if its window was open on the directory before, copy a file in, open it, rename it. As `second`, over `ssh second@localhost`, `ls -l` at home, then `ls /tmp/second-files`. As `desktop`, `fusermount3 -u /tmp/second-files`. Q: then make Prism's AppImage executable in the file manager's Properties, Permissions, and start it by a double click. Close its setup window, and then the main window that follows it.
* Sees: the mount needs no root. The other account's files show in the file manager like any others, and the copy is there for `second` at home. `second` cannot look through `desktop`'s mount. After the unmount the directory is empty, and nothing hangs. The AppImage opens its window in seconds, and `mount` shows its mount under `/tmp` until the last of its windows has closed.
* Pictures: `u6-files`, `u6-appimage` (Q).

### U7: into the machine over Tailscale and SSH

* Steps, Q: start the test's own control server on the host and join the machine to it. `tailnet` is the server, its relay and a second node, `allowed`, in one program, which prints `tailnet: ready`, and SIGTERM ends it:

```sh
mkdir -p build/user-test/tailnet
RACH2_TAILNET_MAGICDNS=1 $tailnet serve build/user-test/tailnet 18443 18444 18445 18446 18447
```

  and beside it:

```sh
run=tests/system/installed-desktop/run.sh
sh $run ssh 'cat > /var/lib/tailscale/test-ca.pem' < build/user-test/tailnet/ca.pem
sh $run ssh 'umask 077; cat > /run/authkey' < build/user-test/tailnet/authkey
sh $run ssh 'systemctl restart tailscaled && tailscale up --login-server=https://10.0.2.100 \
    --auth-key=file:/run/authkey --hostname=rach2 --timeout=30s; rm /run/authkey'
ssh -i krffs/rach2_test_ed25519 -p 18446 test@127.0.0.1
```

  The last line is a login from `allowed`, which carries its port 18446 to port 22 of the machine over the tailnet. In it: `systemctl status tailscaled`, as the administrator `systemctl restart tailscaled`, `tailscale status`, and `ping -c 3 allowed`. From the machine's Firefox, open `http://allowed/` and a site outside by name.
* Steps, L: from the Mac, `ssh` to LENOVO, by its Tailscale name if the owner has approved the device, otherwise over the local network, which the round says. There: `systemctl --failed`, `systemctl restart` of a service of the desktop's choice, `journalctl -b -p err`.
* Sees: the login by name, at once. The session stays open over the daemon's restart and goes on within seconds. Names of the site and of the outside both resolve, before and after. The journal shows no error that repeats.
* Pictures: `u7-tailscale` (Q), `u7-ssh` (L), of the terminal, with no address in it.

### U8: the remote desktop

At a login window with nobody logged in. The account is `second`, with the password `second-rdp`. Q: the client and its screen are those of [rdp/measure](../../rdp/measure/Readme.md), "A client to use by hand", and PORT is the host's port for the machine's 3389.

* Steps:
  1. Connect with a wrong password.
  2. Connect with the right one. Q: over the poor line, `sh rdp/measure/line.sh -d 60 -r 5000 -l 1 -t 127.0.0.1:PORT` before the client, which then connects to 10.92.0.1:PORT. L: over the local network.
  3. Open a text editor, type a line and do not save it. Below it, switch the keyboard with Alt+Shift, which is Option+Shift on a Mac, to Russian and type the Russian line of `text.utf8`, then to Kyrgyz and type the Kyrgyz one, and back to English; switch once by a click on the keyboard's mark of the top panel, and press Caps Lock twice between two words. L: from Windows App in its default keyboard mode, Scancode. Drag the window around, open Firefox and scroll a long page. L: play `clip.mp4`.
  4. Kill the client, with `kill -9` (L: by Force Quit). Connect again, now over the good line.
  5. Copy the unsaved line, and paste it on the client's side (Q: in an `xterm` on the client's screen, as that page says).
  6. In a terminal, `printf '\033[?25l'; cat > /dev/null`, and from the client's machine `rdp-measure -r X,Y,W,H -n 50 type`, with the terminal's inside for `-r`, since the panel's clock would count as an answer. Q: over each line. L: `video` too, with its own clip. It takes the desktop from the client, whose window ends with the reason; connect again.
  7. Log out from the desktop's menu.
* Sees: the wrong password gets no picture of any desktop. The right one gets a whole desktop within seconds, though nobody ever logged in at the machine, and the machine's own screen still shows the login window and nothing of `second`'s. Letters follow the keys. A moved window and a scrolled page may blur over the poor line and are sharp when they stop; nothing stays torn or grey. The remote session switches English, Russian and Kyrgyz as the machine does, and its panel's mark shows EN, RU or KG with the letters that arrive, after Caps Lock too. The second connection finds the same windows and the unsaved lines, with the mark and the keys still in agreement. On the Lenovo the server's journal says that the GPU encoded, the clip is smooth and its sound arrives; in QEMU it says that software did. The logout ends the connection and leaves the login window.
* Time: connection to desktop, each time; the two medians of `rdp-measure` and its freezes over a second.
* Pictures: `u8-refused`, `u8-remote`, `u8-languages` (the typed lines, taken while the mark shows KG), `u8-local-screen`, `u8-returned`.
* Tried in #6300, when the server had a page of text for a desktop: steps 1, 2 and 4 to 7, with Ctrl+C for the copy and Ctrl+Shift+Q for the log out. The desktop came in 1.4 s over the poor line and 0.4 s over the good one, and a letter took 108 ms and 44 ms. Not tried: the windows, the scrolling, the desktop's menu and the line of the journal that names the GPU or the software.

### U9: a container

As `test`, the account that may use Docker: `su - test` in the desktop's terminal.

* Steps:
  1. `cd container && docker build -t visits .`, twice.
  2. `docker run -d --name visits --restart unless-stopped -p 8080:80 -v visits:/visits --memory 64m --cpus 0.5 --pids-limit 32 visits`. Open `http://localhost:8080/cgi-bin/visits` in Firefox and reload it twice. From the host (Q) or the Mac (L), open the same page at the machine's port.
  3. Q: `docker network create pair`, `docker network connect pair visits`, `docker run --rm --network pair busybox:1.37 wget -qO- http://visits/`.
  4. Q: `docker run --rm --memory 64m busybox:1.37 dd if=/dev/zero of=/dev/null bs=200M count=1; echo $?`, and `docker run --rm busybox:1.37 mount -t tmpfs none /mnt`.
  5. As the administrator, `systemctl restart docker`. Reload the page. As `test`, `docker rm -f visits`, then the `docker run` of step 2 again, and reload.
  6. Clean up: `docker rm -f visits && docker volume rm visits`, and `docker network rm pair`.
* Sees: the second build says CACHED for the two COPY steps and the RUN, and takes a moment. The page counts up, 1, 2, 3, and goes on from there after the daemon's restart and in the new container, since the count is in the volume. The page answers from the other machine. The name `visits` is found on the second network, which prints `It works`. The program that asks for 200 MiB is killed, 137, and nothing else notices; the mount is refused. The daemon's restart takes some 12 seconds, since the container's `httpd` does not end on SIGTERM and Docker waits 10 s before it kills it. After the cleanup `docker ps -a` and `docker volume ls` show nothing, and `ip link` shows only Docker's own `docker0` beside the machine's interfaces.
* Pictures: `u9-built`, `u9-page`.

### U10: VS Code and pip

Q.

* Steps: start VS Code from the menu, as an account that logged in at the login window; after an automatic login it asks for a keyring's password. On the first start's pages press Continue without Signing In, then Get Started. Open Folder, `~/user-test/c`; on the Restricted Mode banner press Manage, then Trust. In `total.c` change 25 to 26 and save with Ctrl+S. Decline the C/C++ extensions it offers. Terminal, New Terminal, which a small window keeps under the `...` of its menu bar: `make run`. Maximize the window and close Chat at the right, or the difference is drawn one line above the other. Open Source Control and click `total.c`. Close the window and start VS Code again. In its terminal: `python3 -m venv ~/venv`, `~/venv/bin/pip install requests`, `~/venv/bin/python -c 'import requests; print(requests.__version__)'`.
* Sees: the code is coloured. The program prints `C: total: 43 som`. The difference shows 25 against 26 side by side. The second start comes back to the folder and the file. pip installs into the user's own environment and leaves the system's Python alone.
* Time: menu to window; `make run`.
* Pictures: `u10-build`, `u10-diff`, `u10-reopened`.

### U11: LibreOffice

Q.

* Steps: start Writer from the menu and go through the first start's welcome with Next, Next and Close; Calc has a tip to close too, and Impress a choice of templates. Type the two lines of `text.utf8`, make the first bold with the toolbar's button, save as `user-test.odt` in Documents, and export it as a PDF. Start Calc, enter 5, 12 and 25 in A1 to A3, and in A4 their sum by the sum button beside the input line, since `=SUM(A1:A3)` is known in an English session only: the functions' names follow the session's language. Then change A3 to 26, and save. Start Impress, give one slide a title, save, and show it with F5. Maximize Writer, press Ctrl+Shift+S and type a name without a click, then Escape; maximize Impress, press F5, then Escape. Close all three. Open the four files from the file manager by a double click.
* Sees: every button of the toolbars can be told from the toolbar. The name goes into the dialog. A4 shows 42, then 43 by itself. The slide fills the screen, and Esc leaves it. Each file opens in its program as it was saved, the bold line and both languages with it. The PDF shows the same page, and its text can be selected.
* Time: menu to Writer's window.
* Pictures: `u11-writer`, `u11-calc`, `u11-impress`, `u11-pdf`.

### U12: Java 8 and Java 25

Q, in a terminal. A project takes one of the two through `with-java8` or `with-java25`, as Java's page says. There is no plain `java`.

* Steps: in `~/user-test/java-8`, `mkdir -p out && with-java8 javac -d out src/Total.java && with-java8 java -cp out Total`. The same in `java-25` with `with-java25`. Then compile each with the other one. As `second`, `with-java25 java -version`.
* Sees: `Java 1.8.0_` and the build, `total: 42 som, 2A in hexadecimal`; `Java 25` and the build, `total: 42 som`. With the other Java neither compiles: in one the package `javax.xml.bind` does not exist, and in the other `record` is a symbol that Java 8 cannot find. The choice in a project changes nothing for the other project or the other user.
* Pictures: `u12-both`.

### U13: IntelliJ IDEA

L.

* Steps: start IDEA from the menu. Its first window is JetBrains' User Agreement: unless the owner has accepted it, take its picture, press Exit, start IDEA again and stop there. Otherwise open `~/user-test/java-25`, trust it, and choose Java 25 if it asks for an SDK. Open `Total.java`, run it from the arrow beside `main`. Change 25 to 26, run again. Click beside `return sum;` for a breakpoint, debug, read `sum`, resume. Quit, start again.
* Sees: a bar shows the indexing, which comes to its end, and the code then shows no false errors. The run prints `total: 42 som`, then 43. The debugger stops on the line and shows `sum = 43`. The second start opens the same project with its breakpoint. Where IDEA will not go on without the agreement or a licence, that window is the result, whole and readable, and the same at the second start. The rest goes to the owner's list.
* Time: menu to the project's window; to the end of indexing; to the first run's output.
* Pictures: `u13-run`, `u13-debug`, or `u13-agreement`.

### U14: Rider and CLion

L.

* Steps: each begins with the agreement of U13, and the same holds for it. Start Rider, open `~/user-test/dotnet/Total.csproj`, run, set a breakpoint at `return sum;`, debug, read `sum`, quit. Start CLion, open `~/user-test/cmake`, accept the toolchain it finds, build, run, and do the same with the breakpoint. Start each again.
* Sees: `C#: total: 42 som` and `C++: total: 42 som`; each debugger stops and shows 42; each comes back to its project. Where the agreement or a licence is asked for, as in U13.
* Time: menu to window, and to the first output, for each.
* Pictures: `u14-rider`, `u14-clion`, or `u14-rider-agreement`, `u14-clion-agreement`.

### U15: VLC

L.

* Steps: open `clip.mp4` from the file manager by a double click. On the first start's "Privacy and Network Access Policy" clear the network access, then Next, Next and Finish. Click the middle of the bar. Under the button with the speech bubble, Languages and tracks, choose each of the two subtitles. Pause and go on with Space. Enter full screen and leave it with F. Maximize the window and make it smaller again. Quit, open the clip again.
* Sees: VLC opens, in one window that holds the picture and its controls. The picture moves evenly, and the second it shows is the second on VLC's clock, after the jump too, near 60. The subtitle at a tenth second names that second, in Russian and in Kyrgyz, every letter drawn. The sound's stream runs while the clip plays and stops with it. In full screen nothing but the picture is left once the controls fade. Beside a picture of another shape than the window it is black, and no other window shows through. The reopened clip plays from its beginning; this VLC is built without the media library that remembers the place.
* Pictures: `u15-middle`, `u15-kyrgyz`, `u15-maximized`.

### U16: Blender

L.

* Steps: start Blender. Press Continue in its first window, and Escape in the one that follows. Turn the view. Select the cube, `G`, `X`, `2`, Enter. Save as `~/user-test.blend` with File, Save As. Render with F12, and save the picture with the render window's Image, Save As, pressing the button of the file window. Use the menus and not Alt+Shift+S, whose first two keys change the keyboard. Quit, start again, open the file from File, Open Recent.
* Sees: the view turns smoothly with the pointer's middle button. The cube moves two units and is there after the reopening. The render shows the cube lit, in the place it was moved to, with its progress on the way. The round names the renderer and whether the GPU or the processor did it.
* Time: menu to window; the render.
* Pictures: `u16-scene`, `u16-render`.

### U17: Minecraft's demo in Prism

L, with no account.

* Steps: start Prism from the menu; if it offers to add a Microsoft account, press Finish without one. Add an instance with the version it offers, the newest. Open the arrow beside Launch, choose Launch Demo, answer No to the question of an account, and give the player a name. In the game, press Continue on its first page and then Play Demo World. Walk with W, look around, break a block and leave the hole. Press F3 for the frame rate and the place. Save and quit to the title, quit the game. Launch the demo again, Play Demo World, Continue Playing.
* Sees: the launcher shows the download's progress and needs no sign-in for the demo. The world draws without holes or wrong colours, follows the keys and the pointer, and its sound's stream runs. The hole and the player's place, by F3, are as they were left.
* Time: launch to the title; the frame rate after a minute of play.
* Pictures: `u17-world`, `u17-returned`.

### U18: Telegram and Slack

Q, to the sign-in window and no further.

* Steps: start Telegram from the menu and press Start Messaging. Change its language to Russian in Settings, Language; in a Russian session its first window offers that itself, under the button. Quit by closing the window, start again. Start Slack and press its sign-in button. Return to Slack's window, quit, start again.
* Sees: both windows open whole, with their own icons in the panel. Telegram reaches its sign-in page, changes its language at once and keeps it over the restart. It has Russian in its list, and Kyrgyz only by the link its Readme gives. Slack hands the sign-in to the browser, which opens Slack's page. A quit leaves no process behind.
* Time: menu to window, for each.
* Pictures: `u18-telegram`, taken before its code appears, and `u18-slack`.

### U19: ChatGPT and Claude

L, to the sign-in and no further.

* Steps: start each from the menu and press its sign-in button, which is Get started in Claude. Return from the browser that ChatGPT opens. Close the window, look at the panel's tray, open the window from there and quit with Ctrl+Q. Start each again.
* Sees: each has a window of its own, not a browser's tab, with readable text. ChatGPT hands the sign-in to the browser; Claude shows its sign-in page in its own window. A closed window leaves its program in the tray, and Ctrl+Q ends it.
* Time: menu to window, for each.
* Pictures: `u19-chatgpt`, `u19-claude`.

### U20: Unity Hub

L, to the Hub's licence terms and no further. They come before any sign-in, and the owner accepts them. The editor's terms leave its activation and its use to the owner too.

* Steps: start Unity Hub from the menu, read what it shows, press Disagree, which ends it, and start it again.
* Sees: the window is whole and readable, and shows the terms both times. If the owner has accepted them: it asks for a sign-in, and does not download an editor again.
* Pictures: `u20-hub`.

### U21: Steam

L.

* Steps: start Steam from the menu. Let it update itself. Quit at its sign-in window, start again. If the owner has already signed in and Counter-Strike 2 is there, then instead: start the game from the library, a practice round against bots, play for three minutes, quit.
* Sees: a window with the update's progress within seconds, then the sign-in window, its text readable. The first start downloads 505 MB and then 483 MB, and a window shows how far each has come. The second start reaches the sign-in window in some 10 s. In the game: the picture is whole, the player follows the keys and the pointer, sound's stream runs, and quitting returns to the desktop as it was.
* Time: menu to the first window; to the sign-in window; in the game, the frame rate by its own counter.
* Pictures: `u21-update`; `u21-steam`, with the code beside the sign-in covered; `u21-cs2` if it was played.

## For the owner

### After the test

The chat sends the owner the pictures and these to try, in QEMU or on the Lenovo. None needs a sign-in, and the review waits for them no longer than `AGENTS.md` says.

* Install a program with one command, find it in the menu, and remove it again (U2).
* Connect to the Lenovo from the Mac with Microsoft's Windows App, leave a line unsaved, close the app, connect again (U8).
* Open the C project in VS Code, change a number, build it and look at the difference (U10).
* Choose Russian or Kyrgyz in Language, log in again and write a line (U5).
* Play Minecraft's demo (U17).

### At the final sitting

These need the owner's accounts or the owner's yes, and no agent does any of them. Each is prepared up to its sign-in or its agreement. They hold nothing; what fails becomes a card.

| What | The owner does | Then it should be so |
|---|---|---|
| Tailscale | approves the Lenovo on the tailnet, then takes a phone or the Mac off the home network | SSH and the remote desktop reach the Lenovo by name from outside, and still do after it has moved to another network |
| Remote desktop on a phone | connects with Microsoft's app on the iPhone or an Android phone | the desktop fits the screen, and typing, a tap and a scroll work as on Windows |
| Telegram | signs in, sends `note.txt` to Saved Messages | it arrives on the phone, and a restart asks for nothing |
| Slack | signs in by the browser, sends a message to their own account | the browser returns to Slack by itself, and a restart asks for nothing |
| ChatGPT, Claude | signs in to each, attaches `note.txt` and asks what it asks | the answer is 42 som, and the conversation is there after a restart |
| IDEA, Rider and CLion | accepts JetBrains' User Agreement in each, and activates Rider, CLion, and IDEA if it asks | U13 and U14 go to their ends |
| Unity | accepts the Hub's terms, signs in, takes the Personal licence, makes a project from the 3D template, moves an object, presses Play, saves | the object is where it was left after the project is opened again |
| Steam and Counter-Strike 2 | signs in; once the game is in, a round against bots, then an ordinary online match | the match is played to its end, with no removal from the server, at the frame rate that the game's own card measured |

## Not in this test

* Faults forced on purpose, such as a power cut in the middle of an update, and long or fast runs. They are in the features' own cases and the release's.
* What does not hold the release: io_uring, FUSE's writeback and passthrough, the remote desktop over UDP or for two users at once, and the kernel's overlay.
* The GNU root's programs: Zoom, OBS, the browsers and the games. They stay on that root, which remains the machine's fallback, and the release's native cases run them there. The plan names no task that brings them to the new system.

## The round after the fresh install

The Lenovo was installed afresh at 18:57 (UTC+6) on 20 December, at 12aa68c3a, with the memory list's swap partition and settings. Rounds 1 to 4 had passed by then, but the owner had since used the machine for a day, and what the owner met there became the memory, remote desktop, driver and program work of 19 and 20 December. This round tests that work as the owner meets it, at the milestone's head once the last memory fixes are merged, on the manager's go. U1 to U21 are not done again, but for the parts of them that the scenarios below repeat. Both halves are done by loops that wrote none of the features below and none of the memory list's rules.

### The owner's words

* R10, the memory list. The Lenovo stopped answering at 13:09 on 19 December while the owner ran Unity and CLion on it by remote desktop: Windows App lost the connection several times, showed a black screen, and then took no new connection, and the machine waited for a hand at its power button. The owner approved the memory list at 18:23 that day, its "Lenovo settings" and its "Kill rules", with "the Lenovo trial of the whole list, against the list's acceptance, then the fresh install". What the owner must find: under a load as heavy, the desktop and SSH keep answering, a runaway is ended, and nothing of the owner's is lost.
* R11, Rider: "rider fails to create a project", on 19 December.
* R12, CLion: its debugger showed no local variables, at 13:09 on 19 December.
* R13, Unity: the Editor's main window was white and its New Scene window black, at 13:09 on 19 December; once it drew, its Scene view drew red in bands. The owner starts the Editor from Unity Hub.
* R14, Telegram: only its icon in the tray, and no window, at 12:13 on 19 December.
* R15, a Source game in place of Counter-Strike 2: "If Portal 2 works, I don't care, it is probably the same Source engine" and "I just need proof, Source games do work".
* R16, the remote desktop, on 19 and 20 December: a picture far worse than a remote session to the Mac over the same network, at 12:14; Print Screen did nothing; Jump Desktop could not sign in with the right name and password, where Windows App could; Home, End, Page Up and Page Down from keyboards without them and from a Mac's small keyboard; and a session left with no panel after the stall.
* R17, the owner's USB keyboard and mouse, which share a hub's translator, while the camera streams: in the driver's trials the mouse left the hub for 1.3 s at a time, a pointer that stops for a second and a half.
* R18, Tailscale: the Lenovo on the owner's tailnet again after a restart, by its name and with no new sign-in, as R6 asked ("make it part of our net").
* R19, the owner's class of 21 December, through the manager at 20:46 on 20 December: the priority is "the instructor software (OBS, Zoom, the JetBrains IDEs, Unity, Code) and that the desktop, the remote desktop, sound, camera and network work". OBS Studio and Zoom came to the installed system that evening, from the GNU root (#6680).

The owner handed the machine and its signed-in accounts to testing on 19 December: "so that you can do testing on the machine", "the notebook is yours".

### The machines

#### QEMU on WSL

The machine of rounds 1 to 4 with Unity Hub and the Lenovo's memory settings: [machine/qemu.nix](../../tests/fixtures/user-test/machine/qemu.nix) imports `nix/apps/unity` and `nix/memory`, and a second disk of 8 GiB holds a swap partition labelled `swap`, as the Lenovo's 16 GiB of memory have 16 of swap. [qemu.sh](../../tests/fixtures/user-test/qemu.sh) makes it, starts it with that disk and the forwards of U7 to U9, prepares it with `prepare.sh`, takes its pictures, probes it over SSH and drives the remote desktop's client on the host:

```sh
sh tests/fixtures/user-test/qemu.sh make
sh tests/fixtures/user-test/qemu.sh start
sh tests/fixtures/user-test/qemu.sh prepare
```

The preparation ends with a restart, after which the hour begins at the login window.

* A machine made and prepared before the go takes a later head's kernel: `make ARCH=x86_64 rach2` in a tree at the head, `qemu.sh stop`, and `qemu.sh start build/x86_64/rach2/kernel`, which starts the menu's line with that kernel. The machine and the passwords that `prepare` gave it are in one directory, `build/user-test/machine` or the one `RACH2_DESKTOP` names, so that the tree at the head reaches a machine of an earlier tree through `RACH2_DESKTOP`. When the head has changed anything under `nix/`, `utils/` or `tests/fixtures/` since the machine was made, it is made and prepared again.
* `qemu.sh shot NAME` keeps a picture of the machine's own screen as `build/user-test/round-5/qemu/NAME.png`, and `qemu.sh run keys|type|click|move` works its keyboard and pointer, as run.sh and `nix/reference/run.sh` describe them.
* `qemu.sh client start` connects the client of [rdp/measure](../../rdp/measure/Readme.md)'s "A client to use by hand" as `second`, on a screen of the host; `qemu.sh client xdotool ...` gives it keys and the pointer, `qemu.sh client shot NAME` keeps a picture of the remote session under the same directory, and `qemu.sh client measure ...` runs `rdp-measure`, which takes the desktop from the client's window; `client start` connects it again.
* `qemu.sh probe SECONDS` opens a new SSH connection every 2 s, prints the time each took, and ends with the count of those over 3 s and of those that failed.

#### The Lenovo

The installed system of the fresh install, started once on a trial boot of the head's kernel, as the `machine` skill says. Nothing is switched or committed, and U24's restart, the round's last step, returns the machine to the installed kernel.

* The owner's account, OWNER, numbered 1000, has what no test account has: Rider and CLion activated, Unity's licence and the project `~/Ball`, and Steam signed in with Portal 2 installed. The scenarios that need them run its programs as the cards of 19 and 20 December did, on a desktop of its own drawn on the GPU that no screen shows: Rider and CLion by [desktop.sh](../../nix/apps/rider/desktop.sh) `-r`, Unity's Editor by [editor.sh](../../nix/apps/unity/editor.sh) `-r`, and Portal 2 by [headless.sh](../../nix/apps/steam/headless.sh) `-s -a`. Keys and the pointer reach that desktop by `desktop.sh -x OUT python3 xtest.py ...`, and `desktop.sh -p OUT NAME` keeps its pictures; the other two runners take the same `-x`, and keep pictures every 15 s.
* The remote desktop is that of `test`, the development login, with a password made for the round and kept in `build/flow/user-test/passwords` on the Mac. It is enrolled on a listener of the round's own by `sh tools/lenovo/memaccept/target.sh DIR enrol test PORT < PASSWORD`, which `target.sh DIR clean` stops, so that `/var/lib/rdp` stays as it is. Its clients are on the Mac: Windows App, Jump Desktop, and `rdp-measure` for the figures.
* The probes are from the Mac: `ping -i 0.2 LENOVO`, and an SSH command on a new connection every 2 s, timed as `qemu.sh probe` times it.
* The machine is the owner's. Every step stops, and the machine is left, the moment the owner connects at the machine or remotely; the runners stop by themselves then. Nobody types a password, licence or key of the owner's or accepts terms: a step that asks for one stops at its prompt, and its picture is the result. Nothing of the owner's is written but what the programs write themselves, and what a scenario makes, a solution or a copy of a project, is removed at its end; the owner's files on `/data`, `/var/lib/tailscale` and `/var/lib/rdp` are never written. Sound goes to the runners' null sinks, the machine stays at `mixer vol 1`, and no step takes the machine's own screen.

The round's Lenovo half ran instead on the update the manager installed on the evening of 20 December, at 6b767654d, with no trial boot and so no U24, as #6690 asks. The owner's account runs each program on a desktop of its own, on copies of its files, with its home read only, and [user-test-lenovo/](user-test-lenovo/) has the runners, which [go.sh](user-test-lenovo/go.sh) starts by name:

* OBS, Zoom and VS Code, and U32's and U37's players, in the remote desktop's own Xfce session, as `desk.sh` of #6689 starts it, with a null sink; [session.sh](user-test-lenovo/session.sh) gives that session the camera and the microphone, which `desk.sh` hides, and the test's files. Only Zoom's session has the network, and it has no copy of the owner's sign-ins.
* Rider, CLion and IntelliJ IDEA, which opens `java-25` and runs it as U13 does, and Unity's Editor, by [run.sh](user-test-lenovo/run.sh) on `nix/apps/rider/desktop.sh`, with no network and a copy of the project bound over the owner's. [rider.prep](user-test-lenovo/rider.prep) takes the interim `-Duser.timezone` out of Rider's copied options and has Rider draw through Xwayland, since on Wayland XTEST does not reach it. The keyring's prompt in these runs is the run's own desktop's, on Wayland too; it is ended by its PID in the run's control group, `/sys/fs/cgroup/rach2-desktop-*`.
* U25 by `test`'s listener of the round, made and removed by `target.sh`, from FreeRDP's client on the testing host through an SSH tunnel over the tailnet, by [client.sh](user-test-lenovo/client.sh); Windows App and Jump Desktop are the Mac's, so U26 and Windows App's look go to the owner's list.
* U27 and U31 are #6689's proofs of the same install, and U23 is left out: a runaway on the owner's machine is the memory list's acceptance and not a look by hand.

### Order

* QEMU: U22, U36, U33, U27, U37, U25, U23, then U24, whose restart ends the hour.
* The Lenovo: U22, U38, U34, U35, U33, U32, U27, U25, U26, U28, U29, U30, U37, U31, U23, then U24, whose restart ends the trial boot. The instructor software of R19 comes first.
* The QEMU half has no OBS, Zoom or JetBrains IDE. OBS and Zoom run from the GNU root, which the machine's disk has not, and each IDE takes 5 to 8 GiB; the Lenovo has all of them with the owner's camera, and #6680 ran OBS and Zoom in QEMU with a GNU root an hour before the round.

### Pictures and faults

The pictures are named as in rounds 1 to 4, under `build/user-test/round-5/HALF/`, with no password, name or address in them; the owner's projects are not private, but nothing else of the owner's home is pictured. A fault is what "What counts as a fault" says, and in U23 also: an SSH probe over 3 s or one that fails, a gap of ping's over 1 s, a click or a letter that the screen shows over a second late, a process ended other than the runaway, and a line typed and not saved that is gone. Each fault becomes a card at once, at the top of the board.

### Scenarios of the round

| ID | Scenario | Requests | Q min | L min |
|---|---|---|---:|---:|
| U22 | The installed system and its memory settings | R10 | 3 | 2 |
| U23 | A heavy load and a runaway | R10 | 12 | 10 |
| U24 | Back on the tailnet after a restart | R18 | 6 | 4 |
| U25 | The remote desktop's picture, screenshots, keys and panel | R16 | 15 | 8 |
| U26 | Jump Desktop | R16 | | 3 |
| U27 | Telegram's window | R14 | 4 | 3 |
| U28 | Rider: a new solution | R11 | | 7 |
| U29 | CLion's debugger | R12 | | 6 |
| U30 | Unity's Editor on Vulkan | R13 | | 7 |
| U31 | Portal 2 from Steam | R15 | | 6 |
| U32 | The keyboard and the mouse while the camera streams | R17 | | 3 |
| U33 | VS Code for a lesson | R19 | 4 | 3 |
| U34 | OBS Studio: the screen, the camera and the microphone | R19 | | 6 |
| U35 | Zoom to its sign-in, with the camera and the sound | R19 | | 4 |
| U36 | Unity Hub | R19 | 2 | |
| U37 | Sound | R19 | 4 | 2 |
| U38 | Wi-Fi | R19 | | 2 |
| | Total | | 50 | 80 |

The Lenovo's 80 minutes are over the hour: U31, U23 and U26 come last there and are left where the hour ends, and the round says which.

### U22: the installed system and its memory settings

* Steps: Q: from GRUB's menu, log in as `desktop` and open the terminal. L: the trial boot's login window, then SSH from the Mac. In the terminal or over SSH: `swapon --show`, `sysctl vm.swappiness vm.page-cluster vm.watermark_scale_factor vm.overcommit_memory`, `grep -r . /sys/module/zswap/parameters`, `free -m` and `systemctl --failed`; as the administrator, `cat /proc/$(pidof -s rdpd)/oom_score_adj`, and the same for `tailscaled` and `systemd-journald`. L also: `uname -v`, which names the head's kernel, and `tailscale status`.
* Sees: the login window as before, with no wait for the swap. The swap partition labelled `swap` at priority 10, Q of 8 GiB on the second disk and L of 16 GiB, empty. zswap on, with `lz4` and 20 percent. The settings 100, 0, 125 and 0. rdpd, tailscaled and journald at -1000. No unit failed. L: LENOVO on the tailnet, signed in.
* Pictures: `u22-settings` (Q, the terminal); L keeps the session's text as `u22-settings.txt`.

### U23: a heavy load and a runaway

The load that stopped the Lenovo on 19 December was Unity and CLion, opened by remote desktop beside the day's other programs. The runaway is a program that takes memory without end, as a program with a leak does: `python3 -c 'import os; a = [os.urandom(1 << 20) for _ in iter(int, 1)]'` keeps one more mebibyte of random bytes, which nothing can compress, for as long as it lives.

* Steps:
  1. From the host or the Mac, start the probes and leave them to the end: Q: `qemu.sh probe 900`; L: ping and the SSH probe.
  2. The load. Q: as `desktop`, open Firefox with three pages of the outside, LibreOffice Writer with a line typed and not saved, VS Code on `~/user-test/c`, Telegram, and Mousepad with a line typed and not saved. L: start in OWNER's account Unity's Editor on `~/Ball` as U30 does, CLion on the project of U29 and Rider as U28 does, each on its own desktop; then connect `test`'s remote desktop from the Mac with Windows App, and open Firefox with three pages and Mousepad with a line typed and not saved.
  3. In a terminal of the session, Q the machine's and L the remote one, start the runaway. In a second terminal, `free -m` from time to time. Every 15 s, until the runaway ends: move the pointer over the panel, open the menu and close it, type a word into Mousepad, and look at the panel's clock. Take the picture `u23-load` once `free -m` shows swap in use.
  4. When the runaway's terminal says `Killed`, as the administrator: `journalctl -k -b --since -10min | grep -i -E 'kill|stall|out of memory'`, `free -m`, `swapon --show`.
  5. Q: save Writer's document as `heavy.odt` with Ctrl+S. Start the runaway once more, and while it grows, type a second line into Writer and save again. L: start it once more too, with its Unity, CLion and Rider still open.
  6. Stop the probes. Q: close Writer and open `heavy.odt` from the file manager. L: read each runner's status and last picture.
* Sees: the desktop goes on answering the whole time: the pointer, the menu and each letter within a second, and the clock moves on each minute. Each runaway is ended by itself, alone, within about two minutes of the first slowing and before swap is full; its terminal says `Killed`, and the kernel's line names it, its sizes and its reason, `swap`, `stall`, `no progress` or `out of memory`. Every other program is still there with its lines not saved, and the remote session (L) never drops. No SSH probe takes over 3 s or fails, and ping (L) has no gap over 1 s. Swap holds pages under the load and gives most of them back after it. The document saved under the load opens with both its lines.
* Time: from each runaway's start to its kill; the longest SSH probe and, L, ping's longest gap.
* Pictures: `u23-load`, `u23-killed` (the terminal that says `Killed` and the programs beside it), `u23-reopened` (Q, the saved document).

### U24: back on the tailnet after a restart

* Steps, Q: join the machine to the test's control server and log in from `allowed`, as U7 does, with `sh tests/fixtures/user-test/qemu.sh run ssh` in place of `sh $run ssh`. As the administrator, `systemctl reboot`. At the login window, and with no join again, log in from `allowed` with the same `ssh -p 18446`, and there `tailscale status` and `ping -c 3 allowed`. Log in as `desktop` and open `http://allowed/` in Firefox.
* Steps, L, the round's last: clean the round's listener, then from the Mac `ssh` to LENOVO by its Tailscale name and `tailscale status` there. `systemctl reboot`. Once the machine is back: `ssh` by the same name, `tailscale status`, `uname -v`, and `nc -z` on the remote desktop's port by that name.
* Sees: the machine is back on the tailnet by itself, with the same address and name, within a minute of its login window, and asks for no new sign-in or key; names resolve. L: the installed kernel, not the trial's, runs after the restart.
* Time: from the login window, or the boot's end, to the first login by name.
* Pictures: `u24-allowed` (Q, Firefox at `http://allowed/` after the restart); each half keeps the text of the logins by name as `u24-before.txt` and `u24-after.txt`, with no address in them.

### U25: the remote desktop's picture, screenshots, keys and panel

As U8, at a login window with nobody logged in. Q: `second` with `second-rdp`, by `qemu.sh client`; its pictures are the client's screen. L: `test` with the round's password, from the Mac's Windows App over the local network, at the size of the Mac's screen.

* Steps:
  1. Connect. Copy `rdp/measure/page.html` to the machine and open it in Firefox as `page.html#scroll`, since the page alone fits one screen (Q: `qemu.sh run ssh 'cat > /tmp/page.html' < rdp/measure/page.html`). Scroll it by the wheel for a few seconds, stop, and look at the text.
  2. `rdp-measure -n 30 -e 30 scroll` against `page.html#scroll` at its top (Q: `qemu.sh client measure -n 30 -e 30 scroll`), then connect the window again.
  3. Open Mousepad and press Print, and in the screenshot's window save into Pictures. Then Alt+Print with Mousepad in front, and Shift+Print, dragging a region. Then the keys for keyboards without Print: Q, Super+Shift+S, Super+Shift+3 and Super+Shift+4; L, Command+Shift+3 and Command+Shift+4 on the Mac's keyboard, which Windows App sends as Super. Q also at the machine, in `desktop`'s own session: `qemu.sh run keys print`.
  4. In Mousepad type five lines of a few words. With Num Lock off: Home, End, Page Up, Page Down, Delete at a line's start, and Insert followed by a word. With Num Lock on: the keypad's 7, 1, 9, 3 and its point. L: from the Mac's keyboard Fn+Left, Fn+Right, Fn+Up, Fn+Down and Fn+Delete.
  5. In a terminal, `pkill -KILL -f -x xfce4-panel`, as a panel that the OOM killer ends; the process's own name is NixOS's wrapper's, `.xfce4-panel-wr`, and a panel ended by SIGTERM was asked to quit and stays ended, as under X11 ([nix/Readme.md](../../nix/Readme.md)). Wait, then open the panel's menu and its volume control.
  6. Close the client, connect again (L: by the Tailscale name), and log out from the menu.
* Sees: text at rest is sharp within half a second of the scroll's end, with no blocks or smear, and the scroll moves evenly. L: at least the frames a second of the release's server and text sharp in under 0.5 s, as task 6604 measured at the same size ([rdp-results.md](rdp-results.md)); Q codes in software, and its figures are recorded. Each screenshot key opens the screenshot's window with what it names: the whole screen, the window in front, or the region dragged, and the saved file is in Pictures; the same at the machine. Each navigation key does what its name says, Delete takes the character after the cursor, and the keypad types digits and a point with Num Lock on. The panel comes back by itself within seconds, with every plugin and its volume control working. The second connection finds the same windows; the log out ends it.
* Time: rdp-measure's frames a second, freezes and time to sharp text; the panel's return.
* Pictures: `u25-still`, `u25-print` (the screenshot's window in the remote session), `u25-keys` (Mousepad after the keys), `u25-panel`, and Q `u25-print-local`.

### U26: Jump Desktop

L, from the Mac.

* Steps: in Jump Desktop, add a connection to LENOVO's round listener by RDP with `test` and the round's password; connect over the local network, then by the Tailscale name. Type a line in Mousepad, press Fn+Left and Fn+Right in it, and disconnect.
* Sees: the sign-in is accepted the first time, and the desktop comes in seconds, as in Windows App. If Jump Desktop is not on the Mac, or adding a connection needs the owner's account, the scenario goes to the owner's list.
* Pictures: `u26-jump`.

### U27: Telegram's window

To its sign-in page and no further.

* Steps: Q: as `desktop` at the machine, start Telegram from the menu; minimize its window and bring it back by a click on its tray icon, minimize it again and bring it back by the tray menu's Open Telegram, and quit from the tray's menu. Before the sign-in, closing the window ends Telegram, as upstream does at its welcome page, so the window is minimized instead. Then the same in `second`'s remote session. L: the same in `test`'s remote session, whose desktop is drawn on the GPU.
* Sees: the window opens within seconds, whole, with the sign-in page; a minimized window comes back to the front from the tray's icon and from its menu; quitting leaves no process. In the remote sessions the window shows as at the machine, not only the tray's icon.
* Time: menu to window, for each.
* Pictures: `u27-local` (Q), `u27-remote`.

### U28: Rider: a new solution

L, in OWNER's account, by `desktop.sh -r` with Rider and no project.

* Steps: Rider opens at its welcome window. New Solution, Console, the default name and the installed SDK, and Create. Build, then Run. Close the solution and quit Rider. Remove the solution it made.
* Sees: the welcome window with no project, and the templates listed. The solution opens with `Program.cs`, with no "Unable to expand project template". Build succeeds with no error, and Run prints `Hello, World!` and exit code 0. If Rider asks for a licence or terms, that window is the result and the rest goes to the owner's list.
* Time: start to the welcome window; Create to the open solution; Run to its output.
* Pictures: `u28-templates`, `u28-solution`, `u28-run`.

### U29: CLion's debugger

L, in OWNER's account, by `desktop.sh -r` with CLion, on a copy of `tests/fixtures/user-test/cmake` that OWNER owns, under `/data/trial/user-test`, removed at the end.

* Steps: open the project, and take the Debug profile and the toolchain CLion finds. Click beside `return sum;` for a breakpoint and start Debug. Read the Variables view; step over once; resume. Quit CLion.
* Sees: the program stops on the line, and the Variables view shows `sum = 42` and `prices` with its three numbers. Resuming prints `C++: total: 42 som`. As in U28 for a licence.
* Time: start to the project's window; Debug to the stop.
* Pictures: `u29-variables`, `u29-output`.

### U30: Unity's Editor on Vulkan

L, in OWNER's account.

* Steps: start Unity Hub on `~/Ball` as its user does, by `editor.sh -h -r`; it stops at the login keyring's prompt, as task 6614 found, which only the owner's own session has unlocked. Then open `~/Ball` in the Editor by `editor.sh -r -a -force-vulkan -c 'New Scene'`. Look at the Scene view, enter Play mode for a few seconds with Ctrl+P, and leave it. Close the Editor without saving.
* Sees: the main window drawn whole, not white, and the Scene view drawn, not black, with no red bands, which [bands.py](../../nix/apps/unity/bands.py) confirms on the picture. Play mode starts and stops. The Editor's log names Vulkan on the HD 4400, and the GPU's reset counts stay as they were. The Hub's keyring prompt is recorded and goes to the owner's list.
* Time: start to the main window.
* Pictures: `u30-keyring`, `u30-scene`, `u30-play`.

### U31: Portal 2 from Steam

L, in OWNER's account, by `headless.sh -s -a OWNER 620 OUT 300 'Portal 2/portal2.sh' -game portal2 -steam`.

* Steps: at the game's menu, New Game, and play the first chamber for a minute by keyboard and pointer, with `cl_showfps 1` from the console. Quit the game from its menu.
* Sees: the menu within a minute of the start, the chamber drawn whole with no holes or wrong colours, the player follows the keys and the pointer, the game's sound runs on the runner's sink, and quitting ends every process of the game.
* Time: start to the menu; the frame rate after a minute of play.
* Pictures: `u31-menu`, `u31-play`.

### U32: the keyboard and the mouse while the camera streams

L, with the owner's keyboard and mouse on the hub as the owner left them.

* Steps: show the camera for two minutes in a window of `test`'s remote session, `mpv av://v4l2:/dev/video0`, while `/data` takes a large file, `dd if=/dev/urandom of=/data/trial/user-test/big bs=1M count=3072 conv=fsync`, removed after. Over SSH meanwhile, `journalctl -k -f` and `ls -l /dev/input/by-id`.
* Sees: the camera's picture moves evenly, at its rate; the kernel logs no disconnect of the keyboard's or the mouse's port, and both stay in `/dev/input/by-id` throughout. Whether the pointer and the keys answer in that time needs a hand on them, and goes to the owner's list.
* Pictures: `u32-camera`.

### U33: VS Code for a lesson

Q: as `desktop` at the machine. L: in `test`'s remote session.

* Steps: start Visual Studio Code from the menu and open the folder `~/user-test/c` (L: a copy of `tests/fixtures/user-test/c` in `test`'s home), trusting it. In `total.c` change 25 to 26 and save. In its terminal, `make run`. Open Source Control and click `total.c`. Make the editor's text larger with Ctrl+=, twice, as for a projector, and back with Ctrl+-, twice. Quit, start again.
* Sees: the window within seconds, whole, its text sharp. The program prints `C: total: 43 som`, and the difference shows 25 against 26. The text grows and shrinks at once. The second start comes back to the folder and the file.
* Time: menu to window; `make run`.
* Pictures: `u33-code`, `u33-diff`.

### U34: OBS Studio: the screen, the camera and the microphone

L, in `test`'s remote session, as #6680 proved it in the owner's account.

* Steps: start OBS Studio from Multimedia. If it offers its auto-configuration, choose recording and accept what it finds. Add the source "Screen Capture (PipeWire)": slurp tints the screen, and a click takes it. Add "Video Capture Device (V4L2)" with the camera, and keep "Mic/Aux" in the mixer. Start Recording, speak nothing, wait 10 s, Stop Recording. Over SSH, `ffprobe -show_streams -show_format` on the file it names. Quit OBS.
* Sees: the preview shows the screen and the camera's picture, which moves; the mixer's Mic/Aux moves with the room's sound. OBS does not end by itself. The file has one video and one audio stream and lasts about 10 s plus the clicks. Quitting leaves no process.
* Time: menu to window; the source's choice to the screen in the preview.
* Pictures: `u34-sources`, `u34-recording`.

### U35: Zoom to its sign-in, with the camera and the sound

L, in `test`'s remote session. Nothing is typed into Zoom.

* Steps: start Zoom Workplace from Internet. At its sign-in window, open its settings: Video, then Audio. Close them, quit Zoom from its tray icon, and start it again.
* Sees: the sign-in window within seconds, whole. Video lists the camera, `UVC Camera (0bda:579a)`, with its picture; Audio lists a speaker and a microphone, and the microphone's level moves with the room. The second start comes back to the sign-in window. A share of the screen needs a meeting whose host allows it, and goes to the owner's list.
* Time: menu to the sign-in window.
* Pictures: `u35-signin`, `u35-video`.

### U36: Unity Hub

Q, as `desktop`, to the Hub's licence terms and no further, as U20; the Editor is the Lenovo's, U30.

* Steps: start Unity Hub from Development, read what it shows, press Disagree, which ends it, and start it again.
* Sees: the window within seconds, whole and readable, with the terms both times; Disagree leaves no process.
* Time: menu to window.
* Pictures: `u36-hub`.

### U37: Sound

* Steps: Q: as `desktop`, open `~/user-test/clip.mp4` from the file manager by a double click, let it play past two beeps, at 10 and 20 s, and close it. Open the panel's volume control. On the host, read what QEMU's card played, the machine's `sound.wav`. L: in `test`'s remote session, play the same clip from that session's file manager; the round's listener carries the sound to the client, and the machine's own speakers stay at `mixer vol 1`. Read the session's sink with `pactl list sinks short` and the stream with `pactl list sink-inputs`.
* Sees: the clip plays with its picture moving, and the panel's volume control opens with the output's and the microphone's sliders. Q: `sound.wav` has the beeps at 10 s apart, and not silence. L: the stream runs on the session's sink while the clip plays, and the Mac hears the beep through Windows App at its own volume.
* Pictures: `u37-playing`, `u37-volume`.

### U38: Wi-Fi

L, over SSH, since the Wi-Fi window serves only an account at the machine's own screen ([nix/wifi](../../nix/wifi/Readme.md)).

* Steps: `ssh root@LENOVO sh -s < nix/wifi/first-start.sh`, then `wifi status` and `wifi list` as root, with no network's name in the round's text.
* Sees: each of the five checks `ok`, or the reason it is not; the radio up on its driver, a known network joined by itself with an address on `wlan0`, the cable's route the lowest, and networks in range listed with their signal.
* Pictures: none; the round keeps the text as `u38-wifi.txt`, with names and addresses left out.

### For the owner, after this round

The chat sends the owner the pictures and these to try. None needs anything the owner has not already set up.

* Open the remote desktop from the Mac, by Windows App or Jump Desktop, scroll a page, and read the text when it stops (U25, U26).
* Press Command+Shift+3 and Fn+Left in a remote session (U25).
* In Rider, make a new console solution and run it (U28).
* Open Ball from Unity Hub and look at the Scene view (U30).
* Play a minute of Portal 2 (U31).
* Start OBS Studio, add the screen and the camera, and record a few seconds; start Zoom and look at its camera and microphone in Settings (U34, U35).

What only the owner can do goes to the final sitting: opening a project from Unity Hub in the owner's own session, with its keyring unlocked, and finding Vulkan in the Editor's log; moving the mouse and typing while the camera streams (U32); Jump Desktop if it needed the owner's account (U26); and the load of 19 December itself, Unity and CLion in the owner's own remote session.

## Rounds

Each half's issue records each round: the scenarios that passed and failed, the fault cards, the times, the pictures' paths, and how the owner starts the tested build. A later round does again only what failed.

## The owner's own use

Not a scenario of this test: what the owner reported of the LENOVO in daily use, as evidence beside the rounds.

* 21 December, the owner's class, on the installed 1687f4b54 booted with `rach2.noncq`: the owner recorded the whole class in OBS and played the recording back in VLC; Zoom ran through the class with no hiccups, as seen from the instructor's desktop. Reported by the owner through the chat.
* The same class's demo, on the same system: the browser, Blender, Telegram, VS Code and CLion all worked well. Reported by the owner through the chat.
* On the same system: Portal 2 started from Steam and played with no complaint. Reported by the owner through the chat.
* A Zoom meeting link opened from the browser did not open the desktop Zoom (#6719); with an interim per-user handler the chat put in at 16:38, the owner found that it does. Reported by the owner through the chat. On the installed 5abdd7f23 on 22 December, a portal started on a desktop of its own gave a zoommtg: link to a stand-in zoom through the system's `Zoom.desktop`, with no chooser and the interim handler out of view; the handler was then removed, and `gio mime` still names Zoom.desktop for zoommtg:, zoomus: and zoomphonecall:. No browser was run in that check on the LENOVO; Firefox and Chromium opened the link in QEMU.
* The owner's course project, a FUSE file system, ported by the chat to FUSE 3 at the owner's order, builds and works on the same system (in `nix-shell -p fuse3 pkg-config` until #6721 gives the system FUSE 3's files). Docker's hello-world ran as the owner once the chat had added the owner to the docker group (#6720). Reported by the owner through the chat.
