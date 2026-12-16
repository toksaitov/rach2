# The installed RDP listener

`check.py` boots the installed system with the RDP service, the local greeter and a root in memory. `memory.nix` creates a disposable account, enrols it with a randomly generated RDP password and makes a test TLS certificate. `xfce.nix` uses the same fixture with the private Xfce desktop. The client forwards the guest's loopback port through SSH and pins that certificate.

## Running

On the testing host, from the top of the tree:

```sh
make ARCH=x86_64 nix-desktop NIX_MODULES="[ $PWD/tests/system/rdp/clients/memory.nix ]"
tools=$(nix-build --no-out-link -E '(import (import ./nix/lock) { system = "x86_64-linux"; }).callPackage ./nix/rdp-server/package.nix { }' -A tools)
python3 -I -u tests/system/rdp/clients/check.py "$tools/bin/rdp-probe"
```

The probe waits for the displayed frame and the selected channels. The check refuses a wrong password, a locked account, an expired account and a `nologin` account. The restored account types Russian and Kyrgyz text, copies it to the client and plays a tone. After killing that connection's process, the check opens a new SSH connection and verifies that the existing one and the remote user's work survived. It also checks that clients which decline AVC or the graphics pipeline see the same picture. It boots the same disk again and connects with the original certificate and enrolment. The guest powers off at the end of the run.

To check Xfce, build with `xfce.nix` and add `xfce` after the probe's path. The check waits for the private panel. The probe types into Mousepad, copies its unsaved text in both directions, plays a tone through the private session's audio sink, and resizes the headless output. The local greeter stays up.

### Other clients

Use a disposable account on the trial system and a certificate that the client trusts. Give the account its own RDP password with `rdp-cred add USER` and the server's verified name and port. Leave the local greeter up. Test a refused password before signing in with the right one. In the remote text editor type an unsaved line in Russian and Kyrgyz. Copy it to the client, paste it back, resize or rotate the client where offered, and check sound with `clip.mp4` from `rdp/measure`. End the client, reconnect and confirm the same line is still there. Confirm the local greeter is still up before and after remote logout.

Run these steps with Windows' Remote Desktop Connection (`mstsc`), Windows App on macOS, iOS or iPadOS, and Android, and one independent FreeRDP build. Record the version shown by each client's About screen or its version command. Record the transport, graphics version, codec, encoder and desktop size from `journalctl -b -u rdpd` and the client's own connection details, where shown. Leave the name of the server and the credentials out of the record.

On Windows open `mstsc`, fill in Computer with `HOST:PORT`, and enable clipboard and remote audio under Local Resources. On macOS, iOS and Android add a PC in Windows App with the same address and leave it set to ask for the test account's credentials. [Microsoft's client instructions](https://learn.microsoft.com/en-us/windows-app/get-started-connect-devices-desktops-apps) show where each app adds a PC.

The [measurement instructions](../../../../rdp/measure/Readme.md) give the terminal, browser, drag and video workloads. Use the same client, display size, browser and clip on each server. Run them on a local line, with the poor line and through Tailscale. A run with `line.sh -t` puts loss on the relay's TCP connection, so use it as a client check. For the server's own response to loss use the two network namespaces and pass the server's TCP through them directly. Record separately whether Tailscale used direct traffic or a relay.
