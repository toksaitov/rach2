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
 * doorbell of a transport's (vgpu-shm(4)), or NULL. No reference is taken:
 * the answer holds until the big lock is let go. Under the big lock. */
struct kvm_vm *kvm_vm_by_eventfd(const struct eventfd *ev);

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
 * memfd_secret region (`paging_user_ram_frame`), and held by a reference.
 * The map is taken back, with a call of `revoke(owner)`, which must not
 * sleep and stops every new use of the frames, when the caller's memory
 * behind any of them changes or ends, when a slot over them moves or goes,
 * and when the VM ends; `kvm_gpamap_frame` then answers 0, and the frames
 * stay held until `kvm_gpamap_free`, so that a use begun before the revoke
 * never reaches a frame reused since. Under the big lock. The slots, the
 * walk of the maker's regions and tables and the registration on its
 * change notice run under the maker's regions' lock held to read, with
 * nothing between that sleeps, so that no change of the slots or of the
 * regions comes between them unheard; a lock that another thread holds to
 * write is waited for with the VM held and the big lock let go, and the
 * answer is then -EAGAIN, for the caller to look the VM up again and call
 * again. 0 with the map in `*out`; -EINVAL for a run that is empty, not
 * page-aligned or past the guest-physical width, or for too many pages;
 * -EFAULT for a page in no slot, in a read-only one, not present, not
 * ordinary RAM or in a memfd_secret region, which cannot be shared, and
 * for every page once the maker's address space has ended, which leaves no
 * range on its notice; -ENOMEM; -EAGAIN.
 */
int kvm_gpamap_new(struct kvm_vm *vm, const struct kvm_gpa_run *runs, uint32_t n,
                   void (*revoke)(void *owner), void *owner, struct kvm_gpamap **out);

/** The frame of page `i` of `m`, or 0 past its end or once it is taken
 * back. */
uintptr_t kvm_gpamap_frame(const struct kvm_gpamap *m, uint64_t i);

/** Let go of `m`'s frames without its `revoke`, and free it: its owner's
 * call, once nothing uses the frames, whether or not the map was taken
 * back. NULL is ignored. Under the big lock. */
void kvm_gpamap_free(struct kvm_gpamap *m);

#endif /* _KVM_IFACE_H_ */
