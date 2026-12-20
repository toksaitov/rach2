# The install check

The check that the release's fresh install of the Lenovo kept what the owner signed in to, and where the owner's programs find it, and set up what the memory list asks, task 6633 of the apps milestone. `installcheck.sh` runs on MAC, or on the testing host for the install's rehearsal in QEMU (task 6632), and reads the machine as root over SSH, once on the system the install replaces and once on the installed system. It writes nothing on the machine. It is not part of the product.

## Use

From the repository's root, before the install, on the system it replaces:

    sh tools/lenovo/installcheck/installcheck.sh before DIR HOST

and once the installed system has booted:

    sh tools/lenovo/installcheck/installcheck.sh after DIR HOST

DIR is a directory on the machine that runs the command, such as `build/runs/installcheck-TIME` of the main checkout. It keeps the names of the owner's files with their sums, never their contents, so it stays there: never on the Lenovo, in a file git tracks or in an issue. The command refuses a DIR that git would take, and `before` refuses a DIR that holds a list already, so that a list taken after the install never stands for the one before it.

| Option | Meaning | Default |
|---|---|---|
| `-u OWNER` | the account whose home is listed, a name or a number | the account numbered 1000 |
| `-p PORT`, `-k KEY` | root's SSH port and key on HOST | 22, `tools/flow/machine_key.sh`'s |
| `-r RDP` | the remote desktop's TCP port, for `after` | 3389 |

`before` prints a line for each of the three directories it lists, one for the partitions and one for the remote desktop's settings, and exits 0 when it found all of them, 1 when not, keeping the list either way. `after` prints each difference from the list by name, the first 100 of them, then one line for each check, `installcheck: NAME: PASS: FIGURE` or `FAIL: FIGURE`, and exits 0 only when every check passed. DIR keeps both lists, `before` and `after`, what the machine reported, `facts`, every difference, `differences`, and the check lines, `report`. No line prints a sum.

| Check | Passes when |
|---|---|
| `home`, `tailscale`, `rdp` | every name under the owner's home, `/var/lib/tailscale` and `/var/lib/rdp` has the kind, mode, owner, size, time and SHA-256 it had before, and none came or went; tailscaled's caches are left out, as Design says |
| `partitions` | `/data` is on the partition it was on, and partitions 5 and 6 of its disk keep their starts and sizes |
| `tailscale node key` | `tailscaled.state` has the sum it had, which holds the node's keys |
| `swap` | the partition labelled as `nix/memory` names it, `swap`, is on as a partition at the module's priority, 10 |
| `swap encryption` | the kernel logged that area on `encrypted`, by AES-NI when the processor has it ([swapon(2)](../../../man/man2/swapon.2)) |
| `zswap` | `/sys/module/zswap/parameters` reads the module's settings: enabled, LZ4, 20% |
| `vm.swappiness`, `vm.page-cluster`, `vm.watermark_scale_factor`, `vm.overcommit_memory` | each reads the module's value: 100, 0, 125 and 0 |
| `oom_score_adj of systemd-journald`, `rdpd`, `tailscaled`, `sshd` | the main process of each unit is at -1000 |
| `tailscaled` | the backend is `Running` and the unit active; a backend that says `Starting`, as one does for some seconds after a boot, has 60 s to settle |
| `remote desktop` | a socket of rdpd's main process listens on TCP port RDP |
| `remote desktop settings` | the remote desktop's launcher, `rdp-xfce`, exports the `XDG_CONFIG_HOME` it exported before, the directory where its programs keep their settings and sign-ins |
| `/data` | `/data` is mounted read-write, and dumpe2fs reads no error in its superblock |

Off the Lenovo, `guest.sh` gives the check a made-up installed system in QEMU and `prove.sh` runs the whole proof on it, as Tests says. To work the made-up system by hand, with the kernel, nix-init and the test tailnet built:

    make ARCH=x86_64 rach2 krffs/test_authorized_keys nix-init
    sh tests/system/tailscale/userspace/build_tailnet.sh
    sh tools/lenovo/installcheck/guest.sh disk build/tmp/ic
    sh tools/lenovo/installcheck/guest.sh up build/tmp/ic
    sh tools/lenovo/installcheck/guest.sh enrol build/tmp/ic
    sh tools/lenovo/installcheck/guest.sh home build/tmp/ic
    sh tools/lenovo/installcheck/installcheck.sh before -k build/tmp/ic/machine/key \
        -p "$(cat build/tmp/ic/machine/port)" build/tmp/ic/list 127.0.0.1
    sh tools/lenovo/installcheck/installcheck.sh after -k build/tmp/ic/machine/key \
        -p "$(cat build/tmp/ic/machine/port)" build/tmp/ic/list 127.0.0.1
    sh tools/lenovo/installcheck/guest.sh clean build/tmp/ic

`disk` takes about a minute, `up` some 15 s under KVM, and each of `before` and `after` under a second for the made-up home's 2,052 names.

## Results

The proof ran on 20 December 2026 on the testing host under WSL, under KVM, in a guest of 2 GiB and four processors that booted the kernel of the milestone head f0f3c9f5c. `prove.sh` at 4a4ceb38e passed all eleven runs in about five minutes: each failed exactly the lines below and passed the rest of its 19 checks.

| Run | Forced | Lines that failed |
|---|---|---|
| hold, reboot | nothing, before and after a reboot | none |
| forced | in the home, a file's contents, a mode, an owner and a time, a file removed and one added; a mode under `/var/lib/tailscale` and a time under `/var/lib/rdp`; p5's size and, since 23bf5d3c1, the remote desktop's `$HOME/.config/rdp-xfce` in the list; swap at priority 5; zswap off at 10%; the four vm settings; the four services at `oom_score_adj` 0 | `home`, `tailscale`, `rdp`, `partitions`, `remote desktop settings`, `swap`, `zswap`, the four vm settings and the four services |
| stopped | rdpd and tailscaled stopped | `tailscaled`, `remote desktop`, and the `oom_score_adj` of rdpd and tailscaled, which have no main process |
| listener | sshd listening on port 3389, rdpd stopped | `remote desktop`, whose port listens but not in rdpd, and the `oom_score_adj` of rdpd |
| down | `tailscale down` | `tailscaled`, and `tailscale` and `tailscale node key`, since the state file keeps the setting |
| noswapcrypt | `rach2.noswapcrypt` on the boot line | `swap encryption` |
| noaesni | `rach2.noaesni` on the boot line | `swap encryption` |
| dataerror | `/data`'s superblock with the error bit and an error count of 1 | `/data` |
| restored | the superblock put back | none |
| logout | `tailscale logout` | `tailscaled`, `tailscale` and `tailscale node key` |

The same faults forced by hand on the same system, with the scripts before their last fixes, gave these figures, among others:

    installcheck: home: changed: home/work/d3/f3.dat: size 3325 to 3326, time +317 s, contents
    installcheck: home: changed: home/work/d5/f5.dat: owner 1000:100 to 0:100
    installcheck: home: FAIL: 8 of 2052 names differ: 6 changed, 1 removed, 1 added
    installcheck: partitions: FAIL: /data on disk0p6; p5 at sector 1071104, 32768 sectors, before at sector 1071104, 34816 sectors; p6 at sector 1103872, 25161728 sectors
    installcheck: swap encryption: PASS: encrypted, XTS-AES-256 by AES-NI, its known answers right, 1391 MiB/s; the portable code 61 MiB/s
    installcheck: swap encryption: FAIL: not encrypted; the boot line has rach2.noswapcrypt
    installcheck: swap encryption: FAIL: encrypted, XTS-AES-256 by the portable code, its known answers right, 62 MiB/s; the processor has AES-NI; the boot line has rach2.noaesni
    installcheck: zswap: FAIL: enabled N, lz4, 10% of memory; nix/memory sets Y, lz4, 20%
    installcheck: tailscaled: FAIL: backend NeedsLogin, unit active
    installcheck: /data: PASS: /dev/disk0p6 rw, dumpe2fs: not clean, as a volume mounted writable reads, no error recorded
    installcheck: /data: FAIL: /dev/disk0p6 rw, dumpe2fs: not clean with errors, 1 errors

With the line `remote desktop settings` added, `prove.sh` at 23bf5d3c1 passed all eleven runs again on 20 December 2026, on the testing host under WSL with KVM, in about five minutes, each out of 20 checks. The made-up system's launcher gave `$HOME/.config` in each list. In `forced` the list before named `$HOME/.config/rdp-xfce`, and the line failed as `XDG_CONFIG_HOME $HOME/.config, before $HOME/.config/rdp-xfce`. In `stopped` and `listener`, with rdpd stopped, the line passed on the launcher found through rdpd's unit. On the Lenovo's installed 12aa68c3a, read only, both ways found `/nix/store/...-rdp-xfce` and `$HOME/.config/rdp-xfce`.

What the runs found:

* The first boot after a list wrote tailscaled's `netmap-cache`, which was not there before, and changed the time of its directory; the state file kept its sum. Design says how `after` leaves the caches out.
* For some seconds after a boot the backend reads `Starting`: three runs right after a reboot failed `tailscaled` so, before the check gave it 60 s.
* The system's `nc -l 3389` exited with `nc: Protocol not available`: libressl 4.4.1's nc sets `SO_REUSEPORT` on its listener and ends when that fails (`apps/nc/netcat.c:1081`), and the kernel refuses the option on a stream with ENOPROTOOPT (`sol_socket_set` in `rach2/sys/syscall_net.c`). The listener run uses a second sshd instead.

## Design

* `installcheck.sh` runs on the host and `target.sh` on the machine, sent over SSH on each call, as `tools/lenovo/memaccept` does. `target.sh list` prints the lists and `target.sh facts` what the checks read; the host judges both, so that the machine needs no more than a POSIX shell, `find`, `stat`, `sha256sum`, `readlink` and `awk`, as BusyBox or GNU gives them, and reads `systemctl`, `tailscale` and `dumpe2fs` where it has them. The lists that BusyBox and GNU make of the same files are the same, but for GNU's escape of a name with a backslash, which the host undoes.
* A list holds, for each name under a directory, from that directory's own file system alone: `stat`'s kind, mode, owner, group, size and time in seconds, and the SHA-256 of a file's contents or of a link's text. A directory's size is left out, since it depends on how its blocks were filled. Names are relative to the listed directory, so that a home at `/data/home/NAME` and the same home through `/home` compare. A name with a newline in it cannot go on a line, and is counted and left out.
* The expected settings are read from `nix/memory/default.nix` of the checkout that runs the command, so that the check follows the module; a value it cannot read there stops the check. sshd's listener is the exception: sshd sets -1000 on it itself, as the module says, and the check expects that.
* tailscaled makes three caches again at each start from what its control server sends: `derpmap.cached.json`, `dns-cache` and each profile's `netmap-cache`. No install keeps them, and the first boot of the made-up system after its list wrote a `netmap-cache` that was not there. So `after` leaves them out, with the time of a directory that holds one, and counts them on the `tailscale` line. The state file, which holds the machine's and the node's keys and the profiles, and every other name are compared.
* Encryption is read from the kernel's log, `swap: on: PATH, ..., encrypted` for the area and `swap: crypt:` for the code that encrypts, from `dmesg`, or from the journal once the ring has dropped them; the boot line's `rach2.noswapcrypt` and `rach2.noaesni` are named when they are there.
* A volume mounted writable reads `not clean` in dumpe2fs, since the kernel clears the valid bit while it writes, as Linux's ext2 does; a volume left so by a crash is checked at its next mount and mounted read-only when the check stops. So `/data` passes when it is mounted read-write and its superblock holds neither the error bit nor an error count.
* The remote desktop's listener is found in `/proc/net/tcp` and `/proc/net/tcp6` by its state and port, and its socket among the descriptors of rdpd's main process, so that another program on the port does not pass.
* The remote desktop's settings are read from its launcher, `rdp-xfce` beside the program of rdpd's main process, or beside the program that the start script of rdpd's unit runs when rdpd is stopped: the first line of its text that exports `XDG_CONFIG_HOME` with a value in double quotes, such as `$HOME/.config`. Both lists hold it, so that `after` compares the installed launcher with the one it replaced, which the install has removed. The check reads the launcher, not a session's environment, since it runs with no session of the owner. A launcher that sets the directory otherwise fails the line, which names what it read. The first install of a launcher that gives `$HOME/.config`, over one that gave `$HOME/.config/rdp-xfce`, fails the line once: the programs of the remote desktop then read the settings of the desktop at the machine.
* A fresh install may give the machine new host keys, so `before` and `after` each keep HOST's key in a file of their own in DIR, taken on first contact.
* `guest.sh` boots the tree's kernel with a NixOS generation of `nix/memory` and `guest.nix` through `tests/system/installed-desktop/run.sh`, on a disk whose partitions stand where the Lenovo's do: a swap area labelled `swap` as partition 4, an ext2 volume as partition 5 in Debian's place and the data partition as 6. Tailscale is enrolled with the test tailnet of `tests/system/tailscale/userspace`, whose control server runs on the host, and the remote desktop makes its certificate at the first boot. The home of the account numbered 1000 holds some 2,000 files in 40 directories, links, a fifo, an empty file and names with spaces, a backslash and a newline.

## Limits

* The made-up system's home is small; on the Lenovo, `before` and `after` read every file of the owner's home, at the disk's speed.
* A program that writes in the owner's home between the two lists, such as a session the owner starts, makes `after` fail on the names it wrote; the check is meant to run with no session of the owner, as the machine skill's steps do.
* The check reads the machine; it does not watch for the owner's connection, which the step that runs it does.

## Tests

`sh tools/lenovo/installcheck/prove.sh build/tmp/ic` is the proof of a change: on the made-up system it runs the check where every check holds, before and after a reboot, and once with each check forced to fail, and passes each run when the lines it must fail fail and every other passes. It needs what Use builds and `qemu-io`, and takes about five minutes under KVM.
