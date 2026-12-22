# The installed RDP listener

`check.py` boots the installed system with the RDP service, the local greeter and a root in memory, and drives its remote desktops. `memory.nix` creates two disposable accounts, enrols them with randomly generated RDP passwords and makes a test TLS certificate. `xfce.nix` uses the same fixture with the private Xfce desktop, `blender.nix` adds Blender to it, and `lock.nix` the screen saver. The client forwards the guest's loopback port through SSH and pins that certificate.

## Running

`tests/run installed-rdp` runs the eight cases of [`host.installed-rdp.json`](../../../cases/host.installed-rdp.json) on x86-64. On the testing host, from the top of the tree, one of them or all:

```sh
make ARCH=x86_64 nix-rdp-check NIX_CASES=memory
make ARCH=x86_64 nix-rdp-check
```

The rule has Nix build the four disks, the probe and the checks of [`graphics/`](../graphics/Readme.md) into `build/nix/rdp`, and runs `check.py` on them.

### One user

The probe waits for the displayed frame and the selected channels. The check refuses a wrong password, a locked account, an expired account and a `nologin` account. The restored account types Russian and Kyrgyz text, copies it to the client and plays a tone. After killing that connection's process, the check opens a new SSH connection and verifies that the existing one and the remote user's work survived. It also checks that clients which decline AVC or the graphics pipeline see the same picture. It boots the same disk again and connects with the original certificate and enrolment. The guest powers off at the end of the run.

That is the case `memory`. The case `xfce` boots the disk of `xfce.nix` and waits for the private panel, whose portals must give programs the dark colour scheme. The probe types into Mousepad, copies its unsaved text in both directions, plays a tone through the private session's audio sink, and resizes the headless output. It then types by scan codes in English, Russian and Kyrgyz, which Alt+Shift, Shift+Alt and a click on the panel's mark switch, with a lock sync that turns Caps Lock on between two keys, and requires `rdp-keyboard` to name each layout, read once after a fresh character typed independently of the layout reaches the client's clipboard, and the mark to show EN, RU and KG; a client of the same layout finds Russian still in use, a German client gets German added to the keymap and begins on it, and a Kyrgyz one begins on Kyrgyz. The probe then sends Home, End, Page Up, Page Down, Insert and Delete by their extended scan codes, as Windows App on a Mac sends Fn with the arrows and Fn+Delete, and the keypad's 7, 1, 9, 3, 0 and period by theirs, with Num Lock on and off, between characters sent by their codes, as from a Mac's client in its Unicode mode. Mousepad is stopped while they are sent, so that it reads them all at once and finds each key's binding in the keymap of the characters' keyboard. Mousepad must move, overwrite and delete as each key says, the keypad typing digits with Num Lock on, and `wev` in the desktop must read each key's code and keysym, and Option's and Command's. The local greeter stays up. With the `files` permission, a picture and files are then copied each way and checked where they are pasted, and a picture of over 32 MiB and a list of over 10000 files are copied each way, which the server refuses whole.

After the forced cut the client reads the old clipboard, types new text in Mousepad and copies it. That text confirms that the editor handled the copy before the client replaces the clipboard. The client then copies a text of its own, which the editor pastes over its selected text; once the desktop's primary selection shows that the paste has landed, the editor selects that text and copies it back to the client. Each connection also copies two different texts from the client to the desktop, then two from the desktop to the client. The receiving side reads and compares each text before the next copy. After a second cut the probe's first list of formats offers text copied while disconnected, which the desktop must read.

### Two users

The case `sessions`, whose checks are in `sessions.py`, uses the disk of `xfce.nix` too. Each of two accounts has a client of its own, connected at the same time. The checks:

* logind has a remote session without a seat for each, with the desktop's processes in its scope and no capability left; neither user can open the other's runtime directory, compositor, sound server, bus or environment.
* Each desktop reads and writes its account's `~/.config` and `~/.cache`, those of a desktop at the machine: its panel has them in its environment, and its xfconfd serves a setting saved there before the desktop started.
* Keys, copied text and a tone reach only the desktop that they were for.
* Without their permissions there are no files and no drives. With them each user sees what their own client copied and shares, and can write to the drive, while the other user and root can read neither. Taking a permission back ends the connection and its mount.
* A restart of `rdpd` keeps both desktops.
* A logout leaves no process, mount or directory of its session, a program that ignores SIGTERM included, and the other desktop keeps its work.
* A login at the machine's own screen goes on beside both, through a remote logout.

A held client whose connection the server ends says that its `until` failed, which is what the check waits for. The run takes about a minute.

### A screen's timer

The case `idle`, whose checks are in `idle.py`, uses the disk of `xfce.nix` too. The power manager's settings of both an account at the machine and a remote one switch the screen off after one idle minute, the shortest it takes. `swayidle` in the remote desktop must report a fresh notification after its compositor has counted 90 idle seconds. An early exit of the desktop or the timer fails the case. The picture of the machine's screen that a key must bring back is taken after the screen's first dark minute and a key, once two pictures in a row agree, since a desktop just logged in may still be drawing its background on a loaded host; it must come back after a second dark minute and a key, and a screen that goes dark again first fails the case.

* The remote desktop keeps its output on, its connected client and the unsaved text in Mousepad.
* The machine's own screen goes off, and a key brings back the picture from before, with the same compositor, panel and editor.
* The remote desktop's output is switched off with `wlopm` and removed with `wlr-randr`, and the connections to its compositor are shut down. Each is done under a connected client, which then types on and copies what it typed, and with no client, after which the next one finds that text. The compositor, the panel and the editor are the same processes to the end.

The run takes about three minutes.

### The login keyring

The case `keyring`, whose checks are in `keyring.py`, uses the disk of `xfce.nix` too, which has `secret-tool`. Each of the two accounts is given its RDP password as its own password. Secrets are stored and read with `secret-tool`, through libsecret as Chromium's and Electron's programs keep theirs; a keyring that is missing or shut would hold the request on a prompt, which fails it after 30 seconds. In each remote desktop the Secret Service must be on the bus before anything asks it for a secret, its login keyring open, and the listener's journal must say once more that `rdp-login` gave the keyring's daemon the password. That journal is read by `rdpd`'s unit and by the identifier of its output, `rdpd-start`, since journald files a line under its writer's unit as it reads it, and `rdp-login` writes from the session's scope, where its PAM session has put it.

* The first account has no keyring. Its remote desktop makes one and stores a secret in it, and after a logout the login window opens that keyring, whose secret the desktop at the machine reads; it stores one of its own.
* With that desktop still open, a new remote desktop of the account reads both secrets, the machine's and its own, and logs out beside it.
* The second account logs in at the login window first, which makes its keyring, stores a secret and logs out. Its remote desktop then reads that secret and stores one of its own.
* The first account's password is changed, so that its RDP password is no longer the account's. Its next remote desktop has no Secret Service, `rdp-login` says that the password is not the account's, and the keyring file is as it was.

Each remote logout leaves no process of the session, the keyring's daemon included. The run takes about two minutes.

### The lock

The case `lock`, whose checks are in `lock.py`, boots the disk of `lock.nix`. The screen saver of two accounts starts after an idle minute, the shortest it takes. The first account's lock comes with it, and the second one's a minute later. All text is sent by its characters' codes, as a client with an on-screen keyboard sends it, and each password but the clients' own is the account's.

* A terminal of the open desktop reads Cyrillic, Kyrgyz and Latin text, with a carriage return and with a line feed for Enter.
* Clients come and go ten seconds apart, none with any input. The first desktop must still be locked, and from then on each client must see the prompt with no key pressed. A client that takes the second desktop while its saver is on but not yet locked must see the desktop, which must still be locked when it is due. After 18 visits without both locks the case fails.
* Clients of 1280x720, 1600x900 and 800x1400 at twice the scale see the prompt of the desktop that was locked at 1366x768, and one keeps it while it changes its size to 1024x768.
* The prompt refuses a wrong password and says so, and the right one opens the desktop, whose terminal then reads on.
* A saver that was ended is not started by the next client, which sees the desktop.

The run takes about three minutes.

### Blender's transforms

The case `blender` boots the disk of `blender.nix` and works Blender's default cube with the pointer, as a user does with G, R and S, first over the remote desktop and then at the machine's own screen, whose pointer is QEMU's tablet. Each transform locks the pointer, and Blender then reads only relative motion, which labwc makes of the change in the position of each of those pointers. Blender asks for the lock when it reads the key and takes motion that reaches it sooner as positions, so a check that moved at once would pass without that motion; Blender runs with `WAYLAND_DEBUG=client`, and after each key the check waits until Blender's log shows that labwc has sent the lock's `locked` event. Blender runs [`grab.py`](grab.py), which writes the cube's location, rotation and scale and Blender's last operator to a file five times a second. For each transform the pointer moves 200 pixels in ten steps and the left button ends it, and the check waits for its operator. Each must have changed the cube: the grab its location, the turn its rotation and the scale its size. A stroke whose first position comes before Blender has given up the last transform's lock starts where that one ended, so the turn and the scale differ a little between runs. The run takes about half a minute.

### The capture and the encoders

The case `graphics` boots nothing: it runs `damage-case` and `encoder-case`, the cases of [`graphics/`](../graphics/Readme.md) that need no desktop, built by Nix with the server.

### Other clients

Use a disposable account on the trial system and a certificate that the client trusts. Give the account its own RDP password with `rdp-cred add USER` and the server's verified name and port. Leave the local greeter up. Test a refused password before signing in with the right one. In the remote text editor type an unsaved line in Russian and Kyrgyz. Copy it to the client, paste it back, resize or rotate the client where offered, and check sound with `clip.mp4` from `rdp/measure`. End the client, reconnect and confirm the same line is still there. Confirm the local greeter is still up before and after remote logout.

Run these steps with Windows' Remote Desktop Connection (`mstsc`), Windows App on macOS, iOS or iPadOS, and Android, and one independent FreeRDP build. Record the version shown by each client's About screen or its version command. Record the transport, graphics version, codec, encoder and desktop size from `journalctl -b -u rdpd` and the client's own connection details, where shown. Leave the name of the server and the credentials out of the record.

On Windows open `mstsc`, fill in Computer with `HOST:PORT`, and enable clipboard and remote audio under Local Resources. On macOS, iOS and Android add a PC in Windows App with the same address and leave it set to ask for the test account's credentials. [Microsoft's client instructions](https://learn.microsoft.com/en-us/windows-app/get-started-connect-devices-desktops-apps) show where each app adds a PC.

The [measurement instructions](../../../../rdp/measure/Readme.md) give the terminal, browser, drag and video workloads. Use the same client, display size, browser and clip on each server. Run them on a local line, with the poor line and through Tailscale. A run with `line.sh -t` puts loss on the relay's TCP connection, so use it as a client check. For the server's own response to loss use the two network namespaces and pass the server's TCP through them directly. Record separately whether Tailscale used direct traffic or a relay.
