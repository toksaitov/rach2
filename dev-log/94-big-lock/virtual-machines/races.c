/*
 * races: each race of KVM, VFIO, vhost-net, the change notice and the pins,
 * forced once with its protection off and once with it, on a kernel with the
 * holds of hold.py; then guests whose program is killed while they run.
 *
 * Run as init by guest.py. On x86-64 the machine has three EDU devices, at
 * 0000:00:07.0 to 09.0; the races that leave a device's counts wrong without
 * their protection have the second and the third, and the one that stops the
 * kernel without it comes last, after the sums. With
 * rach2.i915fake on the kernel's line only the race of two drivers' binds is
 * forced. i686 has neither KVM nor VFIO, and forces the rest. Powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define _KINT_H_
#include "io/uring/abi.h"
#include "kvm/kvm_abi.h"
#include "vfio/vfio_abi.h"

#define PAGE 4096u
#define ALL  (64 * PAGE)

static volatile int done, ready, over, held_done, counted;
static int stuck, wrongs[2], met, unmet;
static int race_off, race_spot, race_other; /* `race_other`: the held call arms */
static long ra, rb;                         /* the answers of the two */

static long ctl(int cmd, long off, long spot, long nth)
{
    return prctl(0x52414346, cmd, off, spot, nth);
}

static void ms(int n)
{
    struct timespec t = {n / 1000, n % 1000 * 1000000L};

    nanosleep(&t, NULL);
}

/* Keep the caller on processor `cpu`, so that none waits for another's. */
static void on(int cpu)
{
    cpu_set_t set;

    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof(set), &set);
}

static void need(int ok, const char *what)
{
    if (!ok) {
        printf("races: cannot go on: %s: %s\n", what, strerror(errno));
        fflush(stdout);
        reboot(RB_POWER_OFF);
    }
}

/* What a call answered, or its errno below 0. */
static long got(long r)
{
    return r < 0 ? -errno : r;
}

static void *rival_main(void *arg)
{
    on(1);
    ready = 1;
    while (ctl(2, 0, 0, 0) != 1) {
        if (over) {
            return NULL;
        }
    }
    ctl(11, 0, 0, 0);
    while (!counted && !over) { /* an interrupt it raises may stop the other */
    }
    ((void (*)(void))(uintptr_t)arg)();
    done = 1;
    return NULL;
}

static void *held_main(void *arg)
{
    on(2);
    if (!race_other) {
        ctl(1, race_off, race_spot, 0);
    }
    ((void (*)(void))(uintptr_t)arg)();
    held_done = 1;
    return NULL;
}

/* Run `held`, stopped at `spot`, and `rival` once it stands there: 1 when the
 * rival's calls ended before the held one went on, 0 when they waited, -1 when
 * the held call never came to the spot. `stuck` says that the rival had not
 * ended a second after the held call had, and it is left so when nothing
 * lets it go. */
static int meet(int off, int spot, void (*held)(void), void (*rival)(void))
{
    pthread_t a, b;
    int early = 0, i;

    on(0);
    done = ready = over = held_done = counted = stuck = 0;
    ra = rb = 0;
    race_off = off;
    race_spot = spot;
    ctl(1, off, 0, 0);
    fflush(stdout);
    pthread_create(&b, NULL, rival_main, (void *)(uintptr_t)rival);
    while (!ready) {
        ms(1);
    }
    pthread_create(&a, NULL, held_main, (void *)(uintptr_t)held);
    while (ctl(2, 0, 0, 0) != 1) {
        if (held_done && ctl(2, 0, 0, 0) != 1) {
            printf("races: unmet: the hold is in state %ld\n", ctl(2, 0, 0, 0));
            over = 1;
            pthread_join(a, NULL);
            pthread_join(b, NULL);
            return -1;
        }
    }
    ctl(11, 0, 0, 0);
    counted = 1;
    while (ctl(2, 0, 0, 0) == 1 && !early) {
        early = done && ctl(2, 0, 0, 0) == 1; /* the first look may be old */
    }
    ctl(3, 0, 0, 0);
    pthread_join(a, NULL);
    for (i = 0; i < 1000 && !done; i++) {
        ms(1);
    }
    if (!done) {
        stuck = 1;
        ctl(12, 0, 0, 0);
        for (i = 0; i < 500 && !done; i++) {
            ms(1);
        }
    }
    if (done) {
        pthread_join(b, NULL);
    }
    return early;
}

static void verdict(const char *what, int off, int early, int wrong, const char *text)
{
    printf("races: %-34s protection %-3s the other %-8s %-5s %s\n", what, off ? "off" : "on",
           early < 0 ? "-" : early ? "went on" : "waited",
           early < 0 ? "UNMET" : wrong ? "WRONG" : "right", text);
    fflush(stdout);
    early < 0 ? unmet++ : met++;
    wrongs[off != 0] += early >= 0 && wrong;
}

/* The verdict of a race whose fault is a record used after it was freed. */
static void freed(const char *what, int off, int early)
{
    char text[80];
    long bad = ctl(14, 0, 0, 0);

    snprintf(text, sizeof(text), bad ? "the record was freed under the call (%ld)" : "no record freed in use",
             bad);
    verdict(what, off, early, bad != 0, text);
}

static void sums(void)
{
    printf("races: %d met, %d unmet; %d wrong with the protection, %d without\n", met, unmet,
           wrongs[0], wrongs[1]);
    fflush(stdout);
}

static char *pages(size_t size)
{
    char *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    need(p != MAP_FAILED, "pages");
    memset(p, 1, size);
    return p;
}

/* ---- The pins of io_uring's buffers ---- */

static char *mem;
static int ring;

static void unmap_mem(void) { ra = got(munmap(mem, ALL)); }
static void unregister(void) { rb = got(syscall(427, ring, URING_UNREGISTER_BUFFERS, NULL, 0)); }

static void race_pin(int off)
{
    struct uring_params p;
    struct { void *base; size_t len; } vec;

    memset(&p, 0, sizeof(p));
    mem = pages(ALL);
    vec.base = mem;
    vec.len = ALL;
    ring = (int)syscall(425, 4, &p);
    need(ring >= 0 && syscall(427, ring, URING_REGISTER_BUFFERS, &vec, 1) == 0, "io_uring buffers");
    freed("a pin dropped in its notice", off, meet(off, 12, unmap_mem, unregister));
    close(ring);
}

/* ---- vhost-net ---- */

struct vring_state { unsigned index, num; };
struct vring_addr { unsigned index, flags; uint64_t desc, used, avail, log; };
struct vhost_memory { unsigned n, pad; struct { uint64_t gpa, size, uaddr, flags; } r[1]; };
struct vring_file { unsigned index; int fd; };
#define VHOST_SET_FEATURES    _IOW(0xAF, 0x00, uint64_t)
#define VHOST_SET_OWNER       _IO(0xAF, 0x01)
#define VHOST_SET_MEM_TABLE   0x4008AF03u
#define VHOST_SET_VRING_NUM   _IOW(0xAF, 0x10, struct vring_state)
#define VHOST_SET_VRING_ADDR  _IOW(0xAF, 0x11, struct vring_addr)
#define VHOST_NET_SET_BACKEND _IOW(0xAF, 0x30, struct vring_file)
#define TUNSETIFF             0x400454ca
#define TUNGETIFF             0x800454d2

static int net, tap, space;

static void set_backend(void)
{
    struct vring_file f = {0, tap};

    ra = got(ioctl(net, VHOST_NET_SET_BACKEND, &f));
}

/* End the tap's network namespace, which no thread is in, and see it gone. */
static void end_space(void)
{
    struct ifreq r;

    close(space);
    while (ioctl(tap, TUNGETIFF, &r) == 0) {
        ms(1);
    }
    rb = -errno;
}

static void race_tap(int off)
{
    struct vhost_memory m;
    struct vring_state n = {0, 16};
    struct vring_addr at;
    struct ifreq r;
    char text[80];
    uint64_t features = 1ull << 32;
    int home = open("/proc/self/ns/net", O_RDONLY), early;

    mem = pages(ALL);
    need(unshare(CLONE_NEWNET) == 0, "a network namespace");
    tap = open("/dev/net/tun", O_RDWR);
    memset(&r, 0, sizeof(r));
    strcpy(r.ifr_name, "tapr");
    r.ifr_flags = 0x5002; /* IFF_TAP | IFF_NO_PI | IFF_VNET_HDR */
    need(ioctl(tap, TUNSETIFF, &r) == 0, "a tap");
    space = open("/proc/self/ns/net", O_RDONLY);
    need(setns(home, CLONE_NEWNET) == 0, "the first namespace");
    close(home);
    net = open("/dev/vhost-net", O_RDWR);
    memset(&m, 0, sizeof(m));
    m.n = 1;
    m.r[0].size = ALL;
    m.r[0].uaddr = (uintptr_t)mem;
    memset(mem, 0, ALL);
    memset(&at, 0, sizeof(at));
    at.desc = (uintptr_t)mem;
    at.avail = (uintptr_t)mem + PAGE;
    at.used = (uintptr_t)mem + 2 * PAGE;
    need(net >= 0 && ioctl(net, VHOST_SET_OWNER, 0) == 0 &&
             ioctl(net, VHOST_SET_FEATURES, &features) == 0 &&
             ioctl(net, VHOST_SET_MEM_TABLE, &m) == 0 && ioctl(net, VHOST_SET_VRING_NUM, &n) == 0 &&
             ioctl(net, VHOST_SET_VRING_ADDR, &at) == 0,
         "vhost-net's ring");
    early = meet(off, 21, set_backend, end_space);
    snprintf(text, sizeof(text), "SET_BACKEND answers %ld, the tap %ld", ra, rb);
    verdict("a tap gone as vhost-net takes it", off, early, ra == 0, text);
    close(net);
    close(tap);
    munmap(mem, ALL);
}

#if defined(__x86_64__)
/* ---- KVM ---- */

static int vm, vcpus[2], ev;

static int new_vm(void)
{
    int kvm = open("/dev/kvm", O_RDWR), fd = ioctl(kvm, KVM_CREATE_VM, 0);

    need(fd >= 0, "a VM");
    close(kvm);
    return fd;
}

static long slot(int fd, unsigned id, uint64_t gpa, uint64_t size, char *at)
{
    struct kvm_userspace_memory_region r = {id, 0, gpa, size, (uintptr_t)at};

    return got(ioctl(fd, KVM_SET_USER_MEMORY_REGION, &r));
}

static void slot_a(void) { ra = slot(vm, 0, 0, 16 * PAGE, mem); }
static void slot_b(void) { rb = slot(vm, 1, 8 * PAGE, 16 * PAGE, mem + 16 * PAGE); }

static void race_slots(int off)
{
    char text[80];
    int early;

    vm = new_vm();
    early = meet(off, 1, slot_a, slot_b);
    snprintf(text, sizeof(text), "two slots over one page answer %ld and %ld", ra, rb);
    verdict("two slots at once", off, early, ra == 0 && rb == 0, text);
    close(vm);
}

static void vcpu_a(void) { ra = got(ioctl(vm, KVM_CREATE_VCPU, 0)); }
static void vcpu_b(void) { rb = got(ioctl(vm, KVM_CREATE_VCPU, 0)); }

static void race_vcpus(int off)
{
    char text[80];
    int early;

    vm = new_vm();
    early = meet(off, 2, vcpu_a, vcpu_b);
    snprintf(text, sizeof(text), "vCPU 0 made twice answers %ld and %ld", ra, rb);
    verdict("two vCPUs of one id", off, early, ra >= 0 && rb >= 0, text);
    if (ra >= 0) {
        close((int)ra);
    }
    if (rb >= 0) {
        close((int)rb);
    }
    close(vm);
}

static long new_bridge(void)
{
    struct kvm_create_device d = {KVM_DEV_TYPE_VFIO, 0, 0};

    return ioctl(vm, KVM_CREATE_DEVICE, &d) == 0 ? (long)d.fd : -errno;
}

static void bridge_a(void) { ra = new_bridge(); }
static void bridge_b(void) { rb = new_bridge(); }

static void race_bridges(int off)
{
    char text[80];
    int early;

    vm = new_vm();
    early = meet(off, 3, bridge_a, bridge_b);
    snprintf(text, sizeof(text), "the VM's VFIO device made twice answers %ld and %ld", ra, rb);
    verdict("two VFIO devices of one VM", off, early, ra >= 0 && rb >= 0, text);
    if (ra >= 0) {
        close((int)ra);
    }
    if (rb >= 0) {
        close((int)rb);
    }
    close(vm);
}

static long irqfd(unsigned flags)
{
    struct kvm_irqfd f;

    memset(&f, 0, sizeof(f));
    f.fd = (unsigned)ev;
    f.gsi = 5;
    f.flags = flags;
    return got(ioctl(vm, KVM_IRQFD, &f));
}

static void assign(void) { ra = irqfd(0); }
static void deassign(void) { rb = irqfd(KVM_IRQFD_FLAG_DEASSIGN); }
static void close_ev(void) { ra = got(close(ev)); }
static void close_vm(void) { rb = got(close(vm)); }

static void vm_with_chips(void)
{
    vm = new_vm();
    ev = eventfd(0, EFD_NONBLOCK);
    need(ioctl(vm, KVM_CREATE_IRQCHIP, 0) == 0, "the interrupt controllers");
}

static void race_irqfd(int off)
{
    int early;

    vm_with_chips();
    early = meet(off, 4, assign, deassign);
    verdict("an irqfd removed as it is made", off, early, stuck,
            stuck ? "the removal waits for ever" : "the removal ended");
    close(ev);
    close(vm);
}

static void race_hangup(int off)
{
    vm_with_chips();
    need(irqfd(0) == 0, "an irqfd");
    freed("an eventfd's end and its VM's", off, meet(off, 5, close_ev, close_vm));
}

static void close_vm_a(void) { ra = got(close(vm)); }
static void look(void) { rb = ctl(15, ev, 0, 0); }

static void race_look(int off)
{
    struct kvm_ioeventfd e;
    int early;

    vm = new_vm();
    ev = eventfd(0, EFD_NONBLOCK);
    memset(&e, 0, sizeof(e));
    e.addr = 0x10000;
    e.len = 4;
    e.fd = ev;
    need(ioctl(vm, KVM_IOEVENTFD, &e) == 0, "an ioeventfd");
    early = meet(off, 6, close_vm_a, look);
    verdict("a VM looked up at its end", off, early, rb == 1,
            rb == 1 ? "a VM without a holder is found" : "no VM is found");
    close(ev);
}

static void slot_gone_a(void) { ra = slot(vm, 0, 0, 0, mem); }
static void slot_gone_b(void) { rb = slot(vm, 0, 0, 0, mem); }
static void free_map(void) { rb = ctl(17, 0, 0, 0); }

static void race_map(int off)
{
    vm = new_vm();
    need(slot(vm, 0, 0, ALL, mem) == 0 && ctl(16, vm, 0, 0) == 0, "a map of the guest's page");
    freed("a map freed as its slot goes", off, meet(off, 8, slot_gone_a, free_map));
    close(vm);
}

static long msr(int fd, int write, unsigned index, uint64_t *value)
{
    struct { struct kvm_msrs head; struct kvm_msr_entry one; } m;
    long r;

    memset(&m, 0, sizeof(m));
    m.head.nmsrs = 1;
    m.one.index = index;
    m.one.data = *value;
    r = got(ioctl(fd, write ? KVM_SET_MSRS : KVM_GET_MSRS, &m));
    *value = m.one.data;
    return r;
}

static void enable_calls(void)
{
    uint64_t v = PAGE | 1u;

    ra = msr(vcpus[0], 1, 0x40000001u, &v);
}

static void clear_id(void)
{
    uint64_t v = 0;

    rb = msr(vcpus[1], 1, 0x40000000u, &v);
}

static void two_vcpus(void)
{
    uint64_t id = 1;

    vm = new_vm();
    need(slot(vm, 0, 0, ALL, mem) == 0, "a slot");
    vcpus[0] = ioctl(vm, KVM_CREATE_VCPU, 0);
    vcpus[1] = ioctl(vm, KVM_CREATE_VCPU, 1);
    need(vcpus[0] >= 0 && vcpus[1] >= 0 && msr(vcpus[0], 1, 0x40000000u, &id) == 1, "two vCPUs");
}

static void end_vcpus(void)
{
    close(vcpus[0]);
    close(vcpus[1]);
    close(vm);
}

static void race_msrs(int off)
{
    uint64_t id = 9, call = 9;
    char text[80];
    int early;

    two_vcpus();
    early = meet(off, 9, enable_calls, clear_id);
    msr(vcpus[0], 0, 0x40000000u, &id);
    msr(vcpus[0], 0, 0x40000001u, &call);
    snprintf(text, sizeof(text), "the guest's id is %llu and hypercalls are %s",
             (unsigned long long)id, call & 1 ? "on" : "off");
    verdict("two vCPUs write Hyper-V's MSRs", off, early, id == 0 && (call & 1), text);
    end_vcpus();
}

/* Set `fd` to run from address `at` of the guest in flat 32-bit mode. */
static void flat(int fd, uint64_t at, uint64_t eax, uint64_t ecx)
{
    struct kvm_sregs s;
    struct kvm_regs r;
    struct kvm_segment code = {0, 0xFFFFFFFFu, 8, 11, 1, 0, 1, 1, 0, 1, 0, 0, 0}, data;

    need(ioctl(fd, KVM_GET_SREGS, &s) == 0, "the vCPU's registers");
    data = code;
    data.type = 3;
    data.selector = 16;
    s.cs = code;
    s.ds = s.es = s.fs = s.gs = s.ss = data;
    s.cr0 |= 1;
    memset(&r, 0, sizeof(r));
    r.rip = at;
    r.rflags = 2;
    r.rax = eax;
    r.rcx = ecx;
    r.rsp = 8 * PAGE;
    need(ioctl(fd, KVM_SET_SREGS, &s) == 0 && ioctl(fd, KVM_SET_REGS, &r) == 0, "the vCPU's state");
}

static void run_vcpu(void) { ra = got(ioctl(vcpus[0], KVM_RUN, 0)); }

static long connection(unsigned flags)
{
    struct kvm_hyperv_eventfd c;

    memset(&c, 0, sizeof(c));
    c.conn_id = 1;
    c.fd = ev;
    c.flags = flags;
    return got(ioctl(vm, KVM_HYPERV_EVENTFD, &c));
}

static void disconnect(void) { rb = connection(KVM_HYPERV_EVENTFD_DEASSIGN); }

static void race_signal(int off)
{
    struct { struct kvm_cpuid2 head; struct kvm_cpuid_entry2 e[2]; } c;

    two_vcpus();
    ev = eventfd(0, EFD_NONBLOCK);
    memset(&c, 0, sizeof(c));
    c.head.nent = 2;
    c.e[0].function = 0x40000000u;
    c.e[0].eax = 0x40000001u;
    c.e[1].function = 0x40000001u;
    c.e[1].eax = 0x31237648u; /* Hv#1 */
    enable_calls();
    need(ra == 1 && ioctl(vcpus[0], KVM_SET_CPUID2, &c) == 0 && connection(0) == 0, "a connection");
    memcpy(mem, mem + PAGE, 3); /* the hypercall page's instruction, then hlt */
    mem[3] = (char)0xF4;
    flat(vcpus[0], 0, 0x5Du | 1u << 16, 1);
    freed("a hypercall's connection removed", off, meet(off, 10, run_vcpu, disconnect));
    close(ev);
    end_vcpus();
}

static void drop_mem(void) { ra = got(madvise(mem, 16 * PAGE, MADV_DONTNEED)); }

static void race_notice(int off)
{
    vm = new_vm();
    need(slot(vm, 0, 0, ALL, mem) == 0, "a slot");
    freed("a slot deleted in its notice", off, meet(off, 11, drop_mem, slot_gone_b));
    close(vm);
}

struct told { volatile int vm, ready, go, pid; };
static struct told *told;

static void let_child_end(void)
{
    int st;

    ctl(6, race_off, race_spot, told->pid);
    told->go = 1;
    waitpid(told->pid, &st, 0);
}

static void close_told(void) { rb = got(close(told->vm)); }

/* A VM's maker ends while another process, which shares its descriptors,
 * closes the VM for the last time. */
static void race_exit(int off)
{
    int early;
    long pid;

    memset(told, 0, sizeof(*told));
    pid = syscall(SYS_clone, CLONE_FILES | SIGCHLD, 0, 0, 0, 0);
    if (pid == 0) {
        on(2);
        told->vm = new_vm();
        need(slot(told->vm, 0, 0, ALL, mem) == 0, "a slot");
        told->ready = 1;
        while (!told->go) {
        }
        syscall(SYS_exit_group, 0);
    }
    while (!told->ready) {
        ms(1);
    }
    told->pid = (int)pid;
    race_other = 1;
    early = meet(off, 11, let_child_end, close_told);
    race_other = 0;
    freed("a VM's end beside its memory's", off, early);
}

/* ---- VFIO ---- */

struct dev {
    int container, group, fd;
    char bdf[16];
    volatile uint32_t *bar;
};
static struct dev d;

static long put(const char *path, const char *what)
{
    int fd = open(path, O_WRONLY);
    long r = got(write(fd, what, strlen(what)));

    close(fd);
    return r;
}

static void path_of(char *path, const char *bdf, const char *file)
{
    snprintf(path, 96, "/sys/bus/pci/devices/%s/%s", bdf, file);
}

static long get_fd(void) { return got(ioctl(d.group, VFIO_GROUP_GET_DEVICE_FD, d.bdf)); }

static void command(int off, uint16_t v)
{
    ra = got(pwrite(d.fd, (char *)&v, 1, ((off_t)7 << 40) + off));
}

/* Take EDU `n` for vfio-pci, in a container, with its registers mapped. */
static void take(int n)
{
    char path[96], link[96] = "";

    snprintf(d.bdf, sizeof(d.bdf), "0000:00:0%d.0", n);
    path_of(path, d.bdf, "driver_override");
    put(path, "vfio-pci");
    put("/sys/bus/pci/drivers/vfio-pci/bind", d.bdf);
    path_of(path, d.bdf, "iommu_group");
    need(readlink(path, link, sizeof(link) - 1) > 0, "the group");
    snprintf(path, sizeof(path), "/dev/vfio/%s", strrchr(link, '/') ? strrchr(link, '/') + 1 : "");
    d.container = open("/dev/vfio/vfio", O_RDWR);
    d.group = open(path, O_RDWR);
    need(ioctl(d.group, VFIO_GROUP_SET_CONTAINER, &d.container) == 0 &&
             ioctl(d.container, VFIO_SET_IOMMU, VFIO_TYPE1v2_IOMMU) == 0,
         "the container");
    d.fd = (int)get_fd();
    command(4, 6);
    d.bar = mmap(NULL, 0x100000, PROT_READ | PROT_WRITE, MAP_SHARED, d.fd, 0);
    need(d.fd >= 0 && d.bar != MAP_FAILED && (d.bar[0] & 0xffff) == 0xed, d.bdf);
}

static void give(void)
{
    munmap((void *)d.bar, 0x100000);
    close(d.fd);
    close(d.group);
    close(d.container);
}

static long map_dma(char *at)
{
    struct vfio_iommu_type1_dma_map m;

    memset(&m, 0, sizeof(m));
    m.argsz = sizeof(m);
    m.flags = VFIO_DMA_MAP_FLAG_READ | VFIO_DMA_MAP_FLAG_WRITE;
    m.vaddr = (uintptr_t)at;
    m.iova = 0x1000000;
    m.size = ALL;
    return got(ioctl(d.container, VFIO_IOMMU_MAP_DMA, &m));
}

static char *lent;

static void lend(void) { ra = map_dma(lent); }
static void unmap_lent(void) { rb = got(munmap(lent, ALL)); }

static void race_dma(int off)
{
    char text[80];
    long frame;
    int early;

    take(7);
    lent = pages(ALL);
    early = meet(off, 13, lend, unmap_lent);
    frame = ctl(18, d.container, 0x1000000, 0);
    snprintf(text, sizeof(text), "MAP_DMA answers %ld, and the device reaches %s", ra,
             frame != -1 ? "a freed frame" : "nothing");
    verdict("memory unmapped as it is lent", off, early, frame != -1, text);
    give();
}

static __thread sigjmp_buf out;

static void bus_error(int sig) { siglongjmp(out, sig); }

/* The BAR's first word, or -1 when the access gets SIGBUS. */
static long touch(void)
{
    if (sigsetjmp(out, 1)) {
        return -1;
    }
    return (long)d.bar[0];
}

static void memory_off(void) { command(4, 4); }
static void touch_bar(void) { rb = touch(); }

static void race_bar(int off)
{
    char text[80];
    long after;
    int early;

    take(7);
    early = meet(off, 14, memory_off, touch_bar);
    after = touch();
    snprintf(text, sizeof(text), after < 0 ? "an access after it gets SIGBUS" : "an access after it reads 0x%lx",
             after);
    verdict("a BAR touched as it goes off", off, early, after >= 0, text);
    give();
}

static void same_command(void) { command(4, 6); }

static void interrupt(void)
{
    struct pollfd p = {ev, POLLIN, 0};

    d.bar[0x60 / 4] = 1;
    rb = poll(&p, 1, 3000);
    d.bar[0x64 / 4] = 1;
}

static void race_line(int off)
{
    struct { struct vfio_irq_set head; int fd; } s;
    char text[80];
    long lost;
    int early;

    take(7);
    ev = eventfd(0, EFD_NONBLOCK);
    memset(&s, 0, sizeof(s));
    s.head.argsz = sizeof(s);
    s.head.flags = VFIO_IRQ_SET_DATA_EVENTFD | VFIO_IRQ_SET_ACTION_TRIGGER;
    s.head.index = VFIO_PCI_INTX_IRQ_INDEX;
    s.head.count = 1;
    s.fd = ev;
    need(ioctl(d.fd, VFIO_DEVICE_SET_IRQS, &s) == 0, "the line's eventfd");
    early = meet(off, 15, same_command, interrupt);
    lost = ctl(14, 0, 0, 0);
    snprintf(text, sizeof(text), "%s, the mask %s", rb == 1 ? "an interrupt" : "no interrupt",
             lost ? "undone" : "kept");
    verdict("the line masked in a write", off, early, lost != 0 || rb != 1, text);
    close(ev);
    give();
}

static unsigned long count(const char *name)
{
    FILE *f = fopen("/proc/stat", "r");
    char line[256], key[80];
    unsigned long v = 0, n;

    while (f && fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%79s %lu", key, &n) == 2 && strcmp(key, name) == 0) {
            v = n;
        }
    }
    if (f) {
        fclose(f);
    }
    return v;
}

static void close_dev(void) { ra = got(close(d.fd)); }
static void open_dev(void) { rb = get_fd(); }

static void race_last(int off)
{
    char text[80];
    unsigned long open;
    int early;

    take(off ? 8 : 7);
    munmap((void *)d.bar, 0x100000);
    early = meet(off, 16, close_dev, open_dev);
    open = count("vfio_devices");
    snprintf(text, sizeof(text), "the open answers %ld, and %lu devices are open", rb, open);
    verdict("a device opened at its last close", off, early, rb >= 0 && open != 1, text);
    d.fd = (int)rb;
    d.bar = mmap(NULL, PAGE, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    give();
}

static void leave(void) { ra = got(ioctl(d.group, VFIO_GROUP_UNSET_CONTAINER)); }
static void close_container(void) { rb = got(close(d.container)); }

static void race_container(int off)
{
    take(7);
    munmap((void *)d.bar, 0x100000);
    close(d.fd);
    freed("a container closed as it empties", off, meet(off, 17, leave, close_container));
    close(d.group);
}

static void unbind(void) { ra = put("/sys/bus/pci/drivers/vfio-pci/unbind", d.bdf); }

static void race_unbind(int off)
{
    char text[80];
    int early;

    take(7);
    munmap((void *)d.bar, 0x100000);
    close(d.fd);
    early = meet(off, 19, unbind, open_dev);
    snprintf(text, sizeof(text), "the unbind answers %ld, the open %ld", ra, rb);
    verdict("a device opened as it is unbound", off, early, ra > 0 && rb >= 0, text);
    if (rb >= 0) {
        close((int)rb);
    }
    close(d.group);
    close(d.container);
}

static char name_path[96], name_read[40];

static void name_driver(void) { ra = put(name_path, "abc"); }

static void read_name(void)
{
    int fd = open(name_path, O_RDONLY);
    long n = read(fd, name_read, sizeof(name_read) - 1);

    name_read[n > 0 ? n : 0] = 0;
    name_read[strcspn(name_read, "\n")] = 0;
    close(fd);
}

static void race_name(int off)
{
    char text[80];
    int early;

    path_of(name_path, "0000:00:09.0", "driver_override");
    put(name_path, "vfio-pci");
    early = meet(off, 20, name_driver, read_name);
    snprintf(text, sizeof(text), "vfio-pci becomes abc, and reads %s", name_read);
    verdict("a driver's name read as written", off, early,
            strcmp(name_read, "abc") != 0 && strcmp(name_read, "vfio-pci") != 0, text);
    put(name_path, "\n");
}

static void lend_after(void) { rb = map_dma(lent); }
static void unmap_bar(void) { ra = got(munmap((void *)d.bar, 0x100000)); }

static void race_reaped(int off)
{
    char text[80];
    int early, i;

    take(off ? 9 : 7);
    close(d.fd);
    lent = pages(ALL);
    ctl(19, 1, 0, 0);
    early = meet(off, 18, unmap_bar, lend_after);
    ctl(19, 0, 0, 0);
    for (i = 0; i < 1000 && !stuck && count("vfio_devices"); i++) {
        ms(1);
    }
    snprintf(text, sizeof(text), stuck ? "MAP_DMA waits for ever" : "MAP_DMA answers %ld, and %lu devices are open",
             rb, count("vfio_devices"));
    verdict("a BAR's last mapping in a MAP_DMA", off, early, stuck || count("vfio_devices"), text);
    if (!stuck) {
        close(d.group);
        close(d.container);
        munmap(lent, ALL);
    }
}

/* The fake i915 has each EDU device from the start (rach2.i915fake). */
static void bind_i915(void) { ra = put("/sys/bus/pci/drivers/i915/bind", d.bdf); }

static void bind_vfio(void)
{
    char path[96];

    path_of(path, d.bdf, "driver_override");
    put(path, "vfio-pci");
    rb = put("/sys/bus/pci/drivers/vfio-pci/bind", d.bdf);
}

static void race_drivers(int off)
{
    char text[80];
    int early;

    strcpy(d.bdf, off ? "0000:00:08.0" : "0000:00:07.0");
    need(put("/sys/bus/pci/drivers/i915/unbind", d.bdf) > 0, "i915's unbind");
    early = meet(off, 23, bind_i915, bind_vfio);
    snprintf(text, sizeof(text), "the bind to i915 answers %ld, to vfio-pci %ld", ra, rb);
    verdict("a function given to two drivers", off, early, ra > 0 && rb > 0, text);
}

/* ---- Guests killed as they run ---- */

static void *spin(void *arg)
{
    ioctl((int)(intptr_t)arg, KVM_RUN, 0);
    return NULL;
}

/* A VM with two processors, a map of the interrupt's eventfd and a slot, which
 * loop until a signal ends the process. */
static void guest(void)
{
    pthread_t t[2];
    int i;

    mem = pages(ALL);
    mem[0] = (char)0xEB; /* jmp to itself */
    mem[1] = (char)0xFE;
    vm = new_vm();
    slot(vm, 0, 0, ALL, mem);
    ev = eventfd(0, EFD_NONBLOCK);
    for (i = 0; i < 2; i++) {
        vcpus[i] = ioctl(vm, KVM_CREATE_VCPU, i);
        flat(vcpus[i], 0, 0, 0);
        pthread_create(&t[i], NULL, spin, (void *)(intptr_t)vcpus[i]);
    }
    for (;;) {
        madvise(mem + 32 * PAGE, 8 * PAGE, MADV_DONTNEED);
        slot(vm, 1, 1u << 20, PAGE, mem);
        slot(vm, 1, 0, 0, mem);
    }
}

static void killed(void)
{
    static const char *const names[] = {"kvm_vms", "kvm_vcpus", "kvm_slots", "kvm_tdp_pages"};
    unsigned long at[4];
    int i, n, st, bad = 0;
    pid_t pid[4];
    cpu_set_t set;

    CPU_ZERO(&set);
    for (i = 0; i < 4; i++) {
        CPU_SET(i, &set);
    }
    sched_setaffinity(0, sizeof(set), &set);
    for (i = 0; i < 4; i++) {
        at[i] = count(names[i]);
    }
    for (n = 0; n < 40; n++) {
        for (i = 0; i < 4; i++) {
            pid[i] = fork();
            if (pid[i] == 0) {
                guest();
            }
        }
        ms(20 + n % 7 * 5);
        for (i = 0; i < 4; i++) {
            kill(pid[i], SIGKILL);
        }
        for (i = 0; i < 4; i++) {
            waitpid(pid[i], &st, 0);
            bad += !WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL;
        }
    }
    ms(100);
    printf("races: 160 guests killed as they ran, %d not by the signal;", bad);
    for (i = 0; i < 4; i++) {
        printf(" %s %lu then %lu", names[i], at[i], count(names[i]));
    }
    printf("\n");
}
#endif

int main(void)
{
    static void (*const races[])(int) = {
        race_pin, race_tap,
#if defined(__x86_64__)
        race_slots, race_vcpus, race_bridges, race_irqfd, race_hangup, race_look, race_map,
        race_msrs, race_signal, race_notice, race_exit, race_dma, race_bar, race_line,
        race_container, race_unbind, race_name, race_last, race_reaped,
#endif
    };
    static const int bits[] = {1024, 524288,
#if defined(__x86_64__)
                               1, 2, 4, 8, 16, 32, 128, 256, 512, 1024, 1024, 2048, 4096, 8192,
                               32768, 131072, 262144, 16384, 65536,
#endif
    };
    static const char *const dirs[] = {"/proc", "/sys", "/dev", "/t", NULL};
    struct rlimit all = {RLIM_INFINITY, RLIM_INFINITY};
    int i, n = (int)(sizeof(races) / sizeof(races[0]));

    for (i = 0; dirs[i]; i++) {
        mkdir(dirs[i], 0755);
    }
    mount("proc", "/proc", "proc", 0, "");
    mount("sys", "/sys", "sysfs", 0, "");
    mount("dev", "/dev", "devtmpfs", 0, "");
    setrlimit(RLIMIT_MEMLOCK, &all);
#if defined(__x86_64__)
    signal(SIGBUS, bus_error);
    told = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
#endif
#if defined(__x86_64__)
    if (access("/sys/bus/pci/drivers/i915/bind", F_OK) == 0) {
        race_drivers(0);
        race_drivers(4194304);
        sums();
        reboot(RB_POWER_OFF);
    }
#endif
    if (ctl(14, 0, 0, 0) == 0) { /* a kernel with the holds */
        for (i = 0; i < n; i++) {
#if defined(__x86_64__)
            mem = pages(ALL);
#endif
            races[i](0);
#if defined(__x86_64__)
            if (i == n - 1) {
                killed();
                sums(); /* the last run stops the kernel */
            }
            mem = pages(ALL);
#endif
            races[i](bits[i]);
        }
        sums();
    }
#if defined(__x86_64__)
    else {
        killed();
    }
#endif
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 0;
}
