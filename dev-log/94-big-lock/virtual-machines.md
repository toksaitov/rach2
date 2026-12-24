# KVM, VFIO and vhost-net without the big lock

Task #6942, step 94-9.12 of [the plan](plan.md). The code is in `later/lock-out`, 493ed6c2d1, and not installed. It has not run on the LENOVO, no suite has run on it, and nobody else has read it. The base of the counts is 480696c99b, the same branch without this step. Linux's lines are 6.18.0's.

* **A virtual machine runs without the big lock.** A guest under load took it 212 to 16,162 times in 8 s, and takes it 0 times now, with a tap, with vhost-net and with a PCI function of its own.
* **Its start and its end are free of it too, but for 4 to 6 holds of 2 to 3 us each**, for the names in `/dev` that QEMU opens and for its filter of system calls. No request to KVM, to VFIO or to vhost-net takes the lock.
* **A start with a function given by VFIO had held it 4.3 s.** Each of 242 reads of the function through its descriptor had it for 16 ms in the mean, and every other program that needed the lock waited.
* **The locks are Linux's:** the machine's, its slots' and each processor's in KVM; the group's, the container's and four of each device in VFIO.
* **Twenty-two races were forced.** Without its protection each went wrong, and with it none did. Of 160 guests killed as they ran, none left anything behind.
* FUSE's ring and the pins of io_uring's buffers, from [the last places](last-places.md), went onto the branch with this step.
* Nothing here writes to a disk.

## The count

[start.c](virtual-machines/start.c) starts QEMU with a Debian guest of two processors under Rach2's KVM. The guest writes and sums files from two processes and sends 400 pings in 8 s, and powers off. Rach2 itself is a guest of four processors, with QEMU's Intel IOMMU. Holds of the big lock by all of the system, from `bkl/calls`:

| Guest | Phase | Base: holds | had it, ms | Now: holds | had it, us |
|---|---|---:|---:|---:|---:|
| a tap | start | 2,494 | 15.8 | 4 | 8 |
| | load, 8 s | 16,162 | 95.9 | 0 | 0 |
| | end | 422 | 2.4 | 0 | 0 |
| a tap and vhost-net | start | 2,604 | 22.6 | 6 | 17 |
| | load, 8 s | 4,606 | 24.3 | 0 | 0 |
| | end | 322 | 3.2 | 0 | 0 |
| a virtio card by VFIO | start | 913 | 4,316 | 4 | 13 |
| | load, 8 s | 212 | 0.9 | 0 | 0 |
| | end | 80 | 74.7 | 0 | 0 |

The start with VFIO makes 48,287 requests to KVM and 109 to VFIO. On the base 474 and 111 holds were theirs. An idle system took the lock 0 times in 8 s on both kernels.

Under load the base had it for the interrupts that QEMU raises (KVM_IRQ_LINE_STATUS and KVM_SIGNAL_MSI), for the polls, reads and writes of the tap, and for vhost-net's thread around a pin.

All 400 pings came back in every run, and QEMU ended with 0. The counts of machines, processors, slots, tables, groups, devices and mappings were 0 after each guest, and as many interrupt vectors were free as before it.

**This is a count of holds, not a measure of speed.** The runs shared a busy host, and the guest's rounds of work went from 84 to 488 in 8 s with no order between the kernels.

## What stands in its place

| What | Linux | Ours |
|---|---|---|
| a vCPU's making, the controllers, the capabilities, the bridge to VFIO | `kvm->lock` (virt/kvm/kvm_main.c:4176, 4218, 4832) | the machine's `lock` |
| a change of the slots and of the buses | `kvm->slots_lock` (kvm_main.c:2324) | `slots_lock` |
| a processor's requests | `vcpu->mutex` (kvm_main.c:4444) | the vCPU's `mutex` |
| a slot or a filter that a guest's exit reads | `kvm->srcu` (kvm_main.c:1656) | two counts of readers, as before |
| the guest's page tables | `kvm->mmu_lock` | `mmu_lock`, as before |
| the list of machines | `kvm_lock` (kvm_main.c:110), and `kvm_get_kvm_safe` for a machine near its end (kvm_main.c:1344) | the spinlock `vms_lock`, and a reference taken only from one that lives |
| an irqfd's making and end | `irqfds.lock`, and a work for its end that the release waits for (virt/kvm/eventfd.c:179, 647) | the mutex `irqfds_lock` over KVM_IRQFD, the controllers' spinlock over the list, and a wait for the hang-up under way |
| Hyper-V's MSRs of the partition | `hv->hv_lock` (arch/x86/kvm/hyperv.c:1171, 1241) | the partition's `lock` |
| a signal's connection | `kvm->srcu` (hyperv.c:2442, 2752) | the same read side |
| VMX's numbers of address spaces | `vmx_vpid_lock` (arch/x86/kvm/vmx/vmx.c:3964) | `vpid_lock` |
| the start of the backend | `vendor_module_lock` (arch/x86/kvm/x86.c:137) | `kvm_backend_lock` |
| a group's descriptor, container and open devices | `group->group_lock` (drivers/vfio/group.c:80) | the group's `lock` |
| a device's first open and last close | `dev_set->lock` (drivers/vfio/vfio_main.c:109) | `open_lock` |
| a container's groups and mappings | `container->group_lock` (drivers/vfio/container.c:191) and Type1's `iommu->lock` (vfio_iommu_type1.c:1389) | the container's `lock` |
| whether a BAR answers | `memory_lock` (drivers/vfio/pci/vfio_pci_core.c:1608) | `memory_lock` |
| the setting up of interrupts | `igate` (vfio_pci_core.c:1198) | `igate` |
| the line's mask and the command word | `irqlock` (drivers/vfio/pci/vfio_pci_intrs.c:111) | `irqlock` |
| a bind of a function to a driver | the device's lock (drivers/base/dd.c:1006) | `pci_rescan_lock` |
| the call of a driver whose memory changes | a read section of SRCU, for which an unregistration waits (mm/mmu_notifier.c:468) | a count in the range of the calls that run |
| a pin's frames and its charge | the owner's, and an atomic count (io_uring/rsrc.c:39) | a spinlock in the pin, and an atomic count |
| vhost-net's requests | `dev->mutex` (drivers/vhost/net.c:1536) | the device's `mutex` |

[KVM's Readme](../../rach2/sys/kvm/Readme.md), [VFIO's](../../rach2/sys/vfio/Readme.md) and [the table of the locks' order](../../rach2/sys/proc/Readme.md) on that branch have what each guards and in which order they are taken.

**The end of a machine.** Each descriptor of the machine, of a processor and of its statistics holds it, and so does each mapping of a processor's run page. The last one let go takes it off the list and ends its maps of guest pages. It then takes away its irqfds, which waits for a hang-up of an eventfd that is under way, and frees the processors. Its slots' ranges go off the caller's address space last, which waits for a call that runs. An address space that ends first calls the ranges once more, and keeps its record until the last of them has gone.

**A call of a range does not sleep**, since the thread that takes the range away spins until it returns.

**The last mapping of a BAR leaves its release to a work.** A page fault or a reclaim may let go of a mapping inside a thread that holds a lock which the release takes. Linux's `fput` leaves it for the same reason.

**Where ours is wider than Linux's:**

* One lock for a container, where Linux has two. The second is Type1's own, and here the container has no other driver.
* `pci_rescan_lock` is one for the machine, where Linux locks the device. A bind is rare, and i915's binds and the hot plug take the same lock.
* KVM_IRQFD holds a mutex for its whole request, where Linux holds a spinlock for its steps. Two such requests of one machine take turns.
* `maps_lock`, over the maps of guest pages for the transport over shared memory, is one for all machines.
* The machine-wide `override_lock` is held for the copy of one name.

## The races

[hold.py](virtual-machines/hold.py) puts a wait into the window of each race and a switch over each protection. [races.c](virtual-machines/races.c) and [ring.c](virtual-machines/ring.c) run the rival into the window. i686 has neither KVM nor VFIO, so rows 1, 2 and 22 ran there, and all ran on x86-64 and on its lock checker's kernel.

| | Race | Protection | Without it |
|---:|---|---|---|
| 1 | a pin given back while its memory's change calls it | the count of calls | freed memory is used |
| 2 | a tap ends as vhost-net takes it | a second look, once it is taken | the request answers 0 for a tap that is gone |
| 3 | two slots over one page | `slots_lock` | both are made |
| 4 | two processors of one number | a second look under `lock` | both are made |
| 5 | two bridges to VFIO | `lock` | both are made |
| 6 | an irqfd removed as it is made | `irqfds_lock` | the removal waits for ever |
| 7 | an eventfd's last close beside its machine's end | the wait for the hang-up | freed memory is used |
| 8 | a machine looked up at its end | a reference only from one that lives | a machine with no holder is found |
| 9 | a map of guest pages freed as its slot goes | the count of calls | freed memory is used |
| 10 | two processors write Hyper-V's MSRs | the partition's `lock` | hypercalls are on for a guest whose id is 0 |
| 11 | a connection removed during a hypercall | the read side | freed memory is used |
| 12 | a slot deleted while its memory's change calls it | the count of calls | freed memory is used |
| 13 | a machine's end beside its memory's | the same | freed memory is used |
| 14 | memory unmapped as VFIO_IOMMU_MAP_DMA lends it | the mapping's `lock` and its mark | the device reaches a freed frame |
| 15 | a BAR touched as its decoding goes off | `memory_lock` | the page is mapped again |
| 16 | the line masked during a write of the command word | `irqlock` | the mask is undone |
| 17 | a container closed as its last group leaves | a count of its holders | freed memory is used |
| 18 | a function opened as it is unbound | `open_lock` | an open function with no driver |
| 19 | a driver's name read as it is written | `override_lock` | `abco-pci`, the new name in the old |
| 20 | a function opened at its last close | the group's lock and `open_lock` | an open function counted as closed |
| 21 | a BAR's last mapping goes inside MAP_DMA | the release by a work | MAP_DMA waits for ever, or the kernel stops |
| 22 | a request copied into a FUSE ring's buffer as it is unmapped | the entry's lock | the copy goes to freed frames |

The lock checker reported nothing but the deadlock of row 21, without its protection.

Row 16 met only by chance at first, and failed to in one run. The rival raised the line before the program's own thread had checked in, and the interrupt took that thread's processor. Now the rival waits until both have. The row ran 60 times each way after that: never wrong with the lock, always without.

**A function given to i915 and to vfio-pci at once** was forced too, on a kernel with `rach2.i915fake`. Without the lock of the binds one of the two still failed, since each driver claims the function. That lock was not seen to matter there.

FUSE's ring and io_uring's pins had their own races on their branch, which [the last places](last-places.md) lists.

**Not forced:**

* `vpid_lock`, since the testing host's processor is an AMD and has no VMX;
* `kvm_backend_lock`, and two reads of a function's ROM at once;
* two takings-back of one pin, and two pins at the limit of locked memory;
* the read of a page's entry and the reference to its frame in one hold (`paging_user_ram_frames`);
* a map of guest pages filled beside a change of them, which the host test `kvm_gpamap` has.

## Faults met on the way

The big lock hid some of these, and others could come under it wherever a call slept.

* **A device could be left mapped to a freed frame**: row 14.
* **A fault could map a BAR again behind a reset or a change of power**: row 15.
* **Two processors made at once could share a VPID** and with it each other's translations.
* **A machine's map of guest pages read an entry and took the frame after it**, and reclaim could take the page in between.
* **The reference TSC page of Hyper-V** could still have its old contents when another processor entered the guest.
* **The last mapping of a BAR could wait for a lock that its own thread held**: row 21.
* **Two reads of a function's ROM** could leave its decoding on.
* The driver of i915 took a range's address space as living for as long as the range named one. A range keeps the record of an ended space now, so the driver asks `mmn_live`.
* `tests/kvm/exits.sh` read the column of waits for the big lock as the handling, once that column had gone.

## What still takes the lock

| Place | Whose |
|---|---|
| the open of a node in `/dev`, 4 or 5 in a start of QEMU | the device tree, #6944 |
| a name that the cache does not have yet, at a first start | the names, #6944 |
| the filter that Ubuntu's QEMU sets, once | #6951 |

KVM_RUN lets go of a hold that its system call's entry took for a tracer or a filter, and takes it back at its end.

On the lock checker's kernel the same three starts counted 419, 3,698 and 386 holds. All but those above are of `mmap`, `munmap`, `mprotect`, `brk` and `madvise`, by the checks that only that kernel has.

## Not checked

* **No run on the LENOVO.** VMX ran nowhere, and neither did a real function through VFIO: the guest's was a virtio card, and the races had QEMU's EDU devices.
* None of the suites, and no guest but the Debian one.
* The host tests that this step touches link, and those of KVM, VFIO, the pins and the notice ran once and passed. `paging` and `i915_handoff` fail in 3 and 5 rows, and do so without this step too.
* No comparison of speed, with the base or with Linux.
* A map of guest pages through the shared region was made by the test's own call, not by the testbed's machine.

## Running it

[build.sh](virtual-machines/build.sh) builds the three kernels of a clean tree, with the holds or without. [guest.py](virtual-machines/guest.py) runs a program in a guest on each, side by side; its first lines name what it needs. [load-init](virtual-machines/load-init) is the init of the Debian guest. With `TREE` a built tree and `GUEST` the tree of the kernels:

```
cd dev-log/94-big-lock/virtual-machines
sh build.sh "$GUEST" new; sh build.sh "$GUEST" hold hold.py
python3 -I guest.py start new64
python3 -I guest.py races hold64 hold32 holddep
CPUS=2 python3 -I guest.py ring hold64 hold32 holddep
APPEND=rach2.i915fake python3 -I guest.py races hold64
```
