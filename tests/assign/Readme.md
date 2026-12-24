# Device assignment

The assignment cases boot the GNU root on q35 with an emulated Intel VT-d unit. Its root has the GNU product layers, with no test inventories or staged personal logins, and is selected by the fixed MBR identity `82274701,1` so disk enumeration cannot select the payload. A virtio NIC goes to Debian through Rach2's VFIO, while Rach2 keeps its e1000, NVMe root, AHCI payload disk and virtio-gpu display. The EDU device forces DMA and interrupt faults through the same unit. Four more cases give the function that Rach2's Intel driver has to a guest and take it back, with the script and QEMU's command line that the Lenovo's GPU gets, `gpu.sh`; here the function is EDU under the driver's fake chip. Each case has its own root overlay and powers its nested guest off or kills and reaps it; etude stops the outer machine.

## Running

`ARCH=x86_64 tests/run assign` runs the eleven cases in `tests/cases/machine.assign.json` on Linux. `RACH2_CASES=machine.assign.boot` selects just the boot. The remaining cases are `nic-tcg`, `dma`, `index`, `compat`, `kill` and `reassign`, and the driver's four, `gpu`, `gpu-uefi`, `gpu-grub` and `gpu-kill`, which boot the outer kernel with `rach2.i915fake`. TCG runs the nested guest; the outer machine uses KVM on WSL. The runner also has a `nic-kvm` mode for a comparison made by hand inside the same outer machine with the `host-svm` processor profile.

The machine has `intel-iommu,intremap=on,caching-mode=on`, a `virtio-net-pci,disable-legacy=on,iommu_platform=on` at `0000:01:00.0` behind the PCIe root port at `0000:00:06.0` on the user network `10.0.3.0/24`, and EDU at `0000:00:07.0` with its DMA mask covering every address. The host's e1000 uses a separate user network, `10.0.2.0/24`. The two gateways end in `.2`. `iommu_platform=on` makes the NIC use the bus's DMA address space through VT-d. QEMU gives virtio its PCIe function-level reset capability only behind a root port, as `virtio_pci_realize` in [QEMU 10.2.1](https://github.com/qemu/qemu/blob/v10.2.1/hw/virtio/virtio-pci.c) defines it.

`run.sh` runs as root in the GNU guest. It binds the two functions to vfio-pci, each first unbound from the driver that has it, as virtio-pci has the NIC, and sets the locked-memory limit to unlimited. During each case it writes random data to the ext2 root, flushes and verifies it, and pings the host's gateway. It compares the live VFIO, KVM and free interrupt-vector counts before and after the operation. No IOMMU fault may precede a case, and only the one deliberate fault of an injection case may follow it. The kill case requires live pinned DMA pages and a mapped NIC BAR before sending SIGKILL, and fails with `guest ended before TRAFFIC` when the guest ends before its first batch; the reassignment case then boots a second guest with the same function. Every Debian guest of the suite boots with `no_timer_check`, its own GRUB's menu included, since Linux's boot check of the IO-APIC timer waits a fixed number of loops for ticks, and the outer machine under a full run's load delivers them late enough that the guest panics with `IO-APIC + timer doesn't work!`; QEMU's timer needs no check. The first guest's console is printed as it arrives and kept beside QEMU's diagnostics in the case's scratch directory, which remains after a failure or an interrupted run.

On the Lenovo, as root, with the guest's kernel and initramfs or its disk:

```sh
bash gpu.sh -k vmlinuz -i initrd -l 'root=/dev/sda1' -w 0
bash gpu.sh -f uefi -D debian.img -w 0
bash gpu.sh -k vmlinuz -i initrd -K 'TOKEN'
```

`gpu.sh` takes the function, 0000:00:02.0 unless `-d` names another, from the Intel driver through `/sys/bus/pci/drivers/i915/unbind`, gives it to vfio-pci, and runs

```sh
qemu-system-x86_64 -machine q35,kernel-irqchip=split -accel kvm -cpu host -m 2048 -smp 2 \
    -nodefaults -vga none -display none -no-reboot -serial file:DIR/console \
    -device vfio-pci,host=0000:00:02.0,bus=pcie.0,addr=02.0,x-igd-opregion=on
```

with the guest's kernel loaded by QEMU under SeaBIOS, the form with which Linux gave the Lenovo's GPU to a guest; `-f uefi` boots by OVMF, and `-D` a disk with the guest's own boot loader. `x-igd-opregion=on` is given only for an Intel display function, which the script judges by the ids `/sys` shows once the driver has let the function go, since while the driver has it they are the ids it reports, a display's for the fake chip; the script prints them as `gpu: function: BDF, vendor V, class C`. With `-v` a function that is not a display has QEMU's standard VGA beside it, for a guest whose boot needs a display adapter. When QEMU ends, by the guest's power off, or by the script's SIGKILL at the token `-K` names or when the script is sent SIGUSR1, and after any failure once the function has left the driver, the script takes the function back from vfio-pci, restores its `driver_override` and writes its name to `/sys/bus/pci/drivers/i915/bind`, which resets it and binds the driver. HUP, INT and TERM are held over the give-back, so that it runs once. A QEMU sent SIGKILL has 30 s to end; one still there, as a QEMU stuck in the kernel is, is named with its wait channel, the run fails, and the give-back is tried all the same, which vfio-pci refuses while QEMU holds the function. It passes when the driver has the function again with a DRM card, logged the release, no IOMMU fault was counted, and the counts of VFIO, KVM and the free interrupt vectors are as they were. Its `gpu: memory:` lines give the free memory, LowFree and `window_free_min` before QEMU and after it, and a stop of the script while QEMU runs kills QEMU and fails with the stop's status and QEMU's messages. A command of the script's own whose failure stops it is named after bash's message in `gpu: stopped: line N: status S: COMMAND`, and nothing that fails in the exit trap keeps the function from going back. The script's opening comment has every option.

### On an installed system

[`trial/trial.sh`](trial/trial.sh) gives the graphics card of an installed x86-64 system to a guest once and takes it back, in half a minute, as the last step on a machine under a trial start. No case runs it. `make ARCH=x86_64 build/kvm/guests/debian/initrd` and `sh tests/assign/trial/mktrial.sh build/kvm/guests/debian build/assign/trial` make its directory of 14 MiB: the script, `gpu.sh`, the Debian guest's kernel, its initramfs with [`guest-init`](trial/guest-init) as `/init`, and their digests, which the script checks first. QEMU is the installed system's own. Copied to `/data/trial/NAME`, it runs as root over ssh, `bash /data/trial/NAME/trial.sh`, and leaves the directory for its user to remove.

It does not begin while an account of a person is signed in, a virtual machine runs or the login window is not on the screen. It runs `sync`, stops `desktop-greeter`, which draws on the card, and refuses when another program still has one of the card's nodes open or mapped: an unplugged card keeps its number until its last holder goes, so the driver would come back as another card, and the desktop and the remote desktop look for `card0` and `renderD128`. Once the console has the screen it runs `gpu.sh` with a guest of one processor and 512 MiB that has no driver for the card. The guest prints the ids of the function at 00:02.0 and one register of its first BAR, `GPUTRIAL OK` when that is neither 0 nor all ones, and powers off. Then the panel goes to its lowest and the login window starts again.

It prints `gpu.sh`'s lines and a line `card: ok:` or `card: fail:` for each check: the window stopped and nobody on the card, `gpu.sh`'s pass, the window on the screen again by the mark a boot's health check reads, the card with its driver, its names and its holders as before, its screens lit, and no new line of a fault in the kernel's log. The last line is `card: result: pass`, and the exit status 0.

The work runs in a unit of its own, `gpu-trial.service`, so a dropped connection does not stop it; `systemctl stop gpu-trial` does. A person who signs in, or a key pressed, ends it within a second or two with status 3. However it ends, the card goes back to its driver and the login window starts, by the unit's `ExecStopPost` when everything else in it was killed. It writes only under `/run/gpu-trial`, in memory.

It was tried on the testing PC with the installed desktop's [`run.sh`](../system/installed-desktop/run.sh), the word `rach2.i915fake`, `RACH2_DESKTOP_SEAT=none` and `RACH2_DESKTOP_DEVICES='-machine q35,kernel-irqchip=split -device intel-iommu,intremap=on,caching-mode=on -device edu,addr=07.0,dma_mask=0xffffffffffffffff -device virtio-vga,xres=1366,yres=768,addr=08.0 -device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0'`, as `trial.sh -d 0000:00:07.0 -r 0`. The fake chip has no connector, so the login window is on the virtio card there. `echo on` to the function's `power/control` first keeps it awake: the chip does not model the clocks that waking from package C8 waits for, and each wait logs an error.

## Interfaces

`edu.c` uses Type1v2 VFIO and an eventfd. Its DMA control copies a sentinel into EDU and back, then unmaps the IOVA and requires a DMA fault without a change to the sentinel. Its interrupt control requires a delivered remapped MSI, then writes the real MSI configuration through the privileged `/sys/bus/pci/devices/BDF/config` file to send either an out-of-range remapping index or a compatibility-format message. Each must raise `iommu_irq_faults` without signalling the eventfd. The real MSI address is restored before VFIO releases the device.

In its `gpu` cases `run.sh` runs `gpu.sh` on EDU, which the fake chip of `rach2.i915fake` has bound as the Intel driver's device ([i915](../../rach2/sys/drm/i915/Readme.md)), under TCG, with the disk and network traffic and the counts around it as in every case. The guest, started with `assign.gpu`, prints the ids and class of the function at 00:02.0 and the first register of its first memory BAR, read through `/dev/mem`, which is EDU's identification, 0x010000ED; `gpu-grub` also requires the line the guest's GRUB menu prints, and `gpu-kill` kills QEMU while the guest holds the function.

The counters are the kernel's `/proc/stat` records, described in [vfio](../../rach2/sys/vfio/Readme.md#interfaces) and [VT-d](../../rach2/sys/arch/x86/iommu/Readme.md#use). The EDU register offsets and DMA commands follow [QEMU's EDU specification](https://www.qemu.org/docs/master/specs/edu.html). No elapsed time decides a result.

## Local changes

The outer QEMU needs `qemu-vtd-cfi.patch`. QEMU 10.2.1 does not acknowledge GCMD.CFI in GSTS.CFIS and forwards compatibility-format MSIs even when CFI is clear. The patch adds the status update and fault reason 0x25, preserving delivery when CFI is set or interrupt remapping is off. The patch changes the test host's emulator, not QEMU in the GNU guest. On an emulator without it the kernel logs that the unit's status does not follow GCMD.CFI ([VT-d](../../rach2/sys/arch/x86/iommu/Readme.md#design)), and the `compat` case fails at once with `assign: result: fail: the outer QEMU delivers the compatibility format: it lacks qemu-vtd-cfi.patch`, since the forged message would be delivered and no fault ever counted.

## Building

`make ARCH=x86_64 build/tests/cases/assign/assign.ext2` builds the payload. `mkguest.sh` uses the Debian kernel and BusyBox packages pinned by `tests/kvm/guests/debian.txt`. The initramfs includes the NIC modules and their dependencies in load order, leaving out dependencies Debian built into its kernel. The guest uses a static address, pings its gateway eight times, prints `ASSIGNGUEST OK` and powers off. With `assign.hold` it keeps pinging and prints `ASSIGNGUEST TRAFFIC` after each completed batch. With `assign.gpu` it reports the function at 00:02.0 instead and powers off, or with `assign.hold` as well prints `ASSIGNGUEST HOLD` each second. `mkguest.sh` also writes `grub.img`, the guest's own disk: a 48 MiB FAT volume with Debian's `grubx64.efi`, the image a Debian installation boots, as `EFI/BOOT/BOOTX64.EFI`, its menu `grub.cfg` at the image's prefix, `EFI/debian`, and the same kernel and initramfs. The GRUB package is pinned in `guest.txt` from the kernel's snapshot, and the volume is made with mtools.

### The outer emulator

Every machine of the suite names `assign-qemu` as its `emulator` ([etude](../../tools/etude/Readme.md#cases)), so etude runs it in place of the `qemu-system-x86_64` on `PATH`. `make build/tests/cases/assign/qemu/bin/qemu-system-x86_64`, which the cases' preparation runs, builds it with `build_qemu.sh` through `etude build`, so that the host's store keeps one build for every copy and a copy whose inputs are the same takes it from there. The step's inputs are the script, `qemu.txt` and `qemu-vtd-cfi.patch`, and its key is the same for either `ARCH`.

`build_qemu.sh` takes the official QEMU 10.2.1 archive and the Ubuntu 26.04 packages of GLib, pixman, slirp, PCRE2, libffi, sysprof's capture library, zlib, Ninja and pip that `qemu.txt` pins by URL and SHA-256. Each is kept in `build/cache/qemu`, and one the copy lacks is taken from `/var/cache/rach2-downloads` when the file there has the pinned digest, or downloaded and added there. It unpacks the packages with `dpkg-deb -x` into its scratch directory, with no package installation, applies the patch, and configures and builds with

```sh
configure --target-list=x86_64-softmmu \
    --without-default-features --enable-system --enable-kvm --enable-tcg \
    --enable-slirp --enable-pixman --disable-docs --disable-guest-agent \
    --disable-rust --disable-download --with-pkgversion=rach2-vtd-cfi
```

with pkg-config reading the private packages alone, their libraries found through `LIBRARY_PATH`, and the program linked with the run path `$ORIGIN/../lib`. The host gives only sh, Python 3 with its venv module, a C compiler, binutils, pkg-config, patch, xz and dpkg-deb; Meson comes from QEMU's archive.

The step's output, `build/tests/cases/assign/qemu`, has the stripped `bin/qemu-system-x86_64`; `lib/`, the private libraries it loads, by its run path and with no `LD_LIBRARY_PATH`; `share/qemu/`, the firmware of QEMU's x86 machines and the key maps, which QEMU finds beside its program; and `version`, what the program prints for `--version`, its SHA-256, the patch's and each pinned source's. Make prints `version` when it builds or takes the step. The output names no path of the copy's, which the store requires, and the script fails when it would. The scenario's invocation in the run's evidence names the program and its artifact digest. The build fails, and the cases do not run, when a source cannot be fetched with its digest or the program is not the patched one; no case falls back to the host's QEMU.

## Tests

The boot case requires the unit, both disk controllers and the display interrupt. The NIC case requires the Debian guest's answered pings. The fault cases require their positive DMA or MSI control before their blocked request. The kill and reassignment cases require every live resource count to return to its initial value. The `gpu` cases require the Intel driver's release of its function, the guest's report of EDU at 00:02.0 with its identification register read through the BAR, the driver bound again with its DRM card, and every count as before: under SeaBIOS and under UEFI with the kernel QEMU loads, under UEFI from the guest's disk by the guest's GRUB, and with QEMU killed while the guest runs.
