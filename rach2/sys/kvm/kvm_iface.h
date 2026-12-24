/*
 * kvm_iface.h: the calls the rest of the x86-64 kernel makes into KVM: its
 * start, and the guest pages a transport maps for a VM's driver
 * (vgpu-shm(4)). kvm.h, which includes this, is KVM's own.
 */
#ifndef _KVM_IFACE_H_
#define _KVM_IFACE_H_

#include "../lib/kint.h"

struct eventfd;
struct kvm_vm;

/* kvm.c */

/** Register /dev/kvm when a backend probes; at boot, once. */
void kvm_start(void);

/** The live VM one of whose ioeventfds signals `ev`, the VM that rings a
 * doorbell of a transport's (vgpu-shm(4)), with a reference that the caller
 * drops by `kvm_vm_put`, or NULL. */
struct kvm_vm *kvm_vm_by_eventfd(const struct eventfd *ev);

/** Drop a reference to `vm`, freeing it, its vCPUs, its slots and the
 * backend's share with the last one, as Linux's kvm_put_kvm. No vCPU is in
 * KVM_RUN once the last reference goes, since its descriptor holds one. May
 * sleep; not under a lock of the VM's, nor one that a change notice, an
 * irqfd's hangup or a map's `revoke` waits for. */
void kvm_vm_put(struct kvm_vm *vm);

/* gpamap.c: a guest's pages mapped into a program of the host. */

struct kvm_gpamap;

/* A run of guest-physical pages, as a guest's driver reports a buffer of
 * its own: the first page's address, page-aligned, and the pages. */
struct kvm_gpa_run {
    uint64_t gpa;
    uint64_t pages;
};

/**
 * Hold the frames behind `n` runs of `vm`'s guest-physical pages, in the
 * order the runs give, at most 2^31 - 1 pages in all: each page found
 * through the slot that holds it in the caller's memory, the VM's maker's,
 * as a RAM page that memory maps writable outside an I/O, guard or
 * memfd_secret region (`paging_user_ram_frames`), and held by a reference.
 *
 * The map is taken back, with one call of `revoke(owner)`, when the maker's
 * memory behind any of the pages changes or ends, when a slot over them moves
 * or goes, and when the VM ends. `kvm_gpamap_frame` answers 0 before
 * `revoke` is called, which stops every use of the frames and must not
 * sleep; it runs in the thread that made the change, on any processor, and
 * may come before this call returns, `*out` being set before it. The frames
 * stay held until `kvm_gpamap_free`, so that a use begun before the revoke
 * never reaches a frame reused since.
 *
 * The caller holds a reference to the VM, and no lock that `revoke` takes.
 * The slots stay as they are meanwhile (the VM's `slots_lock`), and a change
 * of the maker's pages that comes in between has them read again. May sleep.
 * 0 with the map in `*out`; -EINVAL for a run that is empty, not
 * page-aligned or past the guest-physical width, or for too many pages;
 * -EFAULT for a page in no slot, in a read-only one, not present, not
 * ordinary RAM or in a memfd_secret region, which cannot be shared, and
 * for every page once the maker's address space has ended; -ENOMEM.
 */
int kvm_gpamap_new(struct kvm_vm *vm, const struct kvm_gpa_run *runs, uint32_t n,
                   void (*revoke)(void *owner), void *owner, struct kvm_gpamap **out);

/** The frame of page `i` of `m`, or 0 past its end or once it is taken
 * back. */
uintptr_t kvm_gpamap_frame(const struct kvm_gpamap *m, uint64_t i);

/** Let go of `m`'s frames without its `revoke`, and free it: its owner's
 * call, once nothing uses the frames, whether or not the map was taken
 * back. It waits for a `revoke` that runs, so the caller holds no lock that
 * `revoke` takes, and is not `revoke`. NULL is ignored. Does not sleep. */
void kvm_gpamap_free(struct kvm_gpamap *m);

#endif /* _KVM_IFACE_H_ */
