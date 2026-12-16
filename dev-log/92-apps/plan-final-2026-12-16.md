# 92 Everyday apps: the final plan

Version of 2026-12-16 for the owner's approval, after three rounds of review by Astra and agy, whose last changes are in it. It takes its scope and its detailed cases from `plan-rewrite-2026-12-13.md`, beside it, and replaces that plan's order, split, sizes and open questions. Where the two differ, this one rules. "Detail" names a task of that plan by its number there.

## Goal

The Lenovo starts a small system described by a configuration file. A user installs, updates and removes programs on their own; an administrator switches to a new system and goes back to the old one if it fails. From the desktop the user runs the seventeen programs below, plays Counter-Strike 2 if the hardware allows it, mounts a FUSE file system and runs Docker containers. From elsewhere the owner reaches the machine over Tailscale, by SSH and by Microsoft's remote desktop client.

The programs are Tailscale, Steam with Counter-Strike 2, Telegram, Slack, VS Code, VLC, LibreOffice, Java 8, Java 25, IntelliJ IDEA, Rider, CLion, Blender, Unity, Prism Launcher for Minecraft's demo, ChatGPT and Claude.

## The owner's decisions

* One milestone, released once: Nix, NixOS's system definition, systemd, FUSE, RDP, Docker, Tailscale and the programs. (December 13)
* RDP's protocol runs in a user program; the kernel supplies what it needs. (December 13)
* The vendors' own Linux builds, unmodified, with their menus in Russian and Kyrgyz where the vendor has them. pip, and both locales. The development login stays. Normal online play in Counter-Strike 2. (December 13)
* Office, Figma, DaVinci Resolve, ReSharper, Dota 2, Roblox and Teams are out. (December 13)
* The Lenovo keeps its 250 GB disk. The 1 TB disk stays on the Mac, as one volume, and serves the Nix cache. (December 13 and 16)
* No money is spent: no disk, no hosting. (December 13)
* The demo's unfinished checks are covered by this release's own runs and get no task. (December 16)
* The owner does every sign-in, approval of a device and licence key.

## What was measured for this plan

On 2026-12-16, 00:44 to 01:45 UTC+6, unless a line says otherwise.

| Question | Answer |
|---|---|
| Does Nix run on Rach2's kernel? | Yes. Nix 2.35.6 from NixOS's cache ran unmodified on the installed Lenovo. It installed signed packages from the Mac (git with its 87 paths in 16 s, gcc in 8 s), ran them, verified every file and collected garbage. |
| What stops it? | Three faults, each traced. `openat2` with a RESOLVE flag gives up with EAGAIN when renames elsewhere disturb its walk four times (`syscall_fs.c:7056`), which breaks parallel installs. A pseudo-terminal's master reads end of file, and polls as hung up, before its slave is first opened (`tty/pty.c:318, 669`), which breaks every build and profile change. `/proc/sys/user/max_user_namespaces` is missing, so Nix refuses its sandbox. |
| Does ext2 hold a Nix store? | Yes. A failed lookup costs 0.1 ms for each 1,000 entries of a directory and a new entry 0.24 ms, so 5,000 store paths cost 0.5 and 1.2 ms. `auto-optimise-store` would put over 100,000 entries in one directory and stays off. |
| How fast is the cache? | The 1 TB disk reads 357 MB/s; the Lenovo fetched at 109 MB/s, the wire's limit. The Mac downloads at 30 MB/s, the testing host at 8, and one of the Mac's two connections to NixOS's cache timed out. |
| Does the Lenovo encode its screen at 60 frames a second? | Yes. On Rach2, OBS recorded 1366x768 through the GPU with 1,818 frames in 30 s and one skipped (`dev-log/91-obs/plan.md`, December 9). In software it skips 45%. The delay a remote user would see is not measured. |
| What can RDP be compared with? | The testing host's Windows 11 Pro has Remote Desktop on, and the Mac has Microsoft's Windows App. |
| Where did the last run's time go? | Milestones 88 to 91: 21 planned tasks took about 9 hours, the user test and its fixes 7, the review, preparation and release 38. Of those 38, the review took 11 minutes, WSL's full run about 6 hours before its reruns and the Lenovo's native collection 5 hours 35 minutes. |

### The Lenovo's disk

`/data` is 137 GiB with 24 free. Of what fills it, 77 GiB are eleven disk images of finished tasks, which nothing in the tree reads:

* `native/bed/vm.disk.before-84` and `vm.disk.3ac5c86a`, 32 GiB, earlier copies of the test bed's virtual machine;
* the five images in `t2670`, 24 GiB, of November 10 to 12;
* `trial/5956d/root.ext2` and `trial/i686.disk`, 15 GiB, a root tried on December 9 and a disk of November 11;
* the two in `build/77-10/images`, 7 GiB, of November 11.

Another 20 GiB, `native/bed/vm.disk` and `guest.qcow2`, are the virtual machines that the release's own cases start (`tests/native/bed.sh`, `crysis.sh`). Their master copy moves to the 1 TB disk, and a release copies them, in about four minutes, to the root partition, which has 41 GiB free, before its native cases. Crysis and the video clips stay. Then:

| | GiB installed |
|---|---:|
| Free on `/data` | 121 |
| Counter-Strike 2 | 66 |
| IDEA, Rider and CLion, unpacked | 18 |
| NixOS's core, desktop, Docker and the free programs, 1,698 paths | 13 |
| Unity's editor | 9 |
| A second generation, the other vendors' programs, Steam's runtime and Docker's images, estimated | 8 |
| Left | 7 |

ext2 also keeps 5% of the partition for root, about 7 GiB; 1% is enough on a data partition and gives back 5. So the installed sizes fit, with an estimated 12 GiB left. Steam asks for 79 GiB free before it installs the game, and its peak is not known, so the game goes in before Unity and the IDEs and its peak is measured then. An install that would not leave its reserve is refused before it downloads.

### How the new system is installed

The kernel already boots an ext2 root image from `/data`, by `rach2.rootimage=`, and leaves that partition mounted at `/data` (`kernel.c:3757`). `bootctl rootimage` arms it for one boot only, so 92-16 makes it permanent.

* NixOS's root is a small image on `/data`, outside `/data/trial`. Its first program binds `/data/nix` and `/data/home` to `/nix` and `/home`, then starts the chosen generation. No partition changes.
* The candidate entry gets a permanent line, `rach2.rootimage=SPEC:/PATH rach2.boot=SPEC rach2.slot=candidate`, which survives kernel trials and `bootctl`'s other commands. It marks the boot as failed before it loads the kernel, and the mark is cleared only when the store, the services, a login and SSH work.
* The fallback entry starts today's GNU root on its own partition, with a kernel known to be good, so it needs nothing from `/data`. Recovery stays as it is.
* After a power cut the image cannot be mounted until `/data` has been checked. The machine then comes up in the fallback, has recovery check `/data`, and returns to the new system, with nobody at the keyboard.
* The release installs the kernel and the GNU root and runs the native cases as it does today. Then, as one added step, it copies that kernel to the fallback slot, makes fallback the default, stages the image, and boots the new system once as a trial. When its health checks and native cases have passed, the running system clears the mark, commits itself with `bootctl booted` and `bootctl commit` and writes its own `/etc/rach2/release`; an ordinary reboot then proves it, and master moves. A reboot before the commit would return to the GNU root.

The GNU root stays until the release after this one.

## What is still unknown, and what each answer does

| Unknown | Settled by | If it goes badly |
|---|---|---|
| Whether Counter-Strike 2 runs on the HD 4400, whose driver offers Vulkan 1.2 | 92-8, on today's system, once the owner has signed in to Steam | Compared with the same test on the Lenovo's Debian. If Debian cannot run it either, the hardware is recorded as the reason. If Debian can, the fault is Rach2's and is fixed. |
| Whether systemd's login service works without virtual terminals, which Rach2 lacks | 92-5, by removing them from the Linux guest | 92-10 adds the few calls it needs. |
| Whether Docker and Tailscale both run on nftables alone | 92-11's trace, before 92-26 writes its front end | 92-26 serves iptables' older interface instead. One of them, never both. |
| What else systemd, Docker and Tailscale need that Rach2 lacks | 92-11's traces on Linux, then the first failing run on Rach2, since a call that does nothing and reports success does not show in a trace | The call goes to the task that owns its file. |
| Whether the GPU can draw a desktop with no screen attached | 92-36's first card | The desktop is drawn in memory and only the encoding uses the GPU. |
| How long a key press takes to show on the remote screen | 92-36, then 92-37 against Windows | 30 frames a second, and the figure is reported. |
| Whether Microsoft's client takes FreeRDP's UDP | 92-37 | TCP, which is complete without it. |

## How the work runs side by side

Nine loops: five of the team's, three of the manager's, the owner's Codex. Seven build the features. Two, one team loop and one of the manager's, write none of them, since `AGENTS.md` asks that of the user test's testers; they do the cache, the traces, the reference measurements, the test scenarios and the registries.

* Every card ends at its merge. A card on the board blocks another until it is closed, so no card mixes work others need early with a proof that comes late. What runs on Linux is one card, and the same thing on Rach2 is a later one.
* One writer for each shared file. 92-1 adds, within two hours, the places where new kernel parts register themselves. After it each large shared file belongs to one task, and everything else is written in new files.
* Build on Linux while the kernel is written. The configuration, desktop, programs, Docker and RDP server first work in a QEMU guest on NixOS's own Linux kernel. A failure on Rach2 then points at the kernel.
* The Lenovo is shared. Its steps are prepared off the machine and run by the owner's loops. Steps on the same kernel share a boot, but one that takes the screen or the GPU has its own.

## Before the first card

* The manager makes the Lenovo's fallback good again: since the demo it still holds the release before, and the installed record names `4904ec2c17` while the kernel and init are `e8df5a1c38`'s. It checks the running kernel against the demo's digests, corrects the record, and runs `bootctl fallback`.
* It copies the test bed's two virtual machines to the 1 TB disk and checks them against `tests/kvm/ref/lenovo-bed.sha256`, removes the eleven old images from the Lenovo's `/data`, and lowers its reserve.
* It applies the saved commit that repairs the `initpolicy` host test, as the branch's first, and then commits `nix/lock/` with nixpkgs at `39b5f66b5e5b20ccd09f8bb68dfb44126068fe94`.
* It installs Nix on the testing host, one store for all accounts, and adds its service to the checks that follow a restart of WSL.

## Tasks

Kernel paths start at `rach2/sys/`.

### Start at once

| Task | Owns | Detail |
|---|---|---|
| 92-1 The kernel's places to register: source lists, system call entries for both ABIs, file-system types, sysctls and `/proc` files, init steps; fork, exec, exit and charge hooks for cgroups; packet hooks for filtering and forwarding; network protocols and link kinds. With `max_user_namespaces` as the first user. The count of interfaces that `/proc` shares with the network, a send buffer for each CPU in IPv4 and IPv6, packet marks carried through both address families and routing, and the device hook for Docker. Merged as soon as both kernels link | the registration points in `sources.mk`, `kernel.c`, the three `systab.c`, `fs/{vfs,procfs,synthfs,devfs}.*`, `proc/{process.h,exit.c,ns.c}`, `syscall_proc.c`'s fork, `network/{ip,ip6}/`, `network/route.c`, `network/driver/netdev.h`, `network/socket/netlink.c` | 92-14, 92-2 |
| 92-2 Nix's other two faults: a scoped `openat2` that finishes while renames go on, with a real EAGAIN still reported; a master that waits for its slave in read and poll alike, by `hung_up` | `syscall_fs.c`, `tty/pty.c` | 92-14 |
| 92-3 Tailscale in userspace mode, for the Dell's stick too | `vendor/tailscale/` | 92-3 |
| 92-4 The package cache on the Mac: NixOS's signatures kept, Rach2's own key, a fetch that retries, a private part for the vendors' programs, space checked before a download. Given by name to the manager's testing loop, since the disk is on the Mac | `nix/cache/`, `tools/nix/` | 92-13 |
| 92-5 The reference system: a NixOS base that boots in QEMU on Linux, with `nix-ld` and a plain graphical session to try programs in. Merged within two to three hours | `nix/{system,reference}/` | 92-12 |
| 92-6 The RDP server over TCP, on Linux: network-level authentication, a desktop that survives a disconnection, keyboard, pointer, sound, clipboard | `rdp/{server,auth,session,tcp,graphics,input,channels}/` | 92-24 |
| 92-7 Out of memory: spare process 1 and choose a victim. Then, as a second card, the static first program that starts a generation | `mm/`; `utils/nix-init/` | 92-14, 92-18 |
| 92-8 Steam on today's system. Then, as a second card once the owner has signed in, Counter-Strike 2: a local round with bots, its resolution, settings, average and 1% low | `vendor/gnu/apps/packages/steam.sh`, `vendor/gnu/games/cs2/`, `nix/apps/{steam,cs2}/` | 92-1, 92-6 |
| 92-9 The user test's scenarios, and Windows' figures as the RDP reference | `dev-log/92-apps/user-test.md`, `rdp/measure/` | 92-8, 92-26 |
| 92-36 First a short card on the Lenovo: can the GPU draw with no screen attached. Then the desktop captured and encoded there, on today's system. 92-37 joins it to the server | `rdp/{capture,damage,vaapi}/` | 92-25 |

### When 92-5's base boots, about three hours in

| Task | Owns | Detail |
|---|---|---|
| 92-11 Traces of systemd, udev, logind, the Nix daemon, runc, containerd, Docker, Tailscale and a FUSE daemon, compared with Rach2's calls | `dev-log/92-apps/traces.md` | 92-12 |
| 92-12 VS Code, Slack, Telegram, VLC, LibreOffice | `nix/apps/` for the five | 92-5, 92-21 |
| 92-13 IDEA, Rider, CLion, Unity, pip | `nix/apps/` for the four, `nix/python/` | 92-20, 92-19 |
| 92-14 Java 8 and 25, Prism, Blender, ChatGPT, Claude | `nix/apps/` for the six | 92-20, 92-21 |
| 92-15 The desktop: Xfce, PipeWire, the portals, locales, keyboards, fonts, the development login; the six wallpapers and the script that exist only on the Lenovo | `nix/{devices,desktop,locales,compat}/` | 92-19 |
| 92-16 Boot, switch and roll back: the root image, the permanent boot entry and its return after a power cut, the health record, the optional root rebuilt at each boot | `nix/{boot,activation,immutable}/`, `utils/{bootctl,init}.c`, `utils/rach2-install`, `mk/nix-system.mk`, the `machine` skill on master | 92-18 |
| 92-17 Docker's configuration, with its ordinary security settings | `nix/containers/` | 92-27, 92-29 |

A task of programs packages the vendor's build, proves its real work on Linux (a document saved and reopened, a project built, a world played) and leaves a script that repeats it.

### The kernel, after 92-1, about two hours in

| Task | Owns | Waits on | Detail |
|---|---|---|---|
| 92-18 Mounts: propagation, moves, separate terminals for each devpts, fresh proc and sysfs, `mountinfo` of each process with its changes reported; splice from a socket; close events for watches; `mknod` through the device hook | `syscall_fs.c`, `fs/{vfs,vfs_ns,procfs,synthfs,fd}.*`, `tty/pty.c` | 92-1, 92-2 | 92-14 |
| 92-10 Device events and attributes for udev | `io/inotify.c`, `fs/{devfs,sysfs}.c`, `kd.c` | 92-1, 92-5 | 92-14, 92-19 |
| 92-19 Credentials, exec and namespaces: separate capability sets, securebits, more than eight groups, longer `#!` lines, the cgroup namespace | `syscall_proc.c`, `proc/{process,ns,exit}.*` | 92-1 | 92-14 |
| 92-20 The cgroup v2 tree: membership, events, kill, delegation | `proc/cgroup/`, `fs/cgroup2/` | 92-1 | 92-15 |
| 92-21 Limits: memory, processes, CPU, the freezer, and Docker's device rules | `proc/{controllers,device-bpf}/`, `proc/{sched,fair,fair_group}.c`, `mm/` after 92-7 | 92-7, 92-20 | 92-27 |
| 92-22 FUSE: the device, the protocol, mounts by ordinary users, a daemon's death | `fs/fuse/` | 92-1 | 92-16 |
| 92-23 Sockets: `IP_PKTINFO`, `TCP_NODELAY`, SACK, marks | `syscall_net.c`, `network/socket/socket.*`, `network/{tcp,udp}/` | 92-1 | 92-2 |
| 92-24 Interfaces and routes: more of them, the TUN header, numbered tables, rules, all for each namespace | `network/socket/netlink.c`, `network/route.c`, `network/ip6/route6.c`, `network/driver/{netdev,tap}.*` | 92-1 | 92-2 |
| 92-25 Containers' network: veth, the bridge, forwarding | `network/{veth,bridge}/`, `network/{ip,ip6}/` after 92-1 | 92-24 | 92-28 |
| 92-26 Filtering, connection tracking and address translation, through nftables | `network/{filter,conntrack,nat}/` | 92-1, 92-11 | 92-28 |
| 92-27 An overlay file system for Docker's ordinary storage | `fs/overlay/` | 92-1 | 92-29 |

### The parts meet on Rach2

| Task | Waits on | Detail |
|---|---|---|
| 92-28 systemd as process 1: a console, then udev and logind | 92-2, 92-5, 92-7 with its second card, 92-18, 92-19, 92-20; its second half 92-10 | 92-15 |
| 92-45 The package manager on Rach2: two users' own profiles, upgrade, rollback, removal, collection while programs run, builds in the sandbox. Local builds stay off until the sandbox passes | 92-4, 92-28 | 92-13 |
| 92-29 The installed system: boot, switch, roll back, power cut at each step on disposable Rach2 disks, then a Lenovo trial boot | 92-4, 92-16, 92-28 | 92-18 |
| 92-30 The desktop | 92-15, 92-22, 92-29 | 92-19 |
| 92-31, 92-32, 92-33 The programs of 92-12, 92-13 and 92-14, by their scripts, then on the Lenovo | 92-30 and their Linux task | 92-5, 92-20, 92-21 |
| 92-34 Docker: first isolated containers, then limits, network and storage | 92-17, 92-28; its second half 92-21, 92-25, 92-26, 92-29, 92-35, the first half of 92-38, and 92-27 if ready | 92-27, 92-29 |
| 92-35 Tailscale as an ordinary interface | 92-3, 92-23, 92-24, 92-26, 92-29 | 92-4 |
| 92-37 RDP on the installed system: Microsoft's clients on Windows, Mac, iPhone and Android, the comparison with Windows; then two users and UDP | 92-6, 92-9, 92-30, 92-35, 92-36 | 92-26 |
| 92-38 FUSE's caches and parallel requests; then splice, writeback and passthrough. Owns `fs/fuse/` after 92-22 | 92-22; its second half 92-18 | 92-22 |
| 92-39 virtiofs, so that test guests share one store. Owns `fs/virtiofs/` | 92-22; writing to it the first half of 92-38 | 92-17 |
| 92-40 io_uring, then FUSE over it. Owns `io/uring/` | 92-1; its second half 92-38 | 92-23 |

A task here fixes the kernel fault it meets, in agreement with the file's owner while that task is open. Where a row names a first and a second half, the manager files two cards. Tasks that build the GNU root or NixOS are labelled `linux-host`.

### The end

* 92-41 The registries, the manual's index and the images, following each part as it lands. The new suites go into `tools/ci/kvm-suites`, without which WSL's full run emulates them. The release's added step goes to master, where the release runs from, and is tried on a QEMU disk first. The test bed's cases read their virtual machines from the root partition.
* 92-42 and 92-43 The user test in QEMU and on the Lenovo, together. No card that does not hold the release blocks them, nor one that waits for the owner.
* 92-44 Review and release.

## What holds the release

Holds: the system's boot, switch, rollback and immutable mode; Nix; every program that runs on Linux, in the owner's languages where the vendor has them; the desktop; FUSE for ordinary users, its caches and virtiofs; Docker with its limits and network; Tailscale; RDP over TCP through the GPU, with Microsoft's clients; no lost data.

Does not hold, if the owner agrees: io_uring and FUSE over it; FUSE's writeback and passthrough; RDP over UDP and for two users at once; the kernel's overlay, if Docker passes on plain copies; Counter-Strike 2 if the same test fails on the Lenovo's Debian. Each is worked on. What is not merged when the rest is ready for the user test opens the next milestone.

## A shorter end

* A new Lenovo case is run alone when its task ends, by its author or an owner's loop, so that the native collection does not meet it first.
* The programs, the game and the test files are installed before the user test starts, and both halves run together.
* After the user test only failures are fixed, and the kernel's later fixes keep the root already copied to the Lenovo. A new wish goes to the next release.
* The branch is rebased before the review, which also covers the fix-up of December 14, which no review has seen.
* The review starts once the user test in QEMU has passed, and the Lenovo's steps and its half of the user test run beside it, since the owner's machine came back only at the end of the building; what they change is read as the review's last part, before the release. It runs in parts, one after the other at one head, because the reviewer's service ended three sessions on the power-cut tests.

## Time

| | Hours | Basis |
|---|---:|---|
| Building | 46 to 72 | 79 to 113 tasks of the last run's size, as the research counted them, at its 21 in 9 hours with nine loops, and seven loops here |
| User test and its fixes | 8 to 14 | 7 last time, with fewer programs |
| Review and release | 22 to 40 | 38 last time; 22 is one clean pass of each stage |
| Together | 76 to 126 | about 3.5 to 5 days. Astra says 79 to 122, agy 78 to 124 |

The longest chain is 92-1, 92-20, 92-28, 92-29, 92-30, the programs. No run has yet changed this much of the kernel, so the manager gives a new estimate when 92-28's console comes up.

## Asked of the owner

* Yes to the plan, with the list of what does not hold the release.
* Yes to removing the eleven old images listed above from the Lenovo's `/data`.
* Only if convenient, early in the run: sign in to Steam on the Lenovo, which alone answers whether Counter-Strike 2 runs, and approve the Lenovo on the tailnet. Otherwise the game's installation, its cases and those on the real tailnet move to the milestone that ends with the final sitting, and hold nothing: the networking is proved against a control server of our own, and the other programs are installed, with the game's space checked again before it goes in.
* At the one final sitting: the other sign-ins, and an ordinary online match.

## Left out

Public hosting of packages; a 32-bit NixOS; detection of a tampered disk; general BPF; rootless Docker; Tailscale's exit nodes and subnet routes; the Dell, which needs only 92-3 and has its own plan.
