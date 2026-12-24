# hold.py TREE: holds in the windows of the races of KVM, VFIO, vhost-net, the
# change notice, the pins and FUSE's rings, for races.c and ring.c.
# prctl(0x52414346, 1, OFF, SPOT, 0) arms the caller and 6 the thread of the
# number after SPOT: its first visit of SPOT waits until two threads have said
# prctl(.., 11), and then until prctl(.., 3) or 1.2e9 cycles; prctl(.., 2) says
# 1 while it waits, 2 once let go, 3 once timed out, 4 when the two never came.
# 12 lets a remover go that waits for a hangup which cannot come; 14 says how
# often a call met a record that was freed under it, which it then leaves
# alone; 15 looks for the VM that has the eventfd OFF in its ioeventfds; 16
# makes a map of the first page of VM OFF, and 17 frees it; 18 is the frame
# behind the I/O address SPOT of container OFF; 19 has a MAP_DMA made with the
# container's lock end the dead mappings of files, as a fault or reclaim in it
# may. OFF undoes a protection for each bit; the comments below name them. Test
# only.
import sys
t=sys.argv[1]+'/rach2/sys/'
def within(f,start,pairs):
    s=open(t+f).read(); assert s.count(start)==1,(f,start,s.count(start)); i=s.index(start); j=s.index('\n}\n',i)+1; b=s[i:j]
    for a,c in pairs:
        assert b.count(a)==1,(f,start,b.count(a),a[:80])
        b=b.replace(a,c)
    open(t+f,'w').write(s[:i]+b+s[j:])
def header(f,*names):
    s=open(t+f).read(); i=s.index('#include "')
    for n in names:
        if '/'+n.split('/')[-1]+'"' not in s: s=s[:i]+'#include "%s"\n'%n+s[i:]
    open(t+f,'w').write(s)
def end(f,text):
    s=open(t+f).read(); open(t+f,'w').write(s+text)
s=open(t+'proc/process.h').read(); i=s.rindex('#endif')
open(t+'proc/process.h','w').write(s[:i]+'''extern volatile unsigned int race_off;
extern volatile int race_quit, race_reap;
extern void *volatile race_freed; /* the record last freed under a call */
void race_spot(int spot);
int race_is(unsigned int bit);
/* Whether `p` was freed while the caller stood at its spot, counted. */
int race_gone(const void *p);
long race_ctl(long cmd, long off, long spot, long nth);
long race_kvm(long cmd, long fd);
long race_vfio(long fd, long iova);

'''+s[i:])
header('proc/process.c','smp.h')
end('proc/process.c','''
volatile unsigned int race_off;
volatile int race_quit, race_reap;
void *volatile race_freed;
static volatile int race_at, race_pid, race_state, race_go;
static volatile unsigned int race_seen, race_bad;

static uint64_t race_tsc(void)
{
    uint32_t lo, hi;

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

int race_is(unsigned int bit)
{
    return (race_off & bit) && current_proc && (int)current_proc->pid == race_pid;
}

int race_gone(const void *p)
{
    if (!p || race_freed != p) {
        return 0;
    }
    __sync_fetch_and_add(&race_bad, 1);
    return 1;
}

static void race_pause(void)
{
    unsigned long flags;

    __asm__ volatile("pushf; pop %0" : "=r"(flags));
    if (!(flags & 0x200u)) {
        smp_service();
    }
    __asm__ volatile("pause");
}

void race_spot(int spot)
{
    uint64_t t0;

    if (race_at != spot || !current_proc || (int)current_proc->pid != race_pid) {
        return;
    }
    race_at = 0;
    t0 = race_tsc();
    race_state = 1;
    while (race_seen < 2) {
        if (race_tsc() - t0 > 30000000000ull) {
            race_state = 4;
            return;
        }
        race_pause();
    }
    t0 = race_tsc();
    while (!race_go && race_tsc() - t0 < 1200000000u) {
        race_pause();
    }
    race_state = race_go ? 2 : 3;
}

long race_ctl(long cmd, long off, long spot, long nth)
{
    if (cmd == 1 || cmd == 6) {
        race_at = 0;
        race_off = (unsigned int)off;
        race_go = 0;
        race_quit = 0;
        race_state = 0;
        race_seen = 0;
        race_bad = 0;
        race_freed = 0;
        race_pid = cmd == 1 ? (int)current_proc->pid : (int)nth;
        race_at = (int)spot;
    } else if (cmd == 3) {
        race_go = 1;
    } else if (cmd == 11) {
        __sync_fetch_and_add(&race_seen, 1);
    } else if (cmd == 12) {
        race_quit = 1;
    } else if (cmd == 14) {
        return (long)race_bad;
    } else if (cmd == 19) {
        race_reap = (int)off;
#if defined(__x86_64__)
    } else if (cmd >= 15 && cmd <= 17) {
        return race_kvm(cmd, off);
    } else if (cmd == 18) {
        return race_vfio(off, spot);
#endif
    }
    return race_state;
}
''')
within('syscall_proc.c','\nlong sys_prctl(isr_params_t *params)\n',[('    long rc;\n','    long rc;\n\n    if (SC_ARG(params, 0) == 0x52414346u) {\n        return race_ctl((long)SC_ARG(params, 1), (long)SC_ARG(params, 2), (long)SC_ARG(params, 3), (long)SC_ARG(params, 4));\n    }\n')])
for f in ('kvm/slots.c','kvm/kvm.c','kvm/vcpu.c','kvm/vfio.c','kvm/irq.c','kvm/hyperv.c','kvm/gpamap.c','vfio/config.c','vfio/container.c','vfio/group.c','vfio/pci.c','mm/notify.c','mm/pin.c','mm/mm.c'):
    header(f,'../proc/process.h')
for f in ('kvm/kvm.c','vfio/container.c'):
    header(f,'../fs/fd.h')
for f in ('network/driver/vhost_net.c','fs/fuse/uring.c'):
    header(f,'../../proc/process.h')
# KVM.
# 1: the slots' lock not taken by a change of a slot. Spot 1: no overlap found.
within('kvm/kvm.c','\nstatic int32_t vm_set_region(',[('    mutex_lock(&vm->slots_lock);\n    r = kvm','    if (!race_is(1)) {\n        mutex_lock(&vm->slots_lock);\n    }\n    r = kvm'),('    mutex_unlock(&vm->slots_lock);\n','    if (!race_is(1)) {\n        mutex_unlock(&vm->slots_lock);\n    }\n')])
within('kvm/slots.c','\nint32_t kvm_slots_set(',[('    return old ? slot_change(','    race_spot(1);\n    return old ? slot_change(')])
# 2: no second look for the id as a vCPU gets its place. Spot 2: before it.
within('kvm/vcpu.c','\nstatic int32_t vcpu_place(',[('    mutex_lock(&vm->lock);\n','    race_spot(2);\n    mutex_lock(&vm->lock);\n'),('if (!id_taken(vm, v->id)) {','if (race_is(2) || !id_taken(vm, v->id)) {')])
# 4: the VM's lock not taken as it gets its VFIO device. Spot 3: it has none.
within('kvm/vfio.c','\nint32_t kvm_vfio_create(',[('    mutex_lock(&vm->lock);\n    if (vm->vfio) {','    if (!race_is(4)) {\n        mutex_lock(&vm->lock);\n    }\n    if (vm->vfio) {'),('    vm->vfio = b;\n    mutex_unlock(&vm->lock);\n','    race_spot(3);\n    vm->vfio = b;\n    if (!race_is(4)) {\n        mutex_unlock(&vm->lock);\n    }\n')])
# 8: the irqfds' lock not taken by an assign. Spot 4: listed and not hooked.
within('kvm/irq.c','\nstatic int32_t irqfd(struct kvm_vm *vm, uintptr_t arg)\n',[('    mutex_lock(&iv->irqfds_lock);\n    err = irqfd_assign(vm, &a);\n    mutex_unlock(&iv->irqfds_lock);\n','    if (!race_is(8)) {\n        mutex_lock(&iv->irqfds_lock);\n    }\n    err = irqfd_assign(vm, &a);\n    if (!race_is(8)) {\n        mutex_unlock(&iv->irqfds_lock);\n    }\n')])
within('kvm/irq.c','\nstatic int32_t irqfd_assign(',[('    if (eventfd_hook_add(','    race_spot(4);\n    if (eventfd_hook_add(')])
# 16: the VM's end not waiting for an eventfd's last close. Spot 5: in the close.
within('kvm/irq.c','\nstatic int irqfd_remove(',[('        spin_unlock_irqrestore(&iv->chip, flags);\n        if (!hung) {\n','        spin_unlock_irqrestore(&iv->chip, flags);\n        if (race_quit) {\n            return 1; /* the record is left to the hook that is added later */\n        }\n        if (race_off & 16u) {\n            race_freed = f;\n            hung = 1;\n        }\n        if (!hung) {\n')])
within('kvm/irq.c','\nstatic void irqfd_hangup(',[('    struct kvm_vm *vm = f->vm;\n    uint32_t flags = kvm_chip_lock(vm);\n    int removing = f->removing;\n','    struct kvm_vm *vm;\n    uint32_t flags;\n    int removing;\n\n    race_spot(5);\n    if (race_gone(f)) {\n        return;\n    }\n    vm = f->vm;\n    flags = kvm_chip_lock(vm);\n    removing = f->removing;\n')])
# 32: a VM found with its last reference gone. Spot 6: gone, and still listed.
within('kvm/kvm.c','\nstruct kvm_vm *kvm_vm_by_eventfd(',[('&& ref_get_live(&vm->refs)','&& ((race_off & 32u) || ref_get_live(&vm->refs))')])
within('kvm/kvm.c','\nvoid kvm_vm_put(',[('    vm_unlist(vm);\n','    race_spot(6);\n    vm_unlist(vm);\n')])
end('kvm/kvm.c','''
long race_kvm(long cmd, long fd)
{
    static struct kvm_gpamap *map;
    struct kvm_gpa_run run = {0, 1};
    struct fd_entry *e = fd_get(current_proc->fds, (int)fd);
    struct eventfd *ev;
    struct kvm_vm *vm;
    int32_t err = 0;

    if (cmd == 15) {
        ev = eventfd_get((int)fd, &err);
        if (!ev) {
            return err;
        }
        vm = kvm_vm_by_eventfd(ev);
        eventfd_put(ev);
        if (vm && !(race_off & 32u)) {
            kvm_vm_put(vm);
        }
        return vm != NULL;
    }
    if (cmd == 16) {
        return e ? kvm_gpamap_new((struct kvm_vm *)e->priv, &run, 1, NULL, NULL, &map) : -EBADF;
    }
    kvm_gpamap_free(map);
    map = NULL;
    return 0;
}
''')
header('kvm/kvm.c','../io/eventfd.h')
# 128: a map freed while the call that takes it back runs. Spot 8: in the call.
within('kvm/gpamap.c','\nstatic void map_revoke(',[('    if (m->revoke) {\n','    race_spot(8);\n    if (race_gone(m)) {\n        return;\n    }\n    if (m->revoke) {\n')])
within('kvm/gpamap.c','\nvoid kvm_gpamap_free(',[('    } while (calls != 0);\n','    } while (calls != 0 && !(race_off & 128u));\n    if (calls != 0) {\n        race_freed = m;\n    }\n')])
# 256: the partition's lock not taken by a write of an MSR. Spot 9: the id read.
within('kvm/hyperv.c','\nstatic int hv_msr(',[('        mutex_lock(&h->lock);\n','        if (!race_is(256)) {\n            mutex_lock(&h->lock);\n        }\n'),('        mutex_unlock(&h->lock);\n','        if (!race_is(256)) {\n            mutex_unlock(&h->lock);\n        }\n')])
within('kvm/hyperv.c','\nstatic int pw_set(',[('        if ((data & HV_HYPERCALL_ENABLE) && hyper','        race_spot(9);\n        if ((data & HV_HYPERCALL_ENABLE) && hyper')])
# 512: a connection freed beside a hypercall. Spot 10: found by the hypercall.
within('kvm/hyperv.c','\nstatic int32_t conn_remove(',[('    kvm_srcu_synchronize(vm);\n','    if (race_off & 512u) {\n        race_freed = c;\n    } else {\n        kvm_srcu_synchronize(vm);\n    }\n')])
within('kvm/hyperv.c','\nstatic uint64_t hc_signal_event(',[('    if (c) {\n        eventfd_signal(c->ev);\n','    if (c) {\n        race_spot(10);\n    }\n    if (c && !race_gone(c)) {\n        eventfd_signal(c->ev);\n')])
# The change notice.
# 1024: a range off the list while a call for it runs. Spots 11 and 12: the call
# of a slot and of a pin.
within('mm/notify.c','\nvoid mmn_unregister(',[('    range_settle(r);\n','    range_settle(r);\n    if ((race_off & 1024u) && r->state != MMN_OFF) {\n        race_freed = r;\n        r->calls = 0;\n        range_settle(r);\n    }\n')])
within('mm/notify.c','\nstatic struct mmn_range *range_call(',[('    *flags = mm_ptl_lock(mm);\n','    *flags = mm_ptl_lock(mm);\n    if ((race_off & 1024u) && race_freed == r) {\n        return NULL;\n    }\n')])
within('kvm/slots.c','\nstatic void slot_invalidate(',[('    struct slot *s = (struct slot *)r->owner;\n\n','    struct slot *s = (struct slot *)r->owner;\n\n    race_spot(11);\n    if (race_gone(r)) {\n        return;\n    }\n')])
within('mm/pin.c','\nstatic void pin_invalidate(',[('    if (taken) {\n        return;\n    }\n','    if (taken) {\n        return;\n    }\n    race_spot(12);\n    if (race_gone(r)) {\n        return;\n    }\n')])
# VFIO.
# 2048: pages mapped that were taken back. Spot 13: before a run is mapped.
within('vfio/container.c','\nstatic int dma_map_pages(',[('        flags = spin_lock_irqsave(&dma->lock);\n        gone = dma->gone;\n','        race_spot(13);\n        flags = spin_lock_irqsave(&dma->lock);\n        gone = dma->gone && !(race_off & 2048u);\n')])
end('vfio/container.c','''
long race_vfio(long fd, long iova)
{
    const struct fd_entry *e = fd_get(current_proc->fds, (int)fd);

    return (long)iommu_iova_to_phys(((struct vfio_container *)e->priv)->domain, (uint64_t)iova);
}
''')
# 4096: a fault that asks for a BAR's page without the lock of its decoding.
# Spot 14: the pages taken, and decoding still on.
within('vfio/config.c','\nstatic void command_write8(',[('            vfio_device_zap(d);\n','            vfio_device_zap(d);\n            race_spot(14);\n')])
within('vfio/pci.c','\nstatic int bar_page(',[('    down_read(&d->memory_lock);\n','    if (!(race_off & 4096u)) {\n        down_read(&d->memory_lock);\n    }\n'),('    up_read(&d->memory_lock);\n','    if (!(race_off & 4096u)) {\n        up_read(&d->memory_lock);\n    }\n')])
# 8192: the command word changed without the lock of the line's handler. Spot
# 15: the word read and not written. A mask of the handler's that is lost is
# counted and put back, or the line would interrupt for ever.
within('vfio/config.c','\nuint16_t vfio_command_change(',[('    uint32_t flags = spin_lock_irqsave(&d->irqlock);\n','    uint32_t flags = race_is(8192) ? 0 : spin_lock_irqsave(&d->irqlock);\n    int masked = d->intx_masked;\n'),('    pci_write_config16(DEV(d), PCI_COMMAND,\n                       vfio_config_command(d, (uint16_t)((cmd & ~(unsigned int)clear) | set)));\n    spin_unlock_irqrestore(&d->irqlock, flags);\n','    if (race_is(8192)) {\n        uint16_t word = vfio_config_command(d, (uint16_t)((cmd & ~(unsigned int)clear) | set));\n\n        race_spot(15);\n        pci_write_config16(DEV(d), PCI_COMMAND, word);\n        if (d->intx_masked && !masked && !(word & 0x400u)) {\n            race_freed = d;\n            (void)race_gone(d);\n            pci_write_config16(DEV(d), PCI_COMMAND, vfio_config_command(d, word));\n        }\n        return cmd;\n    }\n    race_spot(15);\n    pci_write_config16(DEV(d), PCI_COMMAND,\n                       vfio_config_command(d, (uint16_t)((cmd & ~(unsigned int)clear) | set)));\n    spin_unlock_irqrestore(&d->irqlock, flags);\n')])
# 16384: a device's last close without the locks of its opens. Spot 16: in the
# release.
within('vfio/pci.c','\nstatic void device_put(',[('    mutex_lock(&g->lock);\n    mutex_lock(&d->open_lock);\n','    if (!race_is(16384)) {\n        mutex_lock(&g->lock);\n        mutex_lock(&d->open_lock);\n    }\n'),('    mutex_unlock(&d->open_lock);\n','    if (!race_is(16384)) {\n        mutex_unlock(&d->open_lock);\n    }\n'),('    mutex_unlock(&g->lock);\n','    if (!race_is(16384)) {\n        mutex_unlock(&g->lock);\n    }\n')])
within('vfio/pci.c','\nstatic void device_release(struct vfio_device *d)\n{',[('    vfio_container_audit(','    race_spot(16);\n    vfio_container_audit(')])
# 32768: a container freed by the close that finds no group in it, whatever a
# group that leaves it still does. Spot 17: the group out, the lock held.
within('vfio/container.c','\nvoid vfio_container_detach(',[('    mutex_unlock(&c->lock);\n    container_put(c);\n','    race_spot(17);\n    (void)race_gone(c);\n    mutex_unlock(&c->lock);\n    container_put(c);\n')])
within('vfio/container.c','\nstatic void container_close(fd_entry_t *e)\n{',[('    if (c != NULL) {\n','    if (c != NULL && (race_off & 32768u)) {\n        if (c->groups == NULL) {\n            race_freed = c;\n        }\n        return;\n    }\n    if (c != NULL) {\n')])
# 65536: the last mapping of a BAR releases the device where it ends. Spot 18:
# the mapping dead, and not yet ended; MAP_DMA then ends it, under its lock.
within('vfio/pci.c','\nstatic void bar_put(',[('    if (!ref_put_unless_last(&d->refs)) {\n','    if (race_off & 65536u) {\n        device_put(d);\n        return;\n    }\n    if (!ref_put_unless_last(&d->refs)) {\n')])
within('mm/mm.c','\nvoid mm_reap(void)\n',[('    while ((f = vm','    race_spot(18);\n    while ((f = vm')])
within('vfio/container.c','\nstatic int32_t map_check(',[('    if (c->iommu_type == 0) {\n','    if (race_reap) {\n        mm_reap();\n    }\n    if (c->iommu_type == 0) {\n')])
# 131072: a driver taken without the lock of the opens. Spot 19: it is closed.
within('vfio/group.c','\nint vfio_unbind(',[('    mutex_lock(&d->open_lock);\n    busy = d->refs != 0;\n','    if (!race_is(131072)) {\n        mutex_lock(&d->open_lock);\n    }\n    busy = d->refs != 0;\n    race_spot(19);\n'),('    mutex_unlock(&d->open_lock);\n','    if (!race_is(131072)) {\n        mutex_unlock(&d->open_lock);\n    }\n')])
# 262144: a name written without its lock. Spot 20: before its end is.
within('vfio/group.c','\nstatic int32_t store_override(',[('    flags = spin_lock_irqsave(&override_lock);\n','    flags = race_is(262144) ? 0 : spin_lock_irqsave(&override_lock);\n'),("    d->override[n] = '\\0';\n    spin_unlock_irqrestore(&override_lock, flags);\n","    race_spot(20);\n    d->override[n] = '\\0';\n    if (!race_is(262144)) {\n        spin_unlock_irqrestore(&override_lock, flags);\n    }\n")])
# 524288: a tap that went while vhost-net took it. Spot 21: the tap has it.
within('network/driver/vhost_net.c','\nstatic int32_t vn_set_backend(',[('    if (!n->has_tapfile) {\n','    race_spot(21);\n    if (!n->has_tapfile) {\n'),('    if (n->tap_gone) {\n','    if (n->tap_gone && !(race_off & 524288u)) {\n')])
# 1048576: a ring's buffer copied to without its lock. Spot 22: not revoked.
within('fs/fuse/uring.c','\nstatic void buffer_copy(',[('            spin_unlock_irqrestore(&buf->entry->lock, irq);\n            if (dest) {\n','            if (!race_is(1048576)) {\n                spin_unlock_irqrestore(&buf->entry->lock, irq);\n            }\n            if (dest) {\n'),('        irq = spin_lock_irqsave(&buf->entry->lock);\n','        irq = race_is(1048576) ? 0 : spin_lock_irqsave(&buf->entry->lock);\n'),('        base = kmap_cpu(','        if (!dest && source) {\n            race_spot(22);\n        }\n        if (race_gone(buf->pin)) {\n            return;\n        }\n        base = kmap_cpu('),('        kunmap_cpu(base, flags);\n        spin_unlock_irqrestore(&buf->entry->lock, irq);\n','        kunmap_cpu(base, flags);\n        if (!race_is(1048576)) {\n            spin_unlock_irqrestore(&buf->entry->lock, irq);\n        }\n')])
within('mm/pin.c','\nstatic void pin_drop(',[('    for (i = 0; i < pin->count; i++) {\n','    if (race_off & 1048576u) {\n        race_freed = pin;\n    }\n    for (i = 0; i < pin->count; i++) {\n')])
# 4194304: a function given to i915 without the lock of the binds. Spot 23: no
# driver has it.
header('drm/i915/i915_handoff.c','../../proc/process.h')
within('drm/i915/i915_handoff.c','\nstatic int32_t store_bind(',[('    pci_rescan_lock();\n','    if (!race_is(4194304)) {\n        pci_rescan_lock();\n    }\n'),('        err = handoff_bring_up(&pdev);\n','        race_spot(23);\n        err = handoff_bring_up(&pdev);\n'),('    pci_rescan_unlock();\n','    if (!race_is(4194304)) {\n        pci_rescan_unlock();\n    }\n')])
