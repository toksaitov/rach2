# 92 everyday apps: the user test

The plan of the user test of `milestone/92-apps`, as `AGENTS.md`'s Testing section asks before the review. Two loops that wrote none of the features do it at the branch's head once every task that holds the release is merged: a team loop in QEMU on WSL (#6208) and a loop of the manager's on a Lenovo trial boot (#6209). Both halves run at the same time, and each takes an hour at most.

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

A command that this plan does not give is looked up where a user would look: the menu, then the manual page, then the Readme of the part, beginning with [nix/Readme.md](../../nix/Readme.md). This plan was written before some of them were. Nobody who wrote a feature is asked. What cannot be found so in two minutes is a fault of its own, "undocumented", and the tester then reads the source and goes on.

Three accounts are used: `desktop` sits at the machine, `second` is another ordinary user, and `test` is the development login, the only one that may use Docker. "As the administrator" means as root.

### QEMU on WSL (#6208)

* The machine: the installed system of the branch's head on a disk of its own, as the suite of `tests/system/installed-desktop/` (#6194) makes it, under KVM, with 4 processors, 8 GiB of memory, `virtio-vga-gl`, sound, and user networking that reaches the outside and forwards host ports of 127.0.0.1 to the machine's 22, 3389 and 8080. It boots from its disk through GRUB, with no `-kernel`.
* Its disk: once the programs are in, less than 5 GiB above the reserve is free, so that U2's last step asks for more than fits.
* Keys and pointer go through QMP, the screen comes by `screendump`. `nix/reference/run.sh` does both, with its `keys`, `type`, `click` and `shot`, for any QEMU whose QMP socket is the file `qmp` in the directory that `RACH2_REFERENCE` names (#6110).
* The remote desktop's client runs on the host, as [rdp/measure](../../rdp/measure/Readme.md) describes under "A client to use by hand".

### The Lenovo (#6209)

* The trial boot of the head's installed system, after the checks of its boot. The owner's data and the installed system stay as they are.
* Announced on #6209 ten minutes before it starts, since it takes the screen and plays sound. The volume stays at `mixer vol 1`, and sound is judged by the stream's counters, not by ear.
* Keys by `tests/native/deskprobe.py keys`, the pointer by wlr-virtual-pointer as `tests/graphics/zoom.py` drives it, the screen by wlr-screencopy, where the desktop lets them; otherwise by the way #6194 used, which the round names.
* The remote desktop's client is Microsoft's Windows App on the Mac, as #6203 drove it. Where that needs a hand, `rdp-measure look`, `type` and `video`, built on the Mac by `make -C rdp/measure`, take its place, and the look of the Windows App goes to the owner's list.

### Before the hour

The tester does this before the clock starts, and writes the commit, the kernel's digest, `df -h` and `free -m` at the head of the round.

1. Install the half's programs, which #6207 leaves installed, and start none of them. QEMU: VS Code, LibreOffice, Java 8 and 25, Telegram, Slack, and `git`, `gcc` and `gnumake` in `desktop`'s profile. The Lenovo: IDEA, Rider, CLion and what they build with, VLC, Blender, Prism, Unity Hub with its editor, ChatGPT, Claude and Steam.
2. Make the test's files with [make.sh](../../tests/fixtures/user-test/Readme.md) and copy them to `~/user-test` of `desktop`, `container/` to `test`'s home, and `clip.mp4` to `second`'s.
3. Add `system/accounts.nix` to the machine's configuration and switch. Give each of the three accounts a password made for this round, with `passwd` as the administrator, and `second` another one for the remote desktop. They go into a file of the tester's alone under `build/flow/`, never into a comment.
4. Let `desktop` reach `second` over SSH: a key made by `ssh-keygen` for this round, in `second`'s `authorized_keys`.
5. Fetch what the scenarios would download, so that none waits on the network:
   * the two catalogues of U2, as `desktop`: `nix flake prefetch github:NixOS/nixpkgs/ac62194c3917d5f474c1a844b6fd6da2db95077d` and `nix flake prefetch nixpkgs`;
   * U3's and U4's systems: switch to each but `broken.nix` once, build that one without switching, and return to the first;
   * QEMU: `docker pull busybox:1.37`, and Prism's AppImage, [12.0.0 for x86-64](https://github.com/PrismLauncher/PrismLauncher/releases/tag/12.0.0), 98,427,192 bytes, SHA-256 `272c0a3278a8035dd3fcee9dc124783cc27d4c8b9f820684704034b0786b6863`, in `~/user-test`;
   * the Lenovo: `docker pull busybox:1.37`, and the game's files, by an instance of Prism's that is started once in demo mode and deleted.
6. Log everybody out and restart, so that the hour begins at the login window.

### Order

* QEMU: U1, U2, U10, U11, U12, U18, U5, U6, U9, U7, then U3 and U4, which restart the machine, and U8 last, at the login window of U4's last restart.
* The Lenovo: U8 first, at the login window, then U1 and the rest by number. U5 comes before U13, so that the programs open in Russian.
* While a program starts, indexes or downloads, the next one's window may be opened. A scenario that overruns its minutes by half is pictured where it stands, recorded and left.

### Pictures

Each scenario names its pictures. They are files `build/user-test/ROUND/HALF/NAME.png`, where `HALF` is `qemu` or `lenovo` and `NAME` is the name given, never in the repository. Each holds the moment that the "Sees" line describes. No picture shows a password, an account's name or address, or a QR code that signs somebody in: cover it, or take the picture before it appears.

### What counts as a fault

* A fault is what the owner would see as wrong: a feature that is missing, does not work, starts in a way a user would not expect, looks broken (garbage, a black or frozen picture, a window off the screen, text that cannot be read), loses the user's data or settings, shows one user's files or desktop to another, lets in somebody who gave a wrong password, or is so slow that a user would think it failed: no window and no sign of progress 30 s after a start, or input that visibly lags the keys.
* A program that ends by itself, or a kernel message of an oops, is a fault even when the work was saved.
* A slow start that ends well is recorded with its time, not filed.
* A step that only a sign-in opens is not a fault. The picture of the sign-in window is the scenario's result, and the rest is on the owner's list below.
* Each fault becomes a card at once, at the top of the board, with its picture, and the test goes on to the end.

## Scenarios

`Q` is QEMU, `L` the Lenovo. The minutes are each half's budget.

| ID | Scenario | Requests | Q min | L min |
|---|---|---|---:|---:|
| U1 | Starting and logging in | R1, R2, R4 | 3 | 2 |
| U2 | A program for one user: install, update, return, remove | R1 | 6 | |
| U3 | A new system, back to the old one, and one that fails | R2 | 7 | |
| U4 | A system that forgets what it was not told | R2 | 5 | |
| U5 | Russian, Kyrgyz and the keyboards | R9 | 4 | 2 |
| U6 | A directory of another account, mounted by a user | R3 | 4 | 2 |
| U7 | Into the machine over Tailscale and SSH | R4, R6 | 3 | 3 |
| U8 | The remote desktop | R7 | 6 | 8 |
| U9 | A container | R5 | 5 | 3 |
| U10 | VS Code and pip | R8 | 5 | |
| U11 | LibreOffice | R8, R9 | 6 | |
| U12 | Java 8 and Java 25 | R8 | 3 | |
| U13 | IntelliJ IDEA | R8 | | 6 |
| U14 | Rider and CLion | R8 | | 8 |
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

Q, as `desktop` in the desktop's terminal. The old catalogue stands for the one a user had half a year ago. Where the package manager's page gives a user other commands, use those and name them in the round.

* Steps:
  1. `nix registry add nixpkgs github:NixOS/nixpkgs/ac62194c3917d5f474c1a844b6fd6da2db95077d`, then `nix profile add nixpkgs#geany`. Start Geany from the menu and read Help, About.
  2. With that window open, `nix registry remove nixpkgs` and `nix profile upgrade geany`. Type in the open window, then start Geany again from the menu and read About.
  3. `nix profile rollback`, and read About in a new window.
  4. As `second`, over `ssh second@localhost`: `geany --version`, then `nix profile add nixpkgs#geany` and `geany --version`.
  5. As `desktop`, `nix profile remove geany`. As `second`, `geany --version` again.
  6. As the administrator, collect what nobody uses any more, as the package manager's page says, with `df -h /nix` before and after.
  7. As `desktop`, ask for `nixpkgs#texliveFull`, which takes 6 GiB, by the command the page gives for an installation within the space.
* Sees: the installation shows its progress and ends without root's password. Geany is in the menu within seconds, with no new login, and is 2.0; after the update 2.1, while the old window goes on working; after the rollback 2.0. `second` has no Geany until that account installs it, at once and with nothing downloaded, and keeps it when `desktop` removes it. Collecting gives space back and breaks no program in use. The last request is refused before anything is downloaded, with the volume, what is needed and what is free.
* Time: each command.
* Pictures: `u2-old`, `u2-updated` (both windows), `u2-refused`.

### U3: a new system, and back

Q. The administrator's configuration file and the commands are in the installation's page.

* Steps:
  1. As the administrator, add `system/mines.nix` to the configuration and switch, with `desktop`'s session open and a text editor in it with an unsaved line. Open the menu as `desktop`.
  2. Restart, log in, open Mines.
  3. Return to the previous system by its command. Open the menu.
  4. Add `system/broken.nix`, make that system the one for the next start without switching to it, restart, and touch nothing. Then take it out of the configuration again.
* Sees: the switch says what it changes and ends in a plain success. Mines is in every user's menu, the open session and its unsaved line are untouched, and the choice holds over the restart. The return takes Mines out again and leaves the users' files and their own programs. The system that cannot be reached is given up without a hand at the keyboard: the machine is back at the login window of the system before it, and says somewhere a user would look that the new one failed.
* Time: the switch; the return; the failed start to the old system's login window.
* Pictures: `u3-mines`, `u3-returned`, `u3-after-failure`.

### U4: a system that forgets what it was not told

Q. The option that rebuilds the root at each start is in the same page.

* Steps: turn the option on and restart. As the administrator, write a file in `/etc` and one in `/root`. As `desktop`, save a text file in the home directory and change the wallpaper. Restart. Look for each. Connect by SSH from the host. Turn the option off again and restart.
* Sees: the two files are gone, and the system is what its configuration says. The home's file, the wallpaper, each user's programs, the accounts' passwords and the SSH host key are as they were, so that `ssh` gives no warning of a changed machine. An attempt to write into `/nix/store` is refused.
* Pictures: `u4-before`, `u4-after` (a terminal listing the places, both times).

### U5: Russian, Kyrgyz and the keyboards

* Steps: as `desktop`, choose Russian in the menu's Language, log out, log in. Open the panel's menu and the file manager. Open a text editor, switch the keyboards with Alt+Shift, and type the two lines of `text.utf8`, Kyrgyz and Russian. Save under a Russian file name and open it again from the file manager. Q: then choose Kyrgyz and log in once more, and open LibreOffice and VS Code for a look at their menus. L: stay in Russian, in which U13 to U20 open.
* Sees: the desktop's own menus in the chosen language after the new login, with Russian where Kyrgyz is missing, and no boxes in place of letters. The panel or the typing shows which keyboard is on. Both lines are right, the three letters that Kyrgyz adds among them. The file's name and text come back. Each program shows the languages that its page under `nix/apps/` records for it.
* Pictures: `u5-ru-menu`, `u5-ky-menu` (Q), `u5-typed`.

### U6: a directory of another account, mounted by a user

* Steps: as `desktop`, in the terminal, `mkdir /tmp/second-files && sshfs second@localhost: /tmp/second-files`. Open the directory in the file manager, copy a file in, open it, rename it. As `second`, over `ssh second@localhost`, `ls -l` at home, then `ls /tmp/second-files`. As `desktop`, `fusermount3 -u /tmp/second-files`. Q: then make Prism's AppImage executable in the file manager's Properties and start it by a double click; close it.
* Sees: the mount needs no root. The other account's files show in the file manager like any others, and the copy is there for `second` at home. `second` cannot look through `desktop`'s mount. After the unmount the directory is empty, and nothing hangs. The AppImage opens its window, and its mount goes when it closes.
* Pictures: `u6-files`, `u6-appimage` (Q).

### U7: into the machine over Tailscale and SSH

* Steps, Q: join the machine to the test's own control server, as Tailscale's page (#6197) says, with a second node on the host. From that node, `ssh test@NAME` by the machine's name. There: `systemctl status tailscaled`, `systemctl restart tailscaled`, and `ping` the other node. From the machine, open a site by name.
* Steps, L: from the Mac, `ssh` to LENOVO, by its Tailscale name if the owner has approved the device, otherwise over the local network, which the round says. There: `systemctl --failed`, `systemctl restart` of a service of the desktop's choice, `journalctl -b -p err`.
* Sees: the login by name, at once. The session stays open over the daemon's restart and goes on within seconds. Names of the site and of the outside both resolve, before and after. The journal shows no error that repeats.
* Pictures: `u7-tailscale` (Q), `u7-ssh` (L), of the terminal, with no address in it.

### U8: the remote desktop

At a login window with nobody logged in. The account is `second`, enrolled as the RDP server's page says.

* Steps:
  1. Connect with a wrong password.
  2. Connect with the right one. Q: over the poor line, `sh rdp/measure/line.sh -d 60 -r 5000 -l 1 -t 127.0.0.1:PORT` before the client, which then connects to 10.92.0.1. L: over the local network.
  3. Open a text editor, type a line and do not save it. Drag the window around, open Firefox and scroll a long page. L: play `clip.mp4`.
  4. Kill the client. Connect again, now over the good line.
  5. Copy the unsaved line, and paste it on the client's side (L, in the Windows App).
  6. In a terminal, `printf '\033[?25l'; cat > /dev/null`, and from the client's machine `rdp-measure -n 50 type`. L: `video` too, with its own clip.
  7. Log out from the desktop's menu.
* Sees: the wrong password gets no picture of any desktop. The right one gets a whole desktop within seconds, though nobody ever logged in at the machine, and the machine's own screen still shows the login window and nothing of `second`'s. Letters follow the keys. A moved window and a scrolled page may blur over the poor line and are sharp when they stop; nothing stays torn or grey. The second connection finds the same windows and the unsaved line. On the Lenovo the server's journal says that the GPU encoded, the clip is smooth and its sound arrives; in QEMU it says that software did. The logout ends the connection and leaves the login window.
* Time: connection to desktop, each time; the two medians of `rdp-measure` and its freezes over a second.
* Pictures: `u8-refused`, `u8-remote`, `u8-local-screen`, `u8-returned`.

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

* Steps: start Writer from the menu and go through the first start's welcome with Next, Next and Close; Calc has a tip to close too, and Impress a choice of templates. Type the two lines of `text.utf8`, make the first bold with the toolbar's button, save as `user-test.odt` in Documents, and export it as a PDF. Start Calc, enter 5, 12 and 25 in A1 to A3 and `=SUM(A1:A3)` in A4, then change A3 to 26, and save. Start Impress, give one slide a title, save, and show it with F5. Maximize Writer, press Ctrl+Shift+S and type a name without a click, then Escape; maximize Impress, press F5, then Escape. Close all three. Open the four files from the file manager by a double click.
* Sees: every button of the toolbars can be told from the toolbar. The name goes into the dialog. A4 shows 42, then 43 by itself. The slide fills the screen, and Esc leaves it. Each file opens in its program as it was saved, the bold line and both languages with it. The PDF shows the same page, and its text can be selected.
* Time: menu to Writer's window.
* Pictures: `u11-writer`, `u11-calc`, `u11-impress`, `u11-pdf`.

### U12: Java 8 and Java 25

Q, in a terminal. Java's page says how a project takes one of the two.

* Steps: in `~/user-test/java-8`, with Java 8, `javac -d out src/Total.java && java -cp out Total`. The same in `java-25` with Java 25. Then each with the other Java. As `second`, `java -version`.
* Sees: `Java 1.8.0_` and the build, `total: 42 som, 2A in hexadecimal`; `Java 25` and the build, `total: 42 som`. With the other Java neither compiles: `javax.xml.bind` does not exist in one, and `record` is not understood in the other. The choice in a project changes nothing for the other project or the other user.
* Pictures: `u12-both`.

### U13: IntelliJ IDEA

L.

* Steps: start IDEA from the menu. Open `~/user-test/java-25`, trust it, and choose Java 25 if it asks for an SDK. Open `Total.java`, run it from the arrow beside `main`. Change 25 to 26, run again. Click beside `return sum;` for a breakpoint, debug, read `sum`, resume. Quit, start again.
* Sees: a bar shows the indexing, which comes to its end, and the code then shows no false errors. The run prints `total: 42 som`, then 43. The debugger stops on the line and shows `sum = 43`. The second start opens the same project with its breakpoint. Where IDEA will not go on without a licence, its activation window is the result, and the rest goes to the owner's list.
* Time: menu to the project's window; to the end of indexing; to the first run's output.
* Pictures: `u13-run`, `u13-debug`.

### U14: Rider and CLion

L.

* Steps: start Rider, open `~/user-test/dotnet/Total.csproj`, run, set a breakpoint at `return sum;`, debug, read `sum`, quit. Start CLion, open `~/user-test/cmake`, accept the toolchain it finds, build, run, and do the same with the breakpoint. Start each again.
* Sees: `C#: total: 42 som` and `C++: total: 42 som`; each debugger stops and shows 42; each comes back to its project. Where a licence is asked for, as in U13.
* Time: menu to window, and to the first output, for each.
* Pictures: `u14-rider`, `u14-clion`.

### U15: VLC

L.

* Steps: open `clip.mp4` from the file manager by a double click. On the first start's "Privacy and Network Access Policy" clear the network access, then Next, Next and Finish. Click the middle of the bar. Under the button with the speech bubble, Languages and tracks, choose each of the two subtitles. Pause and go on with Space. Enter full screen and leave it with F. Quit, open the clip again.
* Sees: VLC opens, in one window that holds the picture and its controls. The picture moves evenly, and the second it shows is the second on VLC's clock, after the jump too, near 60. The subtitle at a tenth second names that second, in Russian and in Kyrgyz, every letter drawn. The sound's stream runs while the clip plays and stops with it. In full screen nothing but the picture is left once the controls fade. The reopened clip plays from its beginning; this VLC is built without the media library that remembers the place.
* Pictures: `u15-middle`, `u15-kyrgyz`.

### U16: Blender

L.

* Steps: start Blender, close its first window. Select the cube, `G`, `X`, `2`, Enter. Save as `~/user-test.blend`. Render with F12, and save the image. Quit, start again, open the file from File, Open Recent.
* Sees: the view turns smoothly with the pointer's middle button. The cube moves two units and is there after the reopening. The render shows the cube lit, in the place it was moved to, with its progress on the way. The round names the renderer and whether the GPU or the processor did it.
* Time: menu to window; the render.
* Pictures: `u16-scene`, `u16-render`.

### U17: Minecraft's demo in Prism

L, with no account.

* Steps: start Prism from the menu. Add an instance with the version it offers, launch it and choose the demo. In the game, Play Demo World. Walk with W, look around, break a block, put it back. Press F3 for the frame rate. Save and quit to the title, quit the game. Launch it again and return to the world.
* Sees: the launcher shows the download's progress and needs no sign-in for the demo. The world draws without holes or wrong colours, follows the keys and the pointer, and its sound's stream runs. The broken block and the player's place are as they were left.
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

* Steps: start each from the menu, press its sign-in button, return from the browser, quit, start again.
* Sees: each has a window of its own, not a browser's tab, with readable text, and hands the sign-in to the browser.
* Time: menu to window, for each.
* Pictures: `u19-chatgpt`, `u19-claude`.

### U20: Unity Hub

L, to the sign-in and no further. The editor's terms leave its activation and its use to the owner.

* Steps: start Unity Hub from the menu, look at what it offers without a sign-in, quit, start again.
* Sees: the window is whole and readable, and asks for a sign-in. It does not download an editor again.
* Pictures: `u20-hub`.

### U21: Steam

L.

* Steps: start Steam from the menu. Let it update itself. Quit at its sign-in window, start again. If the owner has already signed in and Counter-Strike 2 is there, then instead: start the game from the library, a practice round against bots, play for three minutes, quit.
* Sees: a window with the update's progress within seconds, then the sign-in window, its text readable. The second start is quick. In the game: the picture is whole, the player follows the keys and the pointer, sound's stream runs, and quitting returns to the desktop as it was.
* Time: menu to the first window; to the sign-in window; in the game, the frame rate by its own counter.
* Pictures: `u21-steam`, taken before its code appears; `u21-cs2` if it was played.

## For the owner

### After the test

The chat sends the owner the pictures and these to try, in QEMU or on the Lenovo. None needs a sign-in, and the review waits for them no longer than `AGENTS.md` says.

* Install a program with one command, find it in the menu, and remove it again (U2).
* Connect to the Lenovo from the Mac with Microsoft's Windows App, leave a line unsaved, close the app, connect again (U8).
* Open the C project in VS Code, change a number, build it and look at the difference (U10).
* Choose Russian or Kyrgyz in Language, log in again and write a line (U5).
* Play Minecraft's demo (U17).

### At the final sitting

These need the owner's accounts or the owner's yes, and no agent does any of them. Each is prepared up to its sign-in window. They hold nothing; what fails becomes a card.

| What | The owner does | Then it should be so |
|---|---|---|
| Tailscale | approves the Lenovo on the tailnet, then takes a phone or the Mac off the home network | SSH and the remote desktop reach the Lenovo by name from outside, and still do after it has moved to another network |
| Remote desktop on a phone | connects with Microsoft's app on the iPhone or an Android phone | the desktop fits the screen, and typing, a tap and a scroll work as on Windows |
| Telegram | signs in, sends `note.txt` to Saved Messages | it arrives on the phone, and a restart asks for nothing |
| Slack | signs in by the browser, sends a message to their own account | the browser returns to Slack by itself, and a restart asks for nothing |
| ChatGPT, Claude | signs in to each, attaches `note.txt` and asks what it asks | the answer is 42 som, and the conversation is there after a restart |
| Rider, CLion, and IDEA if it asks | activates each | U13 and U14 go to their ends |
| Unity | signs in, takes the Personal licence, makes a project from the 3D template, moves an object, presses Play, saves | the object is where it was left after the project is opened again |
| Steam and Counter-Strike 2 | signs in; once the game is in, a round against bots, then an ordinary online match | the match is played to its end, with no removal from the server, at the frame rate that the game's own card measured |

## Not in this test

* Faults forced on purpose, such as a power cut in the middle of an update, and long or fast runs. They are in the features' own cases and the release's.
* What does not hold the release: io_uring, FUSE's writeback and passthrough, the remote desktop over UDP or for two users at once, and the kernel's overlay.
* The GNU root's programs: Zoom, OBS, the browsers and the games. They stay on that root, which remains the machine's fallback, and the release's native cases run them there. The plan names no task that brings them to the new system.

## Rounds

Each half's issue records each round: the scenarios that passed and failed, the fault cards, the times, the pictures' paths, and how the owner starts the tested build. A later round does again only what failed.
