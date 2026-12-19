# The installed system

The system that Rach2 installs is a NixOS system without its Linux kernel: its programs, systemd and configuration come from one pinned revision of nixpkgs and the modules here. The same modules make the reference, a NixOS guest in QEMU on NixOS's own Linux kernel, where a service or a program is made to work before it meets Rach2, so that a failure on Rach2 points at its kernel. Its desktop is the GNU root's, Xfce 4.20 on the labwc Wayland compositor, with a login window, PipeWire, the portals, English, Russian and Kyrgyz, and the vendors' programs run unchanged through one interface.

## Use

The reference needs Nix, `/dev/kvm` and python3, which the testing host has. From the top of a clone there:

```sh
sh nix/reference/run.sh start            # build the guest and boot it
sh nix/reference/run.sh ssh              # a root shell in it
sh nix/reference/run.sh app foot         # a program in its graphical session
sh nix/reference/run.sh shot screen.png  # a picture of its screen
sh nix/reference/run.sh stop             # shut it down, its disk kept
```

`start` returns in about 20 seconds once the store holds the guest's closure, which the first build fetches in three minutes. The header of [run.sh](reference/run.sh) describes the other commands, the state directory and two guests side by side. The guest has 8 processors and 8 GiB of memory, unless a module sets `virtualisation.cores` and `virtualisation.memorySize`.

A vendor's own Linux build runs as it comes. Unpack it in `build/reference/shared`, which is `/tmp/shared` in the guest, and start it:

```sh
sh nix/reference/run.sh app /tmp/shared/Telegram/Telegram
sh nix/reference/run.sh ssh journalctl -b _UID=1001   # what it printed
```

To try a module without adding it to the system, name it: `sh nix/reference/run.sh start nix/apps/NAME.nix`.

The guest's account `desktop`, uid 1001, is logged in at boot; when it logs out, the login window takes the screen. A module that sets `rach2.desktop.autologin = lib.mkForce null` boots to the login window, where `start` returns. `keys`, `type` and `click` work the guest's keyboard and pointer as a user would, and `shot` shows what came of it:

```sh
sh nix/reference/run.sh app xfce4-terminal
sh nix/reference/run.sh type 'echo '
sh nix/reference/run.sh keys alt+shift   # the next keyboard: US, Russian, Kyrgyz
sh nix/reference/run.sh click 13 13      # the menu
```

### The desktop

At boot Rach2 shows the login window, which asks an account's name and password; the account's Xfce follows, and the window is back when the user logs out. Root, a system account and an account with a locked password do not log in there. A boot with `rach2.desktop=console` on the kernel's line starts no login window and leaves the screen to the console's login, where root and `test` log in with the development passwords of `krffs/shadow`. Over SSH, root takes the keys of `krffs/authorized_keys` and `test` those of `krffs/test_authorized_keys`, which `krffs/gen_demo_key.sh` writes from the clone's own pairs, as on every image of the tree; a system built without them lets nobody in over SSH. A real machine's system adds [system/owner.nix](system/owner.nix): root takes the keys of `krffs/machine_authorized_keys`, its owner's, alone, and `test` takes none, keeps its password, which only the logins at the screen take, and has number 1099, which leaves 1000 to the owner's account, the number it has on the machine's other system, with which this one shares `/data`. `useradd -u 1000` makes that account, since useradd alone gives one more than the highest number in use. A switch keeps the number of an account that `/etc/passwd` already has: on an image where `test` is 1000, it stays 1000, and the activation warns that it does not apply the change. `usermod -u 1099 test` as root moves it, with the files of its home, and the next switch agrees. No system builds with a key whose private half is public ([published-keys(8)](../man/man8/published-keys.8)) in any account's list.

`make ARCH=x86_64 nix-desktop`, on the testing host, writes a disk with this system, of 16 GiB or of `NIX_DESKTOP_SIZE` GiB, and [run.sh](../tests/system/installed-desktop/run.sh) boots it on Rach2 in QEMU and works it from a shell as `reference/run.sh` works the reference:

```sh
t=tests/system/installed-desktop/run.sh
sh $t start                    # to the login window
sh $t login                    # test, its password typed at the window
sh $t app xfce4-terminal       # a program in that desktop
sh $t shot build/tmp/screen.png
sh $t ssh journalctl -b -p err
sh $t stop
sh $t reset                    # a new overlay, which a disk built again needs
```

The same run.sh starts an installed disk, as `tests/fixtures/user-test/disk.py` makes one, on NixOS's Linux kernel in place of Rach2, when `RACH2_DESKTOP_LINUX` names the directory that `nix-build nix/reference/installed.nix` makes: that file's initrd mounts the data partition and the root image as Rach2's kernel does and starts nix-init, so that one disk is measured on both kernels. Its header gives the words of the menu's entry that Linux's line needs.

Alt+Shift or a click on the top panel's keyboard mark moves to the next keyboard, of US, Russian and Kyrgyz. The active window keeps the keyboard at the machine and over the remote desktop. The menu's Language, under Settings and named in the session's language, sets the account's language for its next login; `rach2-language` is the same from a shell. The wallpaper and the theme are the GNU root's, and Xfce's Desktop settings list the six paintings and apply the choice to the display by its connector name. The theme is dark, and so is the colour scheme that programs read from the desktop, at the machine and over the remote desktop, by which LibreOffice chooses its icons and Firefox its colours; a light theme picked in Appearance sets no preference, which programs take as light.

On the Lenovo's system, the top panel's Wi-Fi button, before the keyboard's mark, opens the [Wi-Fi window](wifi/Readme.md#use), with which an account at the machine's own screen joins and forgets networks.

The volume and mute keys change the volume that the panel shows, by labwc's bindings to `pactl`, and over the remote desktop that of the remote session. The brightness keys step the screen's brightness by a tenth, down to a twentieth, by its bindings to `brightnessctl`, which asks logind to write the level. The power button powers the machine off at once, as on the GNU root: the session's power manager, which under Wayland never sees the key, leaves it to logind, by the default `logind-handle-power-key` of its settings.

The dock's launcher hints follow the session's language, with Russian where Kyrgyz is missing. Xfce keeps all translations in new launcher copies and restores them to older copies of system entries that still match their source. The order and settings of the buttons stay as the account set them.

The terminal's default palette uses lighter blues for text on black. A palette chosen in the terminal's preferences takes precedence for that account.

A double click in the file manager opens a PDF in Firefox; a document, Microsoft's among them, in LibreOffice where its module is added; a video or a sound in VLC where its module is added, and otherwise in mpv, which plays in one window; an archive in File Roller, which lists its files; a text or a script in Mousepad; and a folder in the file manager. An executable file, an AppImage among them, runs instead. These are `xdg.mime.defaultApplications` in `desktop/default.nix`. A type they do not name takes the default of the type it descends from, as C source takes text's, unless a program's entry names it, as Calc's names CSV. mpv is set to draw in software where there is no GPU, which it otherwise refuses with a black picture.

### Vendors' programs

A vendor's program goes in through `rach2.apps.NAME`, which `compat/default.nix` defines: the vendor's build unpacked as it comes, the program in it, the menu entry, and `pages`, the program's pages in `man/`. The launcher `NAME` runs it through nix-ld, or with `fhs` in a file system of the usual layout, which a 32-bit program, `i386`, always gets, and so does a program that `opt` gives trees at `/opt/NAME`. It also names GTK's settings schemas, without which GTK ends a program that opens a file dialog. [compat/example.nix](compat/example.nix) installs two programs of Debian's that way:

```nix
rach2.apps.debian-xterm = {
  package = deb "${debian}/x/xterm/xterm_398-1_amd64.deb" "633a...";
  program = "usr/bin/xterm";
  libraries = p: [ p.libxaw p.libxmu p.libxt ];   # beyond the common set
  desktop = {
    desktopName = "Debian's xterm";
    mimeTypes = [ "x-scheme-handler/rach2-example" ];   # a sign-in's way back
  };
};
```

`libraries` is a function of the package set, so that an `i386` program gets the 32-bit build of each. A link of a scheme in `mimeTypes` that a browser or `xdg-open` opens starts the program with the link as its argument.

`locales` names a locale for each language of a program's menus, for a program that shows the language of `LC_MESSAGES` and reads no `LANGUAGE`: the launcher sets `LC_MESSAGES` to the first of them whose language `LANGUAGE` lists, so that the program shows the session's next language where it lacks the first, as LibreOffice's does in a Kyrgyz session.

`prepare` is shell text that the launcher runs as the user before it sets `environment` and starts the program, which starts whatever its status: a repair of what the program left in the user's files and cannot repair itself, as VLC's launcher forgets a size of its window that is larger than the screen.

From the Mac, start the guest in a shell of the testing host, as `tools/dev/testing.sh sh` opens: `testing.sh run` stops what its command leaves running, the guest with it.

`make ARCH=x86_64 nix-system` builds the system for Rach2, as `nix-build nix/system -A toplevel` does, and `NIX_MODULES='[ /path/to/module.nix ]'` adds to it. Give an external module with related files as a directory with a `default.nix`. The generation keeps these sources and the pinned nixpkgs in the store, where every account can read them. Builds that pass a Nix function or attribute set as a module are for temporary systems and leave out the configuration files below.

### On a machine

The system lives on the data partition of a machine that Rach2 is installed on, beside the installed GNU root, which stays the fallback. Its root is an ext2 image, `/data/nixos/root.ext2`, in which the system keeps `/etc`, `/var` and `/root`; its store is `/data/nix` and its homes `/data/home`. `make ARCH=x86_64 nix-root` builds the image for the generation it has just built, 4 GiB unless `NIX_ROOT_SIZE` says otherwise, in a sparse file. On the machine, [boot/stage.sh](boot/stage.sh) puts it all in place from the GNU root, with Nix there: the generation's closure from the cache in `/data/nix/store`, registered in the database under `/data/nix/var/nix`, the system profile, the pin that keeps the generation from Nix's collector whatever becomes of the profile, `/data/home` and the image, which it builds with the nix-init program it is given:

```sh
sh nix/boot/stage.sh nix-init /nix/store/HASH-nixos-system-rach2-27.05pre-git /data --from http://MAC:8093
```

Then the candidate is made to boot the image, from the GNU root:

```sh
bootctl fallback                        # the fallback gets this kernel
bootctl env saved_entry fallback        # any boot but the trial is the GNU root
bootctl image GPTID=GUID,6:/nixos/root.ext2
bootctl trial candidate
reboot
```

The new system checks itself at each boot (`rach2-health.service`). When `rach2-generation status` says `healthy` for the running generation, `rach2-bootctl commit` makes it the default. Until then each other boot starts the GNU root. `bootctl` is named `rach2-bootctl` in this system, and its page rach2-bootctl(8), since systemd has a `bootctl` of its own.

`/etc/nixos` has the definition that `nixos-rebuild` builds. `configuration.nix` is the machine's own: the first boot puts it there, and nothing changes it afterwards but its administrator. To add a module, write it in `/etc/nixos` and add its path, such as `./local.nix`, to the `imports` list. The other three are the running generation's, links into the store that a release, a switch or a rollback replaces, so that a rebuild always uses the sources that came with the system: `system.nix`, the pinned definition; `release.nix`, the modules the release chose, which `configuration.nix` imports; and `rach2`, those sources. An administrator who wants other programs than the release's takes `./release.nix` out of the list and names modules such as `./rach2/nix/apps/java`. Both kinds of root keep the directory and its edits through a reboot or a switch.

A release installs its own generation, without the administrator's additions, and leaves `configuration.nix` as it was, but for a file of an earlier release, which named the modules by their paths in that release's sources: the system replaces those lines with `./release.nix` as it activates, and keeps the rest; `rach2-profile system boot && reboot` after it brings them back on the new sources.

As root, run `rach2-profile system build` to build the configuration without switching. To try it at the next boot or return to the generation before, run:

```sh
rach2-profile system boot && reboot     # tried once, kept if its checks pass
rach2-generation status                 # the three generations and the last verdicts
rach2-generation rollback && reboot     # the generation before
```

`rach2-profile system switch` also starts the new configuration's services at once. Each runs `nixos-rebuild` once it has found that the store's volume holds the new system beside its reserve; `nixos-rebuild` alone does the same without that check. Either way a generation that does not come up gives way, at the next boot, to the one that ran before it, and an image that does not come up gives way to the GNU root. After a power cut the GNU root has the data partition or the image repaired and returns to this system by itself; [bootctl(8)](../man/man8/bootctl.8) says when it stays instead, and `bootctl trial candidate` then boots the image once more. A new kernel is tried as on the GNU root, with `rach2-bootctl kernel FILE`, and the image stays the candidate's root throughout. `bootctl image none` gives the candidate the root partition back.

### The time zone

The clocks, the login window's and the panel's among them, show the time zone that the machine's GNU root had when the image was built there. An image built elsewhere, as by `make nix-root`, has the zone of the computer that built it, and `NIX_ROOT_ZONE=Asia/Almaty` in the environment of either names another. On the machine, root chooses another with

```sh
timedatectl list-timezones
timedatectl set-timezone Europe/Berlin
```

and it lasts, with either kind of root and through a switch of generations. The panel's clock follows within a minute; another program that runs already may show the old zone until it is started again. `time.timeZone = "Europe/Berlin"` in the configuration sets it for every machine that runs the generation, and `timedatectl` then refuses to change it. The GNU root, the fallback, keeps a zone of its own.

### Programs of one account

Each account installs, updates, returns and removes its own programs with Nix, without root's password, and root collects what nobody uses: [the package manager](profiles/Readme.md) and [packages(7)](../man/man7/packages.7).

### Services

[The Tailscale module](tailscale/Readme.md) runs an enrolled machine as a tailnet peer and gives the procedure for enrolment and recovery.

Test guests on Rach2 that only read packages share the host's store through [virtiofs](../tools/etude/virtiofs/Readme.md), with nothing copied; [a guest's own store](guest-store/Readme.md) is a copy of a closure on the guest's disk, for a test that changes its store.

[services(7)](../man/man7/services.7) has the steps to write a service, restrict it, give it a part of the group tree and try a setting, and lists the settings that Rach2's kernel does not carry out. A service that stays goes into a module as `systemd.services.NAME`. [systemd/console.nix](systemd/console.nix) is the smallest system with systemd, a console login and nothing of the desktop, for finding out whether a fault is systemd's or the kernel's:

```sh
make ARCH=x86_64 nix-systemd-check              # build it and run every case
make ARCH=x86_64 nix-systemd-check NIX_CASES=restrict
echo 'systemctl status' | python3 -I tests/system/systemd/check.py build/nix/console.disk shell
```

### The root in memory

With `rach2.root.inMemory = true` the root is a tmpfs of `rach2.root.size`, 1 GiB by default, made again at every boot, and the store is read-only to all but Nix's daemon. A change the configuration does not declare is gone at the next boot, and one it declares comes with the generation. What lasts is:

* the store, its database, the profiles, the homes and `/data`, which are on the data partition with either root;
* the records of generations, in `/etc/rach2`, from which any other file that the configuration did not put there is removed at each boot;
* the time zone, the link `/etc/localtime`, which `rach2-zone.service` copies to the image a second after it changes;
* `/etc/nixos`, `/etc/machine-id`, `/root`, `/var/lib/nixos`, `/var/lib/rach2` with the SSH host keys, `/var/lib/systemd`, `/var/lib/tailscale` and the journal in `/var/log/journal`;
* the state of AccountsService, Bluetooth, containerd and Docker, when the system runs them;
* what `rach2.root.keep.directories` and `rach2.root.keep.files` add, such as a service's database.

Passwords are the configuration's then: `users.mutableUsers` is off, and one set with `passwd` lasts until the next boot.

## Interfaces

| File | What it gives |
|---|---|
| `lock/` | the one revision of nixpkgs |
| `system/module.nix` | what Rach2 and the reference share; a part that both run is imported here |
| `system/rach2.nix` | what only Rach2 has: no Linux kernel, initrd, module loading or boot loader |
| `system/default.nix` | the system for Rach2, `toplevel`, with `modules` to add to it |
| `system/lenovo.nix` | what a release installs on the Lenovo: the desktop with every program of `apps/`, Docker, Tailscale, the remote desktop, pip and Wi-Fi |
| `system/owner.nix` | who signs in to a real machine over SSH, which a release adds to it |
| `system/installed.nix` | what `/etc/nixos` of an installed machine has |
| `boot/default.nix` | `rach2-bootctl`, `rach2-generation`, and the program a switch runs; the SSH host keys' place |
| `boot/mkroot.sh` | builds the root image of a generation |
| `activation/` | `rach2-generation`, which keeps the records ([rach2-generation(8)](../man/man8/rach2-generation.8)), and the checks of a boot: `rach2.health.units`, `checks`, `timeout` and `restart` |
| `immutable/` | the root in memory: `rach2.root.inMemory`, `size` and `keep` |
| `reference/module.nix` | the reference's guest: its machine, its disk, the host's store |
| `desktop/` | Xfce on labwc, its login window and the session of each account, the panel's mark of the keyboard layout, PipeWire, WirePlumber and the portals; `rach2.desktop.enable`, on by default, `rach2.desktop.autologin`, the account logged in at boot, and `rach2.desktop.wifi`, the Wi-Fi button on the panel at the machine, which `wifi/window.nix` sets |
| `desktop/logins.nix` | the development login over SSH and the console's passwords |
| `locales/` | the three languages, their fonts and keyboards, `rach2-language`, and Firefox's Russian pack with `firefox.js`, which asks Firefox for the session's languages |
| `compat/` | nix-ld with the libraries of desktop programs, Mesa's 32-bit drivers, keymaps under `/usr/share`, `fusermount` and `fusermount3` in `/usr/bin`, and `rach2.apps` |
| `devices/` | what the Lenovo's hardware adds: its VA-API driver |
| `wifi/` | wpa_supplicant on `wlan0` with the GNU root's networks, read in place from its partition, and this system's own; dhcpcd's address on whichever card has a link, the cable first; no wait for an address at boot ([Readme](wifi/Readme.md)) |
| `wifi/window.nix` | the Wi-Fi window of `vendor/gnu/desktop` with its button and menu entry, `wifi`, and root's helper that runs it for the account at the screen ([Readme](wifi/Readme.md#the-window)) |
| `wifi/hwsim.nix` | for the reference, Linux's simulated radios with two access points ([Readme](wifi/Readme.md#tests)) |
| `rdp-server/` | RDP over TCP, with `rach2.rdp.enable`, certificate and key paths, a listen address, a port, `openFirewall`, and a choice of desktop and render node |
| `rdp-sessions/` | a login session for each remote desktop, FUSE for the files and drives of its client, and `rach2.rdp.clipboard`, the way its clipboard goes |
| `profiles/` | the package manager: Nix's daemon, who may ask it what, its builds, and the catalogue ([Readme](profiles/Readme.md)) |
| `space/` | `rach2-profile`, which refuses an install, or an update of a profile or of the system, that would not leave the store's volume its reserve |
| `reference/session.nix` | the reference's account in the session: `desktop`, logged in at boot, with sudo |
| `reference/hide-vt.nix` | NixOS's kernel with its virtual terminals hidden |
| `reference/kernel-novt.nix` | that kernel built without them |
| `reference/default.nix` | the guests `vm` and `vm-novt`, with `modules` to add to them |
| `apps/steam/` | nixpkgs' Steam with the 32-bit libXrandr that its updater's window needs, which refuses a first start with its directory off the data partition or less than 6144 MiB free there ([Readme](apps/steam/Readme.md)) |
| `apps/games/` | the GNU root's `rach2-game` with its GE-Proton11-12 at `/opt/proton` of the launcher's file system, where a prefix made on the GNU root keeps its links ([Readme](apps/games/Readme.md)) |

A module that installs a program of Rach2's installs its page from `man/` beside it, so that `man` and `systemctl help` find it: `boot/` those of `rach2-bootctl`, `rach2-generation` and nix-init, `locales/` that of `rach2-language`, `tailscale/` those of `tailscale` and `tailscaled`, `containers/` rach2-containers(8), `rdp-server/` those of `rdpd` and `rdp-cred`, `profiles/` packages(7), `space/` rach2-profile(1) and `wifi/window.nix` those of `wifi` and `rach2-wifi`. The launcher of `rach2.apps.NAME` installs the pages its `pages` names, which each module of `apps/` sets to its launcher's page, and `apps/java/` and `apps/prism/appimage.nix` install those of `with-java8`, `with-java25` and `prism-appimage`, each in the package of its command, whose build fails when the command is missing. `system/default.nix` archives these pages with the generation's sources, from which a rebuild on the machine reads them. [programs.md](../man/programs.md) lists these commands from [commands](commands) and [apps/commands](apps/commands).

`system.build.installBootLoader` is the program that a switch of generations runs to choose what boots next. On Rach2 it is `rach2-generation publish`; the reference, which QEMU boots by itself, has none.

The desktop's launcher, `desktop/rach2-xfce`, sources each file of `/etc/rach2/session.d` in order before the compositor starts, so that a module gives every session a variable without touching the desktop: `locales/` puts the language there as `10-language` and the keyboards as `20-keyboard`, and the desktop itself as `30-mesa` the form of Mesa's shader cache, one set of database files in place of a file for each shader, whose renames each flush the disk.

## Design

NixOS has an option for a system in a container, which also has no kernel, but it turns udev and the hardware's services off too. `rach2.nix` sets the parts one by one, so that udev, Bluetooth or sound are chosen by their ordinary options.

The guest reads the host's `/nix/store` through virtiofs and lays a writable directory of its own disk over it, so that nothing is copied to start it and what it installs stays on its disk. Every package it names is in NixOS's signed cache at the pin. A start that compiles one has left the pin or changed the package.

### Generations

The root image is a machine's state as well as its first program, so it is written once, and a switch changes one line in it: the record of the generation to start, which [nix-init](../utils/nix-init/Readme.md) reads. There are three records, of the running, the candidate and the fallback generation, each also a root of Nix's collector, and never one generation in two roles that a later step could take away. A generation is published by writes that each reach the disk before the next: the store, the pin, the record, and last one key of GRUB's environment block. The block is two sectors, and every key that `bootctl` writes is in the first, which one write changes whole ([bootctl(8)](../man/man8/bootctl.8)). The old pair stays until the new generation has passed its checks. The generation that ran is then kept in a fourth record, `previous`, while the running and the fallback record change, and the failure mark is cleared after the records say so. A power cut at any of these steps therefore starts a generation that has passed.

The place of the image is a key of the environment block too, not text in the boot menu, so that staging a menu or a kernel cannot lose it. GRUB marks the boot as failed before it loads the kernel, since a system that hangs cannot say so.

The checks run on this system and not in the fallback, which only sees that a boot did not come up. They are a login and an SSH login of a system account with no password, whose key is made in `/run` for the one boot, so that nothing that could be stolen stays on the disk.

### No virtual terminals

Rach2 has no virtual terminals, and the reference has none either. `hide-vt.nix` hides them from udev and logind: before either starts it removes `/dev/tty0` to `/dev/tty63` and `/dev/vcs*` and covers their entries in `/sys`. This keeps NixOS's own kernel, which the cache has. `vm-novt` is the check on it, a kernel built with `CONFIG_VT` off, which takes the testing host 36 minutes to compile.

Both kernels gave the same answers, with systemd 262.2 on Linux 6.18.67:

* logind makes `seat0` with `CanTTY` false, and with `CanGraphical` and `CanMultiSession` true.
* A login that names `seat0` and no terminal is accepted. Its session has `VTNr` 0 and is active at once.
* The session's compositor takes control through logind and is given the card and the input devices. udev's rules give the session's user the card and the sound device.
* A second session on the seat becomes the active one, and `loginctl activate` returns to the first. When a session ends and another starts, the new one is active.

So logind needs nothing in the place of virtual terminals. A login must leave `XDG_VTNR` unset, and a greeter must not ask for a terminal: NixOS's greetd module fixes terminal 1.

logind also puts a login on `/dev/console` on seat0, where it becomes the active session, and the reference does the same with `console-getty.service`, whose agetty opens `/dev/console` itself. The reference's own login on the serial line is `serial-getty@ttyS0.service`'s, on `ttyS0`, which logind gives no seat. Rach2 has one console, its screen, keyboard and serial line, and no `ttyS0`, so its login on the serial line is on `/dev/console` and on seat0; [the login](#the-login) says what keeps it from taking the screen.

### The login

The display managers NixOS offers for Wayland need a virtual terminal: greetd's module fixes terminal 1 and greetd 0.10.3 has no setting for none, and SDDM 0.21 asks the kernel for a new one. So the login is the GNU root's, put on systemd. `desktop-greeter.service` runs the GNU root's login window, its `loginwindow` module, alone on a labwc that starts nothing else, as the system account `greeter`, in a PAM session of class greeter on seat0. The window sends the name and the password over `/run/rach2-login/control`, which only `greeter` and root may open, in the GNU root's protocol. systemd starts `desktop-login@.service` for each connection, as root, which checks the peer's uid, refuses root and the system accounts, checks the password and the account with PAM's `desktop-login` stack, and on success unlocks the account's login keyring and starts `desktop-session@NAME.service`, or, when that account's session already runs behind the window, has logind bring it to the front. A refusal ends the instance with status 0, so that a wrong password leaves no failed unit. To unlock the keyring it starts the account's service manager, has the account's bus start gnome-keyring-daemon, and gives the password to PAM's `desktop-keyring` stack, whose pam_gnome_keyring finds the daemon by `XDG_RUNTIME_DIR`; the daemon unlocks the keyring `login` with it, or creates it at the account's first login. Claude's desktop program, which is built on Chromium, keeps the key of its stored cookies in that keyring, and without it its first start waits on gnome-keyring's prompt for a new keyring ([`apps/claude`](apps/claude/Readme.md)). The automatic login has no password, so its account's keyring is made at that prompt. That unit conflicts with the greeter, which systemd stops first, and runs the launcher as NAME in a login shell, in a PAM session of class user on seat0 with no terminal. pam_systemd gives a regular account's session on a seat the ambient capability `CAP_WAKE_ALARM`, which each program of the session would inherit, and bubblewrap, which runs the programs given their own file system ([below](#programs-of-other-distributions)), refuses to start with a capability. Its `default-capability-ambient-set=` cannot name an empty set, so the unit runs the login shell through `setpriv`, which empties the ambient and inheritable sets: the session's programs hold no capability. When the session ends, by a log out or a failure, its `OnSuccess` and `OnFailure` start the greeter again. A greeter that fails itself is started again at most five times in a minute and then leaves the screen to the console; the starts that follow a session are kept out of that count by the session's `ExecStopPost`, so that an account whose session fails at once may try as often as it likes. pam_systemd moves the launcher and every program of the session into the logind session's scope, out of the unit, so a stop of the unit, or a launcher that fails, would leave them running, and the account's next login would find the old `xfce4-session` on its bus and end at once. The unit's `ExecStopPost` therefore ends the account's logind sessions of the PAM service `desktop-session`, and waits until their programs have gone, unless the launcher returned 0, as a log out gives. At boot `desktop-seat.service`, which `graphical.target` wants, starts the greeter, or the session of the account that `rach2.desktop.autologin` names, and it starts neither while one of them runs. A switch starts every unit that `graphical.target` wants and that does not run, and the greeter and a session each stop the other, so neither is wanted by the target itself, and a switch leaves the screen as it is. Restart and Shut Down in the window ask logind, in place of the GNU root's ConsoleKit.

A login on the console would take the screen as well. logind makes it the active session of seat0, which takes the screen, the keyboard and the pointer from the window or the desktop in front, and brings no session forward when it ends. While the window or a desktop holds the screen only the serial line reaches the console, so `desktop-front.service` ([`desktop/front.py`](desktop/front.py)) follows seat0: whenever a text session, a closing one or none is in front, it brings forward the graphical session that was in front last, or else the window, within a tenth of a second of such a login. It brings forward no other session, since one behind the window waits for its account's password. A login over SSH has no seat and changes nothing.

`desktop/rach2-xfce` is the GNU root's `rach2-xfce` without Debian's paths: it runs labwc with `xfce4-session` as its primary client, which gives the user's systemd the display and the language, starts the target that stands for a graphical session, under which the portals run, and stops that target at a log out while the compositor still runs, so that the portals end without an error and a next login starts them again on its own display. The session's D-Bus is the user's, which systemd starts, as on any NixOS. PipeWire, its Pulse server and WirePlumber are the user's services, which their sockets start. The portal sends ScreenCast and Screenshot to portal-wlr and the rest to portal-gtk, as on the GNU root.

The desktop takes the GNU root's defaults as they are, from `vendor/gnu/desktops/xfce` and `vendor/gnu/desktop`: labwc's configuration, the panel with the keyboard's mark after its Wi-Fi button where `rach2.desktop.wifi` is set, and in its place elsewhere, the Whisker Menu's favourites, the wallpaper and the hidden Mail Reader, the preferred terminal and browser, and the theme Rach2, which the GNU root's `install.sh` makes from Greybird in a tree laid out as that root. Five differ: the icon theme is Rach2, which inherits Adwaita and AdwaitaLegacy, since NixOS's Adwaita inherits only hicolor, which lacks the full-colour icons of the menu's categories, and which holds itself AdwaitaLegacy's icon of each name that Adwaita has only as a symbolic icon, such as Language's and Recent's, since GTK takes Adwaita's symbolic icon first and the menu and Thunar's side pane draw it dark on the dark theme; the menu leaves out the entries that open nothing in this session, Xfce's Keyboard, Mouse and Touchpad and Accessibility, which work on X11 alone, and foot's client and server, by entries of their names marked hidden at the head of the session's `XDG_DATA_DIRS` and, for the Settings Manager, whose wrapper puts xfce4-settings' own entries first, by its menu in `/etc/xdg/rach2-xfce/menus`, and the user menu leaves out Switch User; Lock Screen runs swaylock; labwc names the four workspaces 1 to 4, which the panel's pager shows on its buttons, since its own names, Workspace 1 to Workspace 4, leave the panel no room at 1366x768, and a home's copy of the GNU root's `rc.xml` counts as a former default; and each session, at the machine and over the remote desktop, runs `/etc/xdg/rach2-xfce/dark-scheme`, which sets `org.gnome.desktop.interface color-scheme` to `prefer-dark` for an account that keeps a dark theme and has no scheme of its own, since Appearance sets it only for a theme named `*-dark`, and the portals give programs no preference without it. NixOS's xfdesktop, 4.20.3, saves the wallpaper chosen where the desktop reads it, so the GNU root's `rach2-wallpaper-sync` is not needed.

[panel-keyboard.patch](desktop/panel-keyboard.patch) sets the Wayland panel's keyboard mode to none. labwc can give the keyboard to an on-demand layer surface when it maps or is clicked. The dock maps again when a window opens over a maximized one. A click on the top panel's layout mark changes the layout while the active window keeps the keys. The Whisker Menu opens its own layer surface and takes the keys for its search field. The `rach2-xfce4-panel` package replaces NixOS's panel and supplies its library to the plugins that run in it, so applications such as Thunar keep their NixOS builds.

Under Wayland xfce4-session 4.20 starts the panel once and does not restart it: the panel asks a session manager to restart it when it dies only under X11, through XSMP. So the `xfce4-session.xml` of `/etc/xdg/rach2-xfce`, which every session reads, at the machine and over the remote desktop, gives the failsafe session under Wayland, `FailsafeWayland`, [`desktop/panel-keeper`](desktop/panel-keeper) as the command of its `Client1` in place of the panel, and the build fails unless that client of xfce4-session's own is the panel. The keeper runs the panel and starts it again a second later when it ends by a signal, such as the OOM killer's, or with a status other than 0, while the compositor's socket is there. A panel that was asked to quit, or that found another on the session's bus, ends with 0 and stays ended, as under X11; as xfce4-session counts, the keeper restarts the panel five times at most, and starts the count again once a panel has run for five minutes. [panel-restart.patch](desktop/panel-restart.patch) has a panel that restarts itself, as it does when gtk-layer-shell unmaps its window because the compositor did not answer within a second, release its name on the bus before the new panel asks for it, and run the new panel in its own process, the keeper's child. The new panel quits when it finds the name held, as one did during the memory stall of 2026-12-19, which left the remote desktop with no panel. [panel-markup.patch](desktop/panel-markup.patch) escapes the window titles and workspace names that the tasklist's and the window menu's menus set in bold or italics, since a title such as Unity's `<OpenGL 4.5>` is not valid markup.

A program installed or removed while a session is open, in the user's profile or by a switch of the system, is in the menu or gone from it the next time the menu opens, and so it is in the menu of the desktop's background. A change of a profile moves a link to another directory of the store and leaves the old one as it is, so that NixOS's garcon, the library that reads the menus' entries and watches the directories the links led to, sees nothing; [`desktop/garcon-links.patch`](desktop/garcon-links.patch) has it watch the links too. GTK reads an icon theme again when the time of its directory changes, which in the store never does, so that patch and [`desktop/whisker-icons.patch`](desktop/whisker-icons.patch) have it read them before a menu is loaded. The panel, the Whisker Menu and xfdesktop are built against the patched library, as `rach2-` packages of their own; the panel's launcher and the Whisker Menu run in one process, which loads the library once.

### Languages and keyboards

glibc's locales are `en_US.UTF-8`, `ru_RU.UTF-8` and Kyrgyz, which glibc defines in UTF-8 alone as `ky_KG`; localedef also names it `ky_KG.utf8`, which `ky_KG.UTF-8` finds. A user's language is kept by AccountsService, where display managers keep it, and an account sets its own there without a password. `rach2-language` sets it, and its `--session` prints the variables the launcher exports: `LANG`, and `LANGUAGE`, which orders gettext's catalogues. Kyrgyz is `ky:ru`, so that a program with no Kyrgyz catalogue shows Russian, as a reader of Kyrgyz expects, before English. Of the desktop's programs only GTK has Kyrgyz; Xfce 4.20, labwc and zenity have Russian and no Kyrgyz, so a Kyrgyz session shows Russian but for GTK's own words.

Firefox and LibreOffice follow the session too, Russian in a Russian or a Kyrgyz session and English in an English one, for a new account and for one that used them before. Mozilla makes a Russian language pack for each release of Firefox and no Kyrgyz one. `locales/` puts the pack of the system's Firefox in that Firefox's `distribution/extensions/locale-ru`, from which Firefox copies it into the profile as it starts, before its first window, once Russian is among the languages it is asked for, and `locales/firefox.js`, which Firefox runs through AutoConfig as it starts, asks it for the session's languages in `LANGUAGE`'s order: `ky,ru` in a Kyrgyz session. That is the default of `intl.locale.requested`, which a language picked in Firefox's Settings replaces. The pack changes with Firefox, through Nix; a policy keeps Firefox from fetching a newer build of it from Mozilla, which it would swap in under the open windows. LibreOffice shows the language of `LC_MESSAGES` and reads no `LANGUAGE`, so its launcher sets `LC_MESSAGES` to `ru_RU.UTF-8` in a Kyrgyz session, by `rach2.apps.libreoffice.locales`; the document's language stays the session's.

The keyboards are `services.xserver.xkb`'s `us,ru,kg` with `grp:alt_shift_toggle`, which labwc takes from `XKB_DEFAULT_LAYOUT` and `XKB_DEFAULT_OPTIONS`. `rdpd` has the same variables, and a remote desktop's keymap takes the three from them before the client's layout, as [rdpd(8)](../man/man8/rdpd.8) says. xkb's Kyrgyz layout is the Russian one with Kyrgyz's own letters, U+04E9, U+04A3 and U+04AF, on the keys of `-`, `=` and `\`. Noto Sans and DejaVu draw every letter of both.

The top panel shows the layout in use as EN, RU or KG, between the volume and the clock, at the machine and over the remote desktop, and a click on it moves to the next, as Alt+Shift does; its tooltip says both. The mark, [`desktop/keyboard.c`](desktop/keyboard.c), a plugin of the panel, learns the layout from the program that keeps it and sends that program SIGUSR1 for the next. At the machine the keeper is labwc, which tells every client of its seat the layout with the keyboard's modifiers, and which takes the signal by [`desktop/labwc-layout.patch`](desktop/labwc-layout.patch), since labwc has no other way for a program to change the layout; its package, `rach2-labwc`, takes the place of NixOS's through an overlay, so that the remote desktop and the login window run it too. The package's wlroots has upstream's change [`desktop/wlroots-mode-clients.patch`](desktop/wlroots-mode-clients.patch), without which labwc ends when the output of a remote desktop is switched off and on. Over the remote desktop the keeper is `rdp-session`, whose virtual keyboard's keymap it is, and the mark reads the layout from the file `RACH2_KEYBOARD` names. A panel made from the defaults has the mark, and [`desktop/keyboard-mark`](desktop/keyboard-mark), which each session runs before xfce4-session, adds it once, after the volume as the defaults have it, to a panel made before it; a mark that the user removes stays removed, and a session that cannot read or change the panel's settings leaves the step to the next. Where `rach2.desktop.wifi` is set, [`desktop/wifi-button`](desktop/wifi-button), which a session at the machine runs after it, adds the Wi-Fi button in the same way, before the mark, to a panel made before the button was among the defaults; a session over the remote desktop takes its panel's defaults from `/etc/xdg/rach2-xfce-remote` first, whose panel has no button, and does not run the step. Xfce's own keyboard plugin works on X11 alone.

### Programs of other distributions

nix-ld stands at `/lib64/ld-linux-x86-64.so.2`, which a program built elsewhere names as its loader, and runs it with the libraries of `programs.nix-ld.libraries`: nix-ld's own list, the libraries of a desktop program that `compat/` lists, and those of each `rach2.apps` program without `fhs`. NixOS's cache has no 32-bit nix-ld, so a 32-bit program runs with `fhs`, in bubblewrap's file system of the usual layout with `/lib/ld-linux.so.2`, the 32-bit libraries NixOS's cache has, and Mesa's 32-bit drivers, which `hardware.graphics.enable32Bit` installs. A program that carries its own copy of a library may also look for that library's data under `/usr/share`. The system supplies the keymaps at `/usr/share/X11/xkb`, without which Telegram 7.5.3 ends on a null pointer as its window opens.

An AppImage is started by a double click in the file manager, once "Allow this file to run as a program" is set in the Permissions of its Properties. It mounts itself through FUSE as the user, with a library of its own that runs the set-user-ID helper `fusermount3` or `fusermount`, and the mount goes when the program ends. Prism's looks for the helper in `/usr/bin` alone and tries each name by opening the file for reading; others run `fusermount` from `PATH`. NixOS has only `fusermount3`, in `PATH`, and its users may execute but not read it. So `compat/` makes the helper readable, gives it the second name and links both into `/usr/bin`.

On the reference, `compat/example.nix` works: Debian's xterm 398-1 for amd64, started by `xdg-open rach2-example://signed-in` from a terminal of the session, showed the link; Debian's `eglinfo` of mesa-utils-bin 9.0.0 for i386 named Mesa 26.3.2's llvmpipe.

## Limits

* The guest draws in software, with llvmpipe, and its sound goes nowhere.
* Its Nix knows only the guest's own closure. Another path of the host's store can be read in `/nix/store` there, but is not installed.
* `run.sh app` runs its command in a unit of the user's systemd, which ends with the command: a program that the command starts and leaves, as `xdg-open` does, ends with it. Start such a command from a terminal of the session.
* An AppImage whose runtime loads the system's `libfuse.so.2`, as older ones do, does not mount itself: nixpkgs has removed FUSE 2.
* Rach2's sound devices are OSS, and WirePlumber finds ALSA devices alone, so on Rach2 PipeWire has the two ends that [system/sound.nix](system/sound.nix) names, `/dev/dsp`'s output and input, and none for HDMI or a USB headset.
* One account's session runs at a time, since no display manager serves Xfce's Switch User.
* The desktop has no settings of the keyboard, the mouse or accessibility, since Xfce's work on X11 alone. The keyboards are those of [Languages and keyboards](#languages-and-keyboards), and labwc takes a touchpad's settings from the `<libinput>` section of `~/.config/xfce4/labwc/rc.xml`.
* labwc tells a client the layout only when it changes or the keyboard's modifiers do, so a panel started again in the middle of a session shows the first layout until a key such as Shift is pressed at the machine.
* The hashes of the development passwords, from `krffs/shadow`, are in the store, which every account reads.
* The installed system's switches, power cuts and checks have run together in QEMU, with the console's system of `systemd/console.nix`, but not yet on the Lenovo.
* A health check that fails while somebody is signed in, or while logind does not say who is, leaves the machine up, marked as failed; its next boot starts what ran before.

## Tests

`ARCH=x86_64 tests/run nix-boot` runs each case of [boot/check.py](boot/check.py) in QEMU as a case of [`host.nix-boot.json`](../tests/cases/host.nix-boot.json), and `make ARCH=x86_64 nix-boot-check` runs them by hand, one after another: it gives a copy of the installer's test disk a root image and a store of made-up generations, boots it through GRUB, and types at the console what a person would. `NIX_CASES='switch powercut'` runs some of the cases. `switch` publishes, adopts and rolls back, `commands` runs bootctl's other commands and finds the image still named, `textentry` boots the image from the submenu's entry, `badcandidate` and `failedmark` boot generations that do not come up, the cases named `powercut` end the machine and damage the data partition, the image or both, before a generation's only boot among them, the cases named `kept` end it with removed files held open, on the new system and on the metal root, and see the next restart mend them once, again after the repair is cut off, and not again when `e2fsck -p` refuses the volume, `fsck_again` and `left_many` hold the check to its hour and to the volumes it left, `badrollback` rolls back to a generation that does not come up, `unwritten` has a record's write fail or a directory in a record's place, `unread_line` hides the boot line or cuts it short, `cut_publish`, `cut_healthy` and `cut_rollback` cut the power before each step that reaches the disk and after the last, and compare the generation that starts, its records and its pins with the plan of those steps in [boot/powercut.py](boot/powercut.py), which `nix-generations` judges its cuts by too, `cut_pinned` publishes after a cut between the running generation's new pin and its record, and `memory` boots the root in memory twice. Under KVM each takes about half a minute, and those that cut at each step several minutes.

`ARCH=x86_64 tests/run nix-release` runs each case of [boot/release_check.py](boot/release_check.py) as a case of [`host.nix-release.json`](../tests/cases/host.nix-release.json), and `make ARCH=x86_64 nix-release-check` runs them by hand. The script tries the step of [release.sh](../tools/flow/release.sh) that installs this system on a machine that has the GNU root. It runs that script whole against a QEMU disk, with a small metal root in the GNU root's place and a made-up system, so it shows the order of the step and the way back, and nothing of the real system, its Nix or the Lenovo. `whole` passes and reboots once more; `copy` and `copycut` fail during the copy of the store, `damaged` finds a store path that is not the build's, the system itself with an init that cannot run, which must stay until `-r` puts a copy in its place, `unverified` has a Nix that cannot verify the paths, none of which may go, `unmounted` a data partition that is not mounted, under which nothing may be written, `room` one too full for the store and the root image together, `lacks` a system without one of the services that the release selects, `trial` has a system that does not come up, `checks` one whose checks fail, `restarts` one that then restarts the machine before the release has asked why, `native` one whose native case fails and then `-r` with a good one, and `reboot` one that comes up once and not again after its commit. After each failure the machine must run the GNU root, then and after another reboot, and master must not have moved. `stopped` ends the release during the trial boot and starts it again, `kept` ends it right after the commit, whose image and files the next release must keep, `next` gives an installed system a newer generation after a release whose native case failed and one whose reboot after the commit did, each of which must leave the records, the pins and the profile as they were, and looks at what the collection left, `first` has a command of the milestone's own run before the system is copied, as `lenovo system-first` in the machines file asks, and `plain` is a release whose machines file does not name the system. The cases `beside*` are a release beside the demo, as `lenovo beside` in the machines file asks, with the small metal root as the demo on partition 3 and the test disk's kernel as the demo's in the fallback slot: `beside` installs the system from recovery and leaves the GNU root out, `besidecase` fails on a native case before the commit and `besidelate` at the reboot after it, each of which must leave the machine in recovery with the demo as its next start, which a restart then starts, `besidenext` gives the first installation a later release after one that failed during the copy, one on the trial boot and one after the commit, with all that the machine had selected as it was after each, and `besideother` finds another kernel in the fallback slot and must stop before it writes anything. In each, the first 64 MiB of partition 3, what debugfs says of its file system, its /etc/passwd and the kernel in the fallback slot must be as they were before the release. Under KVM a case takes from ten seconds to six minutes, and `besidenext` seventeen.

`python3 -I nix/boot/beside_check.py DISK` takes the same made-up system to a machine by hand, with no release: DISK is the installer's test disk of an older commit, and this tree's recovery system, root image, menu and kernel are put on it in the order its header gives. It copies the disk after each step, as a power cut there would leave it, and starts every copy, starts the old root from the new menu, and then tries a new system with no init and a data partition marked with an error. It is run when the build that a machine has is older than the last release's, and no suite runs it.

`make ARCH=x86_64 nix-release-real-check` runs the same cases, but for `unverified`, `room` and `lacks`, which need a fault, a size or a lack that only the made-up system has, with what a release gives a machine, on the testing host: the GNU root of `make machine` on an AHCI disk, the system of the modules that [tools/flow/machines](../tools/flow/machines) names, as it is or with one of [boot/release](boot/release), the programs, services, native cases and workloads that the same file names, and `native-deploy`. The release's own build command runs in the tree, whose changes must be committed, and the store is copied from the host's own, so it also shows what the build makes, the system's real checks, and how long the copy takes. Only GitHub and the steps up to the GNU root's commit are made up. While the machines file has `lenovo beside`, the cases are `next`, which then runs `besidenext`, and the `beside*` ones, and the machine has a stand-in of the demo: this build's GNU root and kernel, or with `NIX_CASES='--demo DIR next'` the `kernel`, `root.ext2`, `recovery` and `recovery.krffs` of an older system in DIR. The release then starts on the system that runs, as on the Lenovo, goes through recovery by itself, and must leave every byte of partition 3 as the stand-in left it, which this computer reads from the disk. The stand-in, the root image and this computer have each a time zone of their own, and the new system must have the computer's. `--alone` leaves the line out and runs the other cases. `next` also gives the machine's `/etc/nixos/configuration.nix` an earlier release's form with a line of the administrator's, and evaluates it after the later release. It takes the GNU layer, 120 GiB of disk, and about a quarter of an hour for the first case of each system, most of it the build.

`sh tools/flow/nixstage_check.sh` tries, with no machine, the faults of [nixstage.sh](../tools/flow/nixstage.sh) that no machine shows at will: it loads the script's functions in a mount namespace, on a made-up data partition in a directory of build/tmp, and has `collect` keep another profile's generation, a generation that only a record whose inode does not read selects, and all of them when grep cannot read what is selected, `judge` refuse a list of the store's paths that does not read whole, `keep` fail when its write did not reach the disk, which a bare sync does not say, and both readers of the image's records, its own and rach2-generation's, refuse a store path followed by a NUL byte, as nix-init does. `sh tools/flow/test_nixstage.sh` runs the whole script on such a partition, with a stand-in for the root image and its mount, to try how a release keeps what the machine has selected and puts it back: a pin, a record or a saved record that does not read, a candidate published after the commit, Nix's garbage collected during the trial, an exchange of the running generation that a cut left halfway, which the trial's judgement by the tree's rach2-generation must end by adopting the release's candidate, and another installation's image where a failed release left its mark. Its case `root` judges that `stage`, whole or stopped after any of its mounts or any of Nix's commands, leaves nothing on the root it runs on, since the script mounts the root image, and runs the system's programs, in a directory of `/dev/shm` with a home of its own. Neither is a case of a suite.

`ARCH=x86_64 tests/run nix-systemd` boots the console system in QEMU once for each case of [check.py](../tests/system/systemd/check.py), the cases of [`host.nix-systemd.json`](../tests/cases/host.nix-systemd.json), and judges what systemd and the kernel's files answer there; `make ARCH=x86_64 nix-systemd-check` runs them by hand. The cases are `login`, the console's login with every unit started; `udev`, the boot's devices in udev's database and a rule applied to a keyboard plugged in later; `logind`, a user's sessions at the console and over SSH, which share a runtime directory and end; `services`, the DHCP client's lease and services, sockets, paths and timers started, supervised, restarted and stopped, and the journal; `restrict`, some seventy settings, each by what a process of the unit can then do; `delegate`, a service that divides its own group and may reach no other; `manager`, systemd re-executing itself while services run and mounts come and go; and `shutdown`, a power off that stops every service and every unit with no failure, leaves no process to kill and no file system mounted, and the boot after it. Most of the steps are the guest scripts beside it, since each case has a boot of its own.

`ARCH=x86_64 tests/run installed-desktop` uses the desktop in QEMU, once for each case of [check.py](../tests/system/installed-desktop/check.py), the cases of [`host.installed-desktop.json`](../tests/cases/host.installed-desktop.json), and `make ARCH=x86_64 nix-desktop-check` runs them by hand. The disk is the desktop's with `compat/example.nix` and [check.nix](../tests/system/installed-desktop/check.nix) added, and [run.sh](../tests/system/installed-desktop/run.sh) works its keyboard and pointer. `session` logs in, out and in again, with a secret kept in the keyring; `sound` plays a tone, which it finds in what the sound card played, moves the panel's slider and records; `programs` uses files and settings through the portals and starts Debian's programs from the menu; `languages` picks Kyrgyz and Russian and types on the three keyboards into a file with a Kyrgyz name; `accounts` has two accounts in a session each, with the devices and the keys going to the one in front; `recovery` refuses a password and has sessions fail, with the login window back after each; `console` boots with `rach2.desktop=console`; `line` logs in on the serial line in front of the window and of a desktop, and over SSH, and types in the window and the desktop meanwhile; and `bare` boots a machine with no graphics, sound, keyboard or pointer. Five more run scripts of the programs' modules in the account's session: `java`, `toolchains`, `pip`, `blender` and `appimage`, of [apps/java](apps/java/Readme.md), [apps/jetbrains](apps/jetbrains/prove-toolchains.sh), [python](python/Readme.md), [apps/blender](apps/blender/Readme.md) and [apps/prism](apps/prism/Readme.md); `pip` needs PyPI. The scripts that need an account with the program's maker or a person at the screen are run by hand, as each module's Readme says. `--keep` in `NIX_CASES` keeps each case's directory. [trial.sh](../tests/system/installed-desktop/trial.sh) is the same use on a machine of its own, run there as root on a system that has `check.nix` and [trial.nix](../tests/system/installed-desktop/trial.nix): it logs in at the window and judges the GPU's drawing, its video engine, which encodes and decodes 10 s of H.264 through VA-API, the speaker and the microphone by the kernel's counters. A release runs it on the Lenovo's trial boot of this system as the `desktop` workload of [nixcheck.sh](../tools/flow/nixcheck.sh), with the programs of [release.nix](../tests/system/installed-desktop/release.nix), which the release copies beside the system without selecting them, as `lenovo system-tools` in [tools/flow/machines](../tools/flow/machines) asks.

`ARCH=x86_64 tests/run nix-generations` runs cases like `nix-boot`'s with the real system, systemd as process 1, the cases of [`host.nix-generations.json`](../tests/cases/host.nix-generations.json). Its preparation, [check.py](../tests/system/generations/check.py) with `--prepare`, has Nix build the generations of [its default.nix](../tests/system/generations/default.nix), stages the first on a copy of the installer's test disk with `boot/stage.sh` and puts the others in a binary cache, all in `build/nix/generations`, and makes them again only when a generation changes. A case serves the cache through `tools/nix/server.py`, and installs, fetches, switches, rolls back and cuts the power at the console. `--list` names its cases: a switch and a rollback, a generation that fails its checks while the login window waits, one that fails while somebody is signed in, one with no logind to say who is, and one with a check that never ends, a candidate damaged on the disk and mended from the cache, a cache out of reach and a full disk, the root in memory, its restarts with no unit failing, and its time zone, and power cuts in a transfer, before each step of publishing and of recording a boot that passed, and at points of a candidate's first boot, and `trial`, the Lenovo's trial as its step runs it, with the fallback the default and nothing committed. `make ARCH=x86_64 nix-generations-check` runs the cases by hand. Under TCG a case takes three to five minutes, one that cuts the power six to twelve, and `cut_healthy` half an hour.

`make ARCH=x86_64 nix-packages-check` runs the package manager's cases, which [profiles/Readme.md](profiles/Readme.md#tests) describes.

`sh nix/system/rdp_certificate_check.sh` runs the script of the remote desktop's first-certificate service of [system/lenovo.nix](system/lenovo.nix) on files in scratch: with neither file it must make a key and its certificate, and with a key and no certificate it must sign one with that key and keep the key.

[boot/closure.sh](boot/closure.sh) lists the generation's store paths for a release, and with them those of the programs that the release's checks bring. `sh nix/boot/closure_check.sh` runs it on store paths made in scratch, which a stand-in `nix-store` names: a walk that cannot read a directory below a path must fail, and a sparse file of 5 GiB must count the triple indirect blocks an ext2 volume gives it.
