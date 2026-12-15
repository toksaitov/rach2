# 92 Everyday apps

## Goal

The owner can move the Lenovo to an admitted university network, boot it and open an SSH session from the Mac over Tailscale. A user can log in from Microsoft's Remote Desktop client, work on a private desktop even when nobody is at the machine, lose the connection and return to the same work.

The installed system starts with a small core. Its configuration says which services and programs it runs. A user can install, update and remove programs independently. An administrator can change the configuration, switch to the new system and boot the previous one if the change fails. An optional mode restores the root from the configuration at every boot.

From the desktop, an ordinary user can start Steam, play Counter-Strike 2, exchange messages, work on documents, edit and build programs, run the development tools and use the other applications below. A developer can mount a file system with an ordinary Linux FUSE program and build and run containers with Docker. After quitting or rebooting, the user can resume with saved work intact.

92 releases alone on `milestone/92-apps`. The Dell's only dependency is **92-3**, the working userspace Tailscale package and RAM-root SSH path. The Dell hardware, its network admission and its stick are work for 93. Filing and branch creation follow the owner's approval of this plan. [Owner's instructions](../../build/flow/coordinator/astra-92b/task.md#L9-L19) [Dell plan](../../dev-log/93-dell/plan.md#L41-L46)

## Owner's decisions

* Include the installed system, package manager, FUSE, remote administration, Docker, Tailscale and the applications in one milestone. Order the work inside it. [Decision](../../build/flow/coordinator/astra-92b/task.md#L15-L17)
* Use Nix, NixOS's own system definition and systemd on the installed x86-64 system. Keep Rach2's kernel, boot loader, recovery system, small musl systems and i686 build. Keep the GNU root as the test reference until the new system passes the same cases. [System proposal](../../build/flow/coordinator/research/proposal-2026-12-13.md#L23-L35)
* Provide first-class kernel FUSE support, including ordinary users' mounts. Include virtiofs and, last and costed separately, FUSE over io_uring. [Owner's request](../../build/flow/coordinator/astra-nix/task.md#L18-L28) [FUSE proposal](../../build/flow/coordinator/research/proposal-2026-12-13.md#L52-L63)
* Provide RDP by design B. A user program runs the protocol. The kernel supplies the socket, scheduling, display, buffer and device operations. Use design C only for an operation a Lenovo trace shows the ordinary interface cannot perform promptly enough. [Decision](../../build/flow/coordinator/astra-92b/task.md#L15-L17) [Design B](../../build/flow/coordinator/astra-rdp/answer.md#L465-L511) [Design C](../../build/flow/coordinator/astra-rdp/answer.md#L385-L391)
* Provide Docker with ordinary, isolated containers, the bridge network, persistent storage and enforced device and resource limits. [Docker proposal](../../build/flow/coordinator/research/proposal-2026-12-13.md#L74-L82)
* Run the vendors' official Linux builds unmodified. The seventeen entries are Tailscale, Steam with Counter-Strike 2, Telegram Desktop, Slack, Visual Studio Code, VLC, LibreOffice, Java 8, Java 25, IntelliJ IDEA, Rider, CLion, Blender, Unity, Prism Launcher for Minecraft, ChatGPT Desktop and Claude Desktop. Java 25 is the current long-term support release. [Application list](../../build/flow/coordinator/research/proposal-2026-12-13.md#L44-L50) [Oracle's release schedule](https://www.oracle.com/java/technologies/java-se-support-roadmap.html)
* Keep normal online play in CS2. Test Minecraft in Prism Launcher's demo, with no account. Drop Microsoft Office for now, Figma, DaVinci Resolve, ReSharper, Dota 2, Roblox, Teams and games requiring a kernel anti-cheat driver. [Decisions of December 13](../../build/flow/coordinator/astra-92b/task.md#L21-L28) [Earlier decisions](../../build/flow/coordinator/astra-92/answer.md#L37-L42)
* Install Python's pip and the Russian and Kyrgyz locales on the Lenovo. Supply the programs' menu translations in those languages. Keep the development login, in the lab too. [Decisions of December 13](../../build/flow/coordinator/astra-92b/task.md#L23-L27)
* The owner fits the 512 GB SSD in place of the 250 GB disk before work starts, with the current system carried over. Measure the disk actually fitted. Plan within the storage available on the machines. [Disk decision](../../build/flow/coordinator/astra-92b/task.md#L29-L43)
* The owner creates accounts, approves devices, signs in and enters all credentials and licence keys. No agent does any of these. The owner can provision software privately from the Mac when a download needs an entitlement. All work needing the owner physically at the Lenovo goes to one final sitting. [Account decision](../../build/flow/coordinator/astra-92b/task.md#L25-L29) [Sittings](../../AGENTS.md#L94-L96)

The user test starts from the owner's words in the [everyday apps request](../../build/flow/coordinator/astra-92/task.md#L5-L16), the [package manager, FUSE, systemd and Docker request](../../build/flow/coordinator/astra-nix/task.md#L16-L30), the [remote desktop request](../../build/flow/coordinator/astra-rdp/task.md#L18-L26) and the [disk space request](../../build/flow/coordinator/astra-92b/task.md#L31-L43), with the decisions above.

## Starting evidence

### The installed system

* Rach2 starts process 1 by loading `/sbin/init` as an ELF program. NixOS without its initrd installs a shell script as the generation's `/init`. That script does its early mounts only if `/proc/1` is absent. Rach2 has mounted procfs by then. A static first program must prepare the mounts and execute the script. [Kernel loader](../../rach2/kernel.c#L2069-L2089) [First program](../../rach2/kernel.c#L2347-L2390) [Early mounts](../../rach2/sys/fs/vfs.Readme.md#L25-L35) [NixOS generation](https://raw.githubusercontent.com/NixOS/nixpkgs/nixos-unstable/nixos/modules/system/activation/top-level.nix) [Stage 2](https://raw.githubusercontent.com/NixOS/nixpkgs/nixos-unstable/nixos/modules/system/boot/stage-2-init.sh)
* NixOS can omit its Linux kernel and use an external boot installer. Its normal switch machinery takes a boot-loader installer. The Rach2 module can use these interfaces while retaining hardware services. [Kernel module](https://raw.githubusercontent.com/NixOS/nixpkgs/nixos-unstable/nixos/modules/system/boot/kernel.nix) [External installer](https://raw.githubusercontent.com/NixOS/nixpkgs/nixos-unstable/nixos/modules/system/boot/loader/external/external.nix) [Switch implementation](https://raw.githubusercontent.com/NixOS/nixpkgs/nixos-unstable/nixos/modules/system/activation/switchable-system.nix)
* The GNU root starts `init-metal` and OpenSSH. Its desktop runs udevd and seatd and starts the session services for one account. Its `/run` is a link to `/var/run`. The musl RAM root uses Dropbear. [GNU startup](../../vendor/gnu/Readme.md#L46) [GNU layout](../../vendor/gnu/Readme.md#L146) [Desktop](../../vendor/gnu/desktop/Readme.md#L3-L7) [SSH selection](../../utils/init.c#L116-L126)
* The boot marker says GRUB attempted a boot. It cannot establish that the chosen kernel started or the system became usable. Init clears the failure indication during startup. The release currently builds and transfers `os-real-gnu.ext2` and updates the root through recovery. [Boot marker](../../man/man8/bootctl.8#L81-L93) [Init](../../utils/init.c#L3840-L3854) [Release build](../../tools/flow/release.sh#L974-L1015) [Installation](../../tools/flow/release.sh#L206-L228)
* The versions in the research are Nix 2.35.6, systemd 262.2, Docker 29.10.1, containerd 2.4.2 and runc 1.5.3. Lock the actual package set and record any differences before using those versions as a reference. [Version checks](../../build/flow/coordinator/research/findings-2026-12-13.md#L116-L126) [Package selection](../../build/flow/coordinator/astra-cross/answer.md#L26)

### The kernel

| Area | Starting point |
|---|---|
| File systems | ext2 searches directories linearly, ignores the directory index and neither writes nor replays a journal. `mkdir` refuses a parent at 65,000 links. A file at 65,000 links cannot acquire another hard link. The two limits affect different Nix operations. [ext2](../../rach2/sys/fs/ext2.Readme.md#L19) [Lookup](../../rach2/sys/fs/ext2.Readme.md#L46) [Directories](../../rach2/sys/fs/ext2_dir.c#L2074) [Links](../../rach2/sys/fs/ext2_dir.c#L2211) |
| Mounts | Propagation changes can return success without changing anything. Mount targets have 255 bytes, the option buffer 128. A fresh sysfs mount fails, mounts beneath the synthetic file systems are restricted and `devpts` shares the machine's terminals. `MS_MOVE` and safe no-follow unmount need work. [Mount code](../../rach2/sys/syscall_fs.c#L5969-L5990) [VFS limits](../../rach2/sys/fs/vfs.Readme.md#L221-L226) [Unmount](../../rach2/sys/syscall_fs.c#L6061-L6070) [Checked limits](../../build/flow/coordinator/research/findings-2026-12-13.md#L84-L87) |
| Processes | User, PID, mount, network, UTS and IPC namespaces exist. The user-namespace limit is missing. Cgroup namespaces are refused. Privilege checks collapse to `CAP_SYS_ADMIN`, there are eight supplementary groups, and `#!` has 128 bytes and one level. Keep-caps and securebits are missing. Address randomization works. [Namespaces](../../rach2/sys/proc/ns.Readme.md#L14-L17) [Limits](../../rach2/sys/proc/ns.Readme.md#L56-L58) [User limits](../../rach2/sys/fs/synthfs.c#L377-L379) [Credentials and execution](../../rach2/sys/proc/Readme.md#L330-L333) [Capabilities](../../man/man2/capget.2#L219-L220) [Personality](../../rach2/sys/syscall_proc.c#L1933) |
| Nix | Its Linux builder makes the store shared for late dependencies and mounts private terminals. The daemon's standard-input forwarding uses socket splice. Rach2's splice source check excludes sockets. The process environment exposed to collection ends at 128 KiB. [Builder](https://raw.githubusercontent.com/NixOS/nix/2.35.6/src/libstore/linux/build/linux-derivation-builder.cc) [Daemon](https://raw.githubusercontent.com/NixOS/nix/2.35.6/src/nix/unix/daemon.cc) [Splice](../../rach2/sys/syscall_fs.c#L18516-L18521) [Collection checks](../../build/flow/coordinator/astra-cross/answer.md#L208-L211) |
| systemd | The first systemd console needs the cgroup tree even with every controller disabled. Rach2 has no cgroup file system. The mount table describes the reader's mounts, its poll has no change queue, and a watch on a device node reports no events. The selected udev watches for close after write. [Manager requirements](../../build/flow/coordinator/astra-cross/answer.md#L5-L6) [Process limits](../../rach2/sys/proc/Readme.md#L324) [Mount information](../../rach2/sys/fs/synthfs.Readme.md#L219-L221) [Poll](../../rach2/sys/fs/procfs.c#L8804-L8812) [Watches](../../rach2/sys/io/Readme.md#L106) [udev watches](https://raw.githubusercontent.com/systemd/systemd/v262.2/src/udev/udev-watch.c) |
| Memory | There is no swap. On exhaustion the faulting process dies, and if it is process 1 the kernel panics. An unsized tmpfs takes half of memory as its limit. [Kernel limits](../../Readme.md#L103) [Exhaustion](../../rach2/sys/mm/Readme.md#L233) [tmpfs check](../../build/flow/coordinator/research/findings-2026-12-13.md#L140-L142) |
| FUSE | The GNU desktop has helpers and the kernel lacks `/dev/fuse`. Linux's inspected protocol is 7.47. Rach2 lacks virtiofs, 9p and the three io_uring calls. [Helpers](../../man/man1/fuse3.1#L17-L21) [Linux interface](https://raw.githubusercontent.com/torvalds/linux/master/include/uapi/linux/fuse.h) [File-system inventory](../../build/flow/coordinator/research/findings-2026-12-13.md#L46-L49) [Guest sharing](../../build/flow/coordinator/research/findings-2026-12-13.md#L187) [Call table](../../rach2/sys/arch/x86_64/ia32_systab.c#L586-L594) |
| Docker | A child network namespace has loopback alone. TUN and TAP refuse attachment there. Forwarding cannot be enabled. The kernel lacks veth, bridging, connection tracking, NAT, overlayfs and device BPF. Docker 29 uses the containerd image store on a fresh installation. Its ordinary device policy starts by denying access. [Namespaces](../../rach2/sys/proc/ns.Readme.md#L58) [TAP](../../rach2/sys/network/driver/tap.c#L498-L502) [Forwarding](../../rach2/sys/fs/procfs.c#L11473-L11475) [Kernel inventory](../../build/flow/coordinator/research/findings-2026-12-13.md#L60-L67) [Docker storage](https://docs.docker.com/engine/storage/containerd/) [Device defaults](https://raw.githubusercontent.com/moby/moby/docker-v29.10.1/daemon/pkg/oci/defaults.go) |

### Tailscale, the desktop and games

* The earlier selection was Tailscale 1.106.4. The vendor now lists 1.106.5 static `386` and `amd64` archives. Both versions select the same inspected `wireguard-go` backend. Rach2 already runs GitHub's static amd64 `gh`, including a TLS 1.3 request. The x86-64 apps and agents layers reject i686 selections. Tailscale needs an architecture-aware package that a RAM image can select independently. [Earlier selection](../../build/flow/coordinator/astra-92/answer.md#L49) [Vendor archives](https://pkgs.tailscale.com/stable/#static) [1.106.4 dependencies](https://raw.githubusercontent.com/tailscale/tailscale/v1.106.4/go.mod) [1.106.5 dependencies](https://raw.githubusercontent.com/tailscale/tailscale/v1.106.5/go.mod) [gh recipe](../../vendor/gnu/agents/packages/gh.sh#L2-L11) [Guest TLS case](../../tests/system/agents/gh.sh#L24-L34) [Apps](../../mk/gnu-desktops.mk#L65-L67) [Agents](../../mk/gnu-agents.mk#L33-L34)
* `netdev.name` holds seven characters plus NUL. `tailscale0` needs ten plus NUL. There are four interfaces in all. The TUN driver rejects `IFF_VNET_HDR` and multiqueue. The vendor backend requests the header, verifies it and requires TCP offload handling on that path. Its retry for unsupported multiqueue retains the header. Route netlink has fixed rule dumps and rejects table 52. Socket options can report success without implementing the request. [Interfaces](../../rach2/sys/network/driver/netdev.h#L23) [Name](../../rach2/sys/network/driver/netdev.h#L256) [TUN](../../rach2/sys/network/driver/tap.c#L361-L366) [Vendor implementation](https://raw.githubusercontent.com/tailscale/wireguard-go/5d2f71d36889/tun/tun_linux.go) [Rules](../../rach2/sys/network/socket/netlink.c#L1845-L1852) [Tables](../../rach2/sys/network/socket/netlink.c#L2395-L2403) [Options](../../rach2/sys/syscall_net.c#L2786-L2795)
* The apps layer already stages package-specific recipes, Debian dependencies and notices. The games layer supplies i386 support, GE-Proton and a Steam Linux Runtime used by umu. The Steam client needs its own installation, update and runtime proof. [Apps](../../vendor/gnu/apps/Readme.md#L3) [Games](../../vendor/gnu/games/Readme.md#L3) [Proton](../../vendor/gnu/proton/Readme.md#L3) [i386](../../vendor/gnu/Readme.md#L189)
* The supplied Lenovo measurements are an i3-4030U, 15 GiB RAM, HD 4400, Mesa 25.0.7, OpenGL 4.6 on crocus and Vulkan 1.2.305 on hasvk. The CPU has two cores and four threads. The owner played Crysis through DXVK on this machine. Valve's Linux minimum names AMD GCN or NVIDIA Kepler and recommends `VK_EXT_graphics_pipeline_library`. CS2 needs its own measurement on the Lenovo. [Machine readings](../../build/flow/coordinator/astra-92/answer.md#L48) [Intel CPU](https://www.intel.com/content/www/us/en/products/sku/81018/intel-core-i34030u-processor-3m-cache-1-90-ghz/specifications.html) [Valve requirements](https://store.steampowered.com/app/730/CounterStrike_2/)
* On the GNU image `python3` is Debian's 3.13. `pip3` and `pip3.14` use the port's 3.14, whose bundled wheel is installed offline. Test the Lenovo's actual commands and their interpreters. glibc lists `ru_RU.UTF-8` and `ky_KG` with UTF-8. A locale definition supplies no application's translation catalogue. [Python on the GNU root](../../vendor/gnu/Readme.md#L52) [pip3(1)](../../man/man1/pip3.1#L17-L42) [glibc locales](https://raw.githubusercontent.com/bminor/glibc/master/localedata/SUPPORTED)
* OpenAI publishes a ChatGPT desktop preview for Linux, including an x64 Debian package. Anthropic publishes a Claude Desktop Linux beta for Ubuntu and Debian. The inspected nixpkgs ChatGPT expression changes the application archive and its Tailscale expression builds from source. Use the vendors' distributions. [ChatGPT for Linux](https://learn.chatgpt.com/docs/linux/linux-app) [Claude for Linux](https://claude.com/changelog/claude-desktop-linux-beta) [ChatGPT expression](https://raw.githubusercontent.com/NixOS/nixpkgs/nixos-unstable/pkgs/by-name/ch/chatgpt/package.nix) [Tailscale expression](https://raw.githubusercontent.com/NixOS/nixpkgs/nixos-unstable/pkgs/by-name/ta/tailscale/package.nix)
* Prism's launcher offers demo mode without an account. The launcher source establishes the selection of that mode. A cold download and a playable world still need proof. [Launch controller](https://raw.githubusercontent.com/PrismLauncher/PrismLauncher/develop/launcher/LaunchController.cpp) [Research check](../../build/flow/coordinator/research/findings-2026-12-13.md#L11-L16)

### Remote desktop

* Microsoft's account of Windows Server 2012 says the RDP stack moved to user mode. Its indirect display driver model supplies desktop surfaces to a user-mode driver. Rach2 has DRM buffer export, DMA-BUF sharing and synchronization and an Intel video engine. Its kernel is freestanding C89 with SIMD restrictions. [Microsoft's account](https://techcommunity.microsoft.com/blog/AskPerf/windows-8-1--windows-server-2012-r2---rds-shadowing-is-back/375405) [Display driver model](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/indirect-display-driver-model-overview) [Rach2 interfaces](../../build/flow/coordinator/astra-cross/answer.md#L34-L40)
* The Lenovo delivered 600 Y-tiled BGRx DMA-BUF frames at 1366x768, 56.81 frames/s on Rach2 against 56.55 on Linux. Across 599 intervals the pattern advanced 682 and 636 steps, respectively, an excess of 83 and 37. OBS recorded 1,193 frames in 39.8 seconds at 1092x614 with VA-API H.264. The driver advertises H.264 encoding. Neither run measured input to display at a remote client. [Capture](../../dev-log/88-desktops/88-9.md#L63-L73) [OBS](../../dev-log/88-desktops/user-test.md#L417) [Encoder](../../dev-log/78-intel/78-14b/rerun/vainfo.txt#L16-L20)
* The inspected i965 driver accepts legacy DRM PRIME on import and offers PRIME_2 on export. The inspected portal merges damage beyond four rectangles using the x coordinate for both axes. The session script selects Pixman when it finds no connected display. [Driver and portal checks](../../build/flow/coordinator/research/findings-2026-12-13.md#L94-L95) [Session selection](../../vendor/gnu/desktop/rach2-session#L46-L57) [Headless startup](../../vendor/gnu/desktop/rach2-session#L78-L82)
* In a loaded four-CPU WSL guest 158 of 384 wakes were more than 10 ms late, the worst 80.920 ms. Debian had none that late and a maximum of 4.637 ms. Internet socket calls take the big kernel lock. `sendmmsg` takes the path per message. UDP transmits from one buffer with a shared namespace selector. Its inner lock disables local interrupts. Measure the Lenovo before changing the locking. [Wake measurements](../../rach2/sys/proc/Readme.md#L7) [Socket calls](../../rach2/sys/syscall_net.c#L4682-L4694) [Batch](../../rach2/sys/syscall_net.c#L4302-L4305) [Buffer](../../rach2/sys/network/udp/udp.c#L47) [Namespace](../../rach2/sys/network/udp/udp.c#L336-L358) [Inner lock](../../rach2/sys/network/core/net_core.c#L146-L156)
* IPv4 packet information is missing, `TCP_NODELAY` is not retained and TCP does not use the peer's SACK blocks. The existing send path alone establishes no delay due to Nagle's algorithm. [Socket checks](../../build/flow/coordinator/astra-cross/answer.md#L53-L63) [TCP limits](../../rach2/sys/network/Readme.md#L206)
* FreeRDP 3.34.0 lists experimental server UDP support. The build disables the enclosing UDP option by default. The inspected implementation supports reliable transport. Weston's inspected RDP backend disables network-level authentication. [Release](https://github.com/FreeRDP/FreeRDP/releases/tag/3.34.0) [Build options](https://raw.githubusercontent.com/FreeRDP/FreeRDP/master/cmake/ConfigOptions.cmake) [Transport check](../../build/flow/coordinator/research/findings-2026-12-13.md#L24) [Weston backend](https://raw.githubusercontent.com/wayland-mirror/weston/14.0.2/libweston/backend-rdp/rdp.c)
* The existing password checker uses `crypt` with the shadow entry. The GNU installer omits PAM. The NTLMv2 response calculation needs a different verifier. Enrol a separate RDP credential for each authorized user. [Password check](../../utils/pwauth.c#L472-L495) [Installer](../../vendor/gnu/install_root.sh#L118-L121) [Microsoft's calculation](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-nlmp/5e550938-91d4-459f-b67d-75d70009e3f3)

## Disk space

The last inventory was taken on December 13 from 19:58 to 20:01 UTC+6. These are starting readings, before the planned disk changes. [Inventory](../../build/flow/coordinator/research/findings-2026-12-13.md#L180-L188) [Planned changes](../../build/flow/coordinator/astra-92b/task.md#L29-L35)

| Machine | Last reading | What 92-12 must read again |
|---|---|---|
| Lenovo | 250 GB disk. Root 63 GiB, 19 used, 42 free. `/data` 137 GiB, 106 used, 24 free. The other system partition is 32 GiB. | Disk identity, capacity, partition boundaries, mounted volumes, free blocks and inodes, boot and recovery slots, space actually assigned to `/nix` and `/data`. |
| Testing host | C has 96 GiB free of 299. D has 223 GiB free of 1,562. WSL's disk file occupies 1,004 GiB on D. | Free space on both Windows volumes, the disk file's location, allocated size, growth limit and space held by any previous copy. |
| Inside WSL | 154 GiB used of 1,181. Home directories use 92 GiB, the shared build cache 54 GiB. | Guest free space and inodes, shared caches, retained GNU builds and images, each worker's live output, concurrent image and build reservations. |
| Mac | 103 GiB free of 460. The checkout's `build` uses 52 GiB. | Free space on the actual build volume, release staging, caches and retained runs. |

The expected gain on D from replacing WSL's disk file is about 850 GiB. Count it only after the old file has gone and a fresh reading shows the gain. A write inside WSL must fit both the guest file system and the Windows volume carrying the growing disk file. [Disk instructions](../../build/flow/coordinator/astra-92b/task.md#L33-L43)

The 512 GB disk adds about 244 GiB of nominal capacity over 250 GB. A carried-over partition table may leave that capacity unassigned. Keep the working system, recovery, the other system partition and all persistent data. Use the measured layout to assign the additional space. The release checks the disk by serial before writing. Set the verified replacement identity in the machine's private settings and check it through recovery too. [Disk decision](../../build/flow/coordinator/astra-92b/task.md#L29) [Release identity check](../../tools/flow/release.sh#L661-L677) [Serial setting](../../tools/flow/release.sh#L3390)

If the 250 GB disk is still fitted, proceed with the measurements, RAM images, host work and trials that fit. Do not assume a resize or a date for the replacement. The old inventory has 53 GiB in `native`, 24 in `t2670`, 15 in `trial` and 6.9 in `build`. Even if all 98.9 GiB qualifies for removal, `/data` would have about 123 GiB before installation. Check open runs, retained evidence, caches and private files first. Hold only the installations that cannot leave their reserve. Report the measured shortfall and repeat admission after the disk changes. [Inventory](../../build/flow/coordinator/research/findings-2026-12-13.md#L182-L186) [Removal rules](../../AGENTS.md#L83-L87)

### What the second system costs

The GNU build takes about 35 GiB per architecture. Keep the existing builds and their caches. `os-real-gnu.ext2` and `os-real-gnu-agents.ext2` have capacities of 16,384 MiB each. `gnu-test.ext2` has 24,576 MiB. The root image is sparse. Count actual allocated blocks and the number of live copies. [Build cost](../../AGENTS.md#L104) [Image rules](../../mk/gnu-image.mk#L182-L199) [Sparse files](../../vendor/gnu/Readme.md#L29)

The additional space during 92 is the union of the new store paths absent on each machine, plus its store database, indices, retained generations' unique paths, download and unpacking peaks, boot files, private writable guest data, and application data outside the store. Add simultaneous workers' private output once per worker. Subtract only space actually recovered. Measure the core alone, then the desktop, each application, all seventeen together and a second generation with updates. Report the shared and incremental sizes separately. [Closure and space checks](../../build/flow/coordinator/astra-cross/answer.md#L380-L394) [Nix path information](https://nix.dev/manual/nix/2.35/command-ref/new-cli/nix3-path-info)

One machine has one managed Nix store for all accounts. A test guest reads an approved, read-only selection of its host's store through virtiofs. Give it a small boot image and private writable state. A test of installation, collection or recovery uses a small, disposable writable store. Keep the GNU reference available. Until virtiofs works, share one prepared read-only base and use private changes or a small copied closure for the case. [NixOS virtual machines](https://raw.githubusercontent.com/NixOS/nixpkgs/nixos-unstable/nixos/modules/virtualisation/qemu-vm.nix) [Linux virtiofs](https://docs.kernel.org/filesystems/virtiofs.html)

Move read-only virtiofs to immediately after the FUSE protocol and lifetime work. It can use the ordinary request and high-priority queues before writeback, passthrough or io_uring. This brings the saving forward. Complete writable sharing and its cache and failure cases after ordinary FUSE caching works. Keep the host store read-only throughout. [Transport design](https://docs.kernel.org/filesystems/virtiofs.html) [Dependency analysis](../../build/flow/coordinator/astra-cross/answer.md#L344-L350)

### Steam and Unity

Keep the installed Steam library, CS2 and Unity Editor on the Lenovo. The one exception is a single temporary CS2 image on the testing host, under one lock, for the software-rendered QEMU proof in 92-6. No account keeps another copy. Unity Hub can be exercised without putting an editor in each guest. [Disk instructions](../../build/flow/coordinator/astra-92b/task.md#L39-L43)

Valve asks for 85 GB available, about 79.2 GiB. The public Linux depots of build 27215354 total 66.3 GiB installed and 56.2 GiB to download without the optional depot. Five installed copies would take about 331.5 GiB before Steam and its runtime. One saves about 265.2 GiB of that. A complete download retained beside the installed files would take 122.5 GiB for the two together. The 79.2 GiB requirement is a free-space check before installation, not another allocation to add to those figures. [Valve requirements](https://store.steampowered.com/app/730/CounterStrike_2/) [Depot readings](../../build/flow/coordinator/research/findings-2026-12-13.md#L190-L194)

Reserve at least Valve's stated space and the greater measured installation peak, including the launcher, runtime, staging, shader caches, image overhead and update overlap. Measure whether downloaded and installed blocks coexist. Release the temporary image after the last required proof, retaining only the permitted evidence. A private fixture may be reused while the milestone is open. No Steam account state goes into a shared image.

### Admission and collection

* Before every install and update, resolve the closure and reserve its missing expanded bytes, inodes, temporary space and the overlap with the running and fallback systems. Apply the same rule on the destination volumes for Steam, Unity, pip environments, Docker images and builds. Serialize reservations against the available space. Check again before publishing a generation.
* Give each volume a measured reserve for recovery, the next release and work already admitted. Include the host's existing disk limits in that calculation. Refuse an operation that would cross the reserve. Say which volume, what it needs and what is free. Leave the previous installation usable. [Resource rules](../../AGENTS.md#L83-L87) [Nix space settings](https://nix.dev/manual/nix/2.35/command-ref/conf-file)
* After every release, remove completed scratch and superseded test images, expire old unprotected generations, collect unreachable store paths, and report the blocks and inodes recovered on each machine. Protect running systems, candidates, fallbacks, selected profiles, live guests, open work, persistent volumes and retained evidence. Never remove the only usable copy of a protected input. [Collection semantics](https://nix.dev/manual/nix/2.35/command-ref/nix-collect-garbage) [Project cleanup](../../AGENTS.md#L85-L87)
* Test concurrent installs, a failed download, insufficient inodes, an interrupted update and collection while a program or guest still uses an older generation. An installation that fills a volume or loses data holds the release. [Data-safety rule](../../AGENTS.md#L24)

## Packages and hosting

Use the signed NixOS public cache directly for unchanged free packages. Check every selected output at the locked revision. Do not rebuild an unchanged free package on each machine or account. On a miss, check the pin, configuration and available substitutes before adding a build. Record any uncovered output and its actual cost. [Cache coverage](../../build/flow/coordinator/astra-cross/answer.md#L380-L390)

Publish Rach2's redistributable free outputs in a signed HTTPS binary cache. Populate it from an explicit list with the dependencies checked for redistribution. Keep the definitions and source changes public. Keep the signing key with the publisher and give clients the verification key. Test the publication and trust path against a local cache before using an external service. [Cache design](../../build/flow/coordinator/astra-cross/answer.md#L392-L394) [Nix trust settings](https://nix.dev/manual/nix/2.35/command-ref/conf-file)

Proprietary software never enters a public cache. Fetch the official distribution on the destination machine and verify its digest, or use an authenticated private cache on the testing host where its terms permit that copy. Keep restricted inputs out of general store exports, public build logs and release artifacts. A package available to one account under its licence must remain unavailable to other accounts. Use private mounted storage for such payloads and credentials and keep only the non-secret definition in the common store. [Hosting decision](../../build/flow/coordinator/research/proposal-2026-12-13.md#L37-L42) [Distribution checks](../../build/flow/coordinator/astra-cross/answer.md#L382-L394)

Use `nix-ld`, compatible library environments and FHS layouts around the vendor files. Check the payload's digest after staging. Preserve the vendor's security settings, update mechanism, notices and licence. Record the actual build after any vendor update. Keep mutable profiles, downloads and projects outside store paths. Account for them in the installation and removal records. [Loader module](https://raw.githubusercontent.com/NixOS/nixpkgs/nixos-unstable/nixos/modules/programs/nix-ld.nix) [Package audit](../../build/flow/coordinator/astra-cross/answer.md#L396-L408)

Measure retained compressed bytes, requests and transfer before choosing public hosting. The cited storage tariff is $0.015 per GB-month, with $0.0185 announced from January 1, 2027 for new subscriptions and March 15 for existing ones, plus applicable request charges and allowances. The project's monthly cost is unknown. Use existing facilities within their limits until the owner decides any expenditure. [Published tariff](https://developers.cloudflare.com/r2/pricing/) [Owner's decisions](../../AGENTS.md#L33)

## Tasks and board order

The headings below are tasks. Each `*` under a task is one subtask. The order of the headings groups related work. The waits give the order of execution.

92-12 and 92-8 start at once. Take the measurements before implementation. Then put **92-3** first, alongside 92-13. Deliver the RAM package before merging unrelated system changes into the branch. Record that delivery head for 93. The installed system's first result is signed Nix on the GNU root.

Next come the two serial lanes in 92-14 and 92-2. Alongside them prepare the RDP server in 92-24. Once the common interfaces are in place, run 92-15 and 92-16 together. Start 92-17 as soon as 92-16 lands. Then bring up the installed system, desktop and applications, finish FUSE and RDP, and bring up the container runtime and network. Complete Docker's storage and enforcement before integration. The detailed order follows the [agreed sequence](../../build/flow/coordinator/research/proposal-2026-12-13.md#L93-L110), with read-only virtiofs brought forward.

The five team loops and the owner's loops take independent Ready work themselves. Give Linux builds `linux-host`. Reserve a team loop and an owner's loop that wrote none of the features for the two halves of the user test. Only the owner's loops run Lenovo steps. [Workers](../../AGENTS.md#L35-L36) [Assignment](../../.agents/skills/milestone/SKILL.md#L37-L43) [User test](../../.agents/skills/milestone/SKILL.md#L54-L59)

### File ownership

The manager assigns every file to one task before work on it starts. The owner of an existing shared file supplies the interfaces the other tasks need. Later tasks put their implementations in their own files. The two lanes serialize changes to the common kernel paths.

* The file-system and process lane starts with 92-14. It owns the existing VFS, synthetic file-system, process, credential, memory, scheduler and syscall dispatch files, the common kernel manifests and the common manual pages. It supplies the registration and lifetime interfaces for cgroups, FUSE, virtiofs, io_uring and container storage. The later kernel tasks own separate implementations, headers, source lists and pages. Order changes to these interfaces through 92-14, then its successor responsible for that interface once the first task is closed.
* The network lane starts with 92-2. It owns existing socket, interface, IP, TCP, UDP, route, filter and network dispatch files. Network-specific procfs and sysfs operations go in separate network files registered through 92-14's interfaces. 92-28 extends the network through its own files after 92-2. RDP and installed Tailscale use these interfaces.
* The shared registration files have one writer. 92-14 supplies the kernel source and call registration for separate components. 92-13 supplies the common package build entry points. 92-7 owns the final catalogues, aliases, test manifests, release integration and common documents. A feature task owns its own definitions, new programs, individual manual pages and cases. Where an existing common page changes, its one writer incorporates the feature's contract.
* Give a newly discovered change to its file's owner. If the owner has finished, put the change in one subsequent task in that lane and make it the sole writer from then on. Never put two open tasks on the same file. Record a fault in another project's code in the milestone's upstream record and index through 92-7. [Documentation rules](../../AGENTS.md#L133-L136)

In the ownership lists below, kernel paths start at `rach2/sys/` unless given in full. New Nix definitions live under `nix/`. New cases live under `tests/system/` unless another directory is named. Each feature's tests include failure and restart cases. Its documents include its component Readme, the pages for its programs and calls, and the fixture and result descriptions. These belong to the named feature files or to the common writer above.

### Machine steps

A Lenovo step is the last subtask of its task. Build and prepare it off the machine. A team loop hands over the complete step, its build, commands, expected results and recovery path. An owner's loop takes the lock only for the step. A kernel that has never run there boots in QEMU first and needs the manager's go. Use a trial boot, preserve the installed release, capture the kernel log and return the machine to the release afterwards. Check the actual target before every write and report what was written. [Machine procedure](../../.agents/skills/machine/SKILL.md#L27-L52)

One task uses the Lenovo at a time. Give a screen or GPU step a boot of its own. Announce visible or audible work on the issue ten minutes beforehand. Keep `mixer vol 1` and the lowest backlight after boot and after a program changes either. Measure by counters. [Machine lock](../../.agents/skills/machine/SKILL.md#L29-L32) [Screen and sound](../../.agents/skills/machine/SKILL.md#L54-L57)

During implementation, compile the change, link both kernels for kernel work, use the hooks, run a new test alone when its author needs to establish it works, and use trial boots for behaviour the source cannot settle. The proofs below specify what must pass at the appropriate stage. Suites and the end checks wait for the review and its fixes. [Work and testing](../../AGENTS.md#L58-L76)

### 92-12. Measure the machines and the reference system

**Waits on** nothing. **Owns** `dev-log/92-apps/measurements.md` and the private measurement records under `build/runs/`. No implementation in this task.

* Read the disks as above. Establish the working build copies, current allocations, available space, file and inode limits, download rate and concurrent workers' peaks. Check the actual QEMU accelerator, shared memory, virtiofsd, graphics facilities and available Windows server and clients. Record which measurements can be made on the same hardware.
* Lock one nixpkgs revision and the source revisions and inputs it selects. On Linux build the reference system definition. Obtain the signed free closures. Count paths, compressed and expanded sizes, actual blocks, inodes, immediate subdirectories, hard links, longest paths, interpreter lines, mount options and supplementary groups. Inventory the generated units, accounts, early mounts and activation program. Measure the core, desktop and applications separately. List unavailable private inputs without counting them as zero.
* Run the selected Nix on today's GNU root with tracing. Follow a signed substitution, profile switch, collection and a sandbox request to their first unsupported operation. Trace the reference systemd console, udev, logind, runc, containerd and Docker on Linux. Record the actual calls, options, error paths and fallbacks. Establish a Linux FUSE reference with the selected daemon and workloads.
* Establish the Windows comparison setup and client versions. Exercise the selected FreeRDP TCP and experimental UDP paths on the reference machines where available. Establish how to observe actual display changes, direct Tailscale and relay traffic. Record each missing facility before a task relies on it.
* Last, read the Lenovo's disk, boot slots, RAM and graphics capabilities. On disposable storage measure ext2 creation, lookup, miss, enumeration and removal at 10,000, 20,000 and 30,000 entries in one directory. Measure the socket lock and wakes with 1,000 datagrams/s of 1,232 bytes beside a 60-frame/s desktop, idle and under load. Exercise the three encoder paths in 92-25 at 1366x768 and headless GLES. Read the available application memory and Vulkan limits.

Use the existing programs, traces and reference builds. Where an observation needs a new probe, name the missing reading and put that probe first in the affected implementation task. Take the reading before choosing its implementation. Do not infer that an unavailable probe succeeded. [Measurement order](../../build/flow/coordinator/research/proposal-2026-12-13.md#L93-L101) [Reference measurements](../../build/flow/coordinator/second-opinion/cross-round3-answer.txt#L424-L434)

**Done** when the inventory gives the applicable limits, the exact inputs, the space calculation for each machine, the first observed failures, the comparisons that can be run and the remaining measurements with their owners. Reorder the Ready work and revise the estimate from these readings.

### 92-3. Deliver userspace Tailscale for the Dell stick and both x86 architectures

**Waits on** 92-12's machine and archive measurements only. **Owns** a new `vendor/tailscale/` recipe and RAM startup helper, the Tailscale inputs to `mk/images.mk` and `mk/gnu-image.mk`, the selectable image manifests, `man/man1/tailscale.1`, `man/man8/tailscaled.8` and `tests/system/tailscale/userspace/`.

* Verify the two vendor archives, retain their notices and stage `tailscaled` and `tailscale`. Start with the measured stable selection. Record the digests and backend version. Measure the resulting RAM image and boot it on native i686 and x86-64 kernels in QEMU. Supply trust roots, a usable clock, entropy, the local control socket and an explicit protected state location. Each machine generates its own identity.
* Start with `--tun=userspace-networking`. Exercise the CLI, outbound traffic and incoming SSH to local Dropbear. Use an isolated control server and peers modelled on Tailscale's integration fixture, which can authorize test nodes without a human account. Exercise both an allowed and a denied peer. [Userspace mode](https://tailscale.com/docs/concepts/userspace-networking) [Test controller](https://raw.githubusercontent.com/tailscale/tailscale/v1.106.4/tstest/integration/testcontrol/testcontrol.go) [Inbound forwarding](https://raw.githubusercontent.com/tailscale/tailscale/v1.106.5/wgengine/netstack/netstack.go)
* Write the two pages and the RAM image instructions. Cover state loss, a missing clock, denied access, reboot and restoration of host identity in the cases. Give 93 the invocation, state and trust requirements, image size, boot instructions and recorded delivery head immediately.

**Done** when a peer opens an SSH shell, reads the RAM guest's actual `/proc/sys/kernel/random/boot_id`, and reconnects after a reboot with the expected node and SSH host identity. Its first-stick rehearsal on the owner's real tailnet belongs to 93. This task has no dependency on the installed NixOS system, TUN, table 52, host filtering or the desktop.

### 92-13. Run Nix on the GNU root and provide the package stores

**Waits on** 92-12. **Owns** `nix/{lock,bootstrap,cache,profiles,space}/`, the top-level package make entry points, `mk/nix.mk`, the GNU Nix startup helper, `tests/system/nix/`, its package and administration pages and the package manager's Readme.

* Bootstrap the locked Nix client and daemon on the existing GNU root. Use a private daemon socket, authenticated local peer identity, restricted trusted users and signed substitutes. Permit only the selected installation operations at first. Prove that a cache miss cannot start an unsandboxed local build, including a derivation that prefers local building. `max-jobs = 0` alone has exceptions. [Nix configuration](https://nix.dev/manual/nix/2.35/command-ref/conf-file) [Restricted first installation](../../build/flow/coordinator/astra-cross/answer.md#L230-L232)
* Implement the three distribution paths and the space reservations above. Publish a test closure, verify its signatures from a clean client, rotate and revoke a test key and refuse a corrupt archive, altered metadata, an unauthorized client and an unlisted private dependency. Measure and report public cache coverage and the project's own retained set.
* Exercise two users installing the same package, independent profiles, upgrades, switches, rollback, removal, simultaneous access, store locks, SQLite sync and restart. Collect with running executables, mapped libraries, open files, environment references and temporary roots. Protect the boot and guest roots. Keep paths whose liveness cannot yet be established.
* Write the install, update, removal, recovery, cache publication and collection instructions. Add the admission and interruption cases, including the outer Windows volume. Identify each operation that needs 92-14's kernel work and repeat it there before enabling it.
* Last, exercise a signed installation, update refusal, rollback and collection on the Lenovo's measured volume using the current system or a trial root. Record the bytes, inodes, elapsed transfer and recovery result.

**Done** when two users can install, switch, remove and collect signed packages without an unsafe build or loss of a live package. A required kernel operation found by the trace belongs at the front of 92-14. Keep the corresponding operation closed to users until its proof passes.

### 92-14. Supply the common file-system, process and memory interfaces

**Waits on** 92-12 and the first traced Nix operations from 92-13. **Owns** the existing shared files in `fs/`, `proc/`, `mm/`, `tty/`, `io/` and `ipc/`, `syscall_fs.c`, `syscall_proc.c`, common dispatch and ABI tables, `rach2/sources.mk`, the common kernel Readmes and call pages, and `tests/system/os-interfaces/`. This is the first serial lane.

* Make the store fit its measured directory and inode demands. Fix lookup, directory indexing or link accounting where the measurement requires it. Establish the durable update and recovery operations on the selected backing file system. Exercise interrupted directory changes, sync, rename and metadata recovery. A corrupt store or unrecoverable file system holds the release.
* Implement shared, private, slave and unbindable mounts with recursive propagation and late binds. Implement `MS_MOVE`, safe unmount, private remounts, distinct devpts instances, fresh procfs and sysfs, nested mounts beneath the synthetic file systems, and the required writable sysfs attributes. Extend mount source, target, type and option handling to the measured and Linux-compatible limits. Use the existing fallbacks for the new mount calls until a trace shows a required operation cannot use them. [Mount decision](../../build/flow/coordinator/research/proposal-2026-12-13.md#L104-L110)
* Correct `/proc/PID` identities, environment access, per-process mount information, change notification and polling. Implement device-node watches and socket-to-pipe and pipe-to-socket splice. Check blocking, partial transfers, interrupted waits, close and descriptor reuse. Supply registration for the later file-system, cgroup and ring implementations.
* Enforce the user-namespace limit and its ancestor accounting. Supply separate capability sets, bounding and ambient transitions, keep-caps, securebits, per-operation checks, sufficient supplementary groups, longer interpreter lines and bounded nesting. Prove UID, group, namespace, descriptor, privilege and terminal isolation across fork and exec. Exercise the actual seccomp and personality paths on each ABI.
* Provide memory accounting, reclamation and an exhaustion policy that protects process 1, permits recovery and selects an eligible victim. Test bounded temporary roots, failed allocations and pressure from several users. Keep useful counters for the later controllers.
* Write the changed contracts and cases. Prove the Nix builder's isolated single-ID build, standard-input forwarding, late dependencies, namespace teardown and denial of access to the host. Use separate build users. Repeat the multi-ID case under 92-15.
* Last, repeat the directory, pressure and interrupted-store measurements on the Lenovo with the selected changes. Prove the old generation, recovery and saved files remain usable.

**Done** when the measured Nix path works, the common interfaces enforce their advertised semantics, the two architectures link, and the isolated cases show no cross-user access, stuck wait, panic or data loss. The new components can register through their own source lists.

### 92-2. Supply the Linux networking interfaces the installed Tailscale uses

**Waits on** 92-12 and the vendor selection in 92-3. **Owns** the existing files under `network/`, `syscall_net.c`, `arch/x86_64/ia32_net.c`, separate network procfs and sysfs operations, the network source list, networking manual pages and `tests/system/tailscale/kernel/` and `tests/system/rdp/socket/`. This is the second serial lane.

* Start with `IP_PKTINFO`, retention and implementation of `TCP_NODELAY`, and sender-side use of the peer's SACK blocks. Check destination address, receiving interface and reply source on a wildcard socket with physical and tailnet addresses, against separately bound sockets. Measure small interactive writes, loss recovery, wake delay and queue age.
* Carry Linux-length interface names through creation, lookup, ioctl, netlink, procfs and sysfs. Remove the four-interface limit for the measured workloads. Implement the TUN header format, size queries, checksum and TCP segmentation semantics the pinned binary uses. Return the appropriate unsupported error for optional offloads the kernel cannot perform. Check packet bytes and boundaries on both ABIs.
* Implement privileged socket marks and their readback. Carry the mark through actual IPv4 and IPv6 lookup. Implement the numbered routing tables and ordered rules the daemon installs, including masked marks, lookup fall-through, unreachable actions, add, dump and delete. Compare with the same binary on Linux. Prove unmarked host traffic takes table 52 and marked transport still reaches its physical route.
* Supply the host firewall operations the unmodified client uses for an ordinary endpoint. Implement the required netfilter interface and cleanup. Test permitted SSH, tailnet policy denial and rejection of tailnet-source traffic arriving on the wrong interface. Provide separate interfaces for 92-28's forwarding and bridge work. [Kernel protocol list](../../rach2/sys/network/socket/netlink.c#L326-L329) [Vendor firewall modes](https://tailscale.com/docs/reference/netfilter-modes)
* Write the network, option and routing contracts, negative cases and trace descriptions. Where 92-12 shows excessive serialization, give each transmission its own buffer and namespace context, establish the protection of shared state and only then narrow the socket and epoll locking. Check concurrent sends on several CPUs in distinct namespaces for mixed payloads, checksums and routes. Try pacing, batching or wake affinity only against the measured cause.
* Last, repeat the Lenovo workload from 92-12. Record lock waits and holds, time with interrupts disabled, runnable-to-running delay, migrations, packet bursts, socket queue age and frame age. Compare like loads. Leave the ordinary locking in place where the reading gives no reason to change it.

**Done** when the actual daemon passes traffic in both families, preserves independent routes, removes its own links, routes, rules and firewall state on shutdown, and can start again. Record every missing call seen on the exercised paths and its effect. A required operation needs a working implementation.

### 92-15. Run systemd and provide the cgroup v2 tree

**Waits on** 92-14. **Owns** `proc/cgroup/`, `fs/cgroup2/`, `nix/systemd/`, `tests/system/systemd/`, the cgroup and service pages, and the cgroup Readme.

* Implement the hierarchy, directories, membership, process and thread views, migration, fork and exit, delegation, private cgroup namespaces and the required clone operations. Supply populated events, watches, process cleanup, kill and the accounting needed by the selected services. Start with no resource controllers. [Cgroup order](../../build/flow/coordinator/astra-cross/answer.md#L242-L251)
* Start the locked systemd as process 1 on a prepared console root. Exercise service start, socket activation, notification, credential drop, an allowed capability, a denied operation, child reaping, restart, logging, manager reexecution, mount changes and shutdown. Trace units that fail or skip their work.
* Exercise the Nix daemon as a service and a multi-ID sandbox with a delegated cgroup. Prove the builder's cleanup, private mounts, private terminals, network isolation, UID maps and late dependencies. Enable local builds only for the paths whose isolation has passed.
* Supply the controller registration and accounting interfaces for 92-27. Write the cgroup, service and delegation cases and instructions. Check a service that dies with children, a delegated user that tries to move another user's process and a manager restart.
* Last, boot the console trial on the Lenovo. Verify the actual process 1, login, a restarted service, the journal, independent SSH and a clean reboot.

**Done** when the selected manager runs the console and services, observes mount and process changes, and disposes of a service's descendants without disturbing another service. Each advertised restriction must be effective.

### 92-16. Mount ordinary Linux FUSE file systems

**Waits on** 92-14. **Owns** `fs/fuse/{device,connection,protocol,request,mount,inode,file,dir,control,permission}.*`, its common header and source list, `tests/system/fuse/core/`, the FUSE Readme, `fuse3(1)` and the device, mount and control pages.

* Implement `/dev/fuse`, one connection per open, descriptor sharing, blocking and nonblocking operation, poll, `fuse`, `fuseblk`, subtypes and `fusectl`. Support the 7.47 request layouts, older negotiated versions, record lengths, request identities, credentials, limits and out-of-order replies. Advertise only working features. [Linux interface](https://raw.githubusercontent.com/torvalds/linux/master/include/uapi/linux/fuse.h)
* Implement lookup, forget and batch forget, attributes, directories, links, rename, open-unlinked files, creation, removal, direct I/O, write-through, flush, release, sync and the corresponding errors. Pin objects across requests and drop locks that would prevent a daemon from satisfying an upcall.
* Implement cancellation, interrupt and reply races, daemon death, abort, forced and lazy unmount, congestion and background controls. Reject malformed, stale and duplicate replies. Prove that all waiters return and all references drain. [Connection and abort rules](https://docs.kernel.org/filesystems/fuse/fuse.html)
* Support unmodified libfuse 2 and 3 programs and unprivileged `fusermount3`, descriptor passing, mount-point replacement checks, owner restrictions, `allow_other`, `default_permissions` and safe unmount. Exercise permissions across namespace and UID changes.
* Write the protocol and lifetime cases, the applicable upstream test inventory and the mount and recovery instructions. Prove an ordinary user's file system, SSHFS and the document portal. Expose the transport interface for 92-17.
* Last, mount, use, interrupt and unmount an ordinary user's file system on the Lenovo. Stop the daemon with outstanding requests and check the kernel's remaining requests and references.

**Done** when an unmodified daemon mounts for an ordinary user, the core operations and their errors agree with the Linux reference and termination leaves no blocked request, lost acknowledged write or leaked connection.

### 92-17. Share the host's package store with QEMU

**Waits on** 92-16 and 92-13. **Owns** `fs/virtiofs/`, the virtiofs device transport, `tools/etude/virtiofs/`, `nix/guest-store/`, `tests/system/virtiofs/`, the transport and runner pages and their Readme.

* Implement virtiofs discovery, the ordinary request queues and the high-priority queue using 92-16's protocol and connection lifetimes. Supply the QEMU shared-memory and virtiofsd setup. Keep the guest boot and recovery files readable without the share. [Transport](https://docs.kernel.org/filesystems/virtiofs.html) [NixOS guest setup](https://raw.githubusercontent.com/NixOS/nixpkgs/nixos-unstable/nixos/modules/virtualisation/qemu-vm.nix)
* Construct an export of only the approved closure. Hold a host collection root for every live guest. Enforce read-only access on the host as well as the guest. Exclude private inputs, profiles, signing keys, the daemon socket and the host database. Give each guest its own writable temporary state, machine identity and home.
* Boot two guests from different accounts using the same paths. Verify execution and mappings, refusal of writes, isolation of private changes, collection while both run, host daemon loss, guest restart and root release after the last guest. Measure allocated blocks and boot time against the copied closure.
* Supply the small local-store fixture for store-mutating tests and hosts without the transport. Document the export, locking, recovery and measured saving. Add the runner cases.

**Done** when the guests share immutable package data, cannot change one another's files or the host, and the host can collect the paths after their last user exits. No worker needs a complete private copy of the application system.

### 92-18. Boot, switch and roll back NixOS on Rach2

**Waits on** 92-13, 92-14 and 92-15. **Owns** `nix/{system,boot,activation,recovery,immutable}/`, the static first program under `utils/nix-init/`, `utils/bootctl.c`, `utils/rach2-install`, the generation installer, `mk/nix-system.mk`, the boot and installation pages and `tests/system/generations/`.

* Supply one Rach2 NixOS module. Disable NixOS's Linux kernel, initrd, inappropriate Linux module loading and boot-loader installation. Keep hardware services selectable. Start with normal scripted activation. Build the core, generate `/etc`, establish the accounts and mount the persistent state.
* Pair the boot slot, kernel identity, system store path, boot arguments and record format. Use a short selector. Have the static `/sbin/init` verify the record, mount `/run`, `/nix` and the persistent volumes and execute the selected `/init` with PID 1 preserved. Have activation start systemd. Keep the musl and recovery entry points independent. [Boot sequence](../../build/flow/coordinator/astra-cross/answer.md#L272-L303)
* Implement configuration evaluation, installation, switch, boot selection, rollback and recovery. Pin running, candidate and fallback generations independently. Publish a new pair only after its contents and records are durable. Record success after storage, service startup, login and independent administration work. Preserve the previous pair until then.
* Provide optional immutable mode with a bounded in-memory root rebuilt at every boot and a read-only store view. Persist the store, database, profiles, generation records, homes, `/data`, machine identity, SSH host keys, Tailscale state, authorized credentials, selected service databases, container volumes and explicitly selected logs. Give the package daemon its restricted update path. Check an undeclared change disappears after reboot and an authorized change survives.
* Cut power in a disposable QEMU installation at each update and publication step, including the first boot and health record. Check interrupted transfers, insufficient space, a bad generation, an unavailable store and a damaged candidate. Prove selection of the old pair and recovery of the database and user data. Document installation, migration, switching, rollback, rescue and both root modes.
* Last, rehearse the new and previous pairs on the Lenovo through trial boots, including a failed health check, recovery SSH and the measured memory limit. Keep the installed system until the release installation.

**Done** when an administrator can recreate the system from configuration, boot it with systemd as process 1, switch it, recover from every interrupted update and boot the last working kernel and generation together. A reset at any tested point must leave a recoverable system and intact persistent data.

### 92-19. Bring up devices, the desktop, pip and the two locales

**Waits on** 92-18 and 92-16. **Owns** `nix/{devices,desktop,python,locales,compat}/`, the new desktop session adapter, its per-user launch and library environment, `tests/system/installed-desktop/`, `man/man1/pip3.1`, the locale pages and the desktop configuration Readme.

* Bring up udev, cold enumeration, device properties, the permissions of device nodes, change watches, removal and reinsertion, seats and logind. Start the ordinary graphical desktop with D-Bus, PipeWire, WirePlumber, the document portal and the render node. Preserve the development login and a separate administrative console.
* Provide the amd64 and i386 library environments and graphics drivers the selected applications need. Exercise `nix-ld`, FHS layouts, launchers, desktop files, browser callbacks, sound, file selection and application sandboxes. Supply a common interface for package-specific definitions.
* Install `pip`, `pip3` and the matching interpreter's `python3 -m pip` on the Lenovo. Check which interpreter each invokes. Create an ordinary user's virtual environment, install a local wheel and a package from the configured index, import, update, remove and recreate it. Keep the managed system interpreter intact.
* Generate the Russian and Kyrgyz UTF-8 locales. Install the corresponding fonts, keyboard layouts, input support and available vendor language packs. Switch languages as an ordinary user, log out, log in again and read the actual menus. Check Cyrillic input, Kyrgyz letters, file names and saved text. Record the language displayed by each program and identify absent vendor translations separately.
* Write the desktop, interpreter, locale and compatibility instructions and cases. Cover simultaneous accounts, missing optional devices, a failed graphical login and recovery from the console.
* Last, boot the Lenovo trial, inspect device ownership and acceleration, launch the desktop and demonstrate pip and the two languages from the installed configuration. Save the menu and input results.

**Done** when the graphical system and development login work after restart, an ordinary user can manage a Python environment and both languages can be selected and used. Report each program whose vendor supplies no catalogue in a requested language.

### 92-4. Bring up the installed Lenovo as an ordinary tailnet host

**Waits on** 92-2, 92-3 and 92-18. **Owns** `utils/init.c`, `krffs/resolv.script` and its DHCP and RA integration, `nix/tailscale/`, the installed service settings, `man/man8/init.8` and installed-network cases.

* Supervise `tailscaled` on configured installations. Keep node state private and persistent, start without delaying local login, and recover after a lost lease or network change. Prove site DNS and MagicDNS through lease renewal, reconnect and daemon shutdown. The present resolver script rewrites `/etc/resolv.conf` when its inputs change. [Resolver](../../krffs/resolv.script#L3-L10)
* Use the vendor package from 92-3 in both installed environments. Verify the systemd service, shutdown cleanup and restoration of the resolver. Keep OpenSSH distinct from the graphical services. Write the service, enrollment, recovery and DNS cases and instructions.
* Last, with the owner having authorized the real node, reach a peer from an ordinary program by tailnet address and name. Reach the Lenovo's OpenSSH from the Mac over both direct UDP and a DERP relay. Observe the transport during each connection. Read the boot ID through SSH, reboot, verify a new boot ID and the same enrolled node and trusted SSH host key. Exercise relay fallback on a controlled network so the management link remains available. [Connection types](https://tailscale.com/docs/reference/connection-types)

**Done** when installed networking survives reboot and a change of network, preserves the enrolled identity, resolves both sets of names and accepts authorized SSH on the measured paths. Record isolated-network and real-tailnet results separately.

### 92-1. Install Steam and provide room for its library

**Waits on** 92-13 and 92-19. **Owns** `vendor/gnu/apps/packages/steam.sh`, `vendor/gnu/apps/steam.list`, `vendor/gnu/games/i386.list`, `nix/apps/steam/`, Steam's manual page and its package-specific cases.

* Start with Valve's stable 1.0.0.87 amd64 launcher. Resolve the amd64 and i386 dependencies against the project's pinned Debian layer and the installed compatibility environment. Start Steam from the menu as an ordinary user, allow the vendor update, open its sign-in window, quit and reopen it. Record the resulting client build and the runtime selected by the client. Exercise its container, graphics drivers and web helper. [Valve launcher](https://repo.steampowered.com/steam/archive/stable/) [Linux requirements](https://github.com/ValveSoftware/steam-for-linux/blob/master/README.md)
* Supply the library location, mount and space checks, a protected writable user profile and the single temporary QEMU provision for 92-6. Refuse a missing destination before the first large download. Cover a partial update, insufficient space, a moved library and restart. Write the instructions and cases.
* Last, verify the Lenovo's actual mount and free space. Measure Steam's reservation, installed bytes and update space there and independently on WSL. Have the owner complete any required private authorization. Keep the permanent library on `/data`.

**Done** when the installed desktop opens the updated client, the user's library survives restart, and Steam can place CS2 and its runtime on the intended mounted volume. A missing `/data` must produce a clear error before a download fills root.

### 92-5. Install Telegram Desktop, Slack and Visual Studio Code

**Waits on** 92-19. **Owns** the three `vendor/gnu/apps/packages/` recipes, their individual `*.list` files, `nix/apps/{telegram,slack,vscode}/`, their desktop handlers, manual pages and application-specific cases.

* Package Telegram Desktop 7.5.2 for Linux x64 and Microsoft VS Code 1.150.0 Stable for Linux x64. Slack's Linux release notes say 4.53.304 on December 8, while its download page lists 4.53.292. Verify the downloaded `.deb` control record and digest, and record the version actually exercised. Preserve vendor notices and the applications' normal sandbox. [Telegram](https://github.com/telegramdesktop/tdesktop/releases/tag/v7.5.2) [VS Code](https://code.visualstudio.com/updates/v1_150) [VS Code licence](https://code.visualstudio.com/license) [Slack download](https://slack.com/downloads/linux) [Slack release notes](https://slack.com/release-notes/linux)
* Start all three through the visible desktop menu. For VS Code, open a Git working tree, edit and save C, build with GNU `make` in the integrated terminal, inspect the diff and reopen the folder. Check application updates, links, file selection, both locales and saved settings.
* Supply the account-free cases, application pages and the two private messaging scenarios. For Telegram, the owner sends text and a picture to Saved Messages and verifies both from the phone. For Slack, the owner follows the browser sign-in back into the desktop app, sends a private test message and verifies it after reopening.
* Last, repeat the desktop operations on the Lenovo and check the installed handlers, keyboard input, quit, restart and saved state.

**Done** when the account-free checks pass in QEMU and on the Lenovo and the live messaging results are recorded separately. The owner performs the two live checks in private destinations.

### 92-20. Install Java and the development environments

**Waits on** 92-19. **Owns** `nix/apps/{java8,java25,idea,rider,clion,unity}/`, their project fixtures, desktop entries, package pages and `tests/system/development-apps/`.

* Install official Linux JDKs for Java 8 and 25. Use the selected vendor's published binaries, record the builds and make each selectable per project. Compile, run and debug small projects with each, then switch versions without changing another user's selection. [JDK distributions](https://adoptium.net/temurin/releases/) [Release schedule](https://www.oracle.com/java/technologies/java-se-support-roadmap.html)
* Install IntelliJ IDEA, Rider and CLion with the runtimes and toolchains they need. Open a Java project in IDEA, a .NET project in Rider and a C or C++ project in CLion. Index, edit, build, run, set a breakpoint, inspect a value, change the source and reopen the project. Record the edition and activation state for each. The owner performs any activation.
* Install Unity Hub and select one vendor editor version and its necessary modules. Keep the editor and its project library on the Lenovo. Check the measured space and graphics requirements before fetching it. Use an authorized interface for any automated operation. Leave personal activation and the editor's interactive project use to the owner where required by the terms. [Unity Editor terms](https://unity.com/legal/editor-terms-of-service/software) [Unity access terms](https://unity.com/legal/terms-of-service)
* Supply the package pages, examples, licence boundaries, update and removal cases, and per-project disk measurements. Distinguish a working launcher, an activated editor and a successful project build in the results.
* Last, exercise the two JDKs and the three IDE projects on the Lenovo. In the authorized Unity installation, create or open a small project, edit a scene, enter play mode, save, reopen and produce a working Linux build. Record memory, rendering device, peak storage and recovery after restart.

**Done** when each selected tool performs its project operation, an update preserves the project and the activation and owner-only results are identified. A visible Hub or IDE welcome window alone does not establish development use.

### 92-21. Install media, office, graphics, Minecraft and the two desktop assistants

**Waits on** 92-19 and the Java selection in 92-20 for the Minecraft case. **Owns** `nix/apps/{vlc,libreoffice,blender,prism,chatgpt,claude}/`, their desktop entries, pages, fixtures and `tests/system/everyday-apps/`.

* Install VLC from a VideoLAN distribution and LibreOffice from its vendor. Play a local video with sound, seek, enable subtitles and reopen it. Create and reopen a Writer document, a Calc sheet with recalculated formulas and an Impress presentation. Export a PDF and inspect the text and layout. Test the two menu languages. [VideoLAN distribution](https://snapcraft.io/vlc) [LibreOffice downloads](https://www.libreoffice.org/download/download-libreoffice/)
* Install the official Blender build. Edit a scene, save it, render a frame, reopen the project and compare the result. Select the renderer from the measured driver support and keep a CPU path. Record the actual graphics and memory limits.
* Install the official Prism Launcher distribution. From an empty instance and without an account, select demo mode, fetch the game files, start a world, move, change a block, save, quit and reopen. Exercise an AppImage through FUSE as well as the selected installed distribution. Record the game and Java versions. [Prism distributions](https://prismlauncher.org/download/linux/) [Demo selection](https://raw.githubusercontent.com/PrismLauncher/PrismLauncher/develop/launcher/LaunchController.cpp)
* Install the official Linux ChatGPT and Claude desktop programs. Open each from the menu, check its own window, browser callback, file chooser, storage and restart. The owner signs in privately and checks a conversation, an attached harmless file and reopening the conversation. Check ChatGPT's ChatGPT mode. [OpenAI desktop app](https://learn.chatgpt.com/docs/app) [Linux packages](https://learn.chatgpt.com/docs/linux/linux-app) [Anthropic desktop beta](https://claude.com/changelog/claude-desktop-linux-beta)
* Write the package pages, language inventory, restart and update cases. Verify saved documents and projects across a package removal and reinstall. Record any unmodified vendor payload whose requirements the system cannot yet meet.
* Last, repeat the local workflows on the Lenovo, measure the Blender and Minecraft graphics paths and inspect the programs' menus and saved state. Use the owner's provisioned sessions only for the owner's private checks.

**Done** when the six entries perform the specified workflows in the applicable environments. The Minecraft result requires a playable demo without an account. An unavailable download, a missing translation and an application fault receive separate results.

### 92-6. Play Counter-Strike 2 through Steam

**Waits on** 92-1. **Owns** `vendor/gnu/games/cs2/`, `nix/apps/cs2/`, CS2-specific graphics cases, its manual page and the measured graphics fixes assigned to it.

* Install Valve's native Linux app 730 through Steam. Record the Steam build ID, depots, runtime, download and peak storage. Start from Steam's Library. Record the Vulkan device, required features, first playable scene, keyboard, mouse and sound.
* Use the one shared temporary installation on WSL for a software-rendered QEMU guest. Complete a local playable sequence, leave and start the game again. Keep the private game and account material out of public artifacts. Record the actual occupied and peak blocks, lock the installation against competing users and remove it after its last required proof.
* Supply reproducible local play, restart and graphics cases, the installation instructions and the owner's online scenario. Preserve Steam's normal security settings and VAC. Record a missing depot, rejected graphics feature or failed runtime explicitly.
* Last, on the Lenovo, play a local bot round, finish it, leave, restart and play again. Record resolution, map, settings, average FPS and 1% low during play. The proposed minimum is 1280x720 Low, 30 FPS average and 20 FPS at the 1% low, with usable input. Compare a miss with the same build and settings on Linux on the same hardware where a reference is available. Report a hardware shortfall with the measurements. [Original performance target](../../build/flow/coordinator/astra-92/answer.md#L121-L123)

**Done** when the native client completes local play in QEMU and on the Lenovo and the owner joins and plays a normal VAC-secured Casual match on the Lenovo. The Lenovo supplies the hardware performance result. A first frame, menu or dedicated server cannot establish the requested multiplayer result. The final sitting rule applies to the owner's match. [CS2 and VAC](https://store.steampowered.com/app/730/CounterStrike_2/) [Casual eligibility](https://help.steampowered.com/faqs/view/4D81-BB44-4F5C-9B6B)

### 92-22. Complete ordinary FUSE, caching and passthrough

**Waits on** 92-16 and 92-17. **Owns** `fs/fuse/{cache,notify,parallel,splice,writeback,passthrough,extended}.*`, `fs/virtiofs/coherence.*`, `tests/system/fuse/complete/`, the FUSE performance record and the pages for these operations.

* Complete positive and negative caching, expiry, invalidation, attributes, mapped files, parallel requests, asynchronous reads, larger transfers, parallel directories and `READDIRPLUS`. Match lookup references with forgets. Exercise concurrent modifications and the daemon's notifications.
* Complete permissions, ACLs, extended attributes, ownership and ID mapping, locks, poll, ioctl and the negotiated extended file operations. Exercise the same operation from two users and two namespaces across changes of ownership and cached permissions.
* Provide page-backed splice through the FUSE device and pipes. Establish ownership until completion, cancellation or close. Add writeback after the write-through and cache cases pass. Cover partial pages, delayed errors, pressure, truncation, unmount and daemon death. Implement privileged passthrough registration, removal and backing references with stacking limits and read, write, splice and mapping checks.
* Complete writable virtiofs on a disposable export with coherent changes from both sides, invalidation, concurrent access, host failure and remount. Keep package exports read-only. Exercise the portal, an AppImage, SSHFS, a user-mounted file system and the overlay used in 92-29.
* Write the remaining interface pages and upstream test mapping. Run the applicable libfuse correctness inventory at the end. Compare 4 KiB random access, 128 KiB and 1 MiB transfers, a tree of 100,000 files, invalidation and memory pressure at 1, 4 and 16 clients. Use the same daemon, backing data, request sizes, cache condition and concurrency on Linux and Rach2. [Test inventory](https://raw.githubusercontent.com/libfuse/libfuse/master/test/meson.build) [Proposed comparison](../../build/flow/coordinator/astra-nix/answer.md#L395-L404)
* Last, repeat the representative transfers, small-file and pressure cases on the Lenovo and compare the measured paths against the matching Linux reference where available.

**Done** when all applicable upstream correctness cases pass and the counts of data mismatches, leaked references and requests blocked after teardown are zero. The performance targets are at least 90% of Linux FUSE's cached sequential throughput and 85% of its small-file rate, p99 latency at most 1.25 times Linux's, CPU per GiB at most 1.20 times, and passthrough throughput at least 95% of the underlying Rach2 file system's. Report each comparison and investigate each miss. [Targets](../../build/flow/coordinator/astra-cross/answer.md#L360-L376)

### 92-23. Supply io_uring and the FUSE ring transport

**Waits on** 92-22. **Owns** `io/uring/`, `fs/fuse/uring.*`, `tests/system/uring/`, the three io_uring call pages and the FUSE ring transport document. This is the last FUSE task.

* Implement the Linux-compatible setup, enter and register calls, mapped submission and completion queues, validation, waits, completion, cancellation, registered buffers and files, resource accounting and teardown required by the selected programs. Exercise process exit, shared descriptors, invalid entries and memory pressure.
* Add the FUSE commands, per-CPU queues, buffer and page registration, completion and fetch, interruption and queue shutdown. Retain the ordinary device path for initialization, unsupported operations and fallback. [Linux transport](https://docs.kernel.org/filesystems/fuse/fuse-io-uring.html)
* Write the call contracts and compatibility cases. Repeat the integrity and lifetime cases with ordinary and ring transport. Compare copies, CPU, wake-ups, throughput and latency on identical workloads. Record which operations actually used the ring.
* Last, measure the selected workloads on the Lenovo. Exercise daemon death and return to ordinary FUSE under load.

**Done** when the ring transport works with the unmodified selected daemon, preserves the ordinary path's correctness and cleanup, and its actual benefit or cost is recorded separately. A ring setup call that returns success without performing the requested I/O cannot pass.

### 92-24. Provide an authenticated, reconnectable RDP desktop over TCP

**Waits on** 92-12 for its reference inputs. Develop the user program alongside the kernel lanes. Finish the socket cases with 92-2. **Owns** `rdp/{server,auth,session,tcp,graphics,input,channels}/`, `nix/rdp-server/`, the server and credential pages, `tests/system/rdp/tcp/` and the server Readme.

* Pin a FreeRDP release or revision containing the required server fixes. Build the server on the actual compositor. Keep protocol parsing, TLS, authentication protocol, compression and rate control in user space. Use an unprivileged connection process per client and a small separate authentication and session service. Start the listener before any local desktop login.
* Require a trusted certificate and network-level authentication. Enrol an RDP credential only for an authorized local UID. Keep the NT verifier in the protected service and release only the result of the authentication operation to the connection process. Test the actual crypto provider configuration, authorization, disabled accounts, revoked credentials, saved credentials and rejected certificates. Keep any compatibility greeter separately selected and disabled unless a measured client requires it. [Credential design](../../build/flow/coordinator/astra-cross/answer.md#L123-L136)
* Start one private, reconnectable headless compositor session. Route remote input to its seat. Make attachment to an existing local desktop an explicit permission. Keep a disconnected desktop alive. Exercise authenticated automatic and ordinary reconnect, logout, connection-process death and SSH recovery.
* Negotiate the graphics pipeline, AVC420, AVC444 and AVC444v2 where supported, software H.264 and Progressive, Planar or bitmap fallback. Limit outstanding frames by acknowledgements. Adapt to round-trip time, throughput, loss, age and backlog. Retain current damage and discard obsolete captures before encoding. Give input and cursor changes prompt service.
* Implement keyboard layouts, input methods, pointer and cursor, resize and scaling, display changes, session sound, controlled microphone redirection and text clipboard. Start the guarded UDP interoperability experiment without making administration depend on it. Write the server, enrollment, revocation and recovery instructions and cases.
* Last, boot the Lenovo with no local graphical login. Establish an authorized remote desktop over TCP, use the render node with GLES without a connected output, exercise software fallback and reconnect to unsaved work. Check that a failed desktop or connection process leaves SSH usable. Repeat the socket trace with the real server.

**Done** when an authorized compatible client can log in before a local user, work, disconnect and resume, and a denied client gets no desktop. Record the transport, codec, renderer, visible changes and input destination. Keep credentials and private session contents out of the evidence.

### 92-25. Capture the desktop and encode it on the Lenovo

**Waits on** 92-24 and 92-19. **Owns** `rdp/{capture,damage,vaapi,software}/`, the compositor capture adapter, the specific graphics interface changes assigned to it, `tests/system/rdp/graphics/` and the capture and encoder pages.

* Obtain completed buffers, damage, moves, cursor state and completion fences from the actual desktop. Compare PipeWire capture with direct compositor delivery. Check more than four disjoint changes against a full reference image, with changes at unequal x and y coordinates. Cover partial updates, cursor-only movement, resize and missed frames.
* Compare importing the Y-tiled BGRx surface through legacy PRIME and converting it with VA video processing, allocating NV12 through VA and rendering into its exported planes, and CPU conversion and upload. Check tiling, color, synchronization, alignment, visible cropping and the number of CPU copies. Supply a small libva encoder adapter where the measured path needs it. [Encoder alternatives](../../build/flow/coordinator/astra-cross/answer.md#L92-L107)
* Exercise 1366x768 at 30 and 60 frames/s, zero B-frames, bounded queues, one H.264 stream and the two-stream AVC444v2 case. Measure median, p95 and p99 age at capture, conversion, encoding and send, CPU and GPU use, bytes copied, dropped frames, resets and recovery.
* Write the capture, damage, color and fallback cases and the measured encoder selection. For a remaining delay, trace the ordinary socket, wake, fence or buffer operation to its cause. Only a Lenovo reading that isolates that cost admits a design C change. Keep any added operation bounded and compare it with the ordinary interface under the same load. Leave RDP parsing, authentication and retransmission policy in the process.
* Last, measure the three paths on the Lenovo with the remote client displaying the result. Check the chosen path after reconnect and a graphics reset. Verify automatic software fallback and the cost of sharing the GPU with an ordinary desktop application.

**Done** when hardware encoding is used where it works, the software and non-AVC paths remain usable and the record identifies the actual copy, synchronization and latency costs. A reported encoder capability cannot substitute for a displayed result.

### 92-26. Complete Microsoft client support, UDP and simultaneous RDP sessions

**Waits on** 92-24, 92-25, 92-4, 92-19 and 92-16. **Owns** `rdp/{udp,multitransport,redirect,multisession,measure}/`, `nix/rdp-sessions/`, `tests/system/rdp/clients/`, `dev-log/92-apps/rdp-results.md` and the client and session pages.

* Exercise reliable RDP-UDP2 version 3, cookie validation, Soft-Sync migration and negotiated Core Input. Check actual graphics, keyboard and pointer transports independently. Cover a refused UDP connection, loss before and after migration, an interrupted tunnel, path changes, a client declining AVC and recovery over TCP. Enable UDP for administration only after the interoperability proof. [Transport decision](../../build/flow/coordinator/astra-cross/answer.md#L109-L121)
* Check the inner path MTU in both directions. With a 1,280-byte TUN MTU and ordinary headers the UDP payload limits are 1,252 bytes on IPv4 and 1,232 on IPv6. Check the negotiated size against actual packets, fragmentation and loss, including the reported larger client datagrams. Do not subtract tunnel overhead twice. Provide a TCP-only control. Choose automatically between the working paths from measured delay, backlog, loss and recovery on direct and relayed Tailscale. [MTU analysis](../../build/flow/coordinator/astra-cross/answer.md#L184-L196) [Vendor MTU](https://raw.githubusercontent.com/tailscale/tailscale/v1.106.5/net/tstun/mtu.go)
* Use logind for two simultaneous users with separate desktops, runtime directories, buses, input, audio, permissions and clipboard. Preserve the local console. Add controlled text, image and file clipboard transfer and per-session FUSE access to authorized redirected drives. Check direction, size, revocation, disconnection, leakage between users and cleanup.
* Exercise `mstsc`, Windows App on Windows, macOS, iOS or iPadOS and Android, and an independent FreeRDP client. Record each build and its negotiated capabilities. Exercise touch, orientation, scaling, resize, saved credentials and reconnect where the client offers them. Retain interoperable fallback paths. [Client inventory](../../build/flow/coordinator/astra-rdp/answer.md#L177-L187)
* Prepare the comparison below, its repeatable workloads and its record of defaults and matched settings. Write the administration, client selection, transport and concurrent-session instructions and cases.
* Last, run the Lenovo comparison against Windows, including direct and relayed Tailscale, a changing connection and two users. Stop a connection process and verify recovery of both the desktop and independent administration.

**Done** when the client and failure matrix has actual results, two users can work without crossing session boundaries, and the performance comparison below has been made. State any unavailable client or reference separately. A transport advertised by a library needs an observed connection.

### RDP comparison

Measure the same Microsoft client build, machine, monitor, resolution, workload and network impairment against Windows and Rach2. Use the same server hardware where a suitable Windows installation is available. Report comparisons across different hardware separately. Run once with the defaults a user receives and again matching frame ceiling, codec, resolution and acceleration as closely as possible. Record server builds, drivers, CPU, GPU, memory, negotiated transport, encoder and client presentation rate. [Comparison design](../../build/flow/coordinator/astra-cross/answer.md#L150-L182)

| Workload | Connection |
|---|---|
| Terminal typing, rapid page scrolling, window dragging and 720p30 video, each on every path | LAN |
| The same four | 60 ms round trip, 5 Mbit/s, 1% loss, 5 ms jitter |
| The same four | 200 ms round trip, 1 Mbit/s, 5% loss, 30 ms jitter |
| The same four | Direct Tailscale |
| The same four | Relayed Tailscale |

Start with 200 observations per workload, path and server, 8,000 observations for the two servers in one comparison. For the extended run collect at least 1,000 input responses per main comparison across at least three recorded seeds. Add a path changing from 40 to 200 ms, 10 to 1 to 5 Mbit/s, 0 to 3% loss and 0 to 30 ms jitter. Apply impairments in both directions, including bursts and a separate outage. Repeat with competing clipboard or file traffic. [Sample sizes](../../build/flow/coordinator/astra-cross/answer.md#L160-L169) [Changing path](../../build/flow/coordinator/astra-rdp/answer.md#L573-L586)

Observe physical input and the first correct visible response at the client. Count distinct displayed frames and record the distribution of their intervals, freezes, damage lost, text recovery, queue ages, retransmissions and resource use. Measure capture, conversion, encode, encryption, packetization, send and client presentation separately where observable. [Measurements](../../build/flow/coordinator/astra-rdp/answer.md#L588-L601)

The agreed comparison targets are the following. [Acceptance figures](../../build/flow/coordinator/astra-cross/answer.md#L171-L182)

* Median input-to-visible-response latency at most 10 ms above Windows, p95 at most 20 ms above and p99 at most 35 ms above.
* At least 95% of Windows's distinct displayed frame rate during motion, with p95 frame interval at most 1.20 times Windows's.
* No additional freezes over 250 ms or over one second. Count the two separately.
* Correct final text and colors, with glyph edges checked against the reference and text-region SSIM at least 0.99 within 500 ms after motion stops.
* Report the 16.7 ms p95 server processing budget at 60 frames/s as a diagnostic. Identify the operation responsible for a miss.
* Preserve the session, unsaved work and independent SSH access after a connection process dies.

Keep these as measured comparisons. Automatic suites judge correctness, counters, ownership and recovery. They set no time limit. [Suite rule](../../AGENTS.md#L78)

### 92-27. Run containers and enforce their limits

**Waits on** 92-14 and 92-15. **Owns** `proc/controllers/`, `proc/device-bpf/`, `nix/containers/runtime/`, the runtime source list, `tests/system/containers/runtime/`, the controller, device policy and runtime pages and their Readme.

* Start an ordinary OCI process with a prepared root and networking disabled. Verify its UID, capabilities, PID 1, mount namespace, private terminal, signals, seccomp policy, exit status and cleanup. Repeat through containerd, including shim exit, `exec`, terminal I/O and daemon restart.
* Exercise the selected unmodified Docker daemon with a copying snapshotter, the selected cgroup driver and an ordinary container. Trace the actual namespace, keyring, mount, descriptor and security calls. Supply the operations the selected path requires. A diagnostic configuration remains a diagnostic. [Runtime requirements](../../build/flow/coordinator/astra-cross/answer.md#L478-L492)
* Implement the PID, memory and CPU controllers and the freezer. Implement the CPU set and I/O controls the selected configuration exposes. Exercise hierarchy, delegation, accounting, live limit changes, exhaustion, memory reclamation, freeze, resume and process cleanup. Verify enforcement from the kernel's counters.
* Supply a validated BPF interpreter for the device rules emitted by the selected runtime, with privileged load, attach, query, replacement, detachment and inheritance. Reject invalid programs. Prove access to a permitted device and denial of an ungranted device before and after policy replacement, exec and UID change. [Device policy](../../build/flow/coordinator/astra-cross/answer.md#L494-L506)
* Write the runtime, filtering and resource cases and instructions. Prove denial of host processes, files, forbidden mounts, capabilities and system calls. Test restart with a persistent named volume. Keep the ordinary Docker security settings enabled.
* Last, run the isolated container and pressure cases on the Lenovo and verify that the local system, process 1 and SSH remain usable at the enforced limits.

**Done** when the ordinary runtime and daemon work with actual credentials, device denial and resource enforcement. Privileged containers and disabled device filters cannot satisfy this task.

### 92-28. Provide Docker's bridge network

**Waits on** 92-2 and 92-14. **Owns** `network/{veth,bridge,forward,conntrack,nat,container}/`, the separate container filtering extensions, `nix/containers/network/`, `tests/system/containers/network/` and the bridge, translation and namespace pages. This follows 92-2 in the network lane.

* Implement interface creation and movement in network namespaces, veth pairs, bridge membership, address and neighbor state, namespace-specific routes, loopback, IPv4 and IPv6, and the required TUN and TAP access. Exercise names, MTU, visibility and cleanup under concurrent creation.
* Implement forwarding, bridge filtering, connection tracking, NAT, masquerade, marks and the operations the selected Docker firewall backend installs. Exercise outgoing traffic, published ports, reply routing, DNS, independent bridges and isolation between them. [Network requirements](../../build/flow/coordinator/astra-cross/answer.md#L488-L491)
* Check simultaneous Tailscale, ordinary host routing and container networking. Restart and remove the daemon, bridge and containers in different orders. Preserve unrelated host rules, SSH access and resolver state. Write the network pages and the failure and cleanup cases.
* Last, exercise the Lenovo's physical and tailnet paths beside an isolated bridge, disconnect and reconnect the network and check the remaining interfaces and rules.

**Done** when the selected Docker network works in both directions, unauthorized traffic is denied, the host remains reachable and teardown leaves no foreign interface, rule or translation state.

### 92-29. Choose Docker's storage and prove ordinary Docker use

**Waits on** 92-18, 92-22, 92-27 and 92-28. **Owns** `fs/overlay/`, `nix/containers/{storage,docker}/`, the external snapshotter adapter, `tests/system/containers/docker/`, `dev-log/92-apps/docker-results.md` and the Docker and storage pages.

* Establish the copying reference through containerd's native snapshotter. Compare the FUSE overlay and a kernel overlayfs implementation with the same images, backing data, workload and limits. Use the containerd image store selected for the installed daemon. [Storage decision](../../build/flow/coordinator/astra-cross/answer.md#L518-L526)
* Exercise extraction, copy-up, whiteouts, opaque directories, hard links, permissions, extended attributes, rename, shared mappings, interrupted writes and restart. Measure occupied and peak blocks, inode use, build and startup cost, CPU and cleanup. Select the least expensive implementation that passes the required operations. Keep the comparison record.
* Pull a pinned image, create, start, stop, restart and remove an ordinary container. Build a multistage image twice and verify cache reuse. Exercise a persistent named volume, bridge DNS, outgoing NAT, a published port, a second isolated network and removal of rules and interfaces.
* Exceed CPU, memory and PID limits. Freeze and resume. Verify device and privilege denial through Docker. Fill the image store to its reserve, interrupt extraction and restart. Check the previous image and every existing volume. Write the configuration, recovery, space and removal instructions and cases. [End-to-end proof](../../build/flow/coordinator/astra-nix/answer.md#L636-L643)
* Last, repeat the ordinary image build, service, volume, resource and restart cases on the Lenovo with the selected storage and network.

**Done** when the unmodified Docker tools perform the complete sequence with enforced isolation, persistent data, bounded storage and correct recovery. Record the actual snapshotter, cgroup driver, network backend and policy in force.

### 92-7. Integrate the images, manuals and repeatable cases

**Waits on** the feature tasks. **Owns** shared catalogues including `vendor/gnu/apps/commands`, the apps Readme, `nix/catalogue/`, `man/aliases`, `man/programs.sh` and its generated index, `tests/registry`, the suite manifests, `tests/native/{rows,gpu}.cases`, the shared acceptance and image selection rules, the milestone's upstream record and index, and the common release and collection integration.

* Register the package, application, FUSE, Tailscale, RDP, Docker, generation and recovery cases through the existing QEMU and native runners. Bind the inputs each case needs. Use per-user scratch and private fixtures. Keep proprietary downloads, licensed media and owner profiles out of public artifacts. [Private game precedent](../../tests/native/crysis.sh#L2-L4) [Native registration](../../tests/native/Readme.md#L7-L13)
* Supply the application catalogue and menus, the core-only installation, profiles and the selected Lenovo configuration. Give each staged program and system call a page or alias. Check the installed commands against the generated index and the documents against their component contracts. Record upstream faults in the required form. [Index generator](../../man/programs.sh#L3-L6) [Documentation rules](../../AGENTS.md#L133-L136)
* Keep the GNU reference and register the same applicable cases against NixOS. Record every difference, missing input and justified difference of environment. Continue supplying the RAM, recovery, i686, x86-64 and ia32 profiles.
* Integrate generation-aware preparation, transfer, recovery installation, trial selection, health confirmation and rollback with the release procedure. Verify the kernel and generation identities and the actual mounted store. Preserve the GNU route for its reference runs. Have the post-release sweep invoke the protected generation and image collection. A necessary change to `tools/flow` follows the project's separate process-change rule and must remain compatible with the current release until the new image is selected. [Current release path](../../tools/flow/release.sh#L174-L228) [Process changes](../../AGENTS.md#L51)
* Last, rehearse the installed layout on a Lenovo trial with its actual `/data`, ordinary desktop user and previous boot pair. Exercise the menus, saved work, network recovery, service restart, storage refusal and rollback. Record the final space allocation before release.

**Done** when the installed layout runs the intended programs and the release record distinguishes automatic results, measured comparisons, private owner checks and unavailable inputs. A missing depot, session, licence or reference cannot produce a pass.

## User test, checkpoint slice and release

### 92-8. Write the user test

**Waits on** nothing. Ready from the start. **Owns** `dev-log/92-apps/user-test.md`.

* Write the common scenarios from the owner's requests and decisions above. Cover a core installation, adding and removing software, an update and rollback, immutable reboot, an ordinary FUSE mount, SSH from the Mac, a remote login and reconnect, and a Docker build and service.
* Give each application a visible operation from its task. Include a saved document, a build, a game, menu languages, keyboard input and reopening work. Distinguish the local automatic actions from the actions the owner performs privately.
* Prepare the two runs, their fixtures, expected visible results and picture list. Prestage downloads and projects. Fit each run into an hour and leave the longer performance and fault experiments to their own proofs.

**Done** when the two testers can perform the scenarios from a clean start without a feature writer explaining how to use the system. [User test procedure](../../.agents/skills/milestone/SKILL.md#L54-L59)

### 92-9. Run the user test in QEMU on WSL

**Waits on** 92-8, all feature tasks and 92-7. `linux-host`. **Owns** the QEMU result record and pictures under `build/user-test/92/qemu/` and the QEMU results on its issue.

* Use the tested branch head, the shared store, private writable state and the prepared QEMU fixtures. Follow the scenarios by keyboard, pointer and screen. Keep a picture of each and the instructions to start the same build.
* File each visible fault at once, finish the round, and repeat failed scenarios after their fixes merge. Keep private material out of the pictures. Record the actual result of each scenario.

**Done** when the independent team tester has a passing round for the automatic scenarios and has identified each genuinely owner-only step.

### 92-10. Run the user test on the Lenovo

**Waits on** 92-8, all feature tasks and 92-7. `owner-only`. **Owns** the Lenovo result record and pictures under `build/user-test/92/lenovo/` and the Lenovo results on its issue.

* Prepare the trial, measured disk layout, actual desktop configuration, game installation and remote client. Use an owner's loop that wrote none of the features tested. Keep the machine ready to boot the tested system again.
* Last, run the Lenovo scenarios by keyboard, pointer and screen under the machine lock. Keep a picture for each after any secret entry. File faults immediately, finish the round and repeat the failures after their fixes. Record how the owner starts the tested build.

**Done** when the automatic scenarios have a passing independent round and the owner has the pictures, boot instructions and a few scenarios to try. [Independent testers and response](../../AGENTS.md#L72-L73)

### Checkpoint slice

There is no separate checkpoint run for this standalone milestone. The following is the minutes-long slice for the integrated system. Register these case names in 92-7. Use prepared closures, a small local package and container image, a prepared desktop project and a prepared game. Exclude builds, downloads, personal sign-ins and the extended performance comparisons. [Standalone release rule](../../.agents/skills/milestone/SKILL.md#L47-L52) [Suite runner](../../tests/run#L3-L16)

| Runner | Proposed suite and cases | Proof |
|---|---|---|
| `tests/run` in QEMU on WSL, i686 and x86-64 | `tailscale` with `ram-ssh` | Read the RAM guest's boot ID over the userspace node and check the denied peer. |
| `tests/run` in QEMU on WSL, x86-64 | `tailscale` with `tun-peer-cleanup` | Exchange traffic through the TUN link and remove the daemon's routes and rules. |
| The same | `nix-system` with `profile-switch`, `boot-pair` and `immutable-reboot` | Install a signed package, switch and roll back, then verify declared persistence. |
| The same | `fuse` with `user-mount-abort` and `virtiofs-store` | Read a shared executable, refuse a host-store write and recover a stopped daemon's waiters. |
| The same | `apps` with `vscode-build` and `pip-venv` | Edit, build and reopen from the menu and import a wheel in a private environment. |
| The same | `rdp` with `tcp-reconnect` and `docker` with `bridge-volume` | Preserve an unsaved window and restart a container with its volume and network intact. |
| Lenovo native runner, `rows.cases` and `gpu.cases` | `apps.ssh-reconnect`, `apps.locale`, `rdp.encode-reconnect` and `games.cs2-round` | Reconnect over SSH, inspect a translated menu, display an encoded desktop and complete a prepared native bot round. |

Measure the slice from the first prepared run and shorten fixtures if necessary. Keep the complete feature proofs in their suites. The native cases use the existing collection interface. [Native runner](../../tests/native/Readme.md#L3-L13)

### 92-11. Review, prepare and release

**Waits on** 92-9 and 92-10 and every implementation and integration task. The manager owns the release card, the final record in this plan and the release records under `build/flow/release/`.

* Give the owner the pictures, tested boot instructions and five or six scenarios. Follow the ten-minute owner-response rule before review. Group enrollment, personal sign-ins, activation, live messaging, authorized editor work and live matchmaking into the final sitting wherever they have not already been done remotely. Transfer a human-only step still awaiting the sitting to the milestone ending with it. Keep its result unverified in 92's report. A demonstrated installer, kernel, application, game or data-loss fault remains a fix in 92. [Owner's look](../../AGENTS.md#L72-L75) [Sitting rule](../../AGENTS.md#L95)
* List the open cards, known faults and pending requests here. Resolve the first batch, starting with changes that force a rebuild or new installation. Obtain one review of the whole diff from master. Run no end tests before the review answers and its findings are fixed. Rebase onto master if it moved. [Review](../../.agents/skills/milestone/SKILL.md#L61-L67)
* Run the specified quick checks and narrow proofs. Do the keep-going preparation checks, fix the failures together, then run `sh tools/flow/release.sh -p 92 SHA`. Let preparation finish, collect every failure, fix the batch and repeat at the new head. [Preparation](../../.agents/skills/milestone/SKILL.md#L67-L70)
* Run the full suites once on WSL for i686, x86-64 and the ia32 profile with the required graphics facility present. Include the GNU reference and installed-system comparisons, upstream correctness cases and the recorded feature proofs. Fix failures in batches and repeat the affected cases and suites. Keep the FUSE, RDP and game performance records distinct from counter-based suite results. [Full run](../../.agents/skills/milestone/SKILL.md#L71-L72)
* Last, run `sh tools/flow/release.sh -f DETAIL 92 SHA` for the Lenovo installation, native cases and acceptance on the trial pair. Verify the new disk's identity, actual boot pair, persistent data, SSH and desktop. On failure use `-r` with the corrected head and retain the passes in the existing record. On success verify the release, branch movement, card closure and sweep. Record the accepted head, runs, results, collections and reclaimed space here. [Release](../../.agents/skills/milestone/SKILL.md#L72-L73)

**Done** when every required automatic proof has passed, the Lenovo runs the accepted system, the previous usable pair is protected, the release record identifies any outstanding human-only observations, and the post-release space report accounts for the retained packages and images. No Dell hardware, Windows full run or Mac full run is on this release's critical path. [Release rules](../../AGENTS.md#L74-L76)

## Size and timing

The plan has 29 large tasks, 92-1 through 92-29. Of these, 24 measure or implement the features, one integrates them, three prepare and run the user test and one releases. The subtasks above are the work within those tasks. Faults found in the user test, review and end runs add work as the project procedure requires. [Filing and fixes](../../.agents/skills/milestone/SKILL.md#L18-L23) [End fixes](../../.agents/skills/milestone/SKILL.md#L43)

The research estimates divided the implementations more finely. Use their work counts for the first timing calculation. Counting the 29 larger headings at the previous stack's rate would understate the work.

| Work | Estimated work in the earlier task sizes | Estimated files touched or added before overlap |
|---|---:|---:|
| Reference inputs and generated system | 3-4 | 8-16 |
| Nix, profiles, collection, space and provision | 5-7 | 20-38 |
| Common mounts, namespaces, execution and credentials | 7-10 | 35-65 |
| Cgroup tree and systemd | 6-9 | 30-55 |
| NixOS, activation, recovery and immutable mode | 6-9 | 24-45 |
| Devices, installed networking, desktop and applications | 10-15 | 45-85 |
| Ordinary FUSE through passthrough and performance | 9-13 | 45-80 |
| Docker, enforcement, storage and network | 12-18 | 65-120 |
| RDP including sockets and graphics | 12-16 | 80-130 |
| Total before virtiofs and io_uring | 70-101 | 352-634 |
| Virtiofs and the FUSE ring transport together | 4-7 | 25-55 |
| General io_uring implementation | At least 5 | Measure after the interface inventory |

These are Astra's estimates, with agy's RDP estimate and its lower bound for io_uring. The file figures count touches across work areas. The same file can occur in more than one estimate. agy's independent estimate was 61-87 tasks and 310-535 files with a different division of FUSE and common work. Do not add the two estimates. [Astra's breakdown](../../build/flow/coordinator/astra-cross/answer.md#L445-L468) [FUSE additions](../../build/flow/coordinator/astra-nix/answer.md#L696-L708) [agy's estimate](../../build/flow/coordinator/second-opinion/cross-round3-answer.txt#L419-L423) [io_uring estimate](../../build/flow/coordinator/second-opinion/nix-round1-answer.txt#L397-L402)

Milestones 88 to 91 had 21 planned tasks and 208 closed cards including subtasks and fixes. They opened on December 8 at 21:06 and closed on December 11 at 00:34 UTC+6. That is 51 hours 28 minutes, 9.79 planned tasks per 24 hours or about 2 hours 27 minutes per planned task across the factory. [Measured rate](../../build/flow/coordinator/research/findings-2026-12-13.md#L176-L178)

At that rate 61-87 earlier-sized tasks take 6.2-8.9 days of elapsed factory time. The 70-101 breakdown takes 7.1-10.3 days before the extra FUSE and ring work. Adding 4-7 tasks and allowing only the minimum five for the ring implementation gives 79-113, or 8.1-11.5 days. The upper end assumes the minimum ring implementation. It is not an upper bound on delivery. The five integration, user-test and release cards are separate in this plan. The measured rate already spans a release.

The previous Lenovo collection recorded 369 cases, one failed or incomplete. The collection output spanned 5 hours 35 minutes from file creation to last write. That is a reference for the native collection alone. [Collection result](../../build/flow/release/milestone28-961359224987-lenovo-1210-045152/collection-2.out#L56097) [Recorded duration](../../build/flow/coordinator/astra-92/answer.md#L146)

The long dependencies are the common file-system and process interfaces through systemd to the installed desktop, the FUSE core through the ring transport, the network lane through Tailscale and Docker, the RDP server through the encoder and client comparison, and Steam through CS2. The Lenovo serves these tasks one at a time.

Give the first revised estimate after 92-12 and the first merged implementations. Measure the rate of comparable completed subtasks, the two serial lanes, Lenovo occupation, cache misses, transfer rates and the remaining release stages separately. Update it after the first installed boot, the first native game reading, the encoder comparison and the storage choice. No measured completion rate yet covers this combination of kernel changes and applications.

## Left out

* Microsoft Office is dropped for now. Start it when the owner restores it to scope and identifies the entitled edition. LibreOffice remains in 92. [Application decisions](../../build/flow/coordinator/astra-92b/task.md#L21-L28)
* Figma, DaVinci Resolve, ReSharper, Dota 2, Roblox, Teams and games requiring a kernel anti-cheat driver have no scheduled start. Resume any of them only on a new order. Rider remains in 92. [Current decisions](../../build/flow/coordinator/astra-92b/task.md#L23-L28) [Earlier decisions](../../build/flow/coordinator/astra-92/answer.md#L37-L42)
* A purchased Minecraft edition, personal Minecraft sign-in and multiplayer are outside the demo proof. Start them only if the owner extends the request. [Demo decision](../../build/flow/coordinator/astra-92b/task.md#L23)
* The RDP protocol, TLS and codecs in the kernel, Weston's built-in RDP server, kernel TLS and zero-copy sockets for RDP have no scheduled start. Reconsider an ordinary kernel operation only against the Lenovo evidence in 92-25. [RDP decision](../../build/flow/coordinator/astra-92b/task.md#L15-L17) [Alternatives](../../build/flow/coordinator/research/proposal-2026-12-13.md#L113-L120)
* Native i686 NixOS is outside this installation. Reconsider it when the owner requests that installation and its package coverage has been measured. The i686 system and both Tailscale packages remain supported. [Architecture decision](../../build/flow/coordinator/research/proposal-2026-12-13.md#L23-L35)
* Verified-block tamper detection for immutable mode starts with a later integrity design and its recovery and key-management proof. The first mode promises restoration from configuration at boot. [Immutable mode](../../build/flow/coordinator/research/proposal-2026-12-13.md#L32-L35)
* A general-purpose BPF implementation, Docker orchestration and a separate rootless Docker product are outside the ordinary Docker proof. Start them when a selected workload requires them. Keep all device and resource enforcement required by the present runtime. [Docker scope](../../build/flow/coordinator/research/proposal-2026-12-13.md#L74-L82) [Rootless requirements](../../build/flow/coordinator/astra-cross/answer.md#L508-L516)
* Tailscale exit nodes, subnet routing and a general-purpose firewall are outside endpoint support. Implement the host and container rules the selected programs use. Extend them when a requested service needs more. The Dell's physical enrollment, campus admission and hardware work start under 93. [Dell dependency](../../dev-log/93-dell/plan.md#L61)
* Work that requires the owner at the machine starts at the one final sitting, after automatic work is ready. Its pending observations move to the milestone ending with that sitting. [Sittings](../../AGENTS.md#L95)

