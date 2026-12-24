/*
 * The files of /proc and /sys, made from the kernel's tables.
 *
 * Most files are a snapshot: the text is made into a buffer from the heap
 * when the file is opened and served from there, so a read sees one moment,
 * and made again by a read from offset 0 after the first. Dup and fork share
 * the snapshot until the open file description's last close. The text is
 * built by append functions that grow the buffer and write numbers
 * themselves, since the kernel has no snprintf and i686 has no 64-bit
 * division here.
 */

#if defined(__x86_64__) && !defined(RACH2_HOSTTEST)
#include "../kvm/stats.h"
#include "../vfio/vfio.h"
#include "../iommu.h"
#endif
#ifndef RACH2_HOSTTEST
#include "../network/driver/vhost_net.h"
#endif

#include "../fpu.h"
#include "../klog.h"
#include "../panic.h"
#include "../irq.h"
#include "procfs.h"
#include "permission.h"

#include "../latency.h"
#include "../dmabuf/dmabuf.h"
#include "../drm/virtio_gpu.h"
#include "../network/ip/ip.h"
#include "../network/ip6/ip6.h"
#include "../network/ip6/route6.h"
#include "../network/ip6/nd6.h"
#include "../mm/commit.h"
#include "../mm/filecache.h"
#include "../mm/filemap.h"
#include "../mm/kheap.h"
#include "../mm/lru.h"
#include "../mm/thp.h"
#include "../mm/mempolicy.h"
#include "../mm/pagecache.h"
#include "../mm/pressure.h"
#include "../mm/psi.h"
#include "../mm/rmap.h"
#include "../mm/shmem.h"
#include "../mm/swap.h"
#include "../mm/zswap.h"
#include "../mm/swapfile.h"
#include "bcache.h"
#include "dcache.h"
#include "ext2.h"

#include "../block/loop.h"
#include "synthfs.h"
#include "sysfs.h"
#include "fd.h"
#include "file.h"
#include "devfs.h"
#include "krffs.h"
#include "../usb/core.h"
#include "../pci.h"
#include "../audio/audio_proc.h"
#include "../audio/asound.h"
#include "../speaker.h"
#include "../usb/usb.h"
#include "../usb/xhci.h"
#include "../block/usbdisk.h"
#include "../tty/pty.h"
#include "../proc/tgroup.h"
#include "../proc/seccomp.h"
#include "../proc/ns.h"
#include "../proc/pidfd.h"
#include "../lib/kirq.h"
#include "../lib/lockdep.h"
#include "../lib/rcu.h"
#include "../lib/refcount.h"
#include "../proc/smp.h"
#include "../mm/mm.h"
#include "../mm/paging.h"
#include "../io/poll.h"
#include "../cmdline.h"
#include "../block/diskinfo.h"
#include "../timer.h"
#include "../vdso.h"
#include "vfs.h"
#include "writeback.h"
#include "name.h"
#include "lock.h"
#include "sleeplock.h"
#include "tmpfs.h"
#include "cpuinfo.h"
#include "../dmi.h"
#include "../ipc/sysv.h"
#include "../ipc/mqueue.h"
#include "pathbuf.h"
#include "../syscall.h"
#include "../network/ethernet/ethernet.h"
#include "../network/driver/netdev.h"
#include "../network/wireless/wiphy.h"
#include "../rfkill.h"
#include "../network/arp/arp.h"
#include "../network/tcp/tcp.h"
#include "../network/netconf.h"
#include "../network/net.h"
#include "../network/socket/socket.h"
#include "../network/socket/packet.h"
#include "../ipc/unix.h"
#include "../proc/suspend.h"
#include "../rtc.h"
#include "../ipc/pipe.h"
#include "../proc/process.h"
#include "../mm/usercopy.h"
#include "../lib/kerrno.h"
#include "../serial.h"
#include "../rtc.h"
#include "../proc/autogroup.h"
#include "../proc/sched.h"
#include "../proc/smp.h"
#include "../mm/paging.h"
#include "../io/anon.h"
#include "../io/inotify.h"
#include "../lib/krandom.h"
#include "../lib/kstd.h"
#include "../mm/vm.h"
#include "../ipc/unix.h"
#include "../acpicall.h"
#include "../display/backlight.h"
#include "../watchdog.h"
#include "../evdev.h"

/* O_TRUNC and O_CLOEXEC, Linux's values on i386 and x86-64. */
#define PROCFS_O_TRUNC   01000
#define PROCFS_O_CLOEXEC 02000000

/* Inode namespace for /proc: the directory and the global files, then a
 * per-pid base. The directory is Linux's PROC_ROOT_INO, 1, by which runc's
 * libpathrs knows the root of a proc mount and refuses any other. */
#define PROCFS_INO_DIR           1u
#define PROCFS_INO_CMDLINE       0x101u
#define PROCFS_INO_DISK          0x102u
#define PROCFS_INO_NETDIR        0x103u
#define PROCFS_INO_NETDEV        0x104u
#define PROCFS_INO_UPTIME        0x105u
#define PROCFS_INO_STATSYS       0x106u
#define PROCFS_INO_MEMINFO       0x107u
#define PROCFS_INO_MOUNTS        0x108u
#define PROCFS_INO_AUDIO         0x111u
#define PROCFS_INO_USB           0x10Cu
#define PROCFS_INO_FILESYSTEMS   0x10Du
#define PROCFS_INO_LOOP          0x10Eu
#define PROCFS_INO_INTERRUPTS    0x10Fu
#define PROCFS_INO_CONSOLE       0x110u
#define PROCFS_INO_NETROUTE      0x109u
#define PROCFS_INO_NETARP        0x10Au
#define PROCFS_INO_NETTCP        0x10Bu
#define PROCFS_INO_CPUINFO       0x112u
#define PROCFS_INO_LOADAVG       0x113u
#define PROCFS_INO_DISKSTATS     0x114u
#define PROCFS_INO_VERSION       0x115u
#define PROCFS_INO_PARTITIONS    0x116u
#define PROCFS_INO_SYSVIPC       0x117u /* and its three files after it */
#define PROCFS_INO_NETSTAT       0x11Bu
#define PROCFS_INO_VMSTAT        0x11Cu
#define PROCFS_INO_SLABINFO      0x11Du
#define PROCFS_INO_SWAPS         0x11Eu
#define PROCFS_INO_LOCKS         0x11Fu
#define PROCFS_INO_NET           0x120u /* and the other files of /proc/net after it, by slot */
#define PROCFS_INO_ACPI          0x1F0u /* /proc/acpi */
#define PROCFS_INO_ACPI_CALL     0x1F1u
#define PROCFS_INO_FS            0x1F2u /* /proc/fs */
#define PROCFS_INO_LOCKWAIT      0x1F3u
#define PROCFS_INO_LOCKDEP       0x1F4u
#define PROCFS_INO_LOCKDEP_STATS 0x1F5u
#define PROCFS_INO_DEVICES       0x1F6u
#define PROCFS_INO_PRESSURE      0x1F7u   /* /proc/pressure, and io, memory and cpu after it */
#define PROCFS_INO_SELF          0x3F000u /* /proc/self, above /proc/bus's */
#define PROCFS_INO_THREAD_SELF   0x3F001u

/* Inode namespace for /sys: a fixed directory by its node, with its
 * attribute files 256 apart above it; a PCI function's directory by its
 * key in bits 8 to 23 and its file in the low byte, and its link by its
 * key in a range of its own; a USB device's directory by
 * its key with the top bit set, its uevent with the next bit too, and its
 * link with that bit alone;
 * and an interface's, a disk node's and a processor's directory and files
 * each in a range of its own, by the key from bit 8 and the file in the low
 * byte. The keys are below 2^30 (synthfs.h). */
#define SYSFS_INO_FIXED     0x100u
#define SYSFS_INO_PCI       0x01000000u
#define SYSFS_INO_PCI_LINK  0x02000000u
#define SYSFS_INO_NET       0x03000000u
#define SYSFS_INO_BLOCK     0x04000000u
#define SYSFS_INO_CPU       0x05000000u
#define SYSFS_INO_BACKLIGHT 0x06000000u
#define SYSFS_INO_RFKILL    0x08000000u
#define SYSFS_INO_REG       0x09000000u
#define SYSFS_INO_CACHE     0x0A000000u
#define SYSFS_INO_USB       0x80000000u
#define SYSFS_INO_FILE      0x40000000u
#define PROCFS_INO_SYS      0x3C000u /* and the entries of /proc/sys after it, below /proc/self */
#define PROCFS_INO_PID_BASE 0x40000000u

/* A file of /proc that is one text for the whole system: the kind of its
 * node, the origin its descriptor records, and its inode number. */
struct procfs_global {
    int kind;
    int origin;
    uint32_t ino;
};

static const struct procfs_global procfs_globals[] = {
    {VNODE_PROC_CMDLINE, SYNTH_PROC_BOOTLINE, PROCFS_INO_CMDLINE},
    {VNODE_PROC_DISK, SYNTH_PROC_DISKINFO, PROCFS_INO_DISK},
    {VNODE_PROC_NET_DEV, SYNTH_PROC_NETDEV, PROCFS_INO_NETDEV},
    {VNODE_PROC_NET_ROUTE, SYNTH_PROC_NETROUTE, PROCFS_INO_NETROUTE},
    {VNODE_PROC_NET_ARP, SYNTH_PROC_NETARP, PROCFS_INO_NETARP},
    {VNODE_PROC_NET_TCP, SYNTH_PROC_NETTCP, PROCFS_INO_NETTCP},
    {VNODE_PROC_ACPI_CALL, SYNTH_PROC_ACPI_CALL, PROCFS_INO_ACPI_CALL},
    {VNODE_PROC_FS_LOCKWAIT, SYNTH_PROC_LOCKWAIT, PROCFS_INO_LOCKWAIT},
    {VNODE_PROC_PRESSURE_IO, SYNTH_PROC_PRESSURE + PSI_IO, PROCFS_INO_PRESSURE + 1u + PSI_IO},
    {VNODE_PROC_PRESSURE_MEM, SYNTH_PROC_PRESSURE + PSI_MEM, PROCFS_INO_PRESSURE + 1u + PSI_MEM},
    {VNODE_PROC_PRESSURE_CPU, SYNTH_PROC_PRESSURE + PSI_CPU, PROCFS_INO_PRESSURE + 1u + PSI_CPU},
    {VNODE_PROC_UPTIME, SYNTH_PROC_UPTIME, PROCFS_INO_UPTIME},
    {VNODE_PROC_STAT_SYS, SYNTH_PROC_STATSYS, PROCFS_INO_STATSYS},
    {VNODE_PROC_MEMINFO, SYNTH_PROC_MEMINFO, PROCFS_INO_MEMINFO},
    {VNODE_PROC_CPUINFO, SYNTH_PROC_CPUINFO, PROCFS_INO_CPUINFO},
    {VNODE_PROC_LOADAVG, SYNTH_PROC_LOADAVG, PROCFS_INO_LOADAVG},
    {VNODE_PROC_DISKSTATS, SYNTH_PROC_DISKSTATS, PROCFS_INO_DISKSTATS},
    {VNODE_PROC_VERSION, SYNTH_PROC_VERSION, PROCFS_INO_VERSION},
    {VNODE_PROC_PARTITIONS, SYNTH_PROC_PARTITIONS, PROCFS_INO_PARTITIONS},
    {VNODE_PROC_VMSTAT, SYNTH_PROC_VMSTAT, PROCFS_INO_VMSTAT},
    {VNODE_PROC_SLABINFO, SYNTH_PROC_SLABINFO, PROCFS_INO_SLABINFO},
    {VNODE_PROC_SWAPS, SYNTH_PROC_SWAPS, PROCFS_INO_SWAPS},
    {VNODE_PROC_LOCKS, SYNTH_PROC_LOCKS, PROCFS_INO_LOCKS},
    {VNODE_PROC_LOCKDEP, SYNTH_PROC_LOCKDEP, PROCFS_INO_LOCKDEP},
    {VNODE_PROC_LOCKDEP_STATS, SYNTH_PROC_LOCKDEP_STATS, PROCFS_INO_LOCKDEP_STATS},
    {VNODE_PROC_MOUNTS, SYNTH_PROC_MOUNTS, PROCFS_INO_MOUNTS},
    {VNODE_PROC_AUDIO, SYNTH_PROC_AUDIO, PROCFS_INO_AUDIO},
    {VNODE_PROC_USB, SYNTH_PROC_USB, PROCFS_INO_USB},
    {VNODE_PROC_FILESYSTEMS, SYNTH_PROC_FILESYSTEMS, PROCFS_INO_FILESYSTEMS},
    {VNODE_PROC_DEVICES, SYNTH_PROC_DEVICES, PROCFS_INO_DEVICES},
    {VNODE_PROC_LOOP, SYNTH_PROC_LOOP, PROCFS_INO_LOOP},
    {VNODE_PROC_INTERRUPTS, SYNTH_PROC_INTERRUPTS, PROCFS_INO_INTERRUPTS},
    {VNODE_PROC_CONSOLE, SYNTH_PROC_CONSOLE, PROCFS_INO_CONSOLE}};

/** The system-wide file whose node is of `kind`, or whose descriptor
 * records `origin` when `kind` is -1; NULL for none. */
static const struct procfs_global *procfs_global_find(int kind, int origin)
{
    unsigned i;

    for (i = 0; i < sizeof(procfs_globals) / sizeof(procfs_globals[0]); i++) {
        if (kind >= 0 ? procfs_globals[i].kind == kind : procfs_globals[i].origin == origin) {
            return &procfs_globals[i];
        }
    }
    return NULL;
}

/*
 * A text is built in the heap and grows as it is appended to, so a report
 * lists what there is: every mount, every connection, every vector. The one
 * fixed width is `/proc/disk`, which `diskinfo_format` writes into a buffer
 * of the size it is given, truncating; a text it filled to the end is
 * refused with `-EOVERFLOW` rather than served short.
 */
#define PROCFS_MAX_DISK \
    (DISKINFO_RECORD_BYTES + DISKINFO_DISKS_BYTES) /* the widest record, then the disks */

/* The header line of each network table. */
#define PROCFS_NETROUTE_HEADER                    \
    "Iface\tDestination\tGateway \tFlags\tRefCnt" \
    "\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n"
#define PROCFS_NETARP_HEADER                    \
    "IP address       HW type     Flags       " \
    "HW address            Mask     Device\n"
#define PROCFS_NETTCP_HEADER                        \
    "  sl  local_address rem_address   st tx_queue" \
    " rx_queue tr tm->when retrnsmt   uid  timeout" \
    " inode\n"
#define PROCFS_NETUDP_HEADER                         \
    "   sl  local_address rem_address   st tx_queue" \
    " rx_queue tr tm->when retrnsmt   uid  timeout"  \
    " inode ref pointer drops\n"
/* The IPv6 files' headers, whose address columns are 37 wide. */
#define PROCFS_NETTCP6_HEADER                                                \
    "  sl  local_address                         remote_address            " \
    "            st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout"   \
    " inode\n"
#define PROCFS_NETUDP6_HEADER                                                \
    "  sl  local_address                         remote_address            " \
    "            st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout"   \
    " inode ref pointer drops\n"
#define PROCFS_NETUNIX_HEADER "Num       RefCount Protocol Flags    Type St Inode Path\n"

static const char *procfs_global_fd_path(int origin);

/** The file's name, for the diagnostic of a text that could not be built. */
static const char *procfs_kind_name(const struct vpath *vp)
{
    const struct procfs_global *g = procfs_global_find(vp->kind, 0);

    if (g && procfs_global_fd_path(g->origin)) {
        return procfs_global_fd_path(g->origin);
    }
    if (vp->kind == VNODE_PROC_SYS_FILE) {
        return "/proc/sys";
    }
    if (vp->kind == VNODE_PROC_NET_FILE) {
        return "/proc/net";
    }
    if (vp->kind == VNODE_PROC_SYSVIPC) {
        return "/proc/sysvipc";
    }
    if (vp->kind == VNODE_PROC_ASOUND) {
        return "/proc/asound";
    }
    if (vp->kind == VNODE_PROC_BUS_INPUT) {
        return "/proc/bus/input";
    }
    if (vp->kind == VNODE_SYS_FILE) {
        return "/sys";
    }
    if (vp->procfile == SYNTH_PROC_STAT) {
        return "/proc/<pid>/stat";
    }
    return "/proc/<pid>/cmdline";
}

/*
 * The private record of a descriptor of /proc or /sys, from the heap at the
 * open and freed at the last close. Its origin is the file it was opened
 * on, for the descriptor's link, its inode and its owner: `origin_pid` is
 * the kernel's id of the process or thread for a file under /proc/<pid>,
 * the entry of a /proc/sys file, and the key of a /sys file's device,
 * interface or disk node.
 *
 * `lock` guards the text, `data` to `len`, and `fresh` and `stale`, and is
 * held while a read makes the text and copies it out, as Linux's seq_file
 * holds `m->lock` (fs/seq_file.c `seq_read_iter`): two preads of one
 * description hold nothing else. A generator takes its own locks under it.
 * The rest stays as the open set it.
 */
struct procfs_file {
    struct mutex lock;
    char *data; /* the text, from the heap; NULL for a file with no snapshot */
    int len;
    int origin_pid;          /* the process or thread, or the entry or key above */
    int origin_file;         /* SYNTH_PROC_*, or SYNTH_SYS_UEVENT for any /sys file */
    int origin_task;         /* the process whose task/<origin_pid> it came from,
                              * or 0; for a /sys file, its node << 8 | its
                              * attribute */
    struct mm *mm;           /* /proc/<pid>/mem: a hold on the address space it allowed */
    struct mount_view *view; /* whose mounts a table shows, or NULL */
    /* A file of /proc/sys/user: the user namespace of the opener, held, whose
     * limit each read and write reaches, as Linux's inode keeps the table
     * header its open found (`procfs_open_sysctl`); NULL for another. */
    struct userns *userns;
    /* A snapshot's path, with the process or thread `procfs_resolve_id`
     * gave at the open, by which a read from offset 0 makes it again
     * (`procfs_read`); `fresh` while no read has used the text since it was
     * made. `stale` while the open has left the text to the first read, at
     * any offset (`procfs_text_at_read`). */
    struct vpath vp;
    int gen_pid;
    int fresh;
    int stale;
    /* The owner the last lookup of a file of /proc/<pid> or of a
     * descriptor's fdinfo file gave it (`procfs_lookup_owner`). */
    struct synth_owner own;
};

/* The operations of a file of /proc or /sys run without the big lock: the read
 * makes its text under the record's lock and takes the big lock itself for a
 * text that needs it (`procfs_text_big`), the poll reads words, and the write
 * takes the locks of what it changes, and the big lock itself for the few
 * attributes of /sys that need it (`sysattr_store_big`). */
#define PROC_FREE                                                                  \
    (FILE_OPS_READS_UNLOCKED | FILE_OPS_WRITES_UNLOCKED | FILE_OPS_POLL_UNLOCKED | \
     FILE_OPS_ENDS_UNLOCKED)

/* A mutex of this file named `n`, ready from the start. */
#ifdef RACH2_LOCKDEP
#define PROCFS_MUTEX(n) {0, -1, 0, {0}, LOCKDEP_MAP_STATIC(n)}
#else
#define PROCFS_MUTEX(n) {0, -1, 0, {0}}
#endif

/** A record for an open file of /proc or /sys, zeroed but for its lock, or
 * NULL when the heap has no room. */
static struct procfs_file *procfs_file_new(void)
{
    struct procfs_file *f = kzalloc(sizeof(*f));

    if (f) {
        mutex_init(&f->lock, "proc_file");
    }
    return f;
}

/* The kept owners of the open descriptors, as a Linux inode of /proc/<pid>
 * keeps the owner `pid_revalidate` and `tid_fd_revalidate` set
 * (fs/proc/base.c:2066, fs/proc/fd.c:161) where no getattr works it out
 * again (base.c:776-778, fd.c:103-106, fd.c:350-366, fd.c:411-415,
 * base.c:3945-3958). The list, and what its records say of their nodes, change
 * under `procfs_owned_lock`, which is taken under the big lock by a lookup and
 * without it by a close. */
static struct synth_owner *procfs_owned;
static struct spinlock procfs_owned_lock = SPINLOCK_INIT;

static void procfs_own(struct synth_owner *o, const struct vpath *vp, int id);

/*
 * One text under construction: its buffer in the heap, the buffer's size,
 * how much is written, and whether the heap ran out. The buffer doubles
 * when an append does not fit; a text the heap could not hold is refused
 * whole, never served short.
 */
struct procfs_text {
    char *buf;
    int cap;
    int len;
    int nomem;
    int err; /* 0, or -EIO when a read the text needs failed */
};

#define PROCFS_TEXT_FIRST 256

/** Make `t` an empty text with no buffer. */
static void procfs_text_init(struct procfs_text *t)
{
    t->buf = NULL;
    t->cap = 0;
    t->len = 0;
    t->nomem = 0;
    t->err = 0;
}

/** Grow `t`'s buffer to hold `want` bytes and a NUL: 0, or -1 with `nomem`
 * set when the heap has no room. */
static int procfs_text_room(struct procfs_text *t, int want)
{
    int cap = t->cap ? t->cap : PROCFS_TEXT_FIRST;
    char *grown;

    if (want < t->cap) {
        return 0;
    }
    while (cap <= want) {
        cap *= 2;
    }
    grown = kmalloc((size_t)cap);
    if (!grown) {
        t->nomem = 1;
        return -1;
    }
    if (t->len) {
        k_memcpy(grown, t->buf, (size_t)t->len);
    }
    kfree(t->buf);
    t->buf = grown;
    t->cap = cap;
    return 0;
}

/* The append functions. Each leaves room for a NUL after the text. */

/** Append `c`; nothing, with `nomem` set, when the heap has no room. */
static void ap_ch(struct procfs_text *t, char c)
{
    if (t->len + 1 >= t->cap && procfs_text_room(t, t->len + 1) != 0) {
        return;
    }
    t->buf[t->len] = c;
    t->len++;
}

/** Append the string `s`. */
static void ap_str(struct procfs_text *t, const char *s)
{
    while (*s) {
        ap_ch(t, *s++);
    }
}

/** Append `v` as unsigned decimal; the counters are 32-bit and wrap. */
static void ap_u32(struct procfs_text *t, uint32_t v)
{
    char tmp[12];
    int n = 0;

    if (v == 0) {
        ap_ch(t, '0');
        return;
    }
    while (v && n < (int)sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0) {
        ap_ch(t, tmp[--n]);
    }
}

/** Append `v` as unsigned decimal, a count of bytes or an address as wide
 * as a pointer. */
static void ap_ulong(struct procfs_text *t, unsigned long v)
{
    char tmp[24];
    int n = 0;

    if (v == 0) {
        ap_ch(t, '0');
        return;
    }
    while (v && n < (int)sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0) {
        ap_ch(t, tmp[--n]);
    }
}

/** Append `v` in decimal, all 64 bits of it. */
static void ap_u64(struct procfs_text *t, uint64_t v)
{
    char tmp[24];

    (void)diskinfo_u64_dec(tmp, (int)sizeof(tmp), v);
    ap_str(t, tmp);
}

/** Append `v` as `ap_u64` does, right-aligned in `width` places. */
static void ap_u64_width(struct procfs_text *t, uint64_t v, int width)
{
    char tmp[24];
    int n = diskinfo_u64_dec(tmp, (int)sizeof(tmp), v);

    while (n++ < width) {
        ap_ch(t, ' ');
    }
    ap_str(t, tmp);
}

/** Append `v` as `ap_u32` does, right-aligned in `width` places. */
static void ap_u32_width(struct procfs_text *t, uint32_t v, int width)
{
    uint32_t w = 1, rest;

    for (rest = v; rest >= 10u; rest /= 10u) {
        w++;
    }
    while ((int)w++ < width) {
        ap_ch(t, ' ');
    }
    ap_u32(t, v);
}

/** Append `v` as signed decimal; INT_MIN is negated in unsigned arithmetic,
 * where it has a value. */
static void ap_int(struct procfs_text *t, int v)
{
    char tmp[12];
    int n = 0;
    unsigned int uv;

    if (v < 0) {
        ap_ch(t, '-');
        uv = (unsigned int)(-(v + 1)) + 1u;
    } else {
        uv = (unsigned int)v;
    }
    if (uv == 0) {
        ap_ch(t, '0');
        return;
    }
    while (uv) {
        tmp[n++] = (char)('0' + (uv % 10u));
        uv /= 10u;
    }
    while (n) {
        ap_ch(t, tmp[--n]);
    }
}

void procfs_put_char(struct procfs_text *t, char c)
{
    ap_ch(t, c);
}

void procfs_put_str(struct procfs_text *t, const char *s)
{
    ap_str(t, s);
}

void procfs_put_int(struct procfs_text *t, long v)
{
    if (v < 0) {
        ap_ch(t, '-');
        ap_ulong(t, 0ul - (unsigned long)v);
    } else {
        ap_ulong(t, (unsigned long)v);
    }
}

void procfs_put_u64(struct procfs_text *t, uint64_t v)
{
    ap_u64(t, v);
}

/* The queries over the process table. */

uint32_t procfs_pid_number(uint32_t kid, uint32_t pidns_ino)
{
    process_t *p;
    const struct pidns *ns;
    uint32_t nr = 0;

    if (!pidns_ino) {
        return pid_seen(kid);
    }
    if (pidns_ino == init_pidns.c.inum) {
        return kid;
    }
    rcu_read_lock();
    p = get_process(kid);
    for (ns = p ? p->pidns : NULL; ns; ns = ns->parent) {
        if (ns->c.inum == pidns_ino) {
            nr = p->nspid[ns->level];
            break;
        }
    }
    rcu_read_unlock();
    return nr;
}

/** The kernel's id of the record that has the number `pid` in the PID
 * namespace `pidns_ino`, the caller's own for 0, or -1. The caller is in a
 * read section of RCU and asks again when the index moved meanwhile. */
static int procfs_number_id(int pid, uint32_t pidns_ino)
{
    process_t *p;
    uint32_t flags;

    if (!pidns_ino || pidns_ino == proc_pidns(current_proc)->c.inum) {
        p = proc_named((uint32_t)pid);
    } else if (pidns_ino == init_pidns.c.inum) {
        p = get_process((uint32_t)pid);
    } else {
        struct pidns *ns = pidns_of_ino(pidns_ino);

        p = NULL;
        if (ns) {
            flags = tasklist_read_lock();
            p = pid_order_from(ns, (uint32_t)pid);
            if (p && pidns_number(p, ns) != (uint32_t)pid) {
                p = NULL;
            }
            tasklist_read_unlock(flags);
            ns_put(&ns->c);
        }
    }
    return p && p->state != PROC_UNUSED ? (int)p->pid : -1;
}

/** An execve of a thread that does not lead exchanges two records' ids and
 * numbers in one move of the index, so the record and its id are read between
 * two moves. */
int procfs_resolve_pid(int pid, uint32_t pidns_ino)
{
    uint32_t mark;
    int id;

    if (pid == SYNTH_PID_SELF) {
        return current_proc && procfs_pid_number(current_proc->tgid, pidns_ino)
                   ? (int)current_proc->tgid
                   : -1;
    }
    if (pid <= 0) {
        return -1;
    }
    rcu_read_lock();
    do {
        mark = pid_walk_begin();
        id = procfs_number_id(pid, pidns_ino);
    } while (pid_walk_again(mark));
    rcu_read_unlock();
    return id;
}

int procfs_resolve_id(const struct vpath *vp)
{
    int pid = procfs_resolve_pid(vp->pid, vp->view.pidns_ino), id;
    process_t *p, *t;
    uint32_t mark;

    if (pid < 0 || vp->tid == 0) {
        return pid;
    }
    rcu_read_lock();
    do {
        mark = pid_walk_begin(); /* an execve changes the id and the leader */
        p = get_process_now((uint32_t)pid);
        if (vp->tid == SYNTH_PID_SELF) {
            t = procfs_pid_number(current_proc->pid, vp->view.pidns_ino) ? current_proc : NULL;
        } else {
            int tid = procfs_resolve_pid(vp->tid, vp->view.pidns_ino);

            t = tid > 0 ? get_process_now((uint32_t)tid) : NULL;
        }
        if (!p || !t || t->tg != p->tg || (t->state == PROC_ZOMBIE && t != t->tg->leader)) {
            id = -1;
        } else {
            id = (int)t->pid;
        }
    } while (pid_walk_again(mark));
    rcu_read_unlock();
    return id;
}

/** The state letter of `p` in its stat file, which the State line of its
 * status file gives with its name: a ptrace stop is 't', a stop of its
 * process 'T', and a sleep no signal ends, the disk's waits among them, 'D',
 * as in Linux. */
static char proc_state_char(const process_t *p)
{
    if (p->state == PROC_ZOMBIE) {
        return 'Z';
    }
    if (p->ptrace_status != 0) {
        return 't';
    }
    if (p->state == PROC_STOPPED) {
        return 'T';
    }
    if (p->state == PROC_BLOCKED) {
        return p->uninterruptible ? 'D' : 'S';
    }
    return 'R';
}

/** Append the device number of `p`'s controlling terminal and its
 * foreground process group, as the caller's PID namespace sees it, or 0 and
 * -1 for a process with no terminal, as /proc/<pid>/stat's fields 7 and 8. */
static void ap_tty(struct procfs_text *t, const process_t *p)
{
    uint32_t dev;
    int fg;

    if (!tty_controlling(p, &dev, &fg)) {
        ap_str(t, " 0 -1");
        return;
    }
    ap_ch(t, ' ');
    ap_u32(t, dev);
    ap_ch(t, ' ');
    ap_int(t, fg > 0 ? fg : -1);
}

/**
 * The priority Linux's `task_struct.prio` holds for thread `p`, which
 * /proc/<pid>/sched shows and /proc/<pid>/stat shows less 100: 99 less the
 * effective real-time priority, a priority-inheriting futex's donation
 * included, for a thread that has one; -1 for SCHED_DEADLINE; and 120 plus
 * the nice value for an ordinary thread.
 */
static int procfs_task_prio(const process_t *p)
{
    unsigned int rt = sched_priority(p);

    if (rt > 0) {
        return 99 - (int)rt;
    }
    if (p->sched_policy == SCHED_DEADLINE) {
        return -1;
    }
    return 120 + (int)p->nice;
}

static int procfs_may_read_mem(const process_t *p);
static int procfs_may_trace(const process_t *p, int use_real);
static int procfs_trace_begin(const process_t *p, int use_real);

/* The bits of Linux's task_struct.flags that stat's field 9 shows: a
 * kernel thread, PF_KTHREAD (include/linux/sched.h). */
#define PROC_PF_KTHREAD 0x00200000u

/** Append `v` after a space. */
static void ap_sp_u64(struct procfs_text *t, uint64_t v)
{
    ap_ch(t, ' ');
    ap_u64(t, v);
}

/** Append `v` after a space. */
static void ap_sp_int(struct procfs_text *t, int v)
{
    ap_ch(t, ' ');
    ap_int(t, v);
}

/**
 * Append the fields of thread `p`'s /proc/<pid>/stat from the 23rd, vsize,
 * to the 52nd, exit_code, as Linux 6.12's `do_task_stat` prints them
 * (fs/proc/array.c:582-650), for the whole process when `whole` is set.
 *
 * The addresses of the program's code, data, break, stack, arguments and
 * environment, and the exit code, are shown only to a caller that passes
 * the ptrace read check (`procfs_may_read_mem`); another sees 1 for the
 * code's bounds of a process with an address space and 0 for the rest, as
 * Linux shows them. The stack and instruction pointers, which Linux shows
 * only for a thread dumping core, are 0, as are the swap counts, the block
 * I/O delay (task_delayacct is off) and the guest times. The signal sets
 * are the first 31 signals, the pending one the thread's own. wchan is 1
 * for a thread that is not running or ready, of a process of one thread
 * for the process's file. RLIMIT_RSS, which Rach2 does not keep, is
 * RLIM_INFINITY, its value on Linux.
 *
 * The address space's sizes and bounds are read without its regions' lock,
 * each word once, as Linux's `do_task_stat` reads the mm's counters and
 * bounds with no mmap_lock (fs/proc/array.c), so that a read never waits for
 * the process's own mmap or fault. The address space is held for the read,
 * as Linux's holds it (`get_task_mm`). What a caller that may trace the
 * process sees is read in the hold that judged it (`procfs_trace_begin`), and
 * the space, whose last user this may be, is put after it.
 */
static void ap_stat_tail(struct procfs_text *t, const process_t *p, int whole)
{
    uintptr_t vsize = 0, rss = 0, code[2] = {0, 0}, data[7] = {0, 0, 0, 0, 0, 0, 0}, stack = 0;
    int permitted = procfs_trace_begin(p, 0) == 0;
    int running, i, wchan, exit_signal, cpu, exit_code;
    uint64_t rt_priority, policy;
    struct signal_sets sets;
    struct mm *mm = proc_get_mm(p);

    signal_sets_of(p, &sets);
    running = p->state == PROC_RUNNING || p->state == PROC_READY;
    wchan = permitted && (!whole || p->tg->live < 2) && !running;
    exit_signal = p != p->tg->leader ? -1 : p->tg->no_child_signal ? 0 : SIGCHLD;
    cpu = p->cpu;
    rt_priority = p->rt_priority;
    policy = (uint64_t)(uint32_t)p->sched_policy;
    exit_code = permitted ? (int)p->exit_code : 0;
    if (mm) {
        vsize = vm_total(&mm->vm);
        rss = mm_resident(mm);
        code[0] = permitted ? mm->start_code : 1;
        code[1] = permitted ? mm->end_code : 1;
        if (permitted) {
            stack = mm->start_stack;
            data[0] = mm->start_data;
            data[1] = mm->end_data;
            data[2] = mm->start_brk;
            data[3] = mm->arg_start;
            data[4] = mm->arg_end;
            data[5] = mm->env_start;
            data[6] = mm->env_end;
        }
    }
    if (permitted) {
        proc_exec_read_unlock(p);
    }
    mm_put(mm);
    ap_sp_u64(t, (uint64_t)vsize);            /* 23 vsize */
    ap_sp_u64(t, (uint64_t)rss);              /* 24 rss */
    ap_sp_u64(t, (uint64_t)RLIM_INFINITY);    /* 25 rsslim */
    ap_sp_u64(t, (uint64_t)code[0]);          /* 26 startcode */
    ap_sp_u64(t, (uint64_t)code[1]);          /* 27 endcode */
    ap_sp_u64(t, (uint64_t)stack);            /* 28 startstack */
    ap_str(t, " 0 0");                        /* 29 kstkesp, 30 kstkeip */
    ap_sp_u64(t, sets.pending & 0x7FFFFFFFu); /* 31 signal */
    ap_sp_u64(t, sets.blocked & 0x7FFFFFFFu); /* 32 blocked */
    ap_sp_u64(t, sets.ignored & 0x7FFFFFFFu); /* 33 sigignore */
    ap_sp_u64(t, sets.caught & 0x7FFFFFFFu);  /* 34 sigcatch */
    ap_sp_int(t, wchan);                      /* 35 wchan */
    ap_str(t, " 0 0");                        /* 36 nswap, 37 cnswap */
    ap_sp_int(t, exit_signal);                /* 38 exit_signal */
    ap_sp_int(t, cpu);                        /* 39 processor */
    ap_sp_u64(t, rt_priority);                /* 40 rt_priority */
    ap_sp_u64(t, policy);                     /* 41 policy */
    ap_str(t, " 0 0 0");                      /* 42 blkio delay, 43-44 guest times */
    for (i = 0; i < 7; i++) {                 /* 45-51 start_data to env_end */
        ap_sp_u64(t, (uint64_t)data[i]);
    }
    ap_sp_int(t, exit_code); /* 52 exit_code */
    ap_ch(t, '\n');
}

/**
 * Format /proc/<pid>/stat of `p` into `t`, and return its length.
 *
 * The fields are separated by spaces, as ps and top parse them. comm, field
 * 2, is in parentheses, with each parenthesis in it made '_', so that a
 * parser that scans for the closing ')' finds the right one. The CPU times
 * are in the `clock_t` of USER_HZ that Linux's fields count, whatever the
 * tick's rate (`TICKS_TO_CLOCK`): the whole process's, every
 * thread's, for a process's file (`whole`), and the thread's own for a
 * thread's under /proc/<pid>/task, as Linux keeps them apart; the children's
 * are the process's in both. The nice value is the one setpriority keeps.
 * The start time is when the process or thread was made, in the same
 * units, which ps subtracts from the uptime for its elapsed time, and the
 * virtual size in
 * bytes and the resident pages are the address space's, as statm has them.
 * The page faults are counted as the CPU times are, the children's being
 * the process's in both. The flags show a kernel thread's PF_KTHREAD;
 * itrealvalue is 0, as on Linux. The 52 fields end with
 * `ap_stat_tail`'s, field 39 the processor the thread last ran on.
 */
static int procfs_gen_stat(struct procfs_text *t, process_t *p, int whole)
{
    struct child_usage children;
    uint64_t user;
    uint64_t sys;
    unsigned long minor, major;
    int i;

    ap_int(t, (int)pid_seen(p->pid)); /* 1 pid */
    ap_str(t, " (");                  /* 2 comm */
    if (p->comm[0]) {
        for (i = 0; i < (int)sizeof(p->comm) && p->comm[i]; i++) {
            char c = p->comm[i];
            ap_ch(t, (c == '(' || c == ')') ? '_' : c);
        }
    } else {
        ap_ch(t, '?');
    }
    ap_str(t, ") ");
    ap_ch(t, proc_state_char(p)); /* 3 state */
    ap_ch(t, ' ');
    ap_int(t, (int)pid_seen(p->parent_pid)); /* 4 ppid */
    ap_ch(t, ' ');
    ap_int(t, (int)pid_seen(p->pgid)); /* 5 pgrp */
    ap_ch(t, ' ');
    ap_int(t, (int)pid_seen(p->sid)); /* 6 session */
    ap_tty(t, p);                     /* 7 tty_nr, 8 tpgid */
    if (whole) {
        proc_cpu_time(p, &user, &sys);
        proc_faults(p, &minor, &major);
    } else {
        thread_cpu_time(p, &user, &sys);
        minor = p->min_flt;
        major = p->maj_flt;
    }
    proc_children_usage(p->tg, &children);
    /* 9 flags; 10-13 minflt, cminflt, majflt, cmajflt; 14-17 the CPU times */
    ap_ch(t, ' ');
    ap_u32(t, proc_is_kthread(p) ? PROC_PF_KTHREAD : 0u);
    ap_ch(t, ' ');
    ap_u64(t, (uint64_t)minor);
    ap_ch(t, ' ');
    ap_u64(t, (uint64_t)children.min_flt);
    ap_ch(t, ' ');
    ap_u64(t, (uint64_t)major);
    ap_ch(t, ' ');
    ap_u64(t, (uint64_t)children.maj_flt);
    ap_ch(t, ' ');
    ap_u64(t, TICKS_TO_CLOCK(user));
    ap_ch(t, ' ');
    ap_u64(t, TICKS_TO_CLOCK(sys));
    ap_ch(t, ' ');
    ap_u64(t, TICKS_TO_CLOCK(children.utime));
    ap_ch(t, ' ');
    ap_u64(t, TICKS_TO_CLOCK(children.stime));
    /* 18 priority, Linux's prio less 100; 19 nice */
    ap_ch(t, ' ');
    ap_int(t, procfs_task_prio(p) - 100);
    ap_ch(t, ' ');
    ap_int(t, (int)p->nice);
    ap_ch(t, ' ');
    ap_u32(t, p->tg->live); /* 20 num_threads */
    ap_str(t, " 0 ");       /* 21 itrealvalue */
    ap_u64(t, TICKS_TO_CLOCK(p->start_ticks));
    ap_stat_tail(t, p, whole);
    if (!t->nomem) {
        t->buf[t->len] = '\0';
    }
    return t->len;
}

/** Whether the /proc/<pid> file `file` is one of the user namespace's. */
static int procfs_is_idmap(int file)
{
    return file == SYNTH_PROC_UID_MAP || file == SYNTH_PROC_GID_MAP || file == SYNTH_PROC_SETGROUPS;
}

/** The process `pid` names for one of its /proc files, or NULL. The caller
 * is in a read section of RCU, which keeps it. */
static process_t *procfs_proc(int pid)
{
    return pid < 0 ? NULL : get_process_now((uint32_t)pid);
}

/** `procfs_proc` with a reference, which the caller drops with
 * `proc_ref_put`, as Linux's get_proc_task gives one. */
static process_t *procfs_proc_ref(int pid)
{
    process_t *p;

    rcu_read_lock();
    do {
        p = procfs_proc(pid);
    } while (p != NULL && !ref_get_live(&p->refs)); /* as `get_process_ref` */
    rcu_read_unlock();
    return p;
}

/**
 * The count is Linux's: the directory's entry in its parent, its own `.`,
 * and the `..` of each live thread's directory. Chromium's zygote takes a
 * count of 3 as the proof that it runs one thread, and stops when it is less.
 */
uint32_t procfs_task_links(int pid)
{
    process_t *p;
    uint32_t live;

    rcu_read_lock();
    p = procfs_proc(pid);
    live = p ? p->tg->live : 0u;
    rcu_read_unlock();
    return 2u + live;
}

/**
 * The count is Linux's `proc_readfd_count` (Linux 6.12 fs/proc/fd.c:299):
 * the weight of the open-descriptor bitmap. An open sets its bit when it
 * reserves the number (fs/file.c:531), before an open that may block, such
 * as a FIFO's (fs/open.c:1419), so a slot reserved and not yet given its
 * object counts; a close clears the bit at once, so a descriptor whose
 * release is still under way does not.
 */
int procfs_fd_count(int pid)
{
    process_t *p = procfs_proc_ref(pid);
    fd_table_t *table;
    int fd, n = 0;
    uint32_t flags;

    if (!p) {
        return -ENOENT;
    }
    table = fd_table_lock_of(p, &flags);
    proc_ref_put(p); /* the lock keeps the table */
    if (!table) {
        return 0;
    }
    for (fd = 0; fd < table->cap; fd++) {
        const fd_entry_t *e = fd_table_entry(table, fd);

        if ((e->type != FD_TYPE_NONE || e->ofd != NULL) && !(e->flags & FD_FLAG_CLOSING)) {
            n++;
        }
    }
    fd_table_unlock(table, flags);
    return n;
}

/** The entries of `p`'s descriptor table, FDSize of its status, or 0. */
static uint32_t procfs_fd_size(const process_t *p)
{
    uint32_t flags, cap;
    fd_table_t *table = fd_table_lock_of(p, &flags);

    if (!table) {
        return 0;
    }
    cap = (uint32_t)table->cap;
    fd_table_unlock(table, flags);
    return cap;
}

/** Apply the ptrace filesystem-credential check to an ordinary proc read. */
static int procfs_may_read_mem(const process_t *p)
{
    return procfs_may_trace(p, 0);
}

/** Judge a proc walk as ptrace READ_FSCREDS with its selected credentials.
 * Same-group access passes. Otherwise compare all three IDs, dumpability
 * and permitted capabilities, or require SYS_PTRACE in the target namespace. */
static int procfs_may_trace(const process_t *p, int use_real)
{
    process_t *c = current_proc;
    const struct cred *mine, *its;
    uint32_t uid, gid, cap0;
    int may;

    if (!c) {
        return 0;
    }
    if (p->tg == c->tg) {
        return 1;
    }
    cap0 = fs_access_caps(c, 0, use_real);
    mine = c->cred;
    uid = use_real ? mine->ruid : cred_fsuid(mine);
    gid = use_real ? mine->rgid : cred_fsgid(mine);
    rcu_read_lock();
    its = proc_cred(p);
    if (ns_capable_with(c, its->userns, (cap0 & (1u << CAP_SYS_PTRACE)) != 0)) {
        rcu_read_unlock();
        return 1;
    }
    may = cred_ids_all(its, uid, gid) && mine->userns == its->userns &&
          !(cred_cap_prm(its, 0) & ~cap0) &&
          !(cred_cap_prm(its, 1) & ~fs_access_caps(c, 1, use_real));
    rcu_read_unlock();
    /* After the ids, as Linux: a change of them ends the flag first. */
    return may && proc_dumpable(p);
}

/**
 * Judge `p` for the caller as `procfs_may_trace` does and, when it may, keep
 * the process from another program until `proc_exec_read_unlock`, as Linux's
 * /proc holds exec_update_lock (fs/proc/base.c `call_proc_get_link`,
 * `lock_trace`): what the caller takes meanwhile is the judged program's.
 * 0 with the lock held; without it, -EACCES, or -EINTR when a SIGKILL ends the
 * wait. A walk may come here with a mount's namespace lock, so a holder takes
 * none, and neither sleeps nor asks the heap for room.
 */
static int procfs_trace_begin(const process_t *p, int use_real)
{
    int rc = proc_exec_read_lock(p);

    if (rc == 0 && !procfs_may_trace(p, use_real)) {
        proc_exec_read_unlock(p);
        rc = -EACCES;
    }
    return rc;
}

/**
 * The address space of `p` into `*mm`, counted for the caller, or NULL for
 * none, and whether the caller may trace the process, both of one program:
 * 0, or -EACCES, with the space still given, since a file may answer first
 * that there is none; or -EINTR with NULL. The caller puts the space
 * (`mm_put`) whatever the answer.
 */
static int procfs_mm_judged(const process_t *p, int use_real, struct mm **mm)
{
    int rc = proc_exec_read_lock(p);

    *mm = NULL;
    if (rc == 0) {
        *mm = proc_get_mm(p);
        rc = procfs_may_trace(p, use_real) ? 0 : -EACCES;
        proc_exec_read_unlock(p);
    }
    return rc;
}

int procfs_fd_hold(int pid, int fd, int use_real, struct fd_entry *out)
{
    process_t *p = procfs_proc_ref(pid);
    int rc = p && fd >= 0 ? procfs_trace_begin(p, use_real) : -ENOENT;

    if (rc == 0) {
        rc = fd_peek_hold(p, fd, out) == 0 ? 0 : -ENOENT;
        proc_exec_read_unlock(p);
    }
    proc_ref_put(p);
    return rc;
}

uint32_t procfs_owner_mode(int procfile)
{
    if (procfile == SYNTH_PROC_ENVIRON || procfile == SYNTH_PROC_AUXV ||
        procfile == SYNTH_PROC_SYSCALL) {
        return 0400;
    }
    return procfile == SYNTH_PROC_MEM ? 0600u : 0u;
}

/**
 * Whether the caller may open, with the access mode of `flags`, the file
 * `procfile` of process `pid`, whose mode lets only its owner open it
 * (`procfs_owner_mode`), as Linux's generic_permission judges it: a caller
 * whose file-system user ID owns it (`procfs_oom_owner`), for an access its
 * mode gives the owner, or one holding CAP_DAC_OVERRIDE. 1 for a file of
 * any other mode.
 */
static int procfs_owner_may_open(int pid, int procfile, int flags)
{
    uint32_t mode = procfs_owner_mode(procfile), uid, gid, want;

    if (mode == 0 || proc_capable(current_proc, CAP_DAC_OVERRIDE)) {
        return 1;
    }
    if (procfs_oom_owner(pid, &uid, &gid) != 0) {
        return 0;
    }
    want = (flags & 3) == 0 ? 0400u : (flags & 3) == 1 ? 0200u : 0600u;
    return current_fsuid() == uid && (mode & want) == want;
}

int procfs_may_read(int pid)
{
    return procfs_may_read_as(pid, 0);
}

int procfs_may_read_as(int pid, int use_real)
{
    process_t *p;
    int may;

    rcu_read_lock();
    p = procfs_proc(pid);
    may = p && procfs_may_trace(p, use_real);
    rcu_read_unlock();
    return may;
}

int procfs_hides(const struct synth_view *v, int pid, uint32_t least, int use_real)
{
    if (v->hidepid < least ||
        (v->hidepid != PROC_HIDE_PTRACEABLE && inode_in_group(v->hide_gid, use_real))) {
        return 0;
    }
    return !procfs_may_read_as(pid, use_real);
}

int procfs_held_pid(const struct synth_owner *own)
{
    process_t *p;
    int lives;

    rcu_read_lock();
    p = own->kept ? procfs_proc(own->node[2]) : NULL;
    lives = p && p->serial == own->serial && (p->state != PROC_ZOMBIE || p == p->tg->leader);
    rcu_read_unlock();
    return lives ? own->node[2] : -1;
}

int procfs_dir_coords(const struct synth_dir *sd, int *pid, int *tid)
{
    int id;

    *pid = sd->pid;
    *tid = sd->tid;
    if (!sd->own.kept) {
        return 0;
    }
    id = procfs_held_pid(&sd->own);
    if (id < 0) {
        return -ENOENT;
    }
    *pid = (int)procfs_pid_number((uint32_t)(*tid ? sd->own.node[3] : id), sd->view.pidns_ino);
    if (*tid) {
        *tid = (int)procfs_pid_number((uint32_t)id, sd->view.pidns_ino);
    }
    return *pid && (!sd->tid || *tid) ? 0 : -ENOENT;
}

/** Return the part of a canonical proc name below the root of this mount. */
static const char *proc_dir_suffix(const struct vfs_mount *mnt, const char *path)
{
    const char *s, *prefix;

    if (path[0] != '/' || path[1] != 'p' || path[2] != 'r' || path[3] != 'o' || path[4] != 'c' ||
        (path[5] && path[5] != '/')) {
        return NULL;
    }
    s = path + 5;
    prefix = mnt->bind_of ? mnt->bind_root : "";
    while (*prefix == '/') {
        prefix++;
    }
    if (*s == '/') {
        s++;
    }
    if (*prefix) {
        while (*prefix && *prefix == *s) {
            prefix++;
            s++;
        }
        if (*prefix || (*s && *s != '/')) {
            return NULL;
        }
        if (*s == '/') {
            s++;
        }
    }
    return s;
}

int procfs_dir_name(const struct vfs_mount *mnt, char *path, int cap)
{
    const char *s = proc_dir_suffix(mnt, path);
    const char *place = rcu_dereference(const char, mnt->covered_path);
    size_t base = k_strlen(place), len;

    if (!s) {
        return -ENOENT;
    }
    len = k_strlen(s);
    if (base + (len != 0) + len >= (size_t)cap) {
        return -ENAMETOOLONG;
    }
    k_memmove(path + base + (len != 0), s, len + 1);
    k_memcpy(path, place, base);
    if (len) {
        path[base] = '/';
    }
    return 0;
}

int procfs_dir_relative(const struct synth_dir *sd, const struct vfs_mount *mnt, char *buf, int cap)
{
    char path[256];
    const char *s;
    int pid, tid, len;
    int rc = procfs_dir_coords(sd, &pid, &tid);

    if (rc != 0 && (!sd->own.kept || procfs_held_pid(&sd->own) >= 0))
        return rc;
    synth_dir_path(sd->kind, pid, tid, path, sizeof(path));
    s = proc_dir_suffix(mnt, path);
    if (!s) {
        return -ENOENT;
    }
    s = *s ? s : ".";
    len = (int)k_strlen(s);
    if (len >= cap) {
        return -ENAMETOOLONG;
    }
    k_memcpy(buf, s, (size_t)len + 1);
    return len;
}

int procfs_same_group(int pid)
{
    process_t *p;
    int same;

    rcu_read_lock();
    p = procfs_proc(pid);
    same = p && current_proc && p->tg == current_proc->tg;
    rcu_read_unlock();
    return same;
}

int procfs_fd_dir_access(int kind, int pid, int want, int use_real)
{
    process_t *p = current_proc;
    uint32_t uid, gid;

    if (kind == VNODE_PROC_FDINFO_DIR) {
        /* Judged first: a process reaped meanwhile is gone and not refused. */
        int may = procfs_may_read_as(pid, use_real);

        if (procfs_pid_owner(pid, 0040555u, &uid, &gid) != 0) {
            return -ENOENT;
        }
        return may && inode_may_access(uid, gid, 0040555u, (uint32_t)want, use_real) ? 0 : -EACCES;
    }
    if (kind != VNODE_PROC_FD_DIR) {
        return 0;
    }
    if (procfs_pid_owner(pid, 0040500u, &uid, &gid) != 0) {
        return -ENOENT;
    }
    if (!p || !want || procfs_same_group(pid)) {
        return 0;
    }
    return inode_may_access(uid, gid, 0040500u, (uint32_t)want, use_real) ? 0 : -EACCES;
}

int procfs_exe_file(int pid, struct vfs_ref *out, struct vfs_name **entry, int use_real)
{
    process_t *p = procfs_proc_ref(pid);
    struct mm *mm = NULL;
    int rc = p ? procfs_mm_judged(p, use_real, &mm) : -ENOENT;

    if (rc != -EINTR && (!mm || !mm->exe_file)) {
        rc = -ENOENT;
    }
    if (rc == 0) {
        out->mnt = mm->exe_file->vmnt;
        out->node = mm->exe_file->vnode;
        vfs_ref_hold(out);
        vfs_desc_open(out->mnt);
        if (entry) {
            *entry = vfs_name_ref(mm->exe_file->name);
        }
    }
    mm_put(mm);
    proc_ref_put(p);
    return rc;
}

/** The node of the program's file `ofd` describes when that is a file of
 * the KRFFS root, whose node has a path of its own; NULL otherwise. */
static krffs_node_t *exe_root_node(const struct open_file *ofd)
{
    if (!ofd || ofd->vmnt != vfs_root_mount() || ofd->vmnt->type != &vfs_krffs_type ||
        ofd->vnode == krffs_fs->node) {
        return NULL;
    }
    return ofd->vnode;
}

/** The present path of `node`, a file of the KRFFS root that has a name, in
 * a buffer from the heap the caller frees; NULL when no path resolves back
 * to it, or the heap has no room, and NULL with `*err` -EIO when a read
 * that the path or its walk back needs fails. */
static char *exe_present_path(krffs_node_t *node, int *err)
{
    char *path = kmalloc(VFS_PATH_MAX);
    int rc;

    if (!path) {
        return NULL;
    }
    rc = krffs_node_path(node, path, VFS_PATH_MAX);
    if (rc == 0 && krffs_resolve_err(path, &rc) == node) {
        return path;
    }
    if (rc == -EIO) {
        *err = -EIO;
    }
    kfree(path);
    return NULL;
}

/** Take the big lock to read the path or the attributes of a node of the
 * mount `mnt`, or of the KRFFS root for NULL, unless the caller holds it or
 * the type reads both under locks of its own (`reads_unlocked`), as ext2.
 * Returns whether it was taken, for `path_unlock`. */
static int path_lock(const struct vfs_mount *mnt)
{
    if (bkl_held() || (mnt && vfs_mount_base(mnt)->type->reads_unlocked)) {
        return 0;
    }
    bkl_enter();
    return 1;
}

/** Give back the big lock `path_lock` took when `taken` says it did. */
static void path_unlock(int taken)
{
    if (taken) {
        bkl_exit();
    }
}

/** Take the namespace lock of `mnt` to read the path of one of its nodes,
 * or of an open file's record when `named`, unless the path is read without:
 * a record's on a type that locks each file (`vfs_name_path`), and every one
 * on a file system that a program serves, since a change that waits for that
 * program holds the lock. Returns whether it was taken, for the caller's
 * `vfs_ns_unlock`. */
static int path_ns_lock(struct vfs_mount *mnt, int named)
{
    if ((named && mnt->type->file_locked) || vfs_served(mnt)) {
        return 0;
    }
    vfs_ns_lock(mnt);
    return 1;
}

/** Let go of the directory `dir`, held by `proc_dir_hold`, if it is on a
 * mount: under the big lock for a type whose last put needs it
 * (`ends_unlocked`). */
static void dir_let_go(struct vfs_ref *dir)
{
    int big;

    if (!dir->mnt) {
        return;
    }
    big = !bkl_held() && !vfs_mount_base(dir->mnt)->type->ends_unlocked;
    if (big) {
        bkl_enter();
    }
    vfs_desc_close(dir->mnt, dir->node, NULL);
    if (big) {
        bkl_exit();
    }
}

/** A path from the mount table becomes relative to the reader's root.
 * A path outside that root remains absolute, as the saved exec path did. */
static void exe_relative(char *path)
{
    struct vfs_ref root;
    char *prefix = NULL;
    uint32_t n;
    int rc, big, locked;

    if (!current_proc || proc_dir_hold(current_proc, 1, &root) != 0) {
        return;
    }
    if (!root.mnt || !(prefix = kmalloc(VFS_PATH_MAX)) || vfs_enter_held(root.mnt) != 0) {
        dir_let_go(&root);
        kfree(prefix);
        return;
    }
    big = path_lock(root.mnt);
    locked = path_ns_lock(root.mnt, 0);
    rc = vfs_node_path(root.mnt, root.node, prefix, VFS_PATH_MAX);
    if (locked) {
        vfs_ns_unlock(root.mnt);
    }
    if (rc == -ENOENT && vfs_dir_removed(root.mnt, root.node)) {
        rc = proc_root_name_of(current_proc, prefix, VFS_PATH_MAX);
    }
    path_unlock(big);
    vfs_leave(root.mnt);
    dir_let_go(&root);
    if (rc == 0) {
        n = 0;
        while (prefix[n] && path[n] == prefix[n]) {
            n++;
        }
        if (n > 1 && !prefix[n] && (path[n] == '/' || path[n] == '\0')) {
            k_memmove(path, path + n, k_strlen(path + n) + 1);
            if (!path[0]) {
                path[0] = '/';
                path[1] = '\0';
            }
        }
    }
    kfree(prefix);
}

/** Reconstruct the executable's present path with its description held.
 * A named file on a file-locked mount uses the rename sequence and waits
 * for changes with the namespace lock free. Other paths use that lock
 * (`path_ns_lock`), and those of a type whose names need it the big lock
 * (`path_lock`).
 * The description is released before the reader's root is read.
 * NULL with `*err` -EIO when a header or a path of the KRFFS root, or the
 * path, the held name's path or the attributes of another type, cannot be
 * read, which the reader answers, never a recorded name in its place;
 * `*err` is 0 otherwise. */
static char *exe_file_path(struct open_file *file, int *deleted, int *err)
{
    krffs_node_t *node;
    struct vfs_stat st;
    char *path = NULL;
    int rc, lock_mount, big;

    *deleted = 0;
    *err = 0;
    if (!file || !file->vmnt) {
        return NULL;
    }
    fd_ofd_ref(file);
    big = path_lock(file->vmnt);
    lock_mount = path_ns_lock(file->vmnt, file->name != NULL);
    node = exe_root_node(file);
    if (node) {
        krffs_node_t head;

        if (krffs_node_head(node, &head) != 0) {
            *err = -EIO;
        } else if (head.name[0] == '\0') {
            *deleted = 1;
        } else {
            path = exe_present_path(node, err);
        }
    } else if (file->name) {
        *deleted = vfs_name_deleted(file->name);
        path = kmalloc(VFS_PATH_MAX);
        if (path &&
            (rc = vfs_name_path(file->name, file->vnode, path, VFS_PATH_MAX, deleted)) != 0) {
            if (rc == -EIO) {
                *err = -EIO;
            }
            kfree(path);
            path = NULL;
        }
    } else {
        rc = vfs_getattr(file->vmnt, file->vnode, &st);
        if (rc == 0) {
            *deleted = st.nlink == 0;
        } else if (rc == -EIO) {
            *err = -EIO;
        }
        if (!*err && !*deleted && (path = kmalloc(VFS_PATH_MAX)) != NULL &&
            (rc = vfs_node_path(file->vmnt, file->vnode, path, VFS_PATH_MAX)) != 0) {
            if (rc == -EIO) {
                *err = -EIO;
            }
            kfree(path);
            path = NULL;
        }
    }
    if (lock_mount) {
        vfs_ns_unlock(file->vmnt);
    }
    path_unlock(big);
    fd_ofd_unref(file);
    if (path) {
        exe_relative(path);
    }
    return path;
}

/** Copy the string `s` into `buf` from `n` on, as far as `cap` allows; the
 * length after. */
static int exe_put(char *buf, int cap, int n, const char *s)
{
    while (*s && n < cap) {
        buf[n++] = *s++;
    }
    return n;
}

/**
 * The text of process `pid`'s /proc/<pid>/exe into `buf` of `cap` bytes, as
 * `procfs_readlink_exe` says, with " (deleted)" after the path of a file that
 * lost its name only when `mark` is set. The address space is held while the
 * path is read, and with it the program's file, since reading the node may
 * sleep in the page cache while the process ends.
 */
static int exe_text(int pid, char *buf, int cap, int mark)
{
    process_t *p = procfs_proc_ref(pid);
    struct mm *mm = NULL;
    char *now = NULL;
    int deleted;
    int err = 0;
    int n, rc;

    rc = p ? procfs_mm_judged(p, 0, &mm) : -ENOENT;
    proc_ref_put(p);
    if (rc != -EINTR && (!mm || (!mm->exe && !mm->exe_file))) {
        rc = -ENOENT;
    }
    if (rc != 0) {
        mm_put(mm);
        return rc;
    }
    deleted = 0;
    if (cap > 0) {
        now = exe_file_path(mm->exe_file, &deleted, &err);
    }
    if (err != 0) {
        mm_put(mm);
        return err;
    }
    n = exe_put(buf, cap, 0, now ? now : mm->exe ? mm->exe : "");
    if (deleted && mark) {
        n = exe_put(buf, cap, n, " (deleted)");
    }
    kfree(now);
    mm_put(mm);
    return n;
}

int procfs_readlink_exe(int pid, char *buf, int cap)
{
    return exe_text(pid, buf, cap, 1);
}

int procfs_exe_name(int pid, char *buf, int cap)
{
    return exe_text(pid, buf, cap, 0);
}

/** Append the decimal digits of `v` to the `n` bytes of `buf`, as far as
 * `cap` allows, and return the new length. */
static int self_put_u32(char *buf, int cap, int n, uint32_t v)
{
    char digits[10];
    int k = 0;

    do {
        digits[k++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v);
    while (k && n < cap) {
        buf[n++] = digits[--k];
    }
    return n;
}

int procfs_readlink_self(const struct vpath *vp, char *buf, int cap)
{
    int which = synth_self_link(vp);
    int pid = procfs_resolve_pid(SYNTH_PID_SELF, vp->view.pidns_ino);
    uint32_t tgid, tid;
    int n;

    if (!which) {
        return -EINVAL;
    }
    if (pid < 0) {
        return -ENOENT;
    }
    tgid = procfs_pid_number((uint32_t)pid, vp->view.pidns_ino);
    n = self_put_u32(buf, cap, 0, tgid);
    if (which == 2) {
        tid = procfs_pid_number(current_proc->pid, vp->view.pidns_ino);
        if (tid == 0) {
            return -ENOENT;
        }
        n = exe_put(buf, cap, n, "/task/");
        n = self_put_u32(buf, cap, n, tid);
    }
    return n;
}

int procfs_readlink_ns(int pid, int kind, char *buf, int cap)
{
    struct ns_common *c;
    char text[24];
    int n = procfs_ns_hold(pid, kind, 0, &c);

    if (n != 0) {
        return n;
    }
    ns_link_name(c, text);
    ns_put(c);
    n = (int)k_strlen(text);
    n = n < cap ? n : cap;
    k_memcpy(buf, text, (uint32_t)(n > 0 ? n : 0));
    return n;
}

int procfs_ns_hold(int pid, int kind, int use_real, struct ns_common **out)
{
    process_t *p = procfs_proc_ref(pid);
    int rc = p ? procfs_trace_begin(p, use_real) : -ENOENT;

    *out = NULL;
    if (rc == 0) {
        *out = ns_of(p, kind);
        proc_exec_read_unlock(p);
        rc = *out ? 0 : -ENOENT;
    }
    proc_ref_put(p);
    return rc;
}

int procfs_open_ns(int pid, int kind, int flags)
{
    struct ns_common *c;
    int fd = procfs_ns_hold(pid, kind, 0, &c);

    if (fd != 0) {
        return fd;
    }
    if ((flags & 3) != 0) {
        ns_put(c);
        return -EACCES;
    }
    fd = nsfs_open(c, (uint32_t)flags);
    ns_put(c);
    return fd;
}

/** The path of the root directory `root`, which the caller holds, from the
 * root of the mount table, into the `cap` bytes at `out`: 0, or the error of
 * the mount or of the path. `*gone` says whether the root was removed; one
 * that was keeps the path in `out`, the one it had at its chroot, when `named`
 * says there is one. May sleep. */
static int root_path_of(const struct vfs_ref *root, int named, char *out, uint32_t cap, int *gone)
{
    int rc = vfs_enter_held(root->mnt), big, locked;

    if (rc == 0) {
        big = path_lock(root->mnt);
        *gone = vfs_dir_removed(root->mnt, root->node);
        if (!*gone || !named) {
            locked = path_ns_lock(root->mnt, 0);
            rc = vfs_node_path(root->mnt, root->node, out, cap);
            if (locked) {
                vfs_ns_unlock(root->mnt);
            }
        }
        path_unlock(big);
        vfs_leave(root->mnt);
    }
    return rc;
}

int procfs_root_path(char *out)
{
    struct vfs_ref root;
    int rc, gone = 0;

    root.mnt = NULL;
    if (!current_proc || proc_dir_hold(current_proc, 1, &root) != 0 || !root.mnt) {
        out[0] = '/';
        out[1] = '\0';
        return 0;
    }
    rc = root_path_of(&root, 0, out, VFS_PATH_MAX, &gone);
    dir_let_go(&root);
    return rc;
}

/** The text of the root link of a process whose root is `root`, which the
 * caller holds, into `buf` of `cap` bytes: "/" for none, or the path of it
 * from the caller's root, with `path` and `named` as `root_path_of` takes them
 * and `path` of VFS_PATH_MAX bytes. The length, or an error. May sleep. */
static int root_link_text(const struct vfs_ref *root, int named, char *path, char *buf, int cap)
{
    int gone = 0, rc;

    if (!root->mnt) {
        return exe_put(buf, cap, 0, "/");
    }
    rc = root_path_of(root, named, path, VFS_PATH_MAX, &gone);
    if (rc == 0) {
        exe_relative(path);
        rc = exe_put(buf, cap, 0, path);
        rc = gone ? exe_put(buf, cap, rc, " (deleted)") : rc;
    }
    return rc;
}

/**
 * `procfs_readlink_dir` of the process `p`, which the caller holds. The
 * directory and the name the process has for it are taken as one program has
 * them, and read after, since the path may sleep.
 */
static int readlink_dir_of(const process_t *p, int root, char *buf, int cap)
{
    struct vfs_ref dir;
    char *path = NULL;
    int rc, n = 0;

    if (proc_dir_of(p, root, &dir) != 0) {
        return -ENOENT;
    }
    if (root && !(path = kmalloc(VFS_PATH_MAX))) {
        return -ENOMEM;
    }
    rc = procfs_trace_begin(p, 0);
    if (rc == 0) {
        rc = proc_dir_hold(p, root, &dir);
        if (rc == 0) {
            n = root ? proc_root_name_of(p, path, VFS_PATH_MAX) : proc_cwd_of(p, buf, cap);
        }
        proc_exec_read_unlock(p);
    }
    if (rc == 0) {
        if (root) {
            n = root_link_text(&dir, n == 0, path, buf, cap);
        } else if (n >= 0 && dir.mnt && vfs_dir_removed(dir.mnt, dir.node)) {
            n = exe_put(buf, cap, n, " (deleted)");
        }
        dir_let_go(&dir);
        rc = n;
    }
    kfree(path);
    return rc;
}

int procfs_readlink_dir(int pid, int root, char *buf, int cap)
{
    process_t *p = procfs_proc_ref(pid);
    int rc = p ? readlink_dir_of(p, root, buf, cap) : -ENOENT;

    proc_ref_put(p);
    return rc;
}

/** The working directory of `p` for a jump through its cwd link: 0 with its
 * mount and node in `out`, held (`proc_dir_hold`), as a walk goes on from a
 * held directory of any type; the length of its path in `buf` for one with no
 * mount; or -ENOENT when `p` has none. */
static int procfs_cwd_target(const process_t *p, struct vfs_ref *out, char *buf, int cap)
{
    if (proc_dir_hold(p, 0, out) != 0) {
        return -ENOENT;
    }
    return out->mnt ? 0 : proc_cwd_of(p, buf, cap);
}

/** Name a synthetic directory after releasing the descriptor table lock. */
static int procfs_dir_target(const struct synth_dir *sd, const struct vfs_mount *mnt, char *buf,
                             int cap)
{
    char path[64];
    int dir_pid, tid;

    if (mnt) {
        return procfs_dir_relative(sd, mnt, buf, cap);
    }
    if (procfs_dir_coords(sd, &dir_pid, &tid) != 0) {
        return -ENOENT;
    }
    synth_dir_path(sd->kind, dir_pid, tid, path, (int)sizeof(path));
    return exe_put(buf, cap, 0, path);
}

/** Get the object of a descriptor link under the table lock: 0 with its mount
 * and node in `out`, that of a synthetic directory among them when its
 * description holds one, which the caller holds before it lets the lock go, or
 * 1 for a synthetic directory with none, which the caller names after
 * unlocking. */
static int procfs_fd_target(const fd_entry_t *e, struct vfs_ref *out, struct synth_dir *sd)
{
    if (!e || !fd_entry_open(e))
        return -ENOENT;
    if (mq_fd_ref(e, out))
        return 0;
    if ((e->type == FD_TYPE_FILE || e->type == FD_TYPE_DIR) && e->ofd && e->ofd->vmnt) {
        out->mnt = e->ofd->vmnt;
        out->node = e->ofd->vnode;
        return 0;
    }
    if (e->type != FD_TYPE_SYNTH_DIR || !e->priv)
        return -ENOTDIR;
    *sd = *(const struct synth_dir *)e->priv;
    if (e->ofd && e->ofd->synth_mnt && e->ofd->synth_node &&
        (sd->own.kept || !synth_dir_of_proc(sd->kind))) {
        out->mnt = e->ofd->synth_mnt;
        out->node = e->ofd->synth_node;
        return 0;
    }
    if (sd->view.pidns_ino && e->ofd) {
        out->mnt = e->ofd->synth_mnt;
    }
    return 1;
}

/** `procfs_fd_target` of the descriptor `n` of `p`, with the object held and
 * its mount counted, or the mount alone for a name on it, under the table's
 * lock, a spinlock: a second round has the big lock when the node's hold needs
 * it (`vfs_try_hold`). -ENOENT for a process with no table. */
static int fd_target_hold(const process_t *p, int n, struct vfs_ref *out, struct synth_dir *sd)
{
    fd_table_t *table;
    uint32_t flags;
    int big = 0, rc;

    for (;;) {
        out->mnt = NULL;
        table = fd_table_lock_of(p, &flags);
        if (!table) {
            rc = -ENOENT;
            break;
        }
        rc = procfs_fd_target(n < table->cap ? fd_table_entry(table, n) : NULL, out, sd);
        if (rc == 0) {
            rc = vfs_try_hold(out);
        } else if (rc == 1 && out->mnt) {
            vfs_desc_open(out->mnt);
        }
        fd_table_unlock(table, flags);
        if (rc != -EAGAIN) {
            break;
        }
        bkl_enter();
        big = 1;
    }
    if (big) {
        bkl_exit();
    }
    return rc;
}

/** `procfs_link_target` of the process or thread `p`, which the caller
 * holds, once it is judged and kept from another program. */
static int link_target_of(const process_t *p, const struct vpath *vp, struct vfs_ref *out,
                          char *buf, int cap)
{
    struct synth_dir sd;
    int rc;

    if (vp->kind == VNODE_PROC_ROOT) {
        rc = proc_dir_hold(p, 1, out);
        if (rc == 0 && !out->mnt) {
            out->mnt = vfs_root_mount();
            out->node = out->mnt->root;
            vfs_ref_hold(out);
            vfs_desc_open(out->mnt);
        }
        return rc;
    }
    out->node = NULL;
    if (vp->kind == VNODE_PROC_CWD) {
        return procfs_cwd_target(p, out, buf, cap);
    }
    if (vp->procfd < 0) {
        return -ENOENT;
    }
    rc = fd_target_hold(p, vp->procfd, out, &sd);
    if (rc == 1) {
        rc = procfs_dir_target(&sd, out->mnt, buf, cap);
        if (rc < 0 && out->mnt) {
            vfs_desc_drop(out->mnt);
            out->mnt = NULL;
        }
    }
    return rc;
}

int procfs_link_target(const struct vpath *vp, struct vfs_ref *out, char *buf, int cap,
                       int use_real)
{
    process_t *p = procfs_proc_ref(procfs_resolve_id(vp));
    int rc = p ? procfs_trace_begin(p, use_real) : -ENOENT;

    out->mnt = NULL;
    if (rc == 0) {
        rc = link_target_of(p, vp, out, buf, cap);
        proc_exec_read_unlock(p);
    }
    proc_ref_put(p);
    return rc;
}

/**
 * Write the mount-table path of the node `ref` that the descriptor `fd`
 * names into `path`, within `cap` bytes. A file is named by its entry, and
 * one whose entry was removed by the name it had, which only `source`, a
 * bind's source, accepts, as Linux binds a file it reaches through a
 * descriptor whatever became of its name; otherwise -ENOENT. A synthetic
 * node is named by the path its open recorded from the root of the mount
 * table (`synth_path_record`), so that a chroot or pivot_root since does not
 * move it.
 */
static int mount_fd_path(const fd_entry_t *fd, const struct vfs_ref *ref, char *path, uint32_t cap,
                         int source)
{
    const struct open_file *file = fd->ofd;
    struct vfs_mount *mnt = ref->mnt;
    const char *name;
    int deleted, locked, rc;

    if (ref->node == mnt->root) {
        name = mnt->covered_path;
    } else if (file->synth_mnt) {
        name = fd_opened_whole(file);
        if (!name && fd->type == FD_TYPE_SYNTH_DIR && fd->priv) {
            const struct synth_dir *sd = fd->priv;

            synth_dir_path(sd->kind, sd->pid, sd->tid, path, (int)cap);
            return 0;
        }
    } else if (file->name) {
        locked = path_ns_lock(mnt, 1);
        rc = vfs_name_path(file->name, ref->node, path, cap, &deleted);
        if (locked) {
            vfs_ns_unlock(mnt);
        }
        return rc == 0 && deleted && !source ? -ENOENT : rc;
    } else {
        return vfs_node_path(mnt, ref->node, path, cap);
    }
    if (!name) {
        return -EINVAL;
    }
    if (k_strlen(name) >= cap) {
        return -ENAMETOOLONG;
    }
    k_strncpy(path, name, cap);
    return 0;
}

/**
 * The node a description names, into `out`: a file's or directory's of a
 * mounted type or the KRFFS root, the device node of tmpfs or ext2 a device
 * was opened through, or a synthetic node opened by path; `out->mnt` NULL
 * for none.
 */
static void fd_object(const struct open_file *file, struct vfs_ref *out)
{
    if (file->vmnt) {
        out->mnt = file->vmnt;
        out->node = file->vnode;
    } else if (file->dev_mnt) {
        out->mnt = file->dev_mnt;
        out->node = file->dev_node;
    } else {
        out->mnt = file->synth_mnt;
        out->node = file->synth_node;
    }
}

/** Whether a mount operation may take a place on `mnt` for `how`: the
 * caller's namespace sees it, or with PROCFS_FD_TREE no one does yet. */
static int fd_mount_taken(const struct vfs_mount *mnt, int how)
{
    return how == PROCFS_FD_DIR || vfs_mount_seen(mnt) ||
           (how == PROCFS_FD_TREE && vfs_mount_detached(mnt));
}

/** Whether the node of the descriptor's copy `copy` is held and named under the
 * big lock: that of a type which needs it (`reads_unlocked`), but for a node of
 * /proc, /sys or /dev, whose path the description has from its open. */
static int fd_ref_big(const fd_entry_t *copy)
{
    struct vfs_ref at;

    if (!copy->ofd) {
        return 0;
    }
    fd_object(copy->ofd, &at);
    return at.mnt && !vfs_mount_base(at.mnt)->type->reads_unlocked &&
           !vfs_synth_vpath(at.mnt, at.node);
}

/** The part of `procfs_fd_ref` after the descriptor is found: the node of its
 * copy `copy`, which this takes over, under the big lock where `fd_ref_big`
 * says. */
static int fd_ref_taken(fd_entry_t *copy, struct vfs_ref *out, char *path, int how,
                        struct fd_kept **kept)
{
    int mount = how != PROCFS_FD_DIR;
    struct open_file *file;
    struct fd_kept *k;
    fd_entry_t *fd;
    int rc;

    k = fd_keep_copy(copy, &fd);
    if (!k) {
        return -ENOMEM;
    }
    rc = mount ? -EINVAL : -ENOTDIR;
    file = fd->ofd;
    if (file && (mount || fd->type == FD_TYPE_DIR || fd->type == FD_TYPE_SYNTH_DIR)) {
        fd_object(file, out);
        if (out->mnt && out->node && fd_mount_taken(out->mnt, how)) {
            rc = vfs_enter_held(out->mnt);
            if (rc == 0) {
                fd_object(file, out); /* a write may move a KRFFS node meanwhile */
                vfs_ref_hold(out);
                if (path) {
                    rc = mount_fd_path(fd, out, path, VFS_PATH_MAX, how == PROCFS_FD_SOURCE);
                }
                if (rc != 0) {
                    vfs_ref_release(out);
                }
            }
        }
    }
    if (rc != 0) {
        fd_unkeep(k);
        return rc;
    }
    *kept = k;
    return 0;
}

/** `fd_ref_taken` of the copy `copy`, with the big lock for a node that needs
 * it. */
static int fd_ref_of(fd_entry_t *copy, struct vfs_ref *out, char *path, int how,
                     struct fd_kept **kept)
{
    int big = !bkl_held() && fd_ref_big(copy), rc;

    if (big) {
        bkl_enter();
    }
    rc = fd_ref_taken(copy, out, path, how, kept);
    if (big) {
        bkl_exit();
    }
    return rc;
}

int procfs_fd_ref(const struct vpath *vp, struct vfs_ref *out, char *path, int how,
                  struct fd_kept **kept)
{
    fd_entry_t copy;
    int rc = procfs_fd_hold(procfs_resolve_id(vp), vp->procfd, 0, &copy);

    *kept = NULL;
    return rc != 0 ? rc : fd_ref_of(&copy, out, path, how, kept);
}

int procfs_own_fd_ref(int fd, struct vfs_ref *out, char *path, int how, struct fd_kept **kept)
{
    fd_entry_t copy;

    *kept = NULL;
    if (fd < 0 || fd_peek_hold(current_proc, fd, &copy) != 0) {
        return -EBADF;
    }
    return fd_ref_of(&copy, out, path, how, kept);
}

/**
 * Append to `t` the bytes of `mm` from `start` to `end`, or, when `to_nul`
 * is set, through the first NUL among them, that NUL included: the strings
 * of a program's arguments, as its initial stack has them.
 *
 * The caller holds a user's count of `mm` for the reads, which may sleep,
 * bringing in a page of a file the process maps; the process may end, be
 * reaped or execute another program meanwhile, so nothing of the process is
 * read here. Each read stays within one page, so a page the address space
 * cannot read ends the text there and keeps the bytes before it, as Linux's
 * access_remote_vm does; so does SIGKILL ending the wait for the regions'
 * lock, which access_remote_vm waits for with `mmap_read_lock_killable`.
 */
static void ap_memory(struct procfs_text *t, struct mm *mm, uintptr_t start, uintptr_t end,
                      int to_nul)
{
    char chunk[128];

    while (start < end) {
        uintptr_t page_left = (uintptr_t)PAGE_SIZE - (start & ((uintptr_t)PAGE_SIZE - 1));
        uint32_t n =
            end - start < sizeof(chunk) ? (uint32_t)(end - start) : (uint32_t)sizeof(chunk);
        uint32_t i;

        if (n > page_left) {
            n = (uint32_t)page_left;
        }
        if (paging_access(mm, start, chunk, n, PAGING_ACCESS_KILLABLE) != 0) {
            return;
        }
        for (i = 0; i < n; i++) {
            ap_ch(t, chunk[i]);
            if (to_nul && chunk[i] == '\0') {
                return;
            }
        }
        start += n;
    }
}

/**
 * Format /proc/<pid>/cmdline of `p` into `t`, returning its length.
 *
 * The arguments as the program's initial stack has them, each ended by a
 * NUL, read through its address space: a program that rewrote them shows
 * what it wrote, as on Linux. One whose last argument no longer ends in a
 * NUL has set a title over them, as setproctitle(3) and Perl's $0 do, which
 * may run on into the environment strings that follow them; then, as Linux
 * does (fs/proc/base.c, get_mm_proctitle), the title alone shows: the first
 * page from the first argument, within the arguments and an environment
 * that follows them, up to its first NUL. A process with no address space,
 * or none of its arguments kept, shows its name as the one argument.
 *
 * The address space and its bounds are read from `p` once, before the first
 * read, which may sleep, and one count of that address space is held across
 * every read, since an exec meanwhile gives `p` another.
 */
static int procfs_gen_cmdline(struct procfs_text *t, process_t *p)
{
    struct mm *mm;
    int i;

    mm = proc_get_mm(p);
    if (mm && mm->arg_end > mm->arg_start) {
        uintptr_t start = mm->arg_start;
        uintptr_t end = mm->arg_end;
        uintptr_t env_start = mm->env_start;
        uintptr_t env_end = mm->env_end;
        char last = '\0';

        if (paging_access(mm, end - 1, &last, 1, PAGING_ACCESS_KILLABLE) != 0 || last == '\0') {
            ap_memory(t, mm, start, end, 0);
        } else {
            if (env_start == end && env_end > end) {
                end = env_end;
            }
            if (end - start > PAGE_SIZE) {
                end = start + PAGE_SIZE;
            }
            ap_memory(t, mm, start, end, 1);
        }
        mm_put(mm);
        return t->len;
    }
    mm_put(mm);
    for (i = 0; i < (int)sizeof(p->comm) && p->comm[i]; i++) {
        ap_ch(t, p->comm[i]);
    }
    if (t->len > 0) {
        ap_ch(t, '\0'); /* argv[0] terminator */
    }
    return t->len;
}

/** /proc/<pid>/auxv: the auxiliary vector the program was given, the words
 * of its initial stack as the address space keeps them, 4 bytes each for an
 * i386 program, through its AT_NULL pair; -EACCES for a caller
 * `procfs_may_read_mem` refuses. */
static int procfs_gen_auxv(struct procfs_text *t, process_t *p)
{
    struct mm *mm;
    uint32_t word, pair, i;
    int rc = procfs_mm_judged(p, 0, &mm);

    if (rc != 0 || !mm) {
        mm_put(mm);
        return rc != 0 ? rc : t->len;
    }
    word = (uint32_t)sizeof(mm->auxv[0]);
    if (mm->compat) {
        word = 4u;
    }
    for (pair = 0; (pair + 1u) * 2u * word <= sizeof(mm->auxv); pair++) {
        const uint8_t *at = (const uint8_t *)mm->auxv + pair * 2u * word;
        uint8_t type = 0;

        for (i = 0; i < 2u * word; i++) {
            ap_ch(t, (char)at[i]);
            type |= i < word ? at[i] : 0u;
        }
        if (type == 0) {
            break;
        }
    }
    mm_put(mm);
    return t->len;
}

/** The children of the process `tgid` that the reader's PID namespace sees,
 * in the order each became its child: their number, and the PIDs of the
 * first `room` of them in `ids`. The list lock is held for the walk, under
 * which the heap must not be asked for room. */
static int children_seen(uint32_t tgid, uint32_t *ids, int room)
{
    uint32_t id, flags = tasklist_read_lock();
    const process_t *c;
    int n = 0;

    for (c = proc_children(tgid); c; c = c->ppid_link.next) {
        id = c->state != PROC_UNUSED && c->parent_pid == tgid ? pid_seen(c->pid) : 0;
        if (id == 0) {
            continue;
        }
        if (n < room) {
            ids[n] = id;
        }
        n++;
    }
    tasklist_read_unlock(flags);
    return n;
}

/**
 * /proc/<pid>/task/<tid>/children: the PID of each child of the process,
 * as the reader's PID namespace sees it, each followed by one space, in the
 * order each became its child. A child records the process that made it and
 * not the thread, so the file of the leader lists every child, and the file
 * of any other thread is empty; Linux lists each thread's own.
 */
static int procfs_gen_children(struct procfs_text *t, const process_t *p)
{
    uint32_t *ids;
    int i, n, room;

    if (p->pid != p->tgid) {
        return t->len;
    }
    n = children_seen(p->tgid, NULL, 0);
    if (n == 0) {
        return t->len;
    }
    ids = kmalloc((size_t)n * sizeof(*ids));
    if (!ids) {
        return -ENOMEM;
    }
    room = n;
    n = children_seen(p->tgid, ids, room);
    for (i = 0; i < n && i < room; i++) {
        ap_u32(t, ids[i]);
        ap_ch(t, ' ');
    }
    kfree(ids);
    return t->len;
}

/** /proc/<pid>/comm: the program name and a newline. */
static int procfs_gen_comm(struct procfs_text *t, process_t *p)
{
    int i;

    for (i = 0; i < (int)sizeof(p->comm) && p->comm[i]; i++) {
        ap_ch(t, p->comm[i]);
    }
    ap_ch(t, '\n');
    return t->len;
}

/** Append `v` as lowercase hex digits, at least `width` of them, as
 * /proc/<pid>/maps and status write numbers. */
static void ap_xlow(struct procfs_text *t, unsigned long v, int width)
{
    static const char digits[] = "0123456789abcdef";
    int i;

    while (width < (int)sizeof(v) * 2 && (v >> (width * 4)) != 0) {
        width++;
    }
    for (i = width - 1; i >= 0; i--) {
        ap_ch(t, digits[(v >> (i * 4)) & 0xFu]);
    }
}

/* What /proc/<pid>/syscall shows of a thread. */
struct thread_entry {
    const char *fixed; /* the whole text, for a thread with no frame to show */
    int nr;            /* the call's number, or negative for none */
    unsigned long args[6];
    unsigned long sp;
    unsigned long pc;
};

/** Read into `e` what `procfs_gen_syscall` shows of the thread `p`. */
static void thread_entry_of(const process_t *p, struct thread_entry *e)
{
    const isr_params_t *tf;

    e->fixed = p != current_proc && (p->state == PROC_READY || p->state == PROC_RUNNING)
                   ? "running\n"
               : p->state == PROC_ZOMBIE ? "-1 0x0 0x0\n"
               : proc_is_kthread(p)      ? "0 0x0 0x0 0x0 0x0 0x0 0x0 0x0 0x0\n"
                                         : NULL;
    if (e->fixed) {
        return;
    }
    tf = proc_user_frame(p);
    e->nr = FRAME_SYSCALL(tf) ? (int)p->orig_nr : -1;
    if (e->nr >= 0) {
        e->args[0] = SC_ARG(tf, 0);
        e->args[1] = SC_ARG(tf, 1);
        e->args[2] = SC_ARG(tf, 2);
        e->args[3] = SC_ARG(tf, 3);
        e->args[4] = SC_ARG(tf, 4);
        e->args[5] = SC_ARG(tf, 5);
    }
    e->sp = (unsigned long)FRAME_SP(tf);
    e->pc = (unsigned long)FRAME_PC(tf);
}

/**
 * /proc/<pid>/syscall, in the forms of Linux's `proc_pid_syscall`:
 * "running" for a thread that is ready or on a processor, other than the
 * caller; otherwise, from the frame of the thread's entry to the kernel,
 * "NR A0 A1 A2 A3 A4 A5 SP PC" when that entry was a system call, with the
 * number as a tracer left it (`orig_nr`) and the arguments of the call's
 * ABI, i386's for an `int $0x80` on x86-64; "NR SP PC" when that number is
 * negative, and "-1 SP PC" when the entry was a fault or an interrupt, or
 * after a signal handler's return. A leader that
 * has ended reads "-1 0x0 0x0", as Linux's, whose stack is gone, does. A
 * sleeping kernel thread, one with no address space outside an exit, reads
 * number 0 and every other field 0x0: Linux's has a stack, and the frame
 * `copy_thread` zeroes for it gives `orig_ax` 0. An exiting thread past its
 * address space still has its user frame. All but the number are in hex.
 * -EPERM for a caller `procfs_may_read_mem` refuses, as Linux's
 * `lock_trace` answers its PTRACE_MODE_ATTACH_FSCREDS check; the file's
 * mode of 0400 is the open's (`procfs_owner_may_open`). The open makes the
 * text only to see that it can be made, and the first read makes it again
 * (`procfs_read`), as Linux's seq_file makes it, so the caller's own thread
 * shows the read, and a caller the ptrace check refuses opens the file and
 * gets EPERM from its reads.
 */
static int procfs_gen_syscall(struct procfs_text *t, process_t *p)
{
    struct thread_entry e;
    int i, rc = procfs_trace_begin(p, 0);

    if (rc != 0) {
        return rc == -EACCES ? -EPERM : rc;
    }
    thread_entry_of(p, &e);
    proc_exec_read_unlock(p);
    if (e.fixed) {
        ap_str(t, e.fixed);
        return t->len;
    }
    ap_int(t, e.nr);
    for (i = 0; e.nr >= 0 && i < 6; i++) {
        ap_str(t, " 0x");
        ap_xlow(t, e.args[i], 1);
    }
    ap_str(t, " 0x");
    ap_xlow(t, e.sp, 1);
    ap_str(t, " 0x");
    ap_xlow(t, e.pc, 1);
    ap_ch(t, '\n');
    return t->len;
}

/**
 * The name of the function thread `p` sleeps in, as /proc/<pid>/wchan gives
 * it: the name its wait recorded while it is blocked, Linux's
 * `do_signal_stop` or `ptrace_stop` while it is stopped, and NULL while it
 * runs, is ready to, or has ended, as Linux's `get_wchan` gives 0 then.
 */
static const char *procfs_wchan(const process_t *p)
{
    if (p->state == PROC_BLOCKED) {
        return p->wchan;
    }
    if (p->state == PROC_STOPPED) {
        return p->ptrace_status != 0 ? "ptrace_stop" : "do_signal_stop";
    }
    return NULL;
}

/** /proc/<pid>/wchan: `procfs_wchan`'s name with no newline, or "0" for
 * none and for a caller `procfs_may_read_mem` refuses, as Linux gives 0 to
 * a reader that fails its PTRACE_MODE_READ check. */
static int procfs_gen_wchan(struct procfs_text *t, process_t *p)
{
    const char *name = NULL;

    if (procfs_trace_begin(p, 0) == 0) {
        name = procfs_wchan(p);
        proc_exec_read_unlock(p);
    }
    ap_str(t, name ? name : "0");
    return t->len;
}

/**
 * /proc/<pid>/schedstat, as Linux's `proc_pid_schedstat` prints the
 * thread's sched_info: its run time in nanoseconds, `se.sum_exec_runtime`
 * as the scheduler last charged it, the nanoseconds it waited ready on a
 * run queue and the times it was switched onto a processor (process.h's
 * `run_delay` and `pcount`), read together under the run queues' lock so
 * that i686 reads no 64-bit value half written.
 */
static int procfs_gen_schedstat(struct procfs_text *t, process_t *p)
{
    uint64_t runtime, delay;
    unsigned long count;
    uint32_t flags;

    flags = sched_lock_take();
    runtime = p->se.sum_exec_runtime;
    delay = p->run_delay;
    count = p->pcount;
    sched_lock_give(flags);
    ap_u64(t, runtime);
    ap_ch(t, ' ');
    ap_u64(t, delay);
    ap_ch(t, ' ');
    ap_ulong(t, count);
    ap_ch(t, '\n');
    return t->len;
}

/** Append `v` as signed decimal, right-aligned in `width` places: printf's
 * "%Nlld". */
static void ap_s64_width(struct procfs_text *t, int64_t v, int width)
{
    char tmp[24];
    uint64_t mag = v < 0 ? 0u - (uint64_t)v : (uint64_t)v;
    int n = diskinfo_u64_dec(tmp, (int)sizeof(tmp), mag) + (v < 0);

    while (n++ < width) {
        ap_ch(t, ' ');
    }
    if (v < 0) {
        ap_ch(t, '-');
    }
    ap_str(t, tmp);
}

/** Append a line of Linux's /proc/<pid>/sched for a count: `name` in 45
 * places, a colon and `v` in 21 (debug.c's `__PS`). */
static void ap_sched_num(struct procfs_text *t, const char *name, int64_t v)
{
    int n = (int)k_strlen(name);

    ap_str(t, name);
    while (n++ < 45) {
        ap_ch(t, ' ');
    }
    ap_ch(t, ':');
    ap_s64_width(t, v, 21);
    ap_ch(t, '\n');
}

/** Append a line of Linux's /proc/<pid>/sched for a time of `ns`
 * nanoseconds, as milliseconds with six decimals (debug.c's `__PSN` and
 * `SPLIT_NS`): the whole milliseconds in 14 places, rounded toward zero and
 * signed, so that a time above -1 ms shows no sign, then the remainder. */
static void ap_sched_ns(struct procfs_text *t, const char *name, int64_t ns)
{
    uint64_t mag = ns < 0 ? 0u - (uint64_t)ns : (uint64_t)ns, rem, ms;
    char low[8];
    int n = (int)k_strlen(name), i;

    ms = tick_div64(mag, 1000000u, &rem);
    ap_str(t, name);
    while (n++ < 45) {
        ap_ch(t, ' ');
    }
    ap_ch(t, ':');
    ap_s64_width(t, ns < 0 ? -(int64_t)ms : (int64_t)ms, 14);
    ap_ch(t, '.');
    for (i = 5; i >= 0; i--) {
        low[i] = (char)('0' + (int)(rem % 10u));
        rem /= 10u;
    }
    low[6] = '\0';
    ap_str(t, low);
    ap_ch(t, '\n');
}

/* The schedstats /proc/<pid>/sched shows while kernel.sched_schedstats is
 * 1, in debug.c's order, each a member of struct sched_statistics and 1 for
 * a time, which `ap_sched_ns` prints. */
static const struct {
    const char *name;
    size_t off;
    int ns;
} sched_stat_rows[] = {
#define SCHED_STAT(f, ns) {#f, offsetof(struct sched_statistics, f), ns}
    SCHED_STAT(sum_sleep_runtime, 1),
    SCHED_STAT(sum_block_runtime, 1),
    SCHED_STAT(wait_start, 1),
    SCHED_STAT(sleep_start, 1),
    SCHED_STAT(block_start, 1),
    SCHED_STAT(sleep_max, 1),
    SCHED_STAT(block_max, 1),
    SCHED_STAT(exec_max, 1),
    SCHED_STAT(slice_max, 1),
    SCHED_STAT(wait_max, 1),
    SCHED_STAT(wait_sum, 1),
    SCHED_STAT(wait_count, 0),
    SCHED_STAT(iowait_sum, 1),
    SCHED_STAT(iowait_count, 0),
    SCHED_STAT(nr_migrations_cold, 0),
    SCHED_STAT(nr_failed_migrations_affine, 0),
    SCHED_STAT(nr_failed_migrations_running, 0),
    SCHED_STAT(nr_failed_migrations_hot, 0),
    SCHED_STAT(nr_forced_migrations, 0),
    SCHED_STAT(nr_wakeups, 0),
    SCHED_STAT(nr_wakeups_sync, 0),
    SCHED_STAT(nr_wakeups_migrate, 0),
    SCHED_STAT(nr_wakeups_local, 0),
    SCHED_STAT(nr_wakeups_remote, 0),
    SCHED_STAT(nr_wakeups_affine, 0),
    SCHED_STAT(nr_wakeups_affine_attempts, 0),
    SCHED_STAT(nr_wakeups_passive, 0),
    SCHED_STAT(nr_wakeups_idle, 0)
#undef SCHED_STAT
};

/* What /proc/<pid>/sched shows of one thread, copied under the run queues'
 * lock so that every 64-bit value is whole and all are of one moment. */
struct sched_snap {
    struct sched_entity se;
    unsigned long nvcsw;
    unsigned long nivcsw;
    int policy;
    int prio;
    int stats; /* kernel.sched_schedstats at the copy */
};

/**
 * /proc/<pid>/sched and /proc/<pid>/task/<tid>/sched, as Linux 6.12's
 * `proc_sched_show_task` prints them (kernel/sched/debug.c:1168) for
 * Debian's configuration: the thread's name, id in the reader's PID
 * namespace and its process's thread count, then its entity's start of
 * charging, virtual runtime, run time and migrations; the schedstats while
 * they are kept; its switches; its weight and load averages; its policy,
 * priority and, for an ordinary thread, its slice; and the nanoseconds
 * between two readings of the clock. Rach2 balances no NUMA memory, so the
 * NUMA lines of a kernel with CONFIG_NUMA_BALANCING are left out. The
 * averages and ratios are Linux's: `avg_atom` is the run time per switch
 * and `avg_per_cpu` per migration, -1 for none, in nanoseconds.
 */
static int procfs_gen_sched(struct procfs_text *t, process_t *p)
{
    struct sched_snap *s;
    uint64_t switches, rem;
    int64_t t0, t1;
    uint32_t flags;
    unsigned int i;

    s = kmalloc(sizeof(*s));
    if (!s) {
        t->nomem = 1;
        return -1;
    }
    flags = sched_lock_take();
    s->se = p->se;
    s->nvcsw = p->nvcsw;
    s->nivcsw = p->nivcsw;
    s->policy = p->sched_policy;
    s->prio = procfs_task_prio(p);
    s->stats = fair_schedstats;
    sched_lock_give(flags);
    for (i = 0; i < sizeof(p->comm) && p->comm[i]; i++) {
        ap_ch(t, p->comm[i]);
    }
    ap_str(t, " (");
    ap_int(t, (int)pid_seen(p->pid));
    ap_str(t, ", #threads: ");
    ap_u32(t, p->tg->live);
    ap_str(t, ")\n");
    ap_str(t, "-------------------------------------------------------------------\n");
    ap_sched_ns(t, "se.exec_start", (int64_t)s->se.exec_start);
    ap_sched_ns(t, "se.vruntime", (int64_t)s->se.vruntime);
    ap_sched_ns(t, "se.sum_exec_runtime", (int64_t)s->se.sum_exec_runtime);
    ap_sched_num(t, "se.nr_migrations", (int64_t)s->se.nr_migrations);
    switches = (uint64_t)s->nvcsw + (uint64_t)s->nivcsw;
    if (s->stats) {
        for (i = 0; i < sizeof(sched_stat_rows) / sizeof(sched_stat_rows[0]); i++) {
            int64_t v;

            k_memcpy(&v, (const char *)&s->se.stats + sched_stat_rows[i].off, sizeof(v));
            if (sched_stat_rows[i].ns) {
                ap_sched_ns(t, sched_stat_rows[i].name, v);
            } else {
                ap_sched_num(t, sched_stat_rows[i].name, v);
            }
        }
        ap_sched_ns(t, "avg_atom",
                    switches ? (int64_t)tick_div64(s->se.sum_exec_runtime, switches, &rem) : -1);
        ap_sched_ns(t, "avg_per_cpu",
                    s->se.nr_migrations
                        ? (int64_t)tick_div64(s->se.sum_exec_runtime, s->se.nr_migrations, &rem)
                        : -1);
    }
    ap_sched_num(t, "nr_switches", (int64_t)switches);
    ap_sched_num(t, "nr_voluntary_switches", (int64_t)s->nvcsw);
    ap_sched_num(t, "nr_involuntary_switches", (int64_t)s->nivcsw);
    ap_sched_num(t, "se.load.weight", (int64_t)s->se.load.weight);
    ap_sched_num(t, "se.avg.load_sum", (int64_t)s->se.avg.load_sum);
    ap_sched_num(t, "se.avg.runnable_sum", (int64_t)s->se.avg.runnable_sum);
    ap_sched_num(t, "se.avg.util_sum", (int64_t)s->se.avg.util_sum);
    ap_sched_num(t, "se.avg.load_avg", (int64_t)s->se.avg.load_avg);
    ap_sched_num(t, "se.avg.runnable_avg", (int64_t)s->se.avg.runnable_avg);
    ap_sched_num(t, "se.avg.util_avg", (int64_t)s->se.avg.util_avg);
    ap_sched_num(t, "se.avg.last_update_time", (int64_t)s->se.avg.last_update_time);
    /* util_est without its top bit, UTIL_AVG_UNCHANGED (sched.h:4774) */
    ap_sched_num(t, "se.avg.util_est", (int64_t)(s->se.avg.util_est & 0x7FFFFFFFu));
    ap_sched_num(t, "policy", s->policy);
    ap_sched_num(t, "prio", s->prio);
    if (s->policy == SCHED_DEADLINE) {
        ap_sched_num(t, "dl.runtime", 0);
        ap_sched_num(t, "dl.deadline", 0);
    } else if (s->policy == SCHED_OTHER || s->policy == SCHED_BATCH || s->policy == SCHED_IDLE) {
        ap_sched_num(t, "se.slice", (int64_t)s->se.slice);
    }
    kfree(s);
    t0 = rtc_monotonic_ns();
    t1 = rtc_monotonic_ns();
    ap_sched_num(t, "clock-delta", t1 - t0);
    return t->nomem ? -1 : t->len;
}

/**
 * /proc/<pid>/autogroup, as Linux's `proc_sched_autogroup_show_task`
 * prints it (kernel/sched/autogroup.c:271-283): the session group's id and
 * nice value, "/autogroup-ID nice N", or nothing for a process in the root
 * group. Its length, or -1 for no memory.
 */
static int procfs_gen_autogroup(struct procfs_text *t, process_t *p)
{
    unsigned long id;
    int nice;

    if (autogroup_show(p, &id, &nice)) {
        ap_str(t, "/autogroup-");
        ap_ulong(t, id);
        ap_str(t, " nice ");
        ap_int(t, nice);
        ap_ch(t, '\n');
    }
    return t->nomem ? -1 : t->len;
}

/**
 * Clear thread `pid`'s schedstats, as a write of anything to
 * /proc/<pid>/sched does (Linux's `proc_sched_set_task`). 0, or -ESRCH for
 * a thread that has gone.
 */
static int procfs_sched_clear(int pid)
{
    process_t *p = procfs_proc_ref(pid);
    uint32_t flags;

    if (!p) {
        return -ESRCH;
    }
    flags = sched_lock_take();
    k_memset(&p->se.stats, 0, sizeof(p->se.stats));
    sched_lock_give(flags);
    proc_ref_put(p);
    return 0;
}

/** One mapped file's name for one reading of maps, smaps or numa_maps. */
struct maps_name {
    struct vm_file *file; /* held by a reference until `maps_names_free` */
    char *path;           /* its /proc link target, or NULL with no room */
};

/** The names `procfs_maps_names` built for the mapped files of a process,
 * in the order of their regions, so that each region's file is found at or
 * just before `next`, the entry after the last one found, and for the
 * program and the dynamic linker of `mm`. */
struct maps_names {
    struct maps_name *v;
    uint32_t n;
    uint32_t next;
    struct mm *mm; /* a user's count until `maps_names_free`; NULL for none */
    char *exe;     /* the program's present path, or NULL with none */
    char *interp;  /* the dynamic linker's present path, or NULL */
};

/** The name in `mn` of the mapped file `f`, or NULL when it has none. */
static const char *maps_name_of(struct maps_names *mn, const struct vm_file *f)
{
    uint32_t i;

    if (mn->next < mn->n && mn->v[mn->next].file == f) {
        return mn->v[mn->next++].path;
    }
    if (mn->next > 0 && mn->v[mn->next - 1].file == f) {
        return mn->v[mn->next - 1].path;
    }
    for (i = 0; i < mn->n; i++) {
        if (mn->v[i].file == f) {
            mn->next = i + 1;
            return mn->v[i].path;
        }
    }
    return NULL;
}

/** The path /proc/<pid>/maps gives region `r` of `mm`: the path its object
 * was given, the name `mn` holds for the file it maps, which for the vDSO's
 * two regions is [vvar] or [vdso] (`vdso_map`), [heap], [stack], the
 * program for the segments of its image, which lie below the heap, the
 * dynamic linker for the segments of its own, above it, or none. The program
 * and the linker are named as `mn` named their files at this reading, or by
 * the paths exec recorded when it has no name for them. */
static const char *maps_path(const struct mm *mm, const vma_t *r, struct maps_names *mn)
{
    const char *name;
    int now = mn && mn->mm == mm;

    if (r->file && r->file->path) {
        return r->file->path;
    }
    if (r->file && mn && (name = maps_name_of(mn, r->file)) != NULL) {
        return name;
    }
    if (r->type == VM_HEAP) {
        return "[heap]";
    }
    if (r->type == VM_STACK) {
        return "[stack]";
    }
    if (r->type == VM_CODE || r->type == VM_DATA) {
        if (r->end <= mm->vm.heap_start) {
            return now && mn->exe ? mn->exe : mm->exe;
        }
        return now && mn->interp ? mn->interp : mm->interp;
    }
    return NULL;
}

static void procfs_file_target(struct procfs_text *t, const fd_entry_t *e);

/** Whether `procfs_maps_names` names the file region `r` maps: a mapped
 * file with an open description and no path of its own. The segments of the
 * program and of the dynamic linker are named from the address space's
 * descriptions of their files (`maps_exe_name`). */
static int maps_named(const vma_t *r)
{
    return r->file && !r->file->path && r->type != VM_CODE && r->type != VM_DATA &&
           filemap_entry(r->file);
}

/** The present path of the program's or the dynamic linker's description
 * `file`, from the reader's root, with " (deleted)" once its name is gone,
 * as /proc/PID/exe reads (`exe_text`); `recorded`, the path exec found it
 * at, stands for a name the file system cannot rebuild. A new string from
 * the heap, or NULL for no file or no room. It may sleep. */
static char *maps_exe_name(struct open_file *file, const char *recorded)
{
    static const char mark[] = " (deleted)";
    char *now, *name;
    const char *base;
    size_t len;
    int deleted;
    int err;

    if (!file) {
        return NULL;
    }
    now = exe_file_path(file, &deleted, &err); /* a read that failed shows the recorded name */
    base = now ? now : recorded;
    if (!base) {
        return NULL;
    }
    if (!deleted) {
        if (now) {
            return now;
        }
        len = k_strlen(base);
        if ((name = kmalloc(len + 1)) != NULL) {
            k_memcpy(name, base, len + 1);
        }
        return name;
    }
    len = k_strlen(base);
    if ((name = kmalloc(len + sizeof(mark))) != NULL) {
        k_memcpy(name, base, len);
        k_memcpy(name + len, mark, sizeof(mark));
    }
    kfree(now);
    return name;
}

/**
 * Name into `mn` each mapped file of the process `p` that has no path of its
 * own, with the path its /proc link target gives it from the reader's root,
 * as Linux's show_map_vma names a region's file with d_path at each reading
 * (fs/proc/task_mmu.c:258-268, fs/d_path.c:265-286). The names are built for
 * each reading and kept by none, since a reader with another root sees
 * another path. Building a path may sleep and the regions may change
 * meanwhile, so the files are gathered first under the regions' lock, each
 * with a reference, and named after; a file a region gained since, or one the
 * heap had no room to name, is shown without a path. The
 * program and the dynamic linker are named from the files of the address
 * space, held in `mn`, as Linux names their regions by their vm_file at each
 * reading, with " (deleted)" from d_path once the file is unlinked
 * (fs/proc/task_mmu.c:258-268, fs/d_path.c:286-287).
 * A user's count of the address space is held in `mn` from the look at the
 * caller's rights (`procfs_mm_judged`) to `maps_names_free`, so that the
 * regions and the program's files stay while the target ends or runs another
 * program meanwhile; the caller shows that address space, as Linux shows the
 * one the open of the file judged (fs/proc/task_mmu.c). It is NULL for a
 * process that has none any more.
 * The regions' lock is waited for as Linux's m_start waits for it, with
 * `mmap_read_lock_killable`: 0; -EACCES for a caller that may not trace the
 * process; or -EINTR when SIGKILL ended a wait. What `mn` holds is the
 * caller's to free, whatever the answer.
 */
static int maps_names_fill(const process_t *p, struct maps_names *mn)
{
    struct mm *mm;
    const vma_t *r;
    uint32_t n = 0, i;
    int rc;

    k_memset(mn, 0, sizeof(*mn));
    rc = procfs_mm_judged(p, 0, &mm);
    mn->mm = mm;
    if (rc != 0 || !mm) {
        return rc;
    }
    mn->exe = maps_exe_name(mm->exe_file, mm->exe);
    mn->interp = maps_exe_name(mm->interp_file, mm->interp);
    if (mm_read_begin_killable(mm) != 0) {
        return -EINTR;
    }
    for (r = vm_first(&mm->vm); r; r = vm_next(r)) {
        n += maps_named(r);
    }
    mm_read_end(mm);
    if (n == 0 || (mn->v = kmalloc(n * sizeof(*mn->v))) == NULL) {
        return 0;
    }
    if (p->mm != mm) {
        kfree(mn->v);
        mn->v = NULL;
        return 0;
    }
    if (mm_read_begin_killable(mm) != 0) {
        return -EINTR;
    }
    for (r = vm_first(&mm->vm); r && mn->n < n; r = vm_next(r)) {
        if (maps_named(r) && (mn->n == 0 || mn->v[mn->n - 1].file != r->file)) {
            vm_file_get(r->file);
            mn->v[mn->n].file = r->file;
            mn->v[mn->n].path = NULL;
            mn->n++;
        }
    }
    mm_read_end(mm);
    for (i = 0; i < mn->n; i++) {
        struct procfs_text name;

        procfs_text_init(&name);
        procfs_file_target(&name, filemap_entry(mn->v[i].file));
        if (!name.nomem && name.len > 0 &&
            (mn->v[i].path = kmalloc((uint32_t)name.len + 1u)) != NULL) {
            k_memcpy(mn->v[i].path, name.buf, (uint32_t)name.len);
            mn->v[i].path[name.len] = '\0';
        }
        kfree(name.buf);
    }
    return 0;
}

/** `maps_names_fill`, with -ENOENT for a process that was reaped while the
 * names were made. */
static int procfs_maps_names(const process_t *p, struct maps_names *mn)
{
    int rc = maps_names_fill(p, mn);

    return rc == 0 && proc_pid_gone(p) ? -ENOENT : rc;
}

/** Free the names of `mn` and drop its references to the files and its
 * user's count of the address space, which may be the last. */
static void maps_names_free(struct maps_names *mn)
{
    uint32_t i;

    for (i = 0; i < mn->n; i++) {
        uint32_t flags;

        kfree(mn->v[i].path);
        vm_file_put(mn->v[i].file);
        flags = kirq_save();
        bkl_yield();
        kirq_restore(flags);
    }
    kfree(mn->v);
    kfree(mn->exe);
    kfree(mn->interp);
    if (mn->mm) {
        mm_put(mn->mm);
    }
    k_memset(mn, 0, sizeof(*mn));
}

/** Append the device and inode of the file region `r` of `mm` maps, as stat
 * gives them (`vfs_fill_stat64`): the major and minor numbers in hex, a space
 * and the inode in decimal, or "00:00 0" for a region of no file. A segment
 * of the program or the dynamic linker that was loaded and not mapped, as
 * the debug shell loads its program, has the identity of the file whose
 * path `maps_path` gives it. Shared anonymous memory has the device of the
 * mount `vfs_memfd_mount` has and its own inode number there, as Linux's
 * line shows the shmem file's (fs/proc/task_mmu.c:338-339). */
static void ap_maps_identity(struct procfs_text *t, const struct mm *mm, const vma_t *r)
{
    const struct open_file *ofd = filemap_ofd(r->file);
    const struct vfs_mount *base;
    uint64_t ino = filemap_anon_ino(r->file);
    uint32_t dev = 0;
    int i;

    if (!r->file && (r->type == VM_CODE || r->type == VM_DATA)) {
        ofd = r->end <= mm->vm.heap_start ? mm->exe_file : mm->interp_file;
    }
    if (ofd && ofd->vmnt) {
        base = vfs_mount_base(ofd->vmnt);
        ino = ofd->ino;
    } else if (ino != 0) {
        base = vfs_memfd_mount();
    } else {
        ap_str(t, "00:00 0");
        return;
    }
    if (base->source_dev) {
        dev = base->source_dev;
    } else if ((i = vfs_mount_index(base)) >= 0) {
        dev = procfs_mount_dev(i, base);
    }
    ap_xlow(t, (dev >> 8) & 0xfffu, 2);
    ap_ch(t, ':');
    ap_xlow(t, (dev & 0xffu) | ((dev >> 12) & 0xfff00u), 2);
    ap_ch(t, ' ');
    ap_u64(t, ino);
}

/** Whether region `r` is a shared mapping, Linux's VM_MAYSHARE: a VM_SHARED
 * region, or a read-only shared mapping served as a private one, VM_FILE
 * with VM_PROT_NOWRITE, which only a shared mapping is given; the vDSO's
 * data page, which Linux maps private, is not. */
static int maps_shared(const vma_t *r)
{
    return !vdso_region_name(r->file) &&
           (r->type == VM_SHARED || (r->type == VM_FILE && (r->prot & VM_PROT_NOWRITE)));
}

/** Append region `r` of `mm` as its line of /proc/<pid>/maps, naming its
 * file from `mn` (`maps_path`). */
static void ap_maps_line(struct procfs_text *t, const struct mm *mm, const vma_t *r,
                         struct maps_names *mn)
{
    const char *path = maps_path(mm, r, mn);
    int start = t->len;

    ap_xlow(t, r->start, 8);
    ap_ch(t, '-');
    ap_xlow(t, r->end, 8);
    ap_ch(t, ' ');
    ap_ch(t, VM_READABLE(r->prot) ? 'r' : '-');
    ap_ch(t, (r->prot & VM_PROT_WRITE) ? 'w' : '-');
    ap_ch(t, (r->prot & VM_PROT_EXEC) ? 'x' : '-');
    ap_ch(t, maps_shared(r) ? 's' : 'p');
    ap_ch(t, ' ');
    ap_xlow(t, r->file ? r->pgoff * PAGE_SIZE : 0u, 8);
    ap_ch(t, ' ');
    ap_maps_identity(t, mm, r);
    ap_ch(t, ' ');
    if (path) {
        do {
            ap_ch(t, ' ');
        } while (t->len - start < 73 && !t->nomem);
        ap_str(t, path);
    }
    ap_ch(t, '\n');
}

/**
 * /proc/<pid>/maps: a line for each region, in Linux's form: the range, the
 * rights with p or s for private or shared, p for the vDSO's two regions as
 * on Linux though every process shares their pages, the offset in the file, the
 * file's device and inode, 0 for a region of no file, a space, and the path
 * from column 73. A region with no path ends at that space, as on Linux, where
 * BusyBox's pmap counts on it to find the end of the fields. GNU libc's
 * pthread_getattr_np finds the stack by its [stack] line. -EACCES for a
 * caller `procfs_may_read_mem` refuses, as Linux refuses another user.
 */
static int procfs_gen_maps(struct procfs_text *t, process_t *p)
{
    struct maps_names names;
    int rc;
    struct mm *mm;
    const vma_t *r;

    rc = procfs_maps_names(p, &names);
    mm = names.mm;
    if (rc != 0 || !mm) {
        maps_names_free(&names);
        return rc != 0 ? rc : t->len;
    }
    if (mm_read_begin_killable(mm) != 0) {
        maps_names_free(&names);
        return -EINTR;
    }
    for (r = vm_first(&mm->vm); r; r = vm_next(r)) {
        uint32_t flags;

        ap_maps_line(t, mm, r, &names);
        flags = kirq_save();
        bkl_yield();
        kirq_restore(flags);
    }
    mm_read_end(mm);
    maps_names_free(&names);
    return t->len;
}

/** Append one field of /proc/<pid>/smaps: `name` padded to 16 places, then
 * the kilobytes of `pages` in eight and " kB", as Linux writes them. The
 * count is a long, which holds the kilobytes of any user range: 3 GiB's on
 * i686, and on x86-64 a region past 4 TiB, whose pages times four pass 32
 * bits. */
static void ap_smaps_kb(struct procfs_text *t, const char *name, unsigned long pages)
{
    unsigned long kb = pages * (PAGE_SIZE / 1024u);
    unsigned long w = 1;
    unsigned long v;
    int start = t->len;

    ap_str(t, name);
    while (t->len - start < 16 && !t->nomem) {
        ap_ch(t, ' ');
    }
    for (v = kb; v >= 10u; v /= 10u) {
        w++;
    }
    while (w++ < 8u) {
        ap_ch(t, ' ');
    }
    ap_ulong(t, kb);
    ap_str(t, " kB\n");
}

/** Append the `ProtectionKey:` line of the region `r`, as Linux's smaps has
 * it where the protection keys are on; nothing where they are off. */
static void ap_smaps_key(struct procfs_text *t, const vma_t *r)
{
    if (fpu_pkeys()) {
        ap_str(t, "ProtectionKey:  ");
        ap_u32_width(t, VM_PROT_KEY(r->prot), 8);
        ap_ch(t, '\n');
    }
}

/**
 * Append the possible-access part of the VmFlags line of the region `r`:
 * sh, mr, mw, me and ms. A shared mapping is ms (`maps_shared`), and sh too
 * only when it may be made writable, as Linux clears VM_SHARED for a file
 * opened without write. The vDSO's pages have what Linux's special mappings
 * have: [vdso] mr mw me, and [vvar], which is VM_PROT_NOWRITE, mr. A mapping
 * of memfd_secret or of a file on a noexec mount is not me.
 */
static void ap_smaps_may(struct procfs_text *t, const vma_t *r)
{
    int vvar = vdso_is_data(r->file);
    int shared = maps_shared(r);

    ap_str(t, shared && !(r->prot & VM_PROT_NOWRITE) ? " sh" : "");
    ap_str(t, " mr");
    ap_str(t, !(r->prot & VM_PROT_NOWRITE) ? " mw" : "");
    ap_str(t, vvar || (r->prot & (VM_PROT_SECRET | VM_PROT_NOEXEC)) ? "" : " me");
    ap_str(t, shared ? " ms" : "");
}

/**
 * Append the VmFlags line of smaps for the region `r`, the names Linux's
 * show_smap_vma_flags gives the flags this kernel keeps, in the order of
 * Linux's VM_ bits: access and possible access (`ap_smaps_may`), then gd
 * 0x100, pf 0x400, lo 0x2000, io 0x4000, dc 0x20000, de 0x40000, lf
 * 0x80000, ac 0x100000, nr 0x200000, wf 0x2000000, dd 0x4000000, hg
 * 0x20000000 and nh 0x40000000 (MADV_HUGEPAGE and MADV_NOHUGEPAGE), then
 * sl.
 * The vDSO's [vdso] is de,
 * and its [vvar] pf io de dd, as Linux's special mappings are.
 */
static void ap_smaps_flags(struct procfs_text *t, const vma_t *r)
{
    int vdso = vdso_region_name(r->file) != NULL;
    int io = (r->prot & VM_PROT_IO) || (vdso && vdso_is_data(r->file));

    ap_str(t, "VmFlags:");
    ap_str(t, VM_READABLE(r->prot) ? " rd" : "");
    ap_str(t, (r->prot & VM_PROT_WRITE) ? " wr" : "");
    ap_str(t, (r->prot & VM_PROT_EXEC) ? " ex" : "");
    ap_smaps_may(t, r);
    ap_str(t, r->type == VM_STACK ? " gd" : "");
    ap_str(t, io ? " pf" : "");
    ap_str(t, (r->prot & VM_PROT_LOCKED) ? " lo" : "");
    ap_str(t, io ? " io" : "");
    ap_str(t, (r->prot & VM_PROT_DONTFORK) ? " dc" : "");
    ap_str(t, io || vdso ? " de" : "");
    ap_str(t, (r->prot & VM_PROT_LOCKONFAULT) ? " lf" : "");
    ap_str(t, (r->prot & VM_PROT_ACCOUNT) ? " ac" : "");
    ap_str(t, (r->prot & VM_PROT_NORESERVE) ? " nr" : "");
    ap_str(t, (r->prot & VM_PROT_WIPEONFORK) ? " wf" : "");
    ap_str(t, io || (r->prot & VM_PROT_SECRET) ? " dd" : "");
    ap_str(t, (r->prot & VM_PROT_HUGEPAGE) ? " hg" : "");
    ap_str(t, (r->prot & VM_PROT_NOHUGEPAGE) ? " nh" : "");
    ap_str(t, (r->prot & VM_PROT_SEALED) ? " sl" : "");
    ap_ch(t, '\n');
}

/**
 * /proc/<pid>/smaps: each region's maps line and Linux's fields for it, which
 * BusyBox's pmap and smemcap read. The pages in memory are the present pages
 * of the region's page tables, counted past the tables it lacks
 * (`paging_user_count`), clean or dirty by the entry's dirty bit, and
 * shared or private by the region's type. A private region read from a file, a
 * mapping or a segment of the image, has as anonymous memory the pages written
 * since, the ones Linux has copied from the file; gdb's gcore leaves the others
 * out of a core and reads them from the file. The kernel does not count the
 * processes that map a page, so Pss is Rss, a page another process also maps
 * being counted whole to each. Swap is the region's entries that name a slot of
 * swap (`paging_user_swapped`), and for a mapping of memory shared or not
 * writable, the pages of its file that it covers and that are in swap
 * (`shmem_swapped_in`), as Linux's smaps counts shmem_swap_usage; SwapPss is
 * the same, as Pss is Rss. AnonHugePages is what transparent huge pages map in
 * the region, the huge zero page aside (`paging_user_huge`), and THPeligible
 * whether a fault may map one there (`thp_region_eligible`), after Locked, as
 * in Linux's order. Locked is Rss for a locked region, flagged `lo`, and `lf`
 * when it is locked on fault; a mapping of memfd_secret is flagged `dd`, left
 * out of a core file, and a sealed region `sl`, last, as Linux's highest bit.
 * Where the protection keys are on, the region's key comes before the flags, as
 * `ProtectionKey:`. -EACCES for a caller `procfs_may_read_mem` refuses, as for
 * maps.
 */
static int procfs_gen_smaps(struct procfs_text *t, process_t *p)
{
    struct maps_names names;
    int rc;
    struct mm *mm;
    const vma_t *r;

    rc = procfs_maps_names(p, &names);
    mm = names.mm;
    if (rc != 0 || !mm) {
        maps_names_free(&names);
        return rc != 0 ? rc : t->len;
    }
    if (mm_read_begin_killable(mm) != 0) {
        maps_names_free(&names);
        return -EINTR;
    }
    for (r = vm_first(&mm->vm); r; r = vm_next(r)) {
        unsigned long present, clean, dirty, anon, swapped;
        int shared = r->type == VM_SHARED;
        int of_file = r->file || r->type == VM_CODE || r->type == VM_DATA;

        paging_user_count(mm, r->start, r->end, &present, &dirty, &anon);
        clean = present - dirty;
        ap_maps_line(t, mm, r, &names);
        ap_smaps_kb(t, "Size:", (r->end - r->start) / PAGE_SIZE);
        ap_smaps_kb(t, "KernelPageSize:", 1);
        ap_smaps_kb(t, "MMUPageSize:", 1);
        ap_smaps_kb(t, "Rss:", clean + dirty);
        ap_smaps_kb(t, "Pss:", clean + dirty);
        ap_smaps_kb(t, "Shared_Clean:", shared ? clean : 0);
        ap_smaps_kb(t, "Shared_Dirty:", shared ? dirty : 0);
        ap_smaps_kb(t, "Private_Clean:", shared ? 0 : clean);
        ap_smaps_kb(t, "Private_Dirty:", shared ? 0 : dirty);
        ap_smaps_kb(t, "Referenced:", clean + dirty);
        ap_smaps_kb(t, "Anonymous:", !of_file ? clean + dirty : shared ? 0 : anon);
        ap_smaps_kb(t, "AnonHugePages:", paging_user_huge(mm->dir, r->start, r->end));
        swapped = paging_user_swapped(mm, r->start, r->end);
        if (r->file && filemap_in_memory(r->file) && (shared || !(r->prot & VM_PROT_WRITE)) &&
            filemap_shmem(r->file)) {
            swapped += (unsigned long)shmem_swapped_in(
                filemap_shmem(r->file), r->pgoff,
                r->pgoff + (uint32_t)((r->end - r->start) / PAGE_SIZE) - 1u);
        }
        ap_smaps_kb(t, "Swap:", swapped);
        ap_smaps_kb(t, "SwapPss:", swapped);
        ap_smaps_kb(t, "Locked:", (r->prot & VM_PROT_LOCKED) ? clean + dirty : 0);
        ap_str(t, "THPeligible:    ");
        ap_u32_width(t, (uint32_t)thp_region_eligible(mm, r), 8);
        ap_ch(t, '\n');
        ap_smaps_key(t, r);
        ap_smaps_flags(t, r);
    }
    mm_read_end(mm);
    maps_names_free(&names);
    return t->len;
}

/** Append the policy `pol`, NULL for the default, as Linux's mpol_to_str
 * writes it in numa_maps: the mode's name; for a policy with a mode flag
 * "=" and "static" or "relative", then "balancing", after a "|" when it
 * follows one of the two; and ":0", the policy's nodes, for a mode that has
 * nodes. */
static void ap_numa_policy(struct procfs_text *t, const struct vm_policy *pol)
{
    static const char *const names[] = {
        "default", "prefer", "bind", "interleave", "local", "prefer (many)", "weighted interleave"};
    uint32_t mode = pol ? pol->mode : 0u;
    uint32_t flags = pol ? pol->flags : 0u;

    ap_str(t, mode < sizeof(names) / sizeof(names[0]) ? names[mode] : "unknown");
    if (flags) {
        ap_ch(t, '=');
        ap_str(t, (flags & MPOL_F_STATIC_NODES)     ? "static"
                  : (flags & MPOL_F_RELATIVE_NODES) ? "relative"
                                                    : "");
        if (flags & MPOL_F_NUMA_BALANCING) {
            ap_str(t, flags != MPOL_F_NUMA_BALANCING ? "|balancing" : "balancing");
        }
    }
    if (pol && pol->nodes) {
        ap_str(t, ":0");
    }
}

/** Append what region `r` of `mm` maps, as numa_maps names it: " heap",
 * " stack", or " file=" and the path maps gives the region, with a newline,
 * a tab, a space and an equals sign each written as a backslash and three
 * octal digits, as Linux's seq_path writes them; nothing for anonymous
 * memory and for the vDSO's two regions. */
static void ap_numa_place(struct procfs_text *t, const struct mm *mm, const vma_t *r,
                          struct maps_names *mn)
{
    const char *path = maps_path(mm, r, mn);

    if (r->type == VM_HEAP || r->type == VM_STACK) {
        ap_str(t, r->type == VM_HEAP ? " heap" : " stack");
        return;
    }
    if (!path || vdso_region_name(r->file)) {
        return;
    }
    ap_str(t, " file=");
    for (; *path; path++) {
        if (*path == '\n' || *path == '\t' || *path == ' ' || *path == '=') {
            ap_ch(t, '\\');
            ap_ch(t, (char)('0' + ((*path >> 6) & 3)));
            ap_ch(t, (char)('0' + ((*path >> 3) & 7)));
            ap_ch(t, (char)('0' + (*path & 7)));
        } else {
            ap_ch(t, *path);
        }
    }
}

/** Append `name` and the count `n`, a field of a numa_maps line. */
static void ap_numa_count(struct procfs_text *t, const char *name, unsigned long n)
{
    ap_str(t, name);
    ap_ulong(t, n);
}

/**
 * /proc/<pid>/numa_maps: a line for each region, in Linux's form: the start,
 * the policy that governs it, and what it maps (`ap_numa_place`); then, for
 * a region with pages of memory, the counts of them Linux gives: anon=, the
 * anonymous ones; dirty=, those written; mapped=, all of them, when they are
 * neither all anonymous nor all dirty; N0=, those on node 0, which is all;
 * and the page size in kilobytes. The policy is the one mbind gave the
 * region's first page (`mempolicy_at`), and where it gave none the policy
 * of the thread read, as on Linux. The pages are the frames of the region's
 * page tables (`paging_user_frames`): a page a read brought in zeroed is
 * Linux's zero page and is not one, nor is device memory. Memory of no
 * file is anonymous and counts as written, as Linux's anonymous pages are
 * from their first store; of a private region read from a file the pages
 * written since are the anonymous ones, as in smaps. Linux's mapmax=, the
 * most mappings a page has, and active=, the pages on the active list, are
 * not given: the kernel counts no mappings of a page and has no such list.
 * -EACCES for a caller `procfs_may_read_mem` refuses, as for maps. The
 * thread's policy is taken with a reference of its own once the lock is
 * held, as Linux's m_start takes `task_mempolicy` after mmap_read_lock
 * (fs/proc/task_mmu.c): a thread that ended meanwhile has no policy and
 * shows the default.
 */
static int procfs_gen_numa_maps(struct procfs_text *t, process_t *p)
{
    struct maps_names names;
    struct vm_policy *own;
    uint32_t flags;
    int rc;
    struct mm *mm;
    const vma_t *r;

    rc = procfs_maps_names(p, &names);
    mm = names.mm;
    if (rc != 0 || !mm) {
        maps_names_free(&names);
        return rc != 0 ? rc : t->len;
    }
    if (mm_read_begin_killable(mm) != 0) {
        maps_names_free(&names);
        return -EINTR;
    }
    flags = task_lock(p);
    own = vm_policy_get(p->mempolicy);
    task_unlock(p, flags);
    for (r = vm_first(&mm->vm); r; r = vm_next(r)) {
        struct vm_policy *pol = mempolicy_at(r, r->start);
        int of_file = r->file || r->type == VM_CODE || r->type == VM_DATA;
        struct paging_frame_counts counts;
        unsigned long frames, dirty, anon;

        ap_xlow(t, r->start, 8);
        ap_ch(t, ' ');
        ap_numa_policy(t, pol ? pol : own);
        vm_policy_put(pol);
        ap_numa_place(t, mm, r, &names);
        paging_user_frames(mm->dir, r->start, r->end, &counts);
        frames = counts.frames;
        dirty = counts.dirty;
        anon = counts.anon;
        if (frames != 0) {
            dirty = of_file ? dirty : frames;
            anon = !of_file ? frames : r->type == VM_SHARED ? 0 : anon;
            if (anon) {
                ap_numa_count(t, " anon=", anon);
            }
            if (dirty) {
                ap_numa_count(t, " dirty=", dirty);
            }
            if (frames != anon && frames != dirty) {
                ap_numa_count(t, " mapped=", frames);
            }
            ap_numa_count(t, " N0=", frames);
            ap_numa_count(t, " kernelpagesize_kB=", PAGE_SIZE / 1024u);
        }
        ap_ch(t, '\n');
    }
    mm_read_end(mm);
    vm_policy_put(own);
    maps_names_free(&names);
    return t->len;
}

/** The bytes of `mm`'s regions of type `type`, its counter read without the
 * regions' lock. */
static unsigned long mm_bytes(const struct mm *mm, vm_type_t type)
{
    return (unsigned long)vm_type_total(&mm->vm, type);
}

/** Append "Name:\t" and the kilobytes of `bytes`, right-aligned in eight
 * places as Linux writes them, and " kB". */
static void ap_kb(struct procfs_text *t, const char *name, unsigned long bytes)
{
    unsigned long kb = bytes / 1024u;
    uint32_t w = 1;
    unsigned long v;

    for (v = kb; v >= 10u; v /= 10u) {
        w++;
    }
    ap_str(t, name);
    ap_str(t, ":\t");
    while (w++ < 8u) {
        ap_ch(t, ' ');
    }
    ap_ulong(t, kb);
    ap_str(t, " kB\n");
}

/** The processors started, a bit for each. */
static uint64_t cpu_online_bits(void)
{
    uint64_t mask = 0;
    int c;

    for (c = 0; c < NR_CPUS; c++) {
        if (cpu_table[c].online) {
            mask |= (uint64_t)1 << c;
        }
    }
    return mask;
}

/** Append the processors of `mask` as Linux lists a set of them, ranges
 * with commas between: 0-3, or 0,2-3. */
static void ap_cpu_set(struct procfs_text *t, uint64_t mask)
{
    int c = 0, first = 1;

    while (c < NR_CPUS) {
        int end;

        if (!((mask >> c) & 1u)) {
            c++;
            continue;
        }
        for (end = c; end + 1 < NR_CPUS && ((mask >> (end + 1)) & 1u); end++) {
        }
        if (!first) {
            ap_ch(t, ',');
        }
        ap_u32(t, (uint32_t)c);
        if (end > c) {
            ap_ch(t, '-');
            ap_u32(t, (uint32_t)end);
        }
        first = 0;
        c = end + 1;
    }
}

/**
 * Append the processors of `mask` as Linux's `%*pb` writes a mask of
 * nr_cpu_ids bits, here one past the highest processor started: hex words
 * of 32 bits, the highest first and as wide as its bits need, the others
 * eight digits, with commas between, as in "3" for two processors or
 * "ff,ffffffff" for forty.
 */
static void ap_cpu_mask(struct procfs_text *t, uint64_t mask)
{
    uint64_t online = cpu_online_bits();
    int bits = 1, k;

    while (bits < NR_CPUS && (online >> bits) != 0) {
        bits++;
    }
    for (k = (bits - 1) / 32; k >= 0; k--) {
        int width = k == (bits - 1) / 32 ? bits - 32 * k : 32;
        uint32_t word = (uint32_t)(mask >> (32 * k));

        if (width < 32) {
            word &= ((uint32_t)1 << width) - 1u;
        }
        ap_xlow(t, word, (width + 3) / 4);
        if (k > 0) {
            ap_ch(t, ',');
        }
    }
}

/** Append "Name:\t" and the 64-bit set `set` as sixteen hex digits. */
static void ap_set(struct procfs_text *t, const char *name, uint64_t set)
{
    ap_str(t, name);
    ap_str(t, ":\t");
    ap_xlow(t, (uint32_t)(set >> 32), 8);
    ap_xlow(t, (uint32_t)set, 8);
    ap_ch(t, '\n');
}

/** Append "Name:" and the four ids of `ids`, a tab before each, as `seen`
 * gives each to the reader: the real, effective, saved and file-system
 * ones. */
static void ap_ids(struct procfs_text *t, const char *name, const uint32_t ids[4],
                   uint32_t (*seen)(uint32_t id))
{
    int i;

    ap_str(t, name);
    ap_ch(t, ':');
    for (i = 0; i < 4; i++) {
        ap_ch(t, '\t');
        ap_u32(t, seen(ids[i]));
    }
    ap_ch(t, '\n');
}

/** The Uid and Gid lines of the credentials `c`: the real, effective, saved
 * and file-system ids, as the reader's user namespace sees them. */
static void ap_cred_ids(struct procfs_text *t, const struct cred *c)
{
    uint32_t uids[4], gids[4];

    uids[0] = c->ruid;
    uids[1] = c->euid;
    uids[2] = c->suid;
    uids[3] = cred_fsuid(c);
    gids[0] = c->rgid;
    gids[1] = c->egid;
    gids[2] = c->sgid;
    gids[3] = cred_fsgid(c);
    ap_ids(t, "Uid", uids, uid_seen);
    ap_ids(t, "Gid", gids, gid_seen);
}

/** The leader of the process of `p`, with a reference the caller drops with
 * `proc_ref_put`; NULL once `p` is reaped, after which the leader may be too.
 * The caller holds `p`. */
static process_t *leader_ref(const process_t *p)
{
    uint32_t flags = tasklist_read_lock();
    process_t *leader = proc_pid_gone(p) ? NULL : p->tg->leader;

    if (leader) {
        proc_ref_get(leader);
    }
    tasklist_read_unlock(flags);
    return leader;
}

/** `head`, then the numbers of `p` in each PID namespace from the reader's
 * down to its own, as the NSpid line has them. */
static void ap_ns_pids(struct procfs_text *t, const char *head, const process_t *p)
{
    uint32_t from = proc_pidns(current_proc)->level, to = proc_pidns(p)->level, l;

    ap_str(t, head);
    ap_u32(t, pid_seen(p->pid));
    for (l = from + 1u; l <= to && pid_seen(p->pid) != 0; l++) {
        ap_ch(t, '\t');
        ap_u32(t, p->nspid[l]);
    }
}

/** The five signal sets of `p`'s status: pending for the thread and for
 * the process, blocked, ignored and caught, read together
 * (`signal_sets_of`). */
static void ap_signal_sets(struct procfs_text *t, const process_t *p)
{
    struct signal_sets sets;

    signal_sets_of(p, &sets);
    ap_set(t, "SigPnd", sets.pending);
    ap_set(t, "ShdPnd", sets.shared);
    ap_set(t, "SigBlk", sets.blocked);
    ap_set(t, "SigIgn", sets.ignored);
    ap_set(t, "SigCgt", sets.caught);
}

/** The 64-bit count `*v`, which its thread may add to meanwhile: read again
 * until two readings agree, since i686 reads it in two halves. */
static uint64_t count_read(const uint64_t *v)
{
    const volatile uint64_t *from = v;
    uint64_t a, b = *from;

    do {
        a = b;
        b = *from;
    } while (a != b);
    return a;
}

/** Append the completed timed wakes and their stage times, in microseconds.
 * The thread may finish a wake meanwhile, so that the rows can be of two
 * wakes; each number is whole. */
static void procfs_waketime(struct procfs_text *t, const process_t *p)
{
    const struct wake_record *w = &p->wake_time;
    unsigned int i;

    ap_str(t, "TimedWakeCount:\t");
    ap_u32(t, w->count);
    ap_str(t, "\nTimedWakeLast:\t");
    for (i = 0; i < WAKE_FIELDS; i++) {
        if (i) {
            ap_ch(t, ' ');
        }
        ap_u32(t, w->last[i]);
    }
    ap_str(t, "\nTimedWakeWorst:\t");
    for (i = 0; i < WAKE_FIELDS; i++) {
        if (i) {
            ap_ch(t, ' ');
        }
        ap_u32(t, w->worst[i]);
    }
    ap_str(t, "\nTimedWakeSum:\t");
    for (i = 0; i < WAKE_FIELDS; i++) {
        if (i) {
            ap_ch(t, ' ');
        }
        ap_u64(t, count_read(&w->sum[i]));
    }
    ap_ch(t, '\n');
}

/** Append the memory sizes of an address space to its status record. The
 * resident sizes are the space's counts (`mm_rss_snapshot`), as Linux's
 * task_mem reads get_mm_counter, and the rest its regions' counters, read
 * without the regions' lock; no page table is walked. */
static void procfs_status_memory(struct procfs_text *t, struct mm *mm)
{
    unsigned long rss[MM_RSS_KINDS];
    unsigned long size = vm_total(&mm->vm);

    mm_rss_snapshot(mm, rss);
    ap_kb(t, "VmPeak", size);
    ap_kb(t, "VmSize", size);
    ap_kb(t, "VmLck", vm_locked(&mm->vm));
    ap_kb(t, "VmPin", mm->pinned * PAGE_SIZE);
    ap_kb(t, "VmHWM", mm_resident_peak(mm) * PAGE_SIZE);
    ap_kb(t, "VmRSS", (rss[MM_RSS_ANON] + rss[MM_RSS_FILE] + rss[MM_RSS_SHMEM]) * PAGE_SIZE);
    ap_kb(t, "RssAnon", rss[MM_RSS_ANON] * PAGE_SIZE);
    ap_kb(t, "RssFile", rss[MM_RSS_FILE] * PAGE_SIZE);
    ap_kb(t, "RssShmem", rss[MM_RSS_SHMEM] * PAGE_SIZE);
    ap_kb(t, "VmData", mm_bytes(mm, VM_DATA) + mm_bytes(mm, VM_HEAP) + mm_bytes(mm, VM_ANON));
    ap_kb(t, "VmStk", mm_bytes(mm, VM_STACK));
    ap_kb(t, "VmExe", mm_bytes(mm, VM_CODE));
    ap_kb(t, "VmLib", mm_bytes(mm, VM_FILE));
    ap_kb(t, "VmSwap", mm_swapents(mm) * PAGE_SIZE);
}

/** Append the lines of `p`'s status record that follow its memory sizes,
 * from Threads to the timed wakes. */
static void procfs_status_rest(struct procfs_text *t, const process_t *p)
{
    const struct cred *c;
    uint64_t caps;

    ap_str(t, "Threads:\t");
    ap_u32(t, p->tg->live);
    ap_str(t, "\nSigQ:\t0/");
    ap_u32(t, KSIG_MAX);
    ap_ch(t, '\n');
    ap_signal_sets(t, p);
    c = proc_cred_get(p);
    caps = (uint64_t)cred_cap_eff(c, 1) << 32 | cred_cap_eff(c, 0);
    ap_set(t, "CapInh", (uint64_t)c->cap_inh[1] << 32 | c->cap_inh[0]);
    ap_set(t, "CapPrm", caps | (uint64_t)cred_cap_prm(c, 1) << 32 | cred_cap_prm(c, 0));
    ap_set(t, "CapEff", caps);
    ap_set(t, "CapBnd", (uint64_t)(CAP_HIGH_WORD & ~c->bset_lost[1]) << 32 | ~c->bset_lost[0]);
    ap_set(t, "CapAmb", (uint64_t)c->cap_amb[1] << 32 | c->cap_amb[0]);
    cred_put(c);
    ap_str(t, "NoNewPrivs:\t");
    ap_u32(t, p->no_new_privs);
    ap_str(t, "\nSeccomp:\t");
    ap_u32(t, p->seccomp_mode);
    ap_str(t, "\nSeccomp_filters:\t");
    ap_u32(t, seccomp_filter_count(p));
    ap_str(t, "\nCpus_allowed:\t");
    ap_cpu_mask(t, p->affinity & cpu_online_bits());
    ap_str(t, "\nCpus_allowed_list:\t");
    ap_cpu_set(t, p->affinity & cpu_online_bits());
    ap_ch(t, '\n');
    ap_str(t, "voluntary_ctxt_switches:\t");
    ap_ulong(t, p->nvcsw);
    ap_str(t, "\nnonvoluntary_ctxt_switches:\t");
    ap_ulong(t, p->nivcsw);
    ap_ch(t, '\n');
    procfs_waketime(t, p);
}

/**
 * /proc/<pid>/status: the lines of Linux's that programs read, among them
 * the name, the state, the ids, the tracer, the memory in kilobytes, the
 * thread count and the signal sets. The fourth Uid and Gid columns are the
 * file-system ids (`cred_fsuid`, `cred_fsgid`). The capability sets are
 * those capget(2) reports (`cap_word`, `cap_eff_word`).
 * VmPeak is the present size, since the kernel keeps no peak of it; VmHWM
 * is the most pages the address space has had resident. RssAnon, RssFile
 * and RssShmem divide VmRSS by the kinds mm.h names (MM_RSS_ANON), from
 * one snapshot, so that the three sum to it; Wine's working set and
 * pagefile figures are read from them.
 * Cpus_allowed and its list are the thread's affinity among the processors
 * started, which sched_getaffinity(2) reports.
 *
 * The memory sizes are the address space's counters, read without its
 * regions' lock, as Linux's task_mem reads them (fs/proc/task_mmu.c), so
 * that a read never waits for the process's own mmap or fault. The address
 * space is held for the read, as Linux's proc_pid_status holds it.
 */
static int procfs_gen_status(struct procfs_text *t, process_t *p)
{
    const struct cred *cred;
    process_t *leader;
    struct mm *mm;
    int umask;
    uint32_t i;

    mm = proc_get_mm(p);
    ap_str(t, "Name:\t");
    for (i = 0; i < sizeof(p->comm) && p->comm[i]; i++) {
        ap_ch(t, p->comm[i]);
    }
    umask = proc_umask_of(p);
    if (umask >= 0) {
        ap_str(t, "\nUmask:\t0");
        ap_ch(t, (char)('0' + ((umask >> 6) & 7)));
        ap_ch(t, (char)('0' + ((umask >> 3) & 7)));
        ap_ch(t, (char)('0' + (umask & 7)));
    }
    ap_str(t, "\nState:\t");
    ap_str(t, p->state == PROC_ZOMBIE    ? "Z (zombie)"
              : p->ptrace_status != 0    ? "t (tracing stop)"
              : p->state == PROC_STOPPED ? "T (stopped)"
              : p->state == PROC_BLOCKED ? (p->uninterruptible ? "D (disk sleep)" : "S (sleeping)")
                                         : "R (running)");
    ap_str(t, "\nTgid:\t");
    ap_u32(t, pid_seen(p->tgid));
    ap_str(t, "\nNgid:\t0\nPid:\t");
    ap_u32(t, pid_seen(p->pid));
    ap_str(t, "\nPPid:\t");
    ap_u32(t, pid_seen(p->parent_pid));
    ap_str(t, "\nTracerPid:\t");
    ap_u32(t, p->ptrace ? pid_seen(p->tracer) : 0u);
    ap_ch(t, '\n');
    cred = proc_cred_get(p);
    ap_cred_ids(t, cred);
    ap_str(t, "FDSize:\t");
    ap_u32(t, procfs_fd_size(p));
    ap_str(t, "\nGroups:\t");
    for (i = 0; i < cred->ngroups; i++) {
        ap_u32(t, gid_seen(cred->groups[i]));
        ap_ch(t, ' ');
    }
    cred_put(cred);
    leader = leader_ref(p);
    ap_ns_pids(t, "\nNStgid:\t", leader ? leader : p);
    proc_ref_put(leader);
    ap_ns_pids(t, "\nNSpid:\t", p);
    ap_str(t, "\nNSpgid:\t");
    ap_u32(t, pid_seen(p->pgid));
    ap_str(t, "\nNSsid:\t");
    ap_u32(t, pid_seen(p->sid));
    ap_ch(t, '\n');
    if (mm) {
        procfs_status_memory(t, mm);
    }
    mm_put(mm);
    procfs_status_rest(t, p);
    return t->len;
}

/** /proc/<pid>/statm: the sizes in pages, total, resident, shared, text,
 * library, data with stack, and dirty, of which the kernel keeps the first,
 * second, fourth and sixth. They are the address space's counters, read
 * without its regions' lock, as Linux's `task_statm` reads them
 * (fs/proc/task_mmu.c). */
static int procfs_gen_statm(struct procfs_text *t, process_t *p)
{
    struct mm *mm;

    mm = proc_get_mm(p);
    if (!mm) {
        ap_str(t, "0 0 0 0 0 0 0\n");
        return t->len;
    }
    ap_ulong(t, vm_total(&mm->vm) / PAGE_SIZE);
    ap_ch(t, ' ');
    ap_ulong(t, mm_resident(mm));
    ap_str(t, " 0 ");
    ap_ulong(t, mm_bytes(mm, VM_CODE) / PAGE_SIZE);
    ap_str(t, " 0 ");
    ap_ulong(t, (mm_bytes(mm, VM_DATA) + mm_bytes(mm, VM_HEAP) + mm_bytes(mm, VM_ANON) +
                 mm_bytes(mm, VM_STACK)) /
                    PAGE_SIZE);
    ap_str(t, " 0\n");
    mm_put(mm);
    return t->len;
}

/** Append `s` and spaces to `width` bytes, or `s` and one space when it is
 * as wide: printf's "%-Ns " for a column of N. */
static void ap_left(struct procfs_text *t, const char *s, int width)
{
    int n = (int)k_strlen(s);

    ap_str(t, s);
    do {
        ap_ch(t, ' ');
    } while (++n < width);
}

/** Append a limit's value in its column of 21: "unlimited", or the number. */
static void ap_limit(struct procfs_text *t, unsigned long v)
{
    char digits[24];
    int i = (int)sizeof(digits) - 1;

    if (v == RLIM_INFINITY) {
        ap_left(t, "unlimited", 21);
        return;
    }
    digits[i] = '\0';
    do {
        digits[--i] = (char)('0' + v % 10);
        v /= 10;
    } while (v != 0);
    ap_left(t, digits + i, 21);
}

/**
 * /proc/<pid>/limits: Linux's table of the sixteen resource limits, each a
 * name, the soft and hard values or "unlimited", and a unit, in Linux's
 * columns. The nine the kernel keeps (`rlim`) are the process's, and the
 * others unlimited, as getrlimit reports them.
 */
static int procfs_gen_limits(struct procfs_text *t, process_t *p)
{
    static const struct {
        const char *name;
        int slot;
        const char *unit;
    } rows[] = {{"Max cpu time", -1, "seconds"},
                {"Max file size", RLIM_FSIZE, "bytes"},
                {"Max data size", -1, "bytes"},
                {"Max stack size", RLIM_STACK, "bytes"},
                {"Max core file size", RLIM_CORE, "bytes"},
                {"Max resident set", -1, "bytes"},
                {"Max processes", RLIM_NPROC, "processes"},
                {"Max open files", RLIM_NOFILE, "files"},
                {"Max locked memory", RLIM_MEMLOCK, "bytes"},
                {"Max address space", RLIM_AS, "bytes"},
                {"Max file locks", -1, "locks"},
                {"Max pending signals", -1, "signals"},
                {"Max msgqueue size", -1, "bytes"},
                {"Max nice priority", RLIM_NICE, 0},
                {"Max realtime priority", RLIM_RTPRIO, 0},
                {"Max realtime timeout", -1, "us"}};
    struct proc_rlimit lim[RLIM_COUNT];
    uint32_t i, flags = tasklist_read_lock();

    k_memcpy(lim, p->rlim, sizeof(lim));
    tasklist_read_unlock(flags);
    ap_left(t, "Limit", 26);
    ap_left(t, "Soft Limit", 21);
    ap_left(t, "Hard Limit", 21);
    ap_left(t, "Units", 10);
    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        int s = rows[i].slot;

        ap_ch(t, '\n');
        ap_left(t, rows[i].name, 26);
        ap_limit(t, s < 0 ? RLIM_INFINITY : lim[s].cur);
        ap_limit(t, s < 0 ? RLIM_INFINITY : lim[s].max);
        if (rows[i].unit) {
            ap_left(t, rows[i].unit, 10);
        }
    }
    ap_ch(t, '\n');
    return t->len;
}

/** The name of the /proc/<pid> file of kind `kind`, for a descriptor's link. */
static const char *procfs_pid_file_name(int kind)
{
    switch (kind) {
    case SYNTH_PROC_CMDLINE:
        return "cmdline";
    case SYNTH_PROC_MAPS:
        return "maps";
    case SYNTH_PROC_SMAPS:
        return "smaps";
    case SYNTH_PROC_NUMA_MAPS:
        return "numa_maps";
    case SYNTH_PROC_STATUS:
        return "status";
    case SYNTH_PROC_STATM:
        return "statm";
    case SYNTH_PROC_AUXV:
        return "auxv";
    case SYNTH_PROC_ENVIRON:
        return "environ";
    case SYNTH_PROC_COMM:
        return "comm";
    case SYNTH_PROC_PIDMOUNTS:
        return "mounts";
    case SYNTH_PROC_MOUNTINFO:
        return "mountinfo";
    case SYNTH_PROC_MEM:
        return "mem";
    case SYNTH_PROC_OOM_ADJ:
        return "oom_score_adj";
    case SYNTH_PROC_LIMITS:
        return "limits";
    case SYNTH_PROC_UID_MAP:
        return "uid_map";
    case SYNTH_PROC_GID_MAP:
        return "gid_map";
    case SYNTH_PROC_SETGROUPS:
        return "setgroups";
    case SYNTH_PROC_CHILDREN:
        return "children";
    case SYNTH_PROC_SYSCALL:
        return "syscall";
    case SYNTH_PROC_WCHAN:
        return "wchan";
    case SYNTH_PROC_SCHEDSTAT:
        return "schedstat";
    case SYNTH_PROC_SCHED:
        return "sched";
    case SYNTH_PROC_AUTOGROUP:
        return "autogroup";
    default:
        return synth_proc_def(kind) ? synth_proc_def(kind)->name : "stat";
    }
}

/** The path of the file of origin `origin`, for a descriptor's link; NULL
 * for a file of /proc/<pid>, /proc/sys or /sys, and for the files of
 * /proc/net with a name from `synth_net_name`. */
static const char *procfs_global_fd_path(int origin)
{
    switch (origin) {
    case SYNTH_PROC_BOOTLINE:
        return "/proc/cmdline";
    case SYNTH_PROC_DISKINFO:
        return "/proc/disk";
    case SYNTH_PROC_NETDEV:
        return "/proc/net/dev";
    case SYNTH_PROC_NETROUTE:
        return "/proc/net/route";
    case SYNTH_PROC_NETARP:
        return "/proc/net/arp";
    case SYNTH_PROC_NETTCP:
        return "/proc/net/tcp";
    case SYNTH_PROC_CONSOLE:
        return "/proc/console";
    case SYNTH_PROC_AUDIO:
        return "/proc/audio";
    case SYNTH_PROC_UPTIME:
        return "/proc/uptime";
    case SYNTH_PROC_STATSYS:
        return "/proc/stat";
    case SYNTH_PROC_MEMINFO:
        return "/proc/meminfo";
    case SYNTH_PROC_MOUNTS:
        return "/proc/mounts";
    case SYNTH_PROC_USB:
        return "/proc/usb";
    case SYNTH_PROC_FILESYSTEMS:
        return "/proc/filesystems";
    case SYNTH_PROC_DEVICES:
        return "/proc/devices";
    case SYNTH_PROC_LOOP:
        return "/proc/loop";
    case SYNTH_PROC_INTERRUPTS:
        return "/proc/interrupts";
    case SYNTH_PROC_CPUINFO:
        return "/proc/cpuinfo";
    case SYNTH_PROC_LOADAVG:
        return "/proc/loadavg";
    case SYNTH_PROC_DISKSTATS:
        return "/proc/diskstats";
    case SYNTH_PROC_ACPI_CALL:
        return "/proc/acpi/call";
    case SYNTH_PROC_VERSION:
        return "/proc/version";
    case SYNTH_PROC_PARTITIONS:
        return "/proc/partitions";
    case SYNTH_PROC_VMSTAT:
        return "/proc/vmstat";
    case SYNTH_PROC_SLABINFO:
        return "/proc/slabinfo";
    case SYNTH_PROC_SWAPS:
        return "/proc/swaps";
    case SYNTH_PROC_LOCKS:
        return "/proc/locks";
    case SYNTH_PROC_LOCKDEP:
        return "/proc/lockdep";
    case SYNTH_PROC_LOCKDEP_STATS:
        return "/proc/lockdep_stats";
    case SYNTH_PROC_LOCKWAIT:
        return "/proc/fs/lockwait";
    case SYNTH_PROC_PRESSURE + PSI_IO:
        return "/proc/pressure/io";
    case SYNTH_PROC_PRESSURE + PSI_MEM:
        return "/proc/pressure/memory";
    case SYNTH_PROC_PRESSURE + PSI_CPU:
        return "/proc/pressure/cpu";
    case SYNTH_PROC_SYSVIPC:
        return "/proc/sysvipc/shm";
    case SYNTH_PROC_SYSVIPC + 1:
        return "/proc/sysvipc/sem";
    case SYNTH_PROC_SYSVIPC + 2:
        return "/proc/sysvipc/msg";
    default:
        return NULL;
    }
}

/** Append to `t` the target of `e` when it is open on a file that no path
 * names, "/memfd:NAME (deleted)" for a memfd and "/secretmem (deleted)" for
 * a file of memfd_secret, as Linux shows them: 1, or 0 for any other. */
static int memfd_target(struct procfs_text *t, const fd_entry_t *e)
{
    if (!e->ofd || !e->ofd->vmnt || e->ofd->vmnt->type != &vfs_tmpfs_type) {
        return 0;
    }
    if (tmpfs_secret(e->ofd->vnode)) {
        ap_str(t, "/secretmem (deleted)");
        return 1;
    }
    if (!tmpfs_label(e->ofd->vnode)) {
        return 0;
    }
    ap_str(t, "/memfd:");
    ap_str(t, tmpfs_label(e->ofd->vnode));
    ap_str(t, " (deleted)");
    return 1;
}

/** Append a queue's path on the mount used for the open, if it is a queue. */
static int queue_target(struct procfs_text *t, const fd_entry_t *e)
{
    int deleted;
    const char *queue = mq_fd_name(e, &deleted);
    const struct open_file *file = e->ofd;

    if (!queue) {
        return 0;
    }
    if (file->vmnt->bind_of && fd_opened_whole(file)) {
        ap_str(t, fd_opened_whole(file));
    } else {
        ap_ch(t, '/');
        ap_str(t, queue);
    }
    if (deleted) {
        ap_str(t, " (deleted)");
    }
    return 1;
}

/** Append to `t` the path `file` was opened by, which it has recorded; a heap
 * with no room for it sets `t`'s `nomem`. */
static void opened_target(struct procfs_text *t, const struct open_file *file)
{
    char *path = kmalloc(VFS_PATH_MAX);

    if (path && fd_opened_path(file, path, VFS_PATH_MAX) == 0) {
        ap_str(t, path);
    } else if (path) {
        ap_ch(t, '/');
    } else {
        t->nomem = 1;
    }
    kfree(path);
}

/** Append the path of the live KRFFS node `node` to `t`, or "/" for one that
 * its path does not lead to (`procfs_file_target`). */
static void krffs_target(struct procfs_text *t, krffs_node_t *node)
{
    char *path = kmalloc(VFS_PATH_MAX);
    int rc;

    if (!path) {
        t->nomem = 1;
        return;
    }
    rc = krffs_node_path(node, path, VFS_PATH_MAX);
    if (rc == 0 && krffs_resolve_err(path, &rc) == node) {
        ap_str(t, path);
    } else if (rc == -EIO) {
        t->err = -EIO;
    } else {
        ap_ch(t, '/');
    }
    kfree(path);
}

/** Append the present path of the file or directory of `file`, of a mount or
 * NULL, to `t`, or what stands for it (`procfs_file_target`). */
static void vfs_target(struct procfs_text *t, struct open_file *file)
{
    int deleted = 0, err = 0;
    char *now = NULL;

    if (!file || !file->vmnt) {
        ap_ch(t, '/');
        return;
    }
    if (file->name || file->vmnt->type->ops->path) {
        now = exe_file_path(file, &deleted, &err);
    }
    if (now) {
        ap_str(t, now);
    } else if (err != 0) {
        t->err = err;
        return;
    } else if (file->opened) {
        opened_target(t, file);
    } else {
        ap_ch(t, '/');
        return;
    }
    if (deleted) {
        ap_str(t, " (deleted)");
    }
    kfree(now);
}

/**
 * Append the /proc/<pid>/fd/<fd> target of a file or directory descriptor to
 * `t`: the absolute path of a KRFFS node, "/memfd:NAME (deleted)" for a memfd
 * and "/secretmem (deleted)" for a file of memfd_secret as Linux shows them,
 * the present path of a node of another type, and "/" for the root directory, a
 * stale descriptor or a path the heap had no room to record. A KRFFS path is
 * rebuilt, in a heap buffer of VFS_PATH_MAX bytes, only from a node still live
 * and reachable, since the node of a stale descriptor, unlinked or relocated,
 * may be on the free list; a heap with no room for the buffer sets `t`'s
 * `nomem`. A header or a path that cannot be read sets `t`'s `err` to -EIO,
 * which the reader answers in place of "/" or a recorded path.
 *
 * The present path of a node of a mounted type is what Linux's `d_path` gives:
 * the entry the file was opened by as renames have moved it, or a directory's
 * path as the type rebuilds it, from the reader's root, with " (deleted)" once
 * the entry is gone (`exe_file_path`). A type that keeps neither gives the path
 * the file was opened by. Reading the present path may sleep; `e` is not read
 * after it.
 */
static void procfs_file_target(struct procfs_text *t, const fd_entry_t *e)
{
    struct open_file *file = e->ofd;
    krffs_node_t head;
    int big;

    if (queue_target(t, e) || (!e->node && memfd_target(t, e))) {
        return;
    }
    big = path_lock(e->node || !file ? NULL : file->vmnt);
    if (e->node && krffs_node_head(e->node, &head) != 0) {
        t->err = -EIO;
    } else if (e->node && head.type == KRFFS_RESERVED_NODE) {
        krffs_target(t, e->node);
    } else {
        vfs_target(t, file);
    }
    path_unlock(big);
}

/**
 * Append to `t` the /proc link target of the anonymous descriptor `e`: for
 * a message queue /NAME, the path of its file within the mqueue file
 * system, with " (deleted)" once mq_unlink has taken the name; for a
 * namespace "KIND:[INUM]", as nsfs's; and anon_inode:NAME for any other.
 */
static void anon_target(struct procfs_text *t, const fd_entry_t *e)
{
    if (!nsfs_ns(e)) {
        ap_str(t, "anon_inode:");
    }
    ap_str(t, e->priv ? ((const struct anon_obj *)e->priv)->name : "[unknown]");
}

int procfs_object_path(const fd_entry_t *e, char *buf, int cap)
{
    struct procfs_text text;
    int n;

    if (e->type != FD_TYPE_DEVICE && e->type != FD_TYPE_ANON) {
        return 0;
    }
    procfs_text_init(&text);
    if (e->type == FD_TYPE_ANON) {
        anon_target(&text, e);
    } else {
        ap_str(&text, "/dev/");
        ap_str(&text, devfs_fd_name(e));
    }
    n = text.nomem ? 0 : text.len;
    if (n >= cap) {
        n = 0;
    }
    if (n > 0) {
        k_memcpy(buf, text.buf, (size_t)n);
        buf[n] = '\0';
    }
    kfree(text.buf);
    return n;
}

static char *mount_root_path(const process_t *p);
static const char *path_seen(const char *path, const char *prefix);

/** Append to `t` the path `path`, from the root of the mount table, as the
 * reader sees it from its root, and whole when it is outside that root. */
static void table_path_target(struct procfs_text *t, const char *path)
{
    char *prefix = mount_root_path(current_proc);
    const char *seen = path_seen(path, prefix ? prefix : "");

    ap_str(t, seen ? seen : path);
    kfree(prefix);
}

/**
 * Append to `t` the /proc link target of the synthetic directory `e`: the
 * path from the reader's root by which it was opened, when it was opened by
 * a path, and otherwise the path its kind and owner give.
 */
static void synth_dir_target(struct procfs_text *t, const fd_entry_t *e)
{
    struct synth_dir *sd = (struct synth_dir *)e->priv;
    char path[64];

    if (e->ofd && fd_opened_whole(e->ofd)) {
        table_path_target(t, fd_opened_whole(e->ofd));
    } else if (sd) {
        synth_dir_path(sd->kind, sd->pid, sd->tid, path, (int)sizeof(path));
        ap_str(t, path);
    }
}

/** Append the path of /proc/asound's file `file` (audio/asound.h), its
 * card's directory and the name the file has now. */
static void procfs_asound_path(struct procfs_text *t, int file)
{
    char name[24];

    ap_str(t, "/proc/asound/");
    if (file != ASOUND_CARDS) {
        ap_str(t, "card");
        ap_u32(t, (uint32_t)(file / ASOUND_PER_CARD));
        ap_ch(t, '/');
    }
    if (asound_name(file, name, (int)sizeof(name)) == 0) {
        ap_str(t, name);
    }
}

/**
 * Append to `t` the /proc link target of the descriptor `e` of a file of
 * /proc or /sys, rebuilt from its origin: a global file's path, a file of
 * /proc/net, a sysfs attribute, a sysctl, or a file of a process's or a
 * task's directory, with the ids the reader sees.
 */
static void proc_file_target(struct procfs_text *t, const fd_entry_t *e)
{
    struct procfs_file *pf = (struct procfs_file *)e->priv;
    const char *path;

    if (!pf) {
        return;
    }
    path = procfs_global_fd_path(pf->origin_file);
    if (path) {
        ap_str(t, path);
        return;
    }
    if (synth_net_name(pf->origin_file)) {
        ap_str(t, "/proc/net/");
        ap_str(t, synth_net_name(pf->origin_file));
        return;
    }
    if (pf->origin_file == SYNTH_PROC_ASOUND) {
        procfs_asound_path(t, pf->origin_pid);
        return;
    }
    if (pf->origin_file == SYNTH_PROC_BUS_INPUT) {
        ap_str(t, pf->origin_pid == EVDEV_PROC_HANDLERS ? "/proc/bus/input/handlers"
                                                        : "/proc/bus/input/devices");
        return;
    }
    if (pf->origin_file == SYNTH_PROC_IRQ_AFFINITY) {
        ap_str(t, "/proc/irq/");
        ap_u32(t, (uint32_t)pf->origin_pid);
        ap_str(t, pf->origin_task ? "/effective_affinity" : "/smp_affinity");
        return;
    }
    if (pf->origin_file == SYNTH_SYS_UEVENT) {
        char where[256];
        int node = pf->origin_task >> 8;

        synth_sys_path(node, pf->origin_pid, where, (int)sizeof(where));
        ap_str(t, where);
        if (node == SYSFS_REG) {
            return; /* the path of the table's file itself */
        }
        ap_ch(t, '/');
        ap_str(t, sysfs_attr(node, pf->origin_task & 255) ? sysfs_attr(node, pf->origin_task & 255)
                                                          : "uevent");
        return;
    }
    if (pf->origin_file == SYNTH_PROC_SYSCTL) {
        char where[96];

        synth_dir_path(VNODE_PROC_SYS_DIR, pf->origin_pid, 0, where, (int)sizeof(where));
        ap_str(t, where);
        return;
    }
    ap_str(t, "/proc/");
    if (pf->origin_task != 0) {
        ap_u32(t, procfs_pid_number((uint32_t)pf->origin_task, pf->vp.view.pidns_ino));
        ap_str(t, "/task/");
    }
    ap_u32(t, procfs_pid_number((uint32_t)pf->origin_pid, pf->vp.view.pidns_ino));
    ap_ch(t, '/');
    ap_str(t, procfs_pid_file_name(pf->origin_file));
}

/**
 * The target of each kind of descriptor is the one Linux's /proc gives: the
 * path of a file or directory (`procfs_file_target`), /dev/console,
 * /dev/NAME for a device, /dev/pts/N, which musl's ttyname_r matches,
 * /dev/ptmx, pipe:[N], socket:[N], and for an anonymous descriptor the
 * target `anon_target` gives. A socket names its own inode, the same number
 * `/proc/net/tcp` and `fstat` report, so one socket is one thing to a
 * program reading all three. A synthetic directory has its path, one opened
 * through a bind of /proc or a proc mounted elsewhere the path from the
 * reader's root that reached it (`path_seen`), a descriptor of a file of
 * /proc or /sys the path of that file, rebuilt from its origin, and an O_PATH
 * descriptor of a /dev or /proc node the path it was opened by. The
 * framebuffer and the mouse have no name, and show "anon_inode:[device]". A
 * descriptor that is closed, whose release waits for another thread's call
 * or is under way, has no link, as it has no entry in the directory's
 * listing and no lookup finds it. The entry is copied under its table's
 * lock with a hold on what it names (`fd_peek_hold`), since its owner may
 * close it meanwhile without the big lock, and the hold is given back once
 * the text is made, as Linux's `proc_fd_link` holds the file it reads
 * (fs/proc/fd.c:182).
 */
int procfs_readlink_fd(int pid, int fd, char *buf, int cap)
{
    struct procfs_text text;
    struct procfs_text *t = &text;
    fd_entry_t copy, *e = &copy;
    int n;

    procfs_text_init(t);

    n = procfs_fd_hold(pid, fd, 0, &copy);
    if (n != 0) {
        return n;
    }

    switch (e->type) {
    case FD_TYPE_CONSOLE:
        ap_str(t, "/dev/console");
        break;
    case FD_TYPE_DEVICE:
        ap_str(t, "/dev/");
        ap_str(t, devfs_fd_name(e));
        break;
    case FD_TYPE_PIPE: {
        pipe_t *pp = (pipe_t *)e->priv;
        ap_str(t, "pipe:[");
        ap_u32(t, pp ? pp->inode : 0u);
        ap_ch(t, ']');
        break;
    }
    case FD_TYPE_PTS:
        ap_str(t, "/dev/pts/");
        ap_int(t, PTS_NUMBER(pty_slave_index(e)));
        break;
    case FD_TYPE_PTM:
        ap_str(t, "/dev/ptmx");
        break;
    case FD_TYPE_SOCKET:
        ap_str(t, "socket:[");
        ap_u32(t, e->sock ? e->sock->inode : 0u);
        ap_ch(t, ']');
        break;
    case FD_TYPE_UNIX:
        ap_str(t, "socket:[");
        ap_u32(t, e->priv ? unix_inode(e) : 0u);
        ap_ch(t, ']');
        break;
    case FD_TYPE_ANON:
        anon_target(t, e);
        break;
    case FD_TYPE_FILE:
    case FD_TYPE_DIR:
        procfs_file_target(t, e);
        break;
    case FD_TYPE_SYNTH_DIR:
        synth_dir_target(t, e);
        break;
    case FD_TYPE_PROC:
        proc_file_target(t, e);
        break;
    case FD_TYPE_SYNTH_PATH:
        table_path_target(t, e->ofd && fd_opened_whole(e->ofd) ? fd_opened_whole(e->ofd) : "/");
        break;
    case FD_TYPE_FRAMEBUFFER:
    case FD_TYPE_MOUSE:
    case FD_TYPE_NONE:
    default:
        ap_str(t, "anon_inode:[device]");
        break;
    }
    fd_peek_drop(&copy);
    if (t->nomem || t->err) {
        kfree(t->buf);
        return t->nomem ? -ENOMEM : t->err;
    }
    n = t->len < cap - 1 ? t->len : cap - 1;
    if (n > 0) {
        k_memcpy(buf, t->buf, (size_t)n);
    }
    if (cap > 0) {
        buf[n] = '\0';
    }
    kfree(t->buf);
    return n;
}

/**
 * A process is listed once, by its leader; the ids of its other threads are
 * not listed, as on Linux, though /proc/<tid> still opens. The idle process,
 * pid 0, is not listed, as Linux lists no pid 0, nor is a process outside the
 * mount's PID namespace, one the mount hides, or a fork that has not ended.
 */
int procfs_next_pid(uint32_t *number, const struct synth_view *v)
{
    struct pidns *ns = pidns_of_ino(v->pidns_ino);
    const process_t *p;
    uint32_t flags;
    int id = -1;

    if (!ns) {
        return -1;
    }
    flags = tasklist_read_lock();
    for (p = pid_order_from(ns, *number); p; p = pid_order_next(ns, p)) {
        if (p->pid == p->tgid && p->state != PROC_UNUSED && p != proc_idle &&
            !procfs_hides(v, (int)p->pid, PROC_HIDE_INVISIBLE, 0)) {
            *number = pidns_number(p, ns);
            id = (int)p->pid;
            break;
        }
    }
    tasklist_read_unlock(flags);
    ns_put(&ns->c);
    return id;
}

uint32_t procfs_ino_dir(void)
{
    return PROCFS_INO_DIR;
}

uint32_t procfs_ino_self(void)
{
    return PROCFS_INO_SELF;
}

uint32_t procfs_ino_thread_self(void)
{
    return PROCFS_INO_THREAD_SELF;
}

uint32_t procfs_ino_cmdline(void)
{
    return PROCFS_INO_CMDLINE;
}

uint32_t procfs_ino_disk(void)
{
    return PROCFS_INO_DISK;
}

uint32_t procfs_ino_netdir(void)
{
    return PROCFS_INO_NETDIR;
}

uint32_t procfs_ino_netdev(void)
{
    return PROCFS_INO_NETDEV;
}

uint32_t procfs_ino_uptime(void)
{
    return PROCFS_INO_UPTIME;
}

uint32_t procfs_ino_statsys(void)
{
    return PROCFS_INO_STATSYS;
}

uint32_t procfs_ino_meminfo(void)
{
    return PROCFS_INO_MEMINFO;
}

uint32_t procfs_ino_cpuinfo(void)
{
    return PROCFS_INO_CPUINFO;
}

uint32_t procfs_ino_diskstats(void)
{
    return PROCFS_INO_DISKSTATS;
}

uint32_t procfs_ino_version(void)
{
    return PROCFS_INO_VERSION;
}

uint32_t procfs_ino_partitions(void)
{
    return PROCFS_INO_PARTITIONS;
}

uint32_t procfs_ino_vmstat(void)
{
    return PROCFS_INO_VMSTAT;
}

uint32_t procfs_ino_slabinfo(void)
{
    return PROCFS_INO_SLABINFO;
}

uint32_t procfs_ino_swaps(void)
{
    return PROCFS_INO_SWAPS;
}

uint32_t procfs_ino_locks(void)
{
    return PROCFS_INO_LOCKS;
}

uint32_t procfs_ino_lockdep(void)
{
    return PROCFS_INO_LOCKDEP;
}

/** The inode number of the system-wide file whose node is of `kind`, from
 * `procfs_globals`; 0 for a kind that is not one. */
uint32_t procfs_ino_global(int kind)
{
    const struct procfs_global *g = procfs_global_find(kind, 0);

    return g ? g->ino : 0;
}

uint32_t procfs_ino_lockdep_stats(void)
{
    return PROCFS_INO_LOCKDEP_STATS;
}

uint32_t procfs_ino_loadavg(void)
{
    return PROCFS_INO_LOADAVG;
}

uint32_t procfs_ino_sys(int entry)
{
    return PROCFS_INO_SYS + (uint32_t)entry;
}

uint32_t procfs_ino_sysdir(void)
{
    return PROCFS_INO_SYS;
}

uint32_t procfs_ino_mounts(void)
{
    return PROCFS_INO_MOUNTS;
}

uint32_t procfs_ino_audio(void)
{
    return PROCFS_INO_AUDIO;
}

uint32_t procfs_ino_usb(void)
{
    return PROCFS_INO_USB;
}

uint32_t procfs_ino_loop(void)
{
    return PROCFS_INO_LOOP;
}

uint32_t procfs_ino_filesystems(void)
{
    return PROCFS_INO_FILESYSTEMS;
}

uint32_t procfs_ino_devices(void)
{
    return PROCFS_INO_DEVICES;
}

uint32_t procfs_ino_interrupts(void)
{
    return PROCFS_INO_INTERRUPTS;
}

uint32_t procfs_ino_console(void)
{
    return PROCFS_INO_CONSOLE;
}

uint32_t procfs_ino_netroute(void)
{
    return PROCFS_INO_NETROUTE;
}

uint32_t procfs_ino_netarp(void)
{
    return PROCFS_INO_NETARP;
}

uint32_t procfs_ino_nettcp(void)
{
    return PROCFS_INO_NETTCP;
}

uint32_t procfs_ino_net(int origin)
{
    return PROCFS_INO_NET + (uint32_t)synth_net_slot(origin);
}

uint32_t procfs_ino_netstatdir(void)
{
    return PROCFS_INO_NETSTAT;
}

uint32_t procfs_ino_sysvipcdir(void)
{
    return PROCFS_INO_SYSVIPC;
}

uint32_t procfs_ino_sysvipc(int origin)
{
    return PROCFS_INO_SYSVIPC + 1u + (uint32_t)(origin - SYNTH_PROC_SYSVIPC);
}

uint32_t procfs_ino_irq(int vector, int attr)
{
    return vector < 0 ? 0x20000u : 0x20001u + (uint32_t)vector * 3u + (uint32_t)attr;
}

uint32_t procfs_ino_irqdir(void)
{
    return procfs_ino_irq(-1, 0);
}

int procfs_irq_exists(int vector)
{
    uint64_t requested, effective;

    return pci_irq_affinity(vector, &requested, &effective) == 0;
}

uint32_t procfs_ino_acpidir(void)
{
    return PROCFS_INO_ACPI;
}

uint32_t procfs_ino_acpicall(void)
{
    return PROCFS_INO_ACPI_CALL;
}

uint32_t procfs_ino_fsdir(void)
{
    return PROCFS_INO_FS;
}

uint32_t procfs_ino_lockwait(void)
{
    return PROCFS_INO_LOCKWAIT;
}

uint32_t procfs_ino_pressure(int res)
{
    return PROCFS_INO_PRESSURE + (res < 0 ? 0u : 1u + (uint32_t)res);
}

uint32_t procfs_ino_pressuredir(void)
{
    return PROCFS_INO_PRESSURE;
}

uint32_t procfs_ino_asound(int file, int card)
{
    return file >= 0 ? 0x30010u + (uint32_t)file : 0x30000u + (uint32_t)(card + 1);
}

uint32_t procfs_ino_asounddir(void)
{
    return procfs_ino_asound(-1, -1);
}

uint32_t procfs_ino_bus(int file, int dir)
{
    return file >= 0 ? 0x38010u + (uint32_t)file : 0x38000u + (dir >= 0);
}

uint32_t procfs_ino_busdir(void)
{
    return procfs_ino_bus(-1, -1);
}

uint32_t procfs_fd_ino(struct fd_entry *e)
{
    struct procfs_file *pf;
    const struct procfs_global *g;
    struct vpath vp;

    if (!e || e->type != FD_TYPE_PROC || !e->priv) {
        return 0;
    }
    pf = (struct procfs_file *)e->priv;
    g = procfs_global_find(-1, pf->origin_file);
    if (g) {
        return g->ino;
    }
    if (synth_net_name(pf->origin_file)) {
        return procfs_ino_net(pf->origin_file);
    }
    if (synth_sysvipc_name(pf->origin_file)) {
        return procfs_ino_sysvipc(pf->origin_file);
    }
    if (pf->origin_file == SYNTH_SYS_UEVENT) {
        return sysfs_ino(pf->origin_task >> 8, pf->origin_pid, 1 + (pf->origin_task & 255));
    }
    if (pf->origin_file == SYNTH_PROC_IRQ_AFFINITY) {
        return procfs_ino_irq(pf->origin_pid, pf->origin_task + 1);
    }
    if (pf->origin_file == SYNTH_PROC_SYSCTL) {
        return PROCFS_INO_SYS + (uint32_t)pf->origin_pid;
    }
    if (pf->origin_file == SYNTH_PROC_ASOUND) {
        return procfs_ino_asound(pf->origin_pid, 0);
    }
    if (pf->origin_file == SYNTH_PROC_BUS_INPUT) {
        return procfs_ino_bus(pf->origin_pid, 0);
    }
    if (pf->vp.kind == VNODE_PROC_FILE || pf->vp.kind == VNODE_PROC_FDINFO) {
        return procfs_ino_node(&pf->vp, pf->origin_pid);
    }
    vp.kind = VNODE_PROC_FILE;
    vp.procfile = pf->origin_file;
    vp.tid = pf->origin_task;
    return procfs_ino_node(&vp, pf->origin_pid);
}

/** The number of the node `vp` among those of its process or thread, below
 * 256. The files come at 16 more than their kind, the registered ones after
 * them, and the descriptors' links and their records by the low six bits of
 * the descriptor. */
static uint32_t procfs_node_number(const struct vpath *vp)
{
    switch (vp->kind) {
    case VNODE_PROC_TASK_DIR:
        return 1;
    case VNODE_PROC_FD_DIR:
        return 2;
    case VNODE_PROC_FDINFO_DIR:
        return 3;
    case VNODE_PROC_NS_DIR:
        return 4;
    case VNODE_PROC_EXE:
        return 5;
    case VNODE_PROC_CWD:
        return 6;
    case VNODE_PROC_ROOT:
        return 7;
    case VNODE_PROC_NS_LINK:
        return 8u + (uint32_t)vp->procfd;
    case VNODE_PROC_FILE:
        return vp->procfile >= SYNTH_PROC_REGISTERED
                   ? 112u + (uint32_t)(vp->procfile - SYNTH_PROC_REGISTERED)
                   : 16u + (uint32_t)vp->procfile;
    case VNODE_PROC_FD_LINK:
        return 128u + ((uint32_t)vp->procfd & 63u);
    case VNODE_PROC_FDINFO:
        return 192u + ((uint32_t)vp->procfd & 63u);
    default:
        return 0;
    }
}

uint32_t procfs_ino_node(const struct vpath *vp, int id)
{
    return PROCFS_INO_PID_BASE | ((uint32_t)id & 0x1fffffu) << 9 | (vp->tid != 0 ? 0x100u : 0u) |
           procfs_node_number(vp);
}

/**
 * Render /proc/diskstats: a line for each disk node, the whole disk and each
 * partition, in Linux's twenty fields: the device numbers and name, then the
 * reads that ended well, none merged, their sectors and milliseconds, the
 * same of the writes, the requests in progress, the milliseconds the device
 * was busy and the sum of the transfers' milliseconds, and zero for the
 * discards and the flushes, which are not counted per device. A whole disk's
 * counts are of every transfer to it, through any of its nodes, as Linux's
 * are (`block_request_flags`); a partition's are its view's and those of the
 * kernel's own view of a boot root on it (`devfs_window_alias`).
 */
static int procfs_gen_diskstats(struct procfs_text *t)
{
    const block_device_t *dev, *alias;
    const char *name;
    uint32_t major, minor;
    int i, got;

    for (i = 0; (got = devfs_disk_node_at(i, &name, &major, &minor, &dev, &alias)) >= 0; i++) {
        struct block_stats sum;
        const struct block_stats *s = &sum;

        if (got == 0) {
            continue;
        }
        sum = dev->stats;
        if (alias) {
            sum.reads += alias->stats.reads;
            sum.read_sectors += alias->stats.read_sectors;
            sum.read_ms += alias->stats.read_ms;
            sum.writes += alias->stats.writes;
            sum.write_sectors += alias->stats.write_sectors;
            sum.write_ms += alias->stats.write_ms;
            sum.in_flight += alias->stats.in_flight;
            sum.busy_ms += alias->stats.busy_ms;
        }
        ap_u32_width(t, major, 4);
        ap_u32_width(t, minor, 8);
        ap_ch(t, ' ');
        ap_str(t, name);
        ap_ch(t, ' ');
        ap_u32(t, s->reads);
        ap_str(t, " 0 ");
        ap_u32(t, s->read_sectors);
        ap_ch(t, ' ');
        ap_u32(t, s->read_ms);
        ap_ch(t, ' ');
        ap_u32(t, s->writes);
        ap_str(t, " 0 ");
        ap_u32(t, s->write_sectors);
        ap_ch(t, ' ');
        ap_u32(t, s->write_ms);
        ap_ch(t, ' ');
        ap_u32(t, s->in_flight);
        ap_ch(t, ' ');
        ap_u32(t, s->busy_ms);
        ap_ch(t, ' ');
        ap_u32(t, s->read_ms + s->write_ms);
        ap_str(t, " 0 0 0 0 0 0\n");
    }
    return t->nomem ? -1 : t->len;
}

/**
 * Render /proc/partitions: the header Linux prints, then a line for each disk
 * node /proc/diskstats lists, with its device numbers, its size in kibibytes
 * and its name, in Linux's columns, which BusyBox's `fdisk -l` reads to find
 * the disks.
 */
static int procfs_gen_partitions(struct procfs_text *t)
{
    const block_device_t *dev, *alias;
    const char *name;
    uint32_t major, minor;
    int i, got;

    ap_str(t, "major minor  #blocks  name\n\n");
    for (i = 0; (got = devfs_disk_node_at(i, &name, &major, &minor, &dev, &alias)) >= 0; i++) {
        uint64_t kib = dev ? dev->sector_count : 0;
        uint32_t size = dev ? dev->sector_size : 0;

        if (got == 0) {
            continue;
        }
        for (; size > 1024; size >>= 1) {
            kib <<= 1;
        }
        for (; size != 0 && size < 1024; size <<= 1) {
            kib >>= 1;
        }
        ap_u32_width(t, major, 4);
        ap_u32_width(t, minor, 9);
        ap_u64_width(t, kib, 11);
        ap_ch(t, ' ');
        ap_str(t, name);
        ap_ch(t, '\n');
    }
    return t->nomem ? -1 : t->len;
}

/**
 * Render /proc/net/dev: the two header lines and one line for each interface
 * the caller sees (`netdev_seen_hold`), in the order and with the sixteen
 * counters Linux prints, since `ifconfig` and the programs like it parse
 * this file by counting fields.
 *
 * Seven of the sixteen come from the interface: bytes and packets each way,
 * receive errors, receive drops, and transmit drops. The receive errors and
 * drops are the ones the drivers note (`ethernet_note_rx_error`,
 * `ethernet_note_rx_drop`) and the frames `ethernet_rx` drops, and the
 * transmit drops are the frames a driver refused or `ethernet_tx` did not
 * give it. They are 64 bits wide, copied inside `net_lock` (netdev.h) so
 * that none is read half updated. Seven more come from the card, through
 * the driver's `counters`, in the columns Linux fills from a card's own
 * tallies: frames the card missed add to the receive drops, alignment errors
 * are the frame column, multicasts their own, and on the transmit side
 * errors, underruns (fifo), collisions and the transmissions the card
 * aborted (carrier). A card that keeps no such counts leaves them zero. The
 * two compressed columns and the receive fifo are zero: nothing here has
 * them.
 */
static int procfs_gen_netdev(struct procfs_text *t)
{
    struct netdev *all[NETDEV_SLOTS];
    char name[NETDEV_NAME_SIZE];
    int i, count;

    ap_str(t, "Inter-|   Receive                                                |"
              "  Transmit\n"
              " face |bytes    packets errs drop fifo frame compressed multicast|"
              "bytes    packets errs drop fifo colls carrier compressed\n");
    count = netdev_seen_hold(all);
    for (i = 0; i < count; i++) {
        struct netdev_counters card;
        struct netdev_stats n;
        uint64_t v[7]; /* the interface's counts, as netdev.h orders them */

        netdev_counters(all[i], &card);
        netdev_stats_read(all[i], &n);
        netdev_name_copy(all[i], name);
        netdev_put(all[i]);
        v[0] = n.rx_packets;
        v[1] = n.rx_bytes;
        v[2] = n.rx_errors;
        v[3] = n.rx_dropped;
        v[4] = n.tx_packets;
        v[5] = n.tx_bytes;
        v[6] = n.tx_dropped;
        ap_str(t, "  ");
        ap_str(t, name);
        ap_str(t, ": ");
        ap_u64(t, v[1]);
        ap_ch(t, ' ');
        ap_u64(t, v[0]);
        ap_ch(t, ' ');
        ap_u64(t, v[2]);
        ap_ch(t, ' ');
        ap_u64(t, v[3] + card.rx_missed);
        /* fifo, frame, compressed, multicast */
        ap_str(t, " 0 ");
        ap_u32(t, card.rx_frame);
        ap_str(t, " 0 ");
        ap_u32(t, card.rx_multicast);
        ap_ch(t, ' ');
        ap_u64(t, v[5]);
        ap_ch(t, ' ');
        ap_u64(t, v[4]);
        ap_ch(t, ' ');
        ap_u32(t, card.tx_errors);
        ap_ch(t, ' ');
        ap_u64(t, v[6]);
        /* fifo, colls, carrier, compressed */
        ap_ch(t, ' ');
        ap_u32(t, card.tx_fifo);
        ap_ch(t, ' ');
        ap_u32(t, card.tx_collisions);
        ap_ch(t, ' ');
        ap_u32(t, card.tx_carrier);
        ap_str(t, " 0\n");
    }
    return t->len;
}

/*
 * The machine's own files. Every number below is one the kernel keeps; a
 * field of Linux's that the kernel has no count for is 0.
 */

/** Append a count of ticks as seconds with two decimals, as /proc/uptime
 * has them, the hundredths cut, not rounded. */
static void ap_ticks_as_seconds(struct procfs_text *t, uint64_t ticks)
{
    uint32_t rest, hundredths;

    ap_u64(t, tick_div(ticks, TICK_HZ, &rest));
    hundredths = rest * 100u / TICK_HZ;
    ap_ch(t, '.');
    ap_ch(t, (char)('0' + hundredths / 10u));
    ap_ch(t, (char)('0' + hundredths % 10u));
}

/**
 * Render /proc/uptime: seconds since boot, and the seconds the processors
 * idled, summed over them as Linux sums them.
 *
 * Both are counted in ticks (`sched_account_tick`): the uptime is the boot
 * processor's idle, busy and stolen ticks together, and the idle time the
 * idle ticks of every processor.
 */
static int procfs_gen_uptime(struct procfs_text *t)
{
    uint64_t user, busy, idle, steal;

    sched_cpu_ticks(0, &user, &busy, &idle, &steal);
    ap_ticks_as_seconds(t, busy + idle + steal);
    ap_ch(t, ' ');
    ap_ticks_as_seconds(t, sched_idle_ticks());
    ap_ch(t, '\n');
    return t->len;
}

/**
 * Render /proc/loadavg as Linux does: the load averages over one, five and
 * fifteen minutes with two decimals (`sched_loadavg`), the processes running
 * or ready to run and all the processes, threads counted, with a slash, and
 * the last process ID given out.
 */
static int procfs_gen_loadavg(struct procfs_text *t)
{
    uint32_t avg[3], active, total;
    int i;

    sched_loadavg(avg);
    sched_task_counts(&active, &total);
    for (i = 0; i < 3; i++) {
        uint32_t frac = ((avg[i] & ((1u << SCHED_LOAD_SHIFT) - 1u)) * 100u) >> SCHED_LOAD_SHIFT;

        ap_u32(t, avg[i] >> SCHED_LOAD_SHIFT);
        ap_ch(t, '.');
        ap_ch(t, (char)('0' + frac / 10u));
        ap_ch(t, (char)('0' + frac % 10u));
        ap_ch(t, ' ');
    }
    ap_u32(t, active);
    ap_ch(t, '/');
    ap_u32(t, total);
    ap_ch(t, ' ');
    ap_u32(t, proc_last_pid());
    ap_ch(t, '\n');
    return t->len;
}

/**
 * Render /proc/cpuinfo: a block for each processor online, in the order of
 * their numbers, as the architecture writes one (`cpuinfo_text`).
 */
static int procfs_gen_cpuinfo(struct procfs_text *t)
{
    int c;

    for (c = 0; c < NR_CPUS; c++) {
        if (!cpu_table[c].online) {
            continue;
        }
        if (procfs_text_room(t, t->len + CPUINFO_TEXT_MAX) != 0) {
            return -1;
        }
        t->len += (int)cpuinfo_text(t->buf + t->len, CPUINFO_TEXT_MAX, c);
    }
    return t->len;
}

/** Append a /proc/stat processor line's columns after its name, in the
 * `clock_t` of USER_HZ that Linux's count: `user` ticks, no nice, `busy`
 * less `user` as system, `idle`, and `steal` as the eighth column. */
static void ap_cpu_ticks(struct procfs_text *t, uint64_t user, uint64_t busy, uint64_t idle,
                         uint64_t steal)
{
    ap_str(t, " ");
    ap_u64(t, TICKS_TO_CLOCK(user));
    ap_str(t, " 0 ");
    ap_u64(t, TICKS_TO_CLOCK(busy - user));
    ap_ch(t, ' ');
    ap_u64(t, TICKS_TO_CLOCK(idle));
    ap_str(t, " 0 0 0 ");
    ap_u64(t, TICKS_TO_CLOCK(steal));
    ap_str(t, " 0 0\n");
}

/** Render what the wireless queues counted, summed over the radios: the
 * frames a full transmit queue refused, by kind, and the looks at a full
 * receive queue; the longest wait of any radio's received frames; the
 * completions lost; the renewals of a pairwise key that ended in leaving the
 * AP, by cause; and the silent ones that the gateway's answer saved. */
static void procfs_wlan_refused(struct procfs_text *t)
{
    struct wlan_counters c;
    struct wlan *wlan;
    uint32_t tcp = 0, ack = 0, other = 0, held = 0, wait = 0, lost = 0;
    uint32_t rescues[WLAN_RESCUES] = {0, 0, 0}, saved = 0, far = 0;
    unsigned i, r;

    rcu_read_lock();
    for (i = 0; (wlan = wlan_at(i)) != 0; ++i) {
        wlan_get_counters(wlan, &c);
        tcp += c.tx_refused_tcp;
        ack += c.tx_refused_ack;
        other += c.tx_refused_other;
        held += c.rx_held;
        wait = c.rx_wait_most > wait ? c.rx_wait_most : wait;
        lost += c.tx_status_lost;
        for (r = 0; r < WLAN_RESCUES; ++r)
            rescues[r] += c.rescues[r];
        saved += c.rescue_saved;
        far += c.rx_old_far;
    }
    rcu_read_unlock();
    ap_str(t, "\nwlan_refused_tcp ");
    ap_u32(t, tcp);
    ap_str(t, "\nwlan_refused_ack ");
    ap_u32(t, ack);
    ap_str(t, "\nwlan_refused_other ");
    ap_u32(t, other);
    ap_str(t, "\nwlan_rx_held ");
    ap_u32(t, held);
    ap_str(t, "\nwlan_rx_wait_most ");
    ap_u32(t, wait);
    ap_str(t, "\nwlan_tx_status_lost ");
    ap_u32(t, lost);
    ap_str(t, "\nwlan_rescue_key ");
    ap_u32(t, rescues[WLAN_RESCUE_KEY]);
    ap_str(t, "\nwlan_rescue_message4 ");
    ap_u32(t, rescues[WLAN_RESCUE_MESSAGE4]);
    ap_str(t, "\nwlan_rescue_silent ");
    ap_u32(t, rescues[WLAN_RESCUE_SILENT]);
    ap_str(t, "\nwlan_rescue_saved ");
    ap_u32(t, saved);
    ap_str(t, "\nwlan_rx_old_far ");
    ap_u32(t, far);
}

/* The entries `procfs_entry_holds` lists, the longest first. */
#define PROCFS_HOLD_ENTRIES 16

/** Append to `t` the `bkl_hold_entry` lines: the entries that held the big
 * lock longest since boot, as many as `PROCFS_HOLD_ENTRIES`, each with its
 * kind, its number, its holds and their sum in microseconds. */
static void procfs_entry_holds(struct procfs_text *t)
{
    unsigned char shown[(BKL_ENTRY_KEYS + 7) / 8]; /* a bit for each key */
    uint64_t us, best_us;
    uint32_t holds, best_holds = 0;
    int n, key, best;

    k_memset(shown, 0, sizeof(shown));
    for (n = 0; n < PROCFS_HOLD_ENTRIES; n++) {
        best = -1;
        best_us = 0;
        for (key = 0; key < BKL_ENTRY_KEYS; key++) {
            smp_entry_hold(key, &us, &holds);
            if (!(shown[key / 8] >> (key % 8) & 1) && holds != 0 && (best < 0 || us > best_us)) {
                best = key;
                best_us = us;
                best_holds = holds;
            }
        }
        if (best < 0) {
            break;
        }
        shown[best / 8] |= (unsigned char)(1u << (best % 8));
        ap_str(t, "\nbkl_hold_entry ");
        if (best < BKL_ENTRY_SYSCALLS) {
            ap_str(t, "syscall ");
            ap_u32(t, (uint32_t)best);
        } else if (best < BKL_KEY_BIGCALL) {
            ap_str(t, "vector ");
            ap_u32(t, (uint32_t)(best - BKL_ENTRY_SYSCALLS));
        } else if (best == BKL_KEY_BIGCALL) {
            ap_str(t, "syscall -1");
        } else {
            ap_str(t, best == BKL_KEY_IDLE ? "take 0" : "take 1");
        }
        ap_ch(t, ' ');
        ap_u32(t, best_holds);
        ap_ch(t, ' ');
        ap_u64(t, best_us);
    }
}

/** Append live KVM objects on x86-64, each count one word, and the work KVM
 * did for guests without an exit to their callers. */
static void procfs_kvm_counts(struct procfs_text *t)
{
#if defined(__x86_64__) && !defined(RACH2_HOSTTEST)
    static const char *const names[KVM_COUNT_TOTAL] = {
        "kvm_vms ",          "kvm_vcpus ",    "kvm_slots ",        "kvm_tdp_pages ",
        "kvm_run_mappings ", "kvm_gpa_maps ", "kvm_gpa_map_pages "};
    int i;

    for (i = 0; i < KVM_COUNT_TOTAL; i++) {
        ap_str(t, names[i]);
        ap_u32(t, kvm_resource_count((enum kvm_resource)i));
        ap_ch(t, '\n');
    }
    ap_str(t, "kvm_ioeventfd_signals ");
    ap_u32(t, kvm_event_count(KVM_EVENT_IOEVENTFD));
    ap_str(t, "\nkvm_irqfd_raises ");
    ap_u32(t, kvm_event_count(KVM_EVENT_IRQFD));
    ap_ch(t, '\n');
#else
    (void)t;
#endif
}

/** Append the vhost-net attachments that have ended and their frames. */
static void procfs_vhost_counts(struct procfs_text *t)
{
#ifndef RACH2_HOSTTEST
    uint64_t to, from;
    uint32_t n;

    vhost_net_detached_frames(&n, &to, &from);
    ap_str(t, "vhost_net_detaches ");
    ap_u32(t, n);
    ap_str(t, "\nvhost_net_detached_to_guest ");
    ap_u64(t, to);
    ap_str(t, "\nvhost_net_detached_from_guest ");
    ap_u64(t, from);
    ap_ch(t, '\n');
#else
    (void)t;
#endif
}

/** Append VT-d faults and live VFIO resources on x86-64. */
static void procfs_assignment_counts(struct procfs_text *t)
{
#if defined(__x86_64__) && !defined(RACH2_HOSTTEST)
    static const char *const names[5] = {"vfio_groups ", "vfio_devices ", "vfio_dma_mappings ",
                                         "vfio_dma_pages ", "vfio_dma_io_pages "};
    uint32_t counts[5];
    int i;

    vfio_resource_counts(counts);
    for (i = 0; i < 5; i++) {
        ap_str(t, names[i]);
        ap_u32(t, counts[i]);
        ap_ch(t, '\n');
    }
    ap_str(t, "kvm_exits ");
    ap_u64(t, kvm_exit_count());
    ap_str(t, "\niommu_dma_faults ");
    ap_u64(t, iommu_dma_faults());
    ap_str(t, "\niommu_irq_faults ");
    ap_u64(t, iommu_irq_faults());
    ap_str(t, "\nmsi_vectors_free ");
    ap_u32(t, (uint32_t)isr_free_vector_count());
    ap_ch(t, '\n');
#else
    (void)t;
#endif
}

/** Append a big-lock hold's entry as its vector and system call number, -1
 * for none, or as `take 0` or `take 1` for a take after an idle wait or a
 * switch, as bkl/calls names it. */
static void procfs_hold_entry(struct procfs_text *t, uint32_t vector, int32_t nr)
{
    if (nr == BKL_NR_IDLE || nr == BKL_NR_SWITCH) {
        ap_str(t, nr == BKL_NR_IDLE ? "take 0" : "take 1");
        return;
    }
    ap_u32(t, vector);
    ap_ch(t, ' ');
    if (nr < 0) {
        ap_str(t, "-1");
    } else {
        ap_u32(t, (uint32_t)nr);
    }
}

/** Append the retained holds completed during the longest big-lock wait. */
static void procfs_wait_holds(struct procfs_text *t, uint32_t holds)
{
    uint32_t i, vector;
    uint64_t us;
    int32_t nr;

    for (i = 0; i < holds && i < BKL_WAIT_HOLDS; i++) {
        smp_wait_hold(i, &us, &vector, &nr);
        ap_str(t, "\nbkl_wait_max_hold ");
        procfs_hold_entry(t, vector, nr);
        ap_ch(t, ' ');
        ap_u64(t, us);
    }
}

/** The counts of the kernel's own work for `/proc/stat`, from
 * `process_pid_steps` to the last `bkl_hold_entry`, each on a line of
 * its own. */
static void procfs_work_counts(struct procfs_text *t)
{
    uint64_t total, longest, held, age;
    uint32_t vector, holds;
    int32_t nr;
    uintptr_t pc[BKL_SAMPLE_PCS];
    int i, m;

    smp_wait_stats(&total, &longest, &holds);
    smp_hold_stats(&held, &vector, &nr);
    smp_hold_sample(&age, pc);
    ap_str(t, "process_pid_steps ");
    ap_u32(t, proc_work_count(0));
    ap_str(t, "\nprocess_uid_steps ");
    ap_u32(t, proc_work_count(1));
    ap_str(t, "\ntimer_passes_late ");
    ap_u32(t, timer_late_passes());
    ap_str(t, "\ntlb_shootdowns ");
    ap_u32(t, smp_tlb_count(0));
    ap_str(t, "\ntlb_shootdown_ipis ");
    ap_u32(t, smp_tlb_count(1));
    ap_str(t, "\ntlb_shootdown_deferred ");
    ap_u32(t, smp_tlb_count(2));
    ap_str(t, "\nscheduler_picks ");
    ap_u32(t, sched_work_count(0));
    ap_str(t, "\nscheduler_steps ");
    ap_u32(t, sched_work_count(1));
    ap_str(t, "\nvm_gap_steps ");
    ap_u32(t, vm_gap_steps());
    ap_str(t, "\nclock_calls ");
    ap_u32(t, clock_calls());
    ap_str(t, "\nvdso_tsc ");
    ap_u32(t, (uint32_t)vclock_running());
    ap_str(t, "\nbkl_wait_us ");
    ap_u64(t, total);
    ap_str(t, "\nbkl_wait_max_us ");
    ap_u64(t, longest);
    ap_str(t, "\nbkl_wait_max_holds ");
    ap_u32(t, holds);
    procfs_wait_holds(t, holds);
    ap_str(t, "\nbkl_hold_max_us ");
    ap_u64(t, held);
    ap_str(t, "\nbkl_hold_max_entry ");
    procfs_hold_entry(t, vector, nr);
    ap_str(t, "\nbkl_hold_sample_us ");
    ap_u64(t, age);
    ap_str(t, "\nbkl_hold_sample_pc");
    for (i = 0; i < BKL_SAMPLE_PCS && pc[i]; i++) {
        ap_ch(t, ' ');
        ap_xlow(t, (unsigned long)pc[i], 1);
    }
    for (m = 0; m < BKL_SAMPLE_MARKS; m++) {
        smp_hold_early(m, &age, pc);
        ap_str(t, "\nbkl_hold_max_mark ");
        ap_u32(t, 1u << m);
        ap_ch(t, ' ');
        ap_u64(t, age);
        for (i = 0; i < BKL_SAMPLE_PCS && pc[i]; i++) {
            ap_ch(t, ' ');
            ap_xlow(t, (unsigned long)pc[i], 1);
        }
    }
    procfs_entry_holds(t);
    ap_ch(t, '\n');
}

#ifndef RACH2_HOSTTEST
/** Append /proc/stat's `vkms_` lines, which procfs_gen_statsys describes. */
static void procfs_vkms_counts(struct procfs_text *t)
{
    uint32_t overruns, skipped, missed, catchups, late, lag, took;

    vkms_stats(&overruns, &skipped, &missed, &catchups);
    vkms_crc_stats(&late, &lag, &took);
    ap_str(t, "vkms_vblank_overruns ");
    ap_u32(t, overruns);
    ap_str(t, "\nvkms_vblank_skipped ");
    ap_u32(t, skipped);
    ap_str(t, "\nvkms_crc_missed ");
    ap_u32(t, missed);
    ap_str(t, "\nvkms_crc_catchups ");
    ap_u32(t, catchups);
    ap_str(t, "\nvkms_crc_late ");
    ap_u32(t, late);
    ap_str(t, "\nvkms_crc_lag_us_most ");
    ap_u32(t, lag);
    ap_str(t, "\nvkms_compose_us_most ");
    ap_u32(t, took);
    ap_ch(t, '\n');
}
#endif

/** Append /proc/stat's `procs_running` and `procs_blocked`, the threads that
 * run or are ready to and those in an uninterruptible sleep. */
static void procfs_run_counts(struct procfs_text *t)
{
    const process_t *p;
    uint32_t running = 0;
    uint32_t blocked = 0;

    rcu_read_lock();
    proc_for_each(p)
    {
        if (p->state == PROC_RUNNING || p->state == PROC_READY) {
            running++;
        } else if (p->state == PROC_BLOCKED && p->uninterruptible) {
            blocked++;
        }
    }
    rcu_read_unlock();
    ap_str(t, "procs_running ");
    ap_u32(t, running);
    ap_str(t, "\nprocs_blocked ");
    ap_u32(t, blocked);
    ap_ch(t, '\n');
}

/**
 * Render /proc/stat: the tick counters, the interrupt total, the boot epoch,
 * the process counts, and this kernel's own counters: the sleeps a signal
 * cut short (`process_sleeps_cut_short`), the longest delays since boot
 * (latency.h), and the loopback backlog's.
 *
 * `clock_calls` is the clock's system calls made since boot (vdso.h), and
 * `vdso_tsc` is 1 when the vDSO reads the clock from the TSC and those
 * calls are not needed, 0 when its functions make them.
 *
 * `loopback_dropped` is the datagrams dropped on a full loopback backlog,
 * the sum of /proc/net/softnet_stat's second column, of which the first is
 * logged, and `loopback_peak` is the most one processor's has held at once;
 * the `loopback_delivered_` counts are the backlogs' datagrams
 * delivered by their timers, by the idle wait and at the exit of a system
 * call, and `loopback_left_idle` is those a timer found while every processor
 * was halted in an idle wait, which waited for the timer.
 *
 * `drm_vblank_timer_skipped` is the frames the DRM core's vblank timers
 * found gone past the first in a late pass (drm.h).
 *
 * The `vkms_` counts are vkms's (drm.h): its vblank timer's passes that
 * found more than one frame gone and the frames past the first they found,
 * the frames that got no CRC request while its CRC source was on, its
 * composer's passes that entered more than one frame's CRC and those that
 * entered them after a later vblank, the longest time from a vblank to its
 * CRC and the longest composition, in microseconds.
 *
 * The `vhost_net_` counts are vhost-net's (vhost_net.h): the attachments of
 * a tap that have ended since boot and the frames they moved to and from the
 * guests, each attachment's modulo 2^32.
 *
 * The `namecache_` counts are the name cache's (dcache.h): the resolver's
 * lookups it answered and those it passed to the file system, each a read of
 * a directory, since boot, and the entries it has now, and of those the
 * negative ones.
 *
 * The `cpu` line, and the `cpuN` line of each processor online, have user,
 * nice, system and idle in that order, three columns this kernel does not
 * count, which are zero, steal, and two more zeros: a processor's ticks in
 * user mode, in the kernel, in its idle wait and stolen by the hypervisor,
 * with the `cpu` line their sums. Nice is zero, since no tick is told apart
 * by the nice value; an interrupt's time is the interrupted code's, as
 * `sched_account_tick` charges it.
 *
 * `processes` is what Linux means by it, the count of processes created
 * since boot, not of those alive now. `procs_running` and `procs_blocked`
 * are counted from the process list; a process is blocked, as Linux counts
 * it, while it sleeps in a wait no signal ends, the disk's among them, and
 * not in a wait a signal ends.
 */
static int procfs_gen_statsys(struct procfs_text *t)
{
    struct dcache_counts names;
    uint64_t user = 0, busy = 0, idle = 0, steal = 0, cu, cb, ci, cs;
    int c;

    for (c = 0; c < NR_CPUS; c++) {
        sched_cpu_ticks(c, &cu, &cb, &ci, &cs);
        user += cu;
        busy += cb;
        idle += ci;
        steal += cs;
    }
    ap_str(t, "cpu ");
    ap_cpu_ticks(t, user, busy, idle, steal);
    for (c = 0; c < NR_CPUS; c++) {
        if (cpu_table[c].online) {
            ap_str(t, "cpu");
            ap_u32(t, (uint32_t)c);
            sched_cpu_ticks(c, &cu, &cb, &ci, &cs);
            ap_cpu_ticks(t, cu, cb, ci, cs);
        }
    }
    ap_str(t, "intr ");
    ap_u32(t, isr_interrupt_total());
    ap_ch(t, '\n');
    ap_str(t, "ctxt ");
    ap_u64(t, sched_switches());
    ap_ch(t, '\n');
    ap_str(t, "btime ");
    ap_u32(t, (uint32_t)rtc_boot_epoch());
    ap_ch(t, '\n');
    ap_str(t, "processes ");
    ap_u32(t, process_forks_since_boot());
    ap_str(t, "\nsleeps_interrupted ");
    ap_u32(t, process_sleeps_cut_short());
    ap_ch(t, '\n');
    procfs_work_counts(t);
    procfs_kvm_counts(t);
    procfs_assignment_counts(t);
    procfs_vhost_counts(t);
#ifndef RACH2_HOSTTEST
    ap_str(t, "virtio_gpu_copied_bytes ");
    ap_u64(t, virtio_gpu_copied_bytes());
    ap_str(t, "\nvirtio_gpu_objects ");
    ap_u64(t, virtio_gpu_objects());
    ap_str(t, "\nvirtio_gpu_held_most ");
    ap_u32(t, virtio_gpu_held_most());
    ap_str(t, "\ndrm_vblank_timer_skipped ");
    ap_u32(t, drm_vblank_timer_skipped());
    ap_str(t, "\nwindow_free_min ");
    ap_ulong(t, (unsigned long)frame_window_free_min());
    ap_ch(t, '\n');
    procfs_vkms_counts(t);
#endif
    ap_str(t, "latency_timer_us ");
    ap_u32(t, latency_max(LAT_TIMER));
    ap_str(t, "\nlatency_disk_us ");
    ap_u32(t, latency_max(LAT_DISK));
    ap_str(t, "\nlatency_diskwait_us ");
    ap_u32(t, latency_max(LAT_DISK_WAIT));
    ap_str(t, "\nlatency_console_us ");
    ap_u32(t, latency_max(LAT_CONSOLE));
    procfs_wlan_refused(t);
    ap_str(t, "\nloopback_dropped ");
    ap_u32(t, ip_loop_dropped());
    ap_str(t, "\nloopback_peak ");
    ap_u32(t, ip_loop_peak());
    ap_str(t, "\nloopback_delivered_tick ");
    ap_u32(t, ip_loop_delivered(IP_LOOP_FROM_TIMER));
    ap_str(t, "\nloopback_delivered_idle ");
    ap_u32(t, ip_loop_delivered(IP_LOOP_FROM_IDLE));
    ap_str(t, "\nloopback_delivered_call ");
    ap_u32(t, ip_loop_delivered(IP_LOOP_FROM_CALL));
    ap_str(t, "\nloopback_left_idle ");
    ap_u32(t, ip_loop_left_idle());
    dcache_counts(&names);
    ap_str(t, "\nnamecache_hits ");
    ap_u32(t, names.hits);
    ap_str(t, "\nnamecache_misses ");
    ap_u32(t, names.misses);
    ap_str(t, "\nnamecache_entries ");
    ap_u32(t, names.entries);
    ap_str(t, "\nnamecache_negative ");
    ap_u32(t, names.negative);
    ap_str(t, "\next2_node_visits ");
    ap_u32(t, ext2_node_visits());
    ap_ch(t, '\n');
    procfs_run_counts(t);
    return t->len;
}

/** Append a frame count as kibibytes, which is what /proc/meminfo prints. */
static void ap_frames_as_kb(struct procfs_text *t, size_t frames)
{
    ap_ulong(t, (unsigned long)frames * (PAGE_SIZE / 1024u));
    ap_str(t, " kB\n");
}

/**
 * Render /proc/meminfo from the physical frame pool.
 *
 * The pool is the whole of what this machine manages, so MemTotal and MemFree
 * are the two counts outright. Buffers and Cached are what the buffer cache
 * and the page caches hold, the disk window's and the file page cache's, and
 * KReclaimable the heap's freed runs it keeps mapped for reuse
 * (`kheap_reclaimable`), all of which reclaim gives back under pressure, so
 * MemAvailable is the free count and the three together, as Linux's
 * si_mem_available adds its reclaimable kernel memory, less the high
 * watermark, the reserve among it, which no program is given, as Linux
 * takes off `totalreserve_pages`; never below 0. Linux keeps back up to half
 * of the caches as well, for the working set they hold, which here would
 * move the figure as frames pass between the free count and the caches, and
 * the leak probes judge it across such moves. Shmem is the frames of tmpfs
 * files, memfds, System V segments and shared anonymous memory (mm/shmem.h),
 * which Cached includes, as Linux's does, but not MemAvailable, since only
 * swap can take them. SwapCached, which IGT
 * adds to Cached, is the frames the swap cache holds, and SwapTotal and
 * SwapFree the slots of the swap areas and the free ones (mm/swap.h), and
 * Zswap and Zswapped the frames zswap's pool takes and the pages it holds
 * in them (mm/zswap.h).
 * Active and Inactive, with their anon and file parts, and
 * Unevictable are the page lists (mm/lru.h), which hold the pages processes
 * map: Linux's lists hold its page cache's unmapped pages too, which here
 * Cached counts alone. HeapPages and HeapUsed are the kernel heap's pages
 * and the bytes in use inside it, for a test that makes and frees objects and
 * requires the heap back where it started. RcuPending counts queued
 * callbacks that have yet to return. RmapRecords counts the reverse map's
 * records, one for each user entry that maps a counted frame, RmapLost the
 * mappings since boot that no record could be had for, and RmapStale the
 * records a walk found naming another frame, which a missed change of an
 * entry would leave (mm/rmap.h). LowTotal and LowFree are the window's
 * frames, the memory below HARD_MEMORY_LIMIT that a device can be given and
 * `alloc_kernel_frame` takes from, under Linux's names for its low memory: a
 * test watches LowFree for the pool whose end makes a driver's allocation
 * fail. AnonHugePages is the memory transparent huge pages map, 2 MiB for each
 * one however many address spaces map it, the huge zero page aside
 * (`thp_mapped`). CommitLimit and Committed_AS are the overcommit policy's
 * limit and the pages committed (mm/commit.h, `vm_commit_pages`), which
 * Linux gives under the same names whatever the policy. Slab, last, is the
 * heap's pages but the buffer cache's, which the heap holds and Buffers
 * counts, in kilobytes: the kernel's own objects as Linux's slab holds them,
 * which BusyBox's nmeter adds to MemFree, Buffers and Cached, and subtracts
 * from MemTotal, for the memory in use. Every count is taken before the first
 * append, which may take a page for the heap.
 */
static int procfs_gen_meminfo(struct procfs_text *t)
{
    size_t total = frame_total_count();
    size_t free_frames = frame_free_total();
    size_t kept = mem_wmark_high();
    size_t low_total = frame_window_total_count();
    size_t low_free = frame_window_free_count();
    uint32_t buffers = bcache_resident();
    uint32_t cached = pc_resident() + filecache_pages();
    uint32_t kreclaim = kheap_reclaimable();
    uint32_t anon_huge = thp_mapped();
    uint32_t rcu_pending = rcu_callbacks_pending();
    uint32_t heap_pages = 0;
    size_t heap_bytes = 0, available;
    size_t commit_limit_frames = commit_limit();
    size_t committed = vm_commit_pages();
    struct lru_counts lru;
    struct rmap_counts rmap;
    struct swap_counts swap;
    struct shmem_counts shmem;
    struct zswap_counts zswap;

    kheap_stats(&heap_pages, &heap_bytes);
    lru_counts(&lru);
    rmap_counts(&rmap);
    swap_counts(&swap);
    shmem_counts(&shmem);
    zswap_counts(&zswap);

    ap_str(t, "MemTotal:       ");
    ap_frames_as_kb(t, total);
    ap_str(t, "MemFree:        ");
    ap_frames_as_kb(t, free_frames);
    ap_str(t, "MemAvailable:   ");
    available = free_frames + buffers + cached + kreclaim;
    ap_frames_as_kb(t, available > kept ? available - kept : 0);
    ap_str(t, "Buffers:        ");
    ap_frames_as_kb(t, buffers);
    ap_str(t, "Cached:         ");
    ap_frames_as_kb(t, cached + shmem.resident);
    ap_str(t, "SwapCached:     ");
    ap_frames_as_kb(t, (size_t)swap.cached);
    ap_str(t, "Active:         ");
    ap_frames_as_kb(t, lru.pages[LRU_ACTIVE_ANON] + lru.pages[LRU_ACTIVE_FILE]);
    ap_str(t, "Inactive:       ");
    ap_frames_as_kb(t, lru.pages[LRU_INACTIVE_ANON] + lru.pages[LRU_INACTIVE_FILE]);
    ap_str(t, "Active(anon):   ");
    ap_frames_as_kb(t, lru.pages[LRU_ACTIVE_ANON]);
    ap_str(t, "Inactive(anon): ");
    ap_frames_as_kb(t, lru.pages[LRU_INACTIVE_ANON]);
    ap_str(t, "Active(file):   ");
    ap_frames_as_kb(t, lru.pages[LRU_ACTIVE_FILE]);
    ap_str(t, "Inactive(file): ");
    ap_frames_as_kb(t, lru.pages[LRU_INACTIVE_FILE]);
    ap_str(t, "Unevictable:    ");
    ap_frames_as_kb(t, lru.pages[LRU_UNEVICTABLE]);
    ap_str(t, "HeapPages:      ");
    ap_u32(t, heap_pages);
    ap_str(t, "\n");
    ap_str(t, "HeapUsed:       ");
    ap_ulong(t, (unsigned long)heap_bytes);
    ap_str(t, "\n");
    ap_str(t, "RcuPending:     ");
    ap_u32(t, rcu_pending);
    ap_str(t, "\nRmapRecords:    ");
    ap_ulong(t, (unsigned long)rmap.records);
    ap_str(t, "\nRmapLost:       ");
    ap_u64(t, rmap.lost);
    ap_str(t, "\nRmapStale:      ");
    ap_u64(t, rmap.stale);
    ap_str(t, "\n");
    ap_str(t, "LowTotal:       ");
    ap_frames_as_kb(t, low_total);
    ap_str(t, "LowFree:        ");
    ap_frames_as_kb(t, low_free);
    ap_str(t, "SwapTotal:      ");
    ap_frames_as_kb(t, (size_t)swap.total);
    ap_str(t, "SwapFree:       ");
    ap_frames_as_kb(t, (size_t)swap.free);
    ap_str(t, "Zswap:          ");
    ap_frames_as_kb(t, (size_t)zswap.pool_pages);
    ap_str(t, "Zswapped:       ");
    ap_frames_as_kb(t, (size_t)zswap.stored);
    ap_str(t, "CommitLimit:    ");
    ap_frames_as_kb(t, commit_limit_frames);
    ap_str(t, "Committed_AS:   ");
    ap_frames_as_kb(t, committed);
    ap_str(t, "AnonHugePages:  ");
    ap_frames_as_kb(t, (size_t)anon_huge * 512u);
    ap_str(t, "Shmem:          ");
    ap_frames_as_kb(t, shmem.resident);
    ap_str(t, "KReclaimable:   ");
    ap_frames_as_kb(t, kreclaim);
    ap_str(t, "Slab:           ");
    ap_frames_as_kb(t, heap_pages > buffers ? heap_pages - buffers : 0);
    return t->len;
}

/**
 * Render /proc/swaps as Linux's swap_show does: its header, then a row for
 * each swap area, its name with a space, a tab, a newline and a backslash
 * written in octal and padded to 40 columns, "partition" or "file", its
 * size and use in kilobytes, each followed by a second tab below 10000000,
 * and its priority. The name is the one swapon was given.
 */
static int procfs_gen_swaps(struct procfs_text *t)
{
    struct swap_row row;
    int i;

    ap_str(t, "Filename\t\t\t\tType\t\tSize\t\tUsed\t\tPriority\n");
    for (i = 0; i < SWAP_AREAS; i++) {
        const char *c;
        int width = 0;

        if (!swap_area_row(i, &row)) {
            continue;
        }
        for (c = row.path; *c; c++) {
            if (*c == ' ' || *c == '\t' || *c == '\n' || *c == '\\') {
                ap_ch(t, '\\');
                ap_ch(t, (char)('0' + ((unsigned char)*c >> 6)));
                ap_ch(t, (char)('0' + (((unsigned char)*c >> 3) & 7)));
                ap_ch(t, (char)('0' + ((unsigned char)*c & 7)));
                width += 4;
            } else {
                ap_ch(t, *c);
                width++;
            }
        }
        do {
            ap_ch(t, ' ');
        } while (++width < 40);
        ap_str(t, row.partition ? "partition\t" : "file\t\t");
        ap_u64(t, row.size_kib);
        ap_str(t, row.size_kib < 10000000u ? "\t\t" : "\t");
        ap_u64(t, row.used_kib);
        ap_str(t, row.used_kib < 10000000u ? "\t\t" : "\t");
        ap_int(t, row.prio);
        ap_ch(t, '\n');
    }
    return t->len;
}

/** Append /proc/vmstat's lines of the refault history of `lru` (mm/lru.h),
 * workingset_refault_anon to workingset_restore_file, in Linux's order. */
static void gen_workingset(struct procfs_text *t, const struct lru_counts *lru)
{
    static const char *const names[] = {"workingset_refault_anon",  "workingset_refault_file",
                                        "workingset_activate_anon", "workingset_activate_file",
                                        "workingset_restore_anon",  "workingset_restore_file"};
    uint64_t n[6];
    int i;

    n[0] = lru->refault_anon;
    n[1] = lru->refault_file;
    n[2] = lru->activate_anon;
    n[3] = lru->activate_file;
    n[4] = lru->restore_anon;
    n[5] = lru->restore_file;
    for (i = 0; i < 6; i++) {
        ap_ch(t, '\n');
        ap_str(t, names[i]);
        ap_ch(t, ' ');
        ap_u64(t, n[i]);
    }
}

/** Append /proc/vmstat's lines of reclaim, pgsteal_kswapd to oom_kill, from
 * `mem_pressure_counts` and the scans of the page lists in `lru`, in
 * Linux's order; then, which Linux does not have, the victims of each
 * reason (pressure.h, OOM_STALL to OOM_SWAP) and the allocations
 * refused with no victim to end. */
static void gen_reclaim(struct procfs_text *t, const struct lru_counts *lru)
{
    static const char *const names[] = {"pgsteal_kswapd",
                                        "pgsteal_direct",
                                        "pgscan_kswapd",
                                        "pgscan_direct",
                                        "pgscan_direct_throttle",
                                        "pgscan_anon",
                                        "pgscan_file",
                                        "pgsteal_anon",
                                        "pgsteal_file",
                                        "pageoutrun",
                                        "oom_kill",
                                        "oom_kill_stall",
                                        "oom_kill_no_progress",
                                        "oom_kill_out_of_memory",
                                        "oom_kill_memory_max",
                                        "oom_kill_swap",
                                        "oom_refused"};
    struct mem_pressure_counts pressure;
    uint64_t n[17];
    int i;

    mem_pressure_counts(&pressure);
    n[0] = pressure.reclaimed_kswapd;
    n[1] = pressure.reclaimed;
    n[2] = pressure.scanned_kswapd;
    n[3] = pressure.scanned;
    n[4] = pressure.throttled;
    n[5] = lru->scan_anon;
    n[6] = lru->scan_file;
    n[7] = lru->steal_anon;
    n[8] = lru->steal_file;
    n[9] = pressure.kswapd_runs;
    n[10] = pressure.oom_kills;
    n[11] = pressure.oom_kills_by[OOM_STALL];
    n[12] = pressure.oom_kills_by[OOM_NO_PROGRESS];
    n[13] = pressure.oom_kills_by[OOM_EXHAUSTED];
    n[14] = pressure.oom_kills_by[OOM_MEMORY_MAX];
    n[15] = pressure.oom_kills_by[OOM_SWAP];
    n[16] = pressure.oom_refused;
    for (i = 0; i < 17; i++) {
        ap_ch(t, '\n');
        ap_str(t, names[i]);
        ap_ch(t, ' ');
        ap_u64(t, n[i]);
    }
}

/**
 * Render /proc/vmstat: the counters of Linux's file that procps's vmstat
 * reads, of those the kernel keeps. nr_free_pages and nr_file_pages are the
 * free pages and those of the page caches and the buffer cache; pgpgin and
 * pgpgout the kilobytes read from and written to the disks since boot, counted
 * over the whole disks, as Linux counts them; nr_anon_transparent_hugepages
 * the transparent huge pages mapped, each once (`thp_mapped`); nr_swapcached
 * the frames of the swap cache, and pswpin and pswpout the pages read from
 * and written to swap since boot (mm/swap.h); zswpin, zswpout and zswpwb
 * the pages zswap's pool gave back to faults, took in place of a write and
 * wrote back to their slots (mm/zswap.h); the sizes of the page lists,
 * nr_inactive_anon to nr_unevictable, the refaults that their history of
 * evictions found (`gen_workingset`), and the events of their scans,
 * pgactivate to unevictable_pgs_rescued, in pages (mm/lru.h), among which
 * pgsteal_kswapd and pgsteal_direct are the frames kswapd and the processes
 * that asked for them have given back, pgscan_kswapd and pgscan_direct the
 * entries each looked at in every source, pgscan_direct_throttle the times
 * a process waited for kswapd, pageoutrun kswapd's turns, oom_kill the
 * victims the out-of-memory path has chosen, and the kernel's own
 * oom_kill_stall to oom_refused the victims of each reason and the
 * allocations refused with no victim (`mem_pressure_counts`); and last the
 * events of transparent huge pages the kernel counts (thp.h), in Linux's
 * order. A counter Linux has and the kernel does not keep is not listed,
 * and procps reads it as 0. Each count is read by itself, and the disks' under
 * the big lock, which guards their table.
 */
static int procfs_gen_vmstat(struct procfs_text *t)
{
    static const struct {
        const char *name;
        int event;
    } thp_events[] = {{"thp_fault_alloc", THP_FAULT_ALLOC},
                      {"thp_fault_fallback", THP_FAULT_FALLBACK},
                      {"thp_collapse_alloc", THP_COLLAPSE_ALLOC},
                      {"thp_collapse_alloc_failed", THP_COLLAPSE_ALLOC_FAILED},
                      {"thp_split_page", THP_SPLIT_PAGE},
                      {"thp_underused_split_page", THP_UNDERUSED_SPLIT_PAGE},
                      {"thp_split_pmd", THP_SPLIT_PMD},
                      {"thp_zero_page_alloc", THP_ZERO_PAGE_ALLOC},
                      {"thp_zero_page_alloc_failed", THP_ZERO_PAGE_ALLOC_FAILED}};
    size_t free_frames = frame_free_total();
    uint32_t file_pages = bcache_resident() + pc_resident() + filecache_pages();
    uint32_t in = 0, out = 0, major, minor;
    struct lru_counts lru;
    struct swap_counts swap;
    struct zswap_counts zswap;
    const block_device_t *dev, *alias;
    const char *name;
    int i, got;

    bkl_enter();
    for (i = 0; (got = devfs_disk_node_at(i, &name, &major, &minor, &dev, &alias)) >= 0; i++) {
        struct devfs_disk_row row;

        if (got == 0 || devfs_disk_row(i, &row) <= 0 || row.partno != 0) {
            continue;
        }
        in += dev->stats.read_sectors / 2u + (alias ? alias->stats.read_sectors / 2u : 0);
        out += dev->stats.write_sectors / 2u + (alias ? alias->stats.write_sectors / 2u : 0);
    }
    bkl_exit();
    lru_counts(&lru);
    swap_counts(&swap);
    zswap_counts(&zswap);
    ap_str(t, "nr_free_pages ");
    ap_ulong(t, (unsigned long)free_frames);
    ap_str(t, "\nnr_inactive_anon ");
    ap_ulong(t, (unsigned long)lru.pages[LRU_INACTIVE_ANON]);
    ap_str(t, "\nnr_active_anon ");
    ap_ulong(t, (unsigned long)lru.pages[LRU_ACTIVE_ANON]);
    ap_str(t, "\nnr_inactive_file ");
    ap_ulong(t, (unsigned long)lru.pages[LRU_INACTIVE_FILE]);
    ap_str(t, "\nnr_active_file ");
    ap_ulong(t, (unsigned long)lru.pages[LRU_ACTIVE_FILE]);
    ap_str(t, "\nnr_unevictable ");
    ap_ulong(t, (unsigned long)lru.pages[LRU_UNEVICTABLE]);
    gen_workingset(t, &lru);
    ap_str(t, "\nnr_file_pages ");
    ap_u32(t, file_pages);
    ap_str(t, "\npgpgin ");
    ap_u32(t, in);
    ap_str(t, "\npgpgout ");
    ap_u32(t, out);
    ap_str(t, "\nnr_anon_transparent_hugepages ");
    ap_u32(t, thp_mapped());
    ap_str(t, "\nnr_swapcached ");
    ap_u64(t, swap.cached);
    ap_str(t, "\npswpin ");
    ap_u64(t, swap.pswpin);
    ap_str(t, "\npswpout ");
    ap_u64(t, swap.pswpout);
    ap_str(t, "\nzswpin ");
    ap_u64(t, zswap.zswpin);
    ap_str(t, "\nzswpout ");
    ap_u64(t, zswap.zswpout);
    ap_str(t, "\nzswpwb ");
    ap_u64(t, zswap.zswpwb);
    ap_str(t, "\npgactivate ");
    ap_u64(t, lru.activate);
    ap_str(t, "\npgdeactivate ");
    ap_u64(t, lru.deactivate);
    ap_str(t, "\npgrefill ");
    ap_u64(t, lru.refill);
    gen_reclaim(t, &lru);
    ap_str(t, "\nunevictable_pgs_culled ");
    ap_u64(t, lru.culled);
    ap_str(t, "\nunevictable_pgs_rescued ");
    ap_u64(t, lru.rescued);
    ap_ch(t, '\n');
    for (i = 0; i < (int)(sizeof(thp_events) / sizeof(thp_events[0])); i++) {
        ap_str(t, thp_events[i].name);
        ap_ch(t, ' ');
        ap_u32(t, thp_count(thp_events[i].event));
        ap_ch(t, '\n');
    }
    return t->len;
}

/**
 * Render /proc/usb: one line for each device the USB stack has configured,
 * with the root port it is on, its speed, what it says it is, the class it
 * was driven as and, for a keyboard or mouse, the reports it has delivered;
 * then one line for each stick that is a disk, with its node, what the drive
 * says it is, its size and whether it is still there; on a machine that has
 * had a stick, a line with how many names are free and how many sticks have
 * been given up since boot; and, while the stack has not finished with a
 * device present (`usb_busy`), a last line with how many. A machine with
 * no controller, or one booted without USB, has the file, empty.
 *
 * The count is taken before the lines. Each line is read under its device's
 * mutex alone, so the USB thread can run between two of them and finish a
 * device whose line was already passed; counted after, that device would be
 * neither listed nor busy. Counted first, a reading without the `busy` line
 * lists every device that was running when it began, since a device not in
 * progress then needs several passes of the thread before it runs. The sticks
 * that are disks are read under the big lock, which `usb-storage` holds over
 * its table of them.
 */
static int procfs_gen_usb(struct procfs_text *t)
{
    int i;
    int busy = usb_busy();
    char line[96];

    for (i = 0; i < USB_MAX_DEVICES; i++) {
        int n = usb_core_describe(i, line, (int)sizeof(line));
        int j;

        for (j = 0; j < n; j++) {
            ap_ch(t, line[j]);
        }
    }
    bkl_enter();
    for (i = 0; i < USBDISK_MAX; i++) {
        int n = usbdisk_describe(i, line, (int)sizeof(line));
        int j;

        for (j = 0; j < n; j++) {
            ap_ch(t, line[j]);
        }
    }
    if (usbdisk_free() != USBDISK_MAX || usbdisk_teardowns() != 0) {
        ap_str(t, "disks ");
        ap_u32(t, (uint32_t)usbdisk_free());
        ap_str(t, " free ");
        ap_u32(t, usbdisk_teardowns());
        ap_str(t, " reclaimed\n");
    }
    bkl_exit();
    if (busy > 0) {
        ap_str(t, "busy ");
        ap_u32(t, (uint32_t)busy);
        ap_str(t, "\n");
    }
    return t->nomem ? -1 : t->len;
}

/** Whether entry `i` of the mount table, `m`, is listed in the tables of the
 * mount namespace `ns`: a mount that namespace sees but the memfd mount,
 * which has no place in the tree; the root, /dev and /proc as they are, and
 * every other mount while it is active and its device is present. */
static int procfs_mount_listed(int i, const struct vfs_mount *m, const struct mntns *ns)
{
    if (!m || m == vfs_memfd_mount() || !idset_has(&m->ns_seen, ns->id)) {
        return 0;
    }
    return i < 3 || (m->state == VFS_ACTIVE && !vfs_mount_gone(m));
}

/** The path of the root of `p` from the root of the mount table, from the
 * heap, as an empty string for the root of the mount table, or when the path
 * cannot be had, so that a table is shown whole; NULL when the heap has no
 * room. May sleep. */
static char *mount_root_path(const process_t *p)
{
    char *prefix = kmalloc(VFS_COVERED_PATH_MAX);
    struct vfs_ref root;
    int rc = -ENOENT, gone;

    if (!prefix) {
        return NULL;
    }
    prefix[0] = '\0';
    if (!p || proc_dir_hold(p, 1, &root) != 0 || !root.mnt) {
        return prefix;
    }
    if (root.node == root.mnt->root) {
        rcu_read_lock(); /* a move gives the mount another string */
        k_strncpy(prefix, rcu_dereference(const char, root.mnt->covered_path),
                  VFS_COVERED_PATH_MAX);
        rcu_read_unlock();
        rc = 0;
    } else {
        rc = root_path_of(&root, 0, prefix, VFS_COVERED_PATH_MAX, &gone);
    }
    dir_let_go(&root);
    if (rc != 0 || (prefix[0] == '/' && prefix[1] == '\0')) {
        prefix[0] = '\0';
    }
    return prefix;
}

/*
 * The tables of mounts. A file of one shows the mounts of the process it is
 * of, whoever reads it: those its mount namespace sees at or below its root,
 * both as they were at the open, as on Linux (`mounts_open_common`,
 * fs/proc_namespace.c). The file holds the two, so it goes on showing the
 * namespace's table when the process is gone or has left it.
 */
struct mount_view {
    struct mntns *ns;
    struct vfs_mount *root; /* the mount of the process's root, counted */
    /* The path of a root that is not its mount's root; NULL for one that
     * is, whose path is the mount's place. */
    char *prefix;
    uint32_t seen; /* the namespace's `changes` at the last poll */
};

/** Let go of `v`, which may be NULL. */
static void mount_view_free(struct mount_view *v)
{
    if (v) {
        vfs_desc_drop(v->root);
        ns_put(v->ns ? &v->ns->c : NULL);
        kfree(v->prefix);
        kfree(v);
    }
}

/** The tables' view of the process `p`, into `*out`: 0; -EINVAL for one with
 * no root or no mount namespace any more, as Linux answers; or -ENOMEM. May
 * sleep. */
static int mount_view_new(const process_t *p, struct mount_view **out)
{
    struct mount_view *v = kzalloc(sizeof(*v));
    struct vfs_ref root;
    int rc = 0;

    if (!v) {
        return -ENOMEM;
    }
    if (!p || proc_dir_hold(p, 1, &root) != 0) {
        kfree(v);
        return -EINVAL;
    }
    v->root = root.mnt ? root.mnt : vfs_root_mount();
    vfs_desc_open(v->root);
    v->ns = (struct mntns *)ns_of(p, NS_MNT);
    if (!v->ns) {
        rc = -EINVAL;
    } else {
        v->seen = v->ns->changes;
    }
    if (rc == 0 && root.mnt && root.node != root.mnt->root) {
        v->prefix = mount_root_path(p);
        rc = v->prefix ? 0 : -ENOMEM;
    }
    dir_let_go(&root);
    if (rc != 0) {
        mount_view_free(v);
        return rc;
    }
    *out = v;
    return 0;
}

/** `mount_view_new` of the process `pid`, held meanwhile. */
static int mount_view_of(int pid, struct mount_view **out)
{
    process_t *p = procfs_proc_ref(pid);
    int rc = mount_view_new(p, out);

    proc_ref_put(p);
    return rc;
}

/** The path `path`, from the root of the mount table, as a reader whose
 * root's path is `prefix` (`mount_reader_root`) sees it, or NULL for a place
 * outside that root. */
static const char *path_seen(const char *path, const char *prefix)
{
    uint32_t n = 0;

    if (prefix[0] == '\0') {
        return path;
    }
    while (prefix[n] && path[n] == prefix[n]) {
        n++;
    }
    if (prefix[n] || (path[n] != '/' && path[n] != '\0')) {
        return NULL;
    }
    return path[n] ? path + n : "/";
}

/** The mount point of `m` as the process of the view `v` sees it, or NULL
 * for a mount outside its root, which it cannot reach and the tables leave
 * out, as Linux does. */
static const char *mount_point_seen(const struct vfs_mount *m, const struct mount_view *v)
{
    const char *root = v->prefix ? v->prefix : v->root->covered_path;

    if (!vfs_mount_within(m, v->root)) {
        return NULL;
    }
    return path_seen(m->covered_path, root[0] == '/' && root[1] == '\0' ? "" : root);
}

/* A mount that a table lists: its slot in the mount table, and its number in
 * the order the mounts were made (`seq`). */
struct mount_place {
    int slot;
    uint32_t seq;
};

/** Sift the place at `root` down the heap of the `n` places at `a`, the one
 * made last on top. */
static void mount_place_sift(struct mount_place *a, int root, int n)
{
    struct mount_place moving = a[root];
    int child;

    while ((child = 2 * root + 1) < n) {
        if (child + 1 < n && a[child + 1].seq > a[child].seq) {
            child++;
        }
        if (a[child].seq <= moving.seq) {
            break;
        }
        a[root] = a[child];
        root = child;
    }
    a[root] = moving;
}

/**
 * The mounts the view `v` lists in the order they were made, so that a mount
 * over another's root follows it: `*n` places, from the heap for the caller
 * to free, or NULL when the heap has no room. The table has the mounts of
 * every namespace and is walked once, then the places are put in order by a
 * heap sort. Under the lock of the tree of mounts (`vfs_tree_lock`), which the
 * text of a table is made in one hold of, as Linux's is in one of its
 * `namespace_sem` (`m_start`, fs/namespace.c), so that it is the table of one
 * moment.
 */
static struct mount_place *mounts_in_order(const struct mount_view *v, int *n)
{
    struct mount_place *a = kmalloc((uint32_t)vfs_mount_slots() * sizeof(*a)), last;
    int count = 0, i;

    if (!a) {
        return NULL;
    }
    for (i = 0; i < vfs_mount_slots(); i++) {
        const struct vfs_mount *m = vfs_mount_at(i);

        if (procfs_mount_listed(i, m, v->ns)) {
            a[count].slot = i;
            a[count++].seq = m->seq;
        }
    }
    for (i = count / 2; i > 0; i--) {
        mount_place_sift(a, i - 1, count);
    }
    for (i = count - 1; i > 0; i--) {
        last = a[i];
        a[i] = a[0];
        a[0] = last;
        mount_place_sift(a, 0, i);
    }
    *n = count;
    return a;
}

/** The source of entry `i`, `m`, as /proc/mounts names it; a bind's is that
 * of the mount it shows. */
static const char *procfs_mount_source(int i, const struct vfs_mount *m)
{
    int j;

    for (j = 0; m->bind_of && j < vfs_mount_slots(); j++) {
        if (vfs_mount_at(j) == m->bind_of) {
            i = j;
            m = m->bind_of;
        }
    }
    if (i == 0 && m->type == &vfs_krffs_type) {
        return krffs_mount_source();
    }
    return i == 1 ? "devtmpfs" : i == 2 ? "proc" : m->source;
}

/* The flags of a mount alone that its options name, Linux's
 * `show_mnt_opts` (fs/proc_namespace.c:73-88), and of its file system,
 * `show_sb_opts` (fs/proc_namespace.c:49-66), in the order Linux prints
 * them. */
struct mount_word {
    uint32_t flag;
    const char *word; /* the option with a comma before it */
};
static const struct mount_word mount_words[] = {
    {VFS_MS_NOSUID, ",nosuid"},          {VFS_MS_NODEV, ",nodev"},
    {VFS_MS_NOEXEC, ",noexec"},          {VFS_MS_NOATIME, ",noatime"},
    {VFS_MS_NODIRATIME, ",nodiratime"},  {VFS_MS_RELATIME, ",relatime"},
    {VFS_MS_NOSYMFOLLOW, ",nosymfollow"}};
static const struct mount_word sb_words[] = {{VFS_MS_SYNCHRONOUS, ",sync"},
                                             {VFS_MS_DIRSYNC, ",dirsync"}};

/** Append the word of each of the `n` flags of `w` set in `flags`. */
static void ap_flag_words(struct procfs_text *t, uint32_t flags, const struct mount_word *w, int n)
{
    int k;

    for (k = 0; k < n; k++) {
        if (flags & w[k].flag) {
            ap_str(t, w[k].word);
        }
    }
}

/** Whether `word`, past its leading comma, is the `len` bytes at `s`. */
static int procfs_word_is(const char *word, const char *s, int len)
{
    int k;

    for (k = 0; k < len; k++) {
        if (word[k + 1] != s[k]) {
            return 0;
        }
    }
    return word[len + 1] == '\0';
}

/** Whether the `len` bytes at `s` are ro, rw or a word of `mount_words` or
 * `sb_words` without its comma. */
static int procfs_flag_word(const char *s, int len)
{
    uint32_t k;

    if (procfs_word_is(",ro", s, len) || procfs_word_is(",rw", s, len)) {
        return 1;
    }
    for (k = 0; k < sizeof(mount_words) / sizeof(mount_words[0]); k++) {
        if (procfs_word_is(mount_words[k].word, s, len)) {
            return 1;
        }
    }
    for (k = 0; k < sizeof(sb_words) / sizeof(sb_words[0]); k++) {
        if (procfs_word_is(sb_words[k].word, s, len)) {
            return 1;
        }
    }
    return 0;
}

/** Append a file system's option, including its leading comma. */
static void ap_fs_option(void *out, const char *name, uint64_t value, enum vfs_option_format format)
{
    struct procfs_text *t = out;

    ap_ch(t, ',');
    ap_str(t, name);
    if (format == VFS_OPT_WORD) {
        return;
    }
    ap_ch(t, '=');
    if (format == VFS_OPT_OCT || format == VFS_OPT_OCT3 || format == VFS_OPT_OCT4) {
        uint32_t v = (uint32_t)value;
        int shift = 0;

        while (shift < 30 && (v >> shift) > 7) {
            shift += 3;
        }
        if (format == VFS_OPT_OCT4 && shift < 9) {
            shift = 9;
        } else if (format == VFS_OPT_OCT3 && shift < 6) {
            shift = 6;
        }
        for (; shift >= 0; shift -= 3) {
            ap_ch(t, (char)('0' + ((v >> shift) & 7u)));
        }
    } else {
        ap_u64(t, value);
        if (format == VFS_OPT_KIB) {
            ap_ch(t, 'k');
        }
    }
}

/**
 * Append the options of the file system `m` shows that no flag names, as
 * its type's `show_options` gives them: for the KRFFS root and its binds,
 * the words of what its mount recorded (`krffs_mount_options`) that are no
 * flag (`procfs_flag_word`), such as window, since a RAM root and a disk
 * root differ in ways the mount table does not keep. Other types give the
 * options from their current state through the base mount's callback.
 */
static void ap_fs_options(struct procfs_text *t, const struct vfs_mount *m)
{
    const struct vfs_mount *base = vfs_mount_base(m);
    const char *s;

    if (base->show_options) {
        base->show_options(base, ap_fs_option, t);
    }
    if (base != vfs_mount_at(0) || base->type != &vfs_krffs_type) {
        return;
    }
    s = krffs_mount_options();
    while (*s != '\0') {
        int len = 0;

        while (s[len] != '\0' && s[len] != ',') {
            len++;
        }
        if (len > 0 && !procfs_flag_word(s, len)) {
            ap_ch(t, ',');
            while (len-- > 0) {
                ap_ch(t, *s++);
            }
        } else {
            s += len;
        }
        if (*s == ',') {
            s++;
        }
    }
}

/**
 * Append the options of the mount `m`, as /proc/mounts gives them, read
 * from the flags each time so that a remount shows at once, as Linux's
 * `show_vfsmnt` does (fs/proc_namespace.c:94-125): ro when a write through
 * the mount is refused (`vfs_mount_rdonly`) and rw otherwise; the file
 * system's sync and dirsync, which its base mount keeps; the mount's own
 * flags (`vfs_mount_flags`); and the file system's other options
 * (`ap_fs_options`).
 */
static void ap_mount_options(struct procfs_text *t, const struct vfs_mount *m)
{
    ap_str(t, vfs_mount_rdonly(m) ? "ro" : "rw");
    ap_flag_words(t, vfs_mount_base(m)->flags, sb_words,
                  (int)(sizeof(sb_words) / sizeof(sb_words[0])));
    ap_flag_words(t, vfs_mount_flags(m), mount_words,
                  (int)(sizeof(mount_words) / sizeof(mount_words[0])));
    ap_fs_options(t, m);
}

/** Append the field `s` of a table of mounts, its blanks and backslashes as
 * a backslash and three octal digits, as Linux's `mangle` writes them. */
static void ap_mangled(struct procfs_text *t, const char *s)
{
    for (; *s; s++) {
        if (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\\' || *s == '#') {
            unsigned char c = (unsigned char)*s;

            ap_ch(t, '\\');
            ap_ch(t, (char)('0' + (c >> 6)));
            ap_ch(t, (char)('0' + ((c >> 3) & 7)));
            ap_ch(t, (char)('0' + (c & 7)));
        } else {
            ap_ch(t, *s);
        }
    }
}

/** Append the type of the mount `m`, with its subtype after a dot where
 * mount(2) named one, as Linux's `show_type` gives "fuse.sshfs". */
static void ap_mount_type(struct procfs_text *t, const struct vfs_mount *m)
{
    const char *sub = vfs_mount_base(m)->subtype;

    ap_str(t, m->type->name);
    if (sub && sub[0]) {
        ap_ch(t, '.');
        ap_mangled(t, sub);
    }
}

/**
 * Render /proc/PID/mounts for the view `v` in the six-field fstab shape `df`
 * and `mount` parse: the root, then /dev and /proc, which are real mounts to
 * every program that walks this file, then every other mount in the order
 * they were made, each with its source as the caller gave it, its mount
 * point from the process's root, its type and its options. A mount outside
 * that root is left out. Under the lock of the tree of mounts.
 */
static int procfs_gen_mounts(struct procfs_text *t, const struct mount_view *v)
{
    int n, k;
    struct mount_place *places = mounts_in_order(v, &n);

    if (!places) {
        return -ENOMEM;
    }
    for (k = 0; k < n; k++) {
        struct vfs_mount *m = vfs_mount_at(places[k].slot);
        const char *point = mount_point_seen(m, v);

        if (!point) {
            continue;
        }
        ap_mangled(t, procfs_mount_source(places[k].slot, m));
        ap_ch(t, ' ');
        ap_mangled(t, point);
        ap_ch(t, ' ');
        ap_mount_type(t, m);
        ap_ch(t, ' ');
        ap_mount_options(t, m);
        ap_str(t, " 0 0\n");
    }
    kfree(places);
    return t->nomem ? -1 : t->len;
}

uint32_t procfs_mount_dev(int i, const struct vfs_mount *m)
{
    uint32_t major, minor;

    if (m->source_dev) {
        return m->source_dev;
    }
    if (i == 0 && m->type == &vfs_krffs_type) {
        return 0;
    }
    if (!m->type->nodev && devfs_numbers(m->source, &major, &minor)) {
        return (minor & 0xFFu) | major << 8 | (minor & ~0xFFu) << 12;
    }
    if (m->type == &vfs_devfs_type) {
        return DEVFS_FSID;
    }
    if (m->type == &vfs_procfs_type) {
        return PROCFS_FSID;
    }
    if (m->type == &vfs_sysfs_type) {
        return SYSFS_FSID;
    }
    return 0x10u + (uint32_t)i;
}

uint32_t procfs_mount_id(const struct vfs_mount *m)
{
    return m ? m->id : 0;
}

/** Whether the files of the synthetic mount `m` are of device `dev`. A
 * devpts mount's device is its record's (`source_dev`), which one being
 * made does not have yet. */
static int synth_mount_of(const struct vfs_mount *m, uint64_t dev)
{
    if (m->type == &vfs_devpts_type) {
        return vfs_mount_base(m)->source_dev == dev;
    }
    return (m->type == &vfs_devfs_type && dev == DEVFS_FSID) ||
           (m->type == &vfs_procfs_type && dev == PROCFS_FSID) ||
           (m->type == &vfs_sysfs_type && dev == SYSFS_FSID);
}

/* The walk does not sleep, so that a record it finds stays, and passes by a
 * mount that is not active: one being made has no files yet. */
uint32_t procfs_synth_mount_id(uint64_t dev, const struct vfs_mount *hint)
{
    uint32_t id = 0;
    int j;

    if (dev != DEVFS_FSID && dev != PROCFS_FSID && dev != SYSFS_FSID && !pts_dev_is(dev)) {
        return 0;
    }
    if (hint && synth_mount_of(hint, dev)) {
        return procfs_mount_id(hint);
    }
    for (j = 0; id == 0 && j < vfs_mount_slots(); j++) {
        const struct vfs_mount *m = vfs_mount_at(j);

        if (m && m->state == VFS_ACTIVE && synth_mount_of(m, dev) && vfs_mount_seen(m)) {
            id = (uint32_t)j + 1u;
        }
    }
    return id;
}

/** Append the fields that tell how the mount `m` passes on mounts, each
 * after a blank, as Linux's `show_mountinfo` does: its peer group, the group
 * it receives from and, when the view has no mount of that one, the nearest
 * above it that it has. */
static void ap_propagation(struct procfs_text *t, const struct vfs_mount *m,
                           const struct mount_view *v)
{
    uint32_t from;

    if (m->group) {
        ap_str(t, " shared:");
        ap_u32(t, m->group);
    }
    if (m->master) {
        ap_str(t, " master:");
        ap_u32(t, m->master);
        from = vfs_mount_sender(m, v->ns->id, v->root);
        if (from && from != m->master) {
            ap_str(t, " propagate_from:");
            ap_u32(t, from);
        }
    }
    if (m->unbindable) {
        ap_str(t, " unbindable");
    }
}

/** Append the first three fields of the mountinfo line of `m`, the entry
 * `i`: its id, its parent's, and its device's numbers. */
static void ap_mount_ids(struct procfs_text *t, int i, const struct vfs_mount *m)
{
    int parent = m->parent ? vfs_mount_index(m->parent) : i;
    uint32_t dev = procfs_mount_dev(vfs_mount_index(vfs_mount_base(m)), vfs_mount_base(m));

    ap_u32(t, (uint32_t)i + 1);
    ap_ch(t, ' ');
    ap_u32(t, (uint32_t)parent + 1);
    ap_ch(t, ' ');
    ap_u32(t, (dev >> 8) & 0xfff);
    ap_ch(t, ':');
    ap_u32(t, (dev & 0xff) | ((dev >> 12) & 0xfff00));
}

/**
 * Render /proc/<pid>/mountinfo, the table util-linux's libmount reads, one
 * line for each mount of /proc/<pid>/mounts in its order, which bubblewrap
 * reads to find the mount it has just made at the path a descriptor of it
 * gives, and so a mount point is a path from the process's root: the mount's
 * id, its parent's, the major and minor numbers of the device stat gives its
 * files, the root of the mount within its file system, its mount point, its
 * options, how it passes on mounts (`ap_propagation`), a hyphen, its type,
 * its source and the file system's options. The id is the entry's index plus
 * one, and a mount with no parent, the root or a namespace's copy of it, is
 * its own parent; one whose parent is hidden, as after pivot_root, gives
 * the hidden parent's id, as Linux gives the id of a parent outside the
 * process's view. A bind mount has the device of the mount it shows and the
 * path of its root within that file system, with "//deleted" after it once
 * that directory is removed, as Linux's `seq_dentry` writes it. Under the lock
 * of the tree of mounts.
 */
static int procfs_gen_mountinfo(struct procfs_text *t, const struct mount_view *v)
{
    int n, k;
    struct mount_place *places = mounts_in_order(v, &n);

    if (!places) {
        return -ENOMEM;
    }
    for (k = 0; k < n; k++) {
        struct vfs_mount *m = vfs_mount_at(places[k].slot);
        const char *point = mount_point_seen(m, v);

        if (!point) {
            continue;
        }
        ap_mount_ids(t, places[k].slot, m);
        ap_ch(t, ' ');
        ap_mangled(t, m->bind_of ? m->bind_root : "/");
        if (m->bind_of && vfs_dir_removed(m, m->root)) {
            ap_str(t, "//deleted");
        }
        ap_ch(t, ' ');
        ap_mangled(t, point);
        ap_ch(t, ' ');
        ap_str(t, (vfs_mount_flags(m) & VFS_MS_RDONLY) ? "ro" : "rw");
        ap_flag_words(t, vfs_mount_flags(m), mount_words,
                      (int)(sizeof(mount_words) / sizeof(mount_words[0])));
        ap_propagation(t, m, v);
        ap_str(t, " - ");
        ap_mount_type(t, m);
        ap_ch(t, ' ');
        ap_mangled(t, procfs_mount_source(places[k].slot, m));
        ap_str(t, vfs_sb_rdonly(m) ? " ro" : " rw");
        ap_flag_words(t, vfs_mount_base(m)->flags, sb_words,
                      (int)(sizeof(sb_words) / sizeof(sb_words[0])));
        ap_fs_options(t, m);
        ap_ch(t, '\n');
    }
    kfree(places);
    return t->nomem ? -1 : t->len;
}

/** Append `v` right-aligned in `width` places, in decimal with its sign, or
 * in octal with `octal`, as printf's %*d and %*o give it. */
static void ap_num_width(struct procfs_text *t, int32_t v, int width, int octal)
{
    char tmp[12];
    uint32_t base = octal ? 8u : 10u;
    uint32_t u = !octal && v < 0 ? 0u - (uint32_t)v : (uint32_t)v;
    int n = 0;

    do {
        tmp[n++] = (char)('0' + u % base);
        u /= base;
    } while (u != 0 && n < (int)sizeof(tmp) - 1);
    if (!octal && v < 0) {
        tmp[n++] = '-';
    }
    while (width-- > n) {
        ap_ch(t, ' ');
    }
    while (n > 0) {
        ap_ch(t, tmp[--n]);
    }
}

/** Append `v` as Linux's `%02x` writes it: lowercase, at least two digits. */
static void ap_hex_two(struct procfs_text *t, uint32_t v)
{
    static const char digits[] = "0123456789abcdef";
    int shift = 28;

    while (shift > 4 && (v >> shift) == 0) {
        shift -= 4;
    }
    for (; shift >= 0; shift -= 4) {
        ap_ch(t, digits[(v >> shift) & 15u]);
    }
}

/** The device number of the mount `mnt` of a lock's key, or 0 for one that has
 * been unmounted since the key was copied or is being: the mount is only
 * compared until it is found in the table, in a section of RCU, and entered. */
static uint32_t lock_mount_dev(const struct vfs_mount *mnt)
{
    struct vfs_mount *found = NULL;
    uint32_t dev;
    int i, at = 0;

    rcu_read_lock();
    for (i = 0; mnt && !found && i < vfs_mount_slots(); i++) {
        struct vfs_mount *m = vfs_mount_at(i);

        if (m == mnt && vfs_enter(m) == 0) {
            found = m;
            at = i;
        }
    }
    rcu_read_unlock();
    if (!found) {
        return 0;
    }
    dev = procfs_mount_dev(at, found);
    vfs_leave(found);
    return dev;
}

/** Append the file of the lock key `key` as Linux's /proc/locks gives it,
 * the major and minor numbers of its mount's device in hexadecimal and its
 * inode number, which stat(2) reports for the file too. */
static void ap_lock_file(struct procfs_text *t, const struct lock_key *key)
{
    char ino[24];
    uint32_t dev = lock_mount_dev(key->mnt);

    ap_hex_two(t, (dev >> 8) & 0xFFFu);
    ap_ch(t, ':');
    ap_hex_two(t, (dev & 0xFFu) | ((dev >> 12) & 0xFFF00u));
    ap_ch(t, ':');
    diskinfo_u64_dec(ino, (int)sizeof(ino), key->shown);
    ap_str(t, ino);
}

/**
 * Render /proc/locks, which util-linux's lslocks reads: a line for each lock
 * held, the newest first, in Linux's columns. An open file description's
 * record lock is OFDLCK with the process -1, a flock(2) lock covers the
 * whole file, `0 EOF`, and a lock to the end of the file ends at EOF. The
 * waits for a lock are not listed.
 */
static int procfs_gen_locks(struct procfs_text *t)
{
    static const char *const kind[] = {"POSIX  ADVISORY  ", "OFDLCK ADVISORY  ",
                                       "FLOCK  ADVISORY  "};
    struct lock_row *rows;
    char num[24];
    int n = lock_count();
    int i;

    rows = kmalloc(sizeof(*rows) * (size_t)(n ? n : 1));
    if (!rows) {
        return -ENOMEM;
    }
    n = lock_rows(rows, n);
    for (i = 0; i < n; i++) {
        ap_int(t, i + 1);
        ap_str(t, ": ");
        ap_str(t, kind[rows[i].kind]);
        ap_str(t, rows[i].type == F_WRLCK ? "WRITE " : "READ  ");
        ap_int(t, rows[i].pid);
        ap_ch(t, ' ');
        ap_lock_file(t, &rows[i].key);
        diskinfo_u64_dec(num, (int)sizeof(num), rows[i].kind == LOCK_ROW_FLOCK ? 0 : rows[i].start);
        ap_ch(t, ' ');
        ap_str(t, num);
        ap_ch(t, ' ');
        if (rows[i].kind == LOCK_ROW_FLOCK || rows[i].end == LOCK_EOF) {
            ap_str(t, "EOF\n");
        } else {
            diskinfo_u64_dec(num, (int)sizeof(num), rows[i].end);
            ap_str(t, num);
            ap_ch(t, '\n');
        }
    }
    kfree(rows);
    return t->nomem ? -ENOMEM : t->len;
}

/**
 * Render /proc/fs/lockwait: a line for each kind of sleeping lock, in the
 * order the kinds were first used (`sleep_lock_records`), with its name, the
 * holds of it that crossed a disk wait, the longest of them in microseconds,
 * that hold's thread ID, or 0 while there was none, six counts of the waits
 * for it (`struct sleep_lock_record`), and the longest hold's name, or `-`.
 * The name is last, since a process may put a space in it. Each number is
 * read by itself: a wait may end between two of them.
 */
static int procfs_gen_lockwait(struct procfs_text *t)
{
    const struct sleep_lock_record *r;
    char comm[sizeof(r->longest_comm) + 1];

    for (r = sleep_lock_records(); r; r = r->next) {
        k_memcpy(comm, r->longest_comm, sizeof(r->longest_comm));
        comm[sizeof(r->longest_comm)] = '\0';
        ap_str(t, r->kind);
        ap_ch(t, ' ');
        ap_u32(t, r->crossings);
        ap_ch(t, ' ');
        ap_u32(t, r->longest_us);
        ap_ch(t, ' ');
        ap_u32(t, r->longest_pid);
        ap_ch(t, ' ');
        ap_u32(t, r->waits);
        ap_ch(t, ' ');
        ap_u32(t, r->asked);
        ap_ch(t, ' ');
        ap_u32(t, r->killed);
        ap_ch(t, ' ');
        ap_u32(t, r->most_late);
        ap_ch(t, ' ');
        ap_u32(t, r->most_after);
        ap_ch(t, ' ');
        ap_u32(t, r->most_passed);
        ap_ch(t, ' ');
        ap_str(t, comm[0] ? comm : "-");
        ap_ch(t, '\n');
    }
    return t->nomem ? -ENOMEM : t->len;
}

/**
 * Render /proc/slabinfo in Linux's version 2.1 format, which slabtop reads:
 * one line for each size class of the kernel heap, named kmalloc-SIZE as
 * Linux names its general caches. A page of the class is a slab of one
 * page: its objects are the blocks the page holds after its header, and the
 * active ones those in use. The tunables and the shared count are 0, since
 * the heap has no per-CPU caches.
 */
static int procfs_gen_slabinfo(struct procfs_text *t)
{
    struct kheap_class c;
    uint32_t cls;
    int width;

    ap_str(t, "slabinfo - version: 2.1\n# name            <active_objs> <num_objs> <objsize> "
              "<objperslab> <pagesperslab> : tunables <limit> <batchcount> <sharedfactor> : "
              "slabdata <active_slabs> <num_slabs> <sharedavail>\n");
    for (cls = 0; kheap_class(cls, &c) == 0; cls++) {
        ap_str(t, "kmalloc-");
        ap_u32(t, c.size);
        for (width = c.size >= 1000 ? 12 : c.size >= 100 ? 11 : 10; width < 18; width++) {
            ap_ch(t, ' ');
        }
        ap_num_width(t, (int32_t)c.live, 6, 0);
        ap_ch(t, ' ');
        ap_num_width(t, (int32_t)(c.pages * c.per_page), 6, 0);
        ap_ch(t, ' ');
        ap_num_width(t, (int32_t)c.size, 6, 0);
        ap_ch(t, ' ');
        ap_num_width(t, (int32_t)c.per_page, 4, 0);
        ap_str(t, "    1 : tunables    0    0    0 : slabdata ");
        ap_num_width(t, (int32_t)c.pages, 6, 0);
        ap_ch(t, ' ');
        ap_num_width(t, (int32_t)c.pages, 6, 0);
        ap_str(t, "      0\n");
    }
    return t->len;
}

/**
 * Render /proc/sysvipc/shm, sem or msg, for `origin`: Linux's heading and a
 * line for each object of that kind, in its columns, from the key, the id
 * and the bits in octal to the times, which ipcs reads, and a segment's
 * bytes in memory and in swap.
 */
static int procfs_gen_sysvipc(struct procfs_text *t, int origin)
{
    static const char *const heads[] = {
        "       key      shmid perms                  size  cpid  lpid nattch   uid   gid  cuid  "
        "cgid      atime      dtime      ctime                   rss                  swap\n",
        "       key      semid perms      nsems   uid   gid  cuid  cgid      otime      ctime\n",
        "       key      msqid perms      cbytes       qnum lspid lrpid   uid   gid  cuid  cgid    "
        "  "
        "stime      rtime      ctime\n"};
    int kind = origin - SYNTH_PROC_SYSVIPC;
    struct sysv_row r;
    int i, got;

    ap_str(t, heads[kind]);
    for (i = 0; (got = sysv_row_at(kind, i, &r)) >= 0; i++) {
        if (got == 0) {
            continue;
        }
        ap_num_width(t, r.key, 10, 0);
        ap_ch(t, ' ');
        ap_num_width(t, r.id, 10, 0);
        ap_str(t, "  ");
        ap_num_width(t, (int32_t)r.mode, 4, 1);
        if (kind == SYSV_SHM) {
            ap_u32_width(t, r.a, 22);
            ap_u32_width(t, r.b, 6);
            ap_u32_width(t, r.c, 6);
            ap_u32_width(t, r.d, 7);
        } else if (kind == SYSV_SEM) {
            ap_u32_width(t, r.a, 11);
        } else {
            ap_u32_width(t, r.a, 12);
            ap_u32_width(t, r.b, 11);
            ap_u32_width(t, r.c, 6);
            ap_u32_width(t, r.e, 6);
        }
        ap_u32_width(t, r.uid, 6);
        ap_u32_width(t, r.gid, 6);
        ap_u32_width(t, r.cuid, 6);
        ap_u32_width(t, r.cgid, 6);
        ap_u32_width(t, (uint32_t)r.t0, 11);
        ap_u32_width(t, (uint32_t)r.t1, 11);
        if (kind != SYSV_SEM) {
            ap_u32_width(t, (uint32_t)r.t2, 11);
        }
        if (kind == SYSV_SHM) {
            ap_u64_width(t, r.rss, 22);
            ap_u64_width(t, r.swap, 22);
        }
        ap_ch(t, '\n');
    }
    return t->nomem ? -1 : t->len;
}

/** Append one counter of /proc/console: `name value`. */
static void ap_counter(struct procfs_text *t, const char *name, uint32_t v)
{
    ap_str(t, name);
    ap_ch(t, ' ');
    ap_u32(t, v);
    ap_ch(t, '\n');
}

/**
 * Render /proc/console: the serial receive path's counters, from the UART
 * to the readers, so where a typed byte was lost can be read off the
 * machine rather than guessed; then the speaker's (`speaker_get_counters`),
 * so that a tone can be counted where it cannot be heard.
 */
static int procfs_gen_console(struct procfs_text *t)
{
    struct console_counters c;
    struct speaker_counters sp;

    tty_console_counters(&c);
    speaker_get_counters(&sp);
    ap_counter(t, "uart-bytes", c.uart_bytes);
    ap_counter(t, "uart-overruns", c.uart_overruns);
    ap_counter(t, "irq-drains", c.irq_drains);
    ap_counter(t, "irq-bytes", c.irq_bytes);
    ap_counter(t, "tick-drains", c.tick_drains);
    ap_counter(t, "reader-drains", c.reader_drains);
    ap_counter(t, "ring-full", c.ring_full);
    ap_counter(t, "ring-max", c.ring_max);
    ap_counter(t, "shell-bytes", c.shell_bytes);
    ap_counter(t, "line-drops", c.ldisc.line_drops);
    ap_counter(t, "queue-drops", c.ldisc.queue_drops);
    ap_counter(t, "flush-bytes", c.ldisc.flush_bytes);
    ap_counter(t, "partial-moved", c.ldisc.partial_moved);
    ap_counter(t, "read-bytes", c.ldisc.read_bytes);
    ap_counter(t, "queue-max", c.ldisc.queue_max);
    ap_counter(t, "line-max", c.ldisc.line_max);
    ap_counter(t, "speaker-tones", sp.tones);
    ap_counter(t, "speaker-sounds", sp.sounds);
    ap_counter(t, "speaker-ends", sp.ends);
    ap_counter(t, "speaker-cuts", sp.cuts);
    ap_counter(t, "speaker-divisor", sp.divisor);
    ap_counter(t, "speaker-ms", sp.ms);
    ap_counter(t, "speaker-beeps", sp.beeps);
    ap_counter(t, "speaker-beep-divider", sp.beep_divider);
    ap_counter(t, "speaker-beep-retries", sp.beep_retries);
    return t->len;
}

/** Append `s` right-aligned in `width` places. */
static void ap_str_width(struct procfs_text *t, const char *s, int width)
{
    int n = (int)k_strlen(s);

    while (n++ < width) {
        ap_ch(t, ' ');
    }
    ap_str(t, s);
}

/**
 * Render /proc/interrupts in Linux's form (show_interrupts in
 * kernel/irq/proc.c): a heading of the online processors, then a line for
 * each device vector that has a handler and a source, which the system
 * call's gate has not (`isr_vector_source`), with the
 * vector in 3 places and a colon, each processor's count in 10 places and a
 * space, the source in 8 places after a space, and two spaces and the names
 * of the handlers, separated by commas. A vector given back
 * (`isr_free_vector`) has no handler and no line, whatever it counted, as
 * Linux 6.12 skips a descriptor with no action. Then
 * SPU, the count of the APIC's spurious vector, and FBK, the times the
 * timer's drain of the USB controllers found work with no USB interrupt
 * pending (`usb_fallback_count`): work an interrupt should have announced,
 * or one still in transit. Fields are separated by spaces, as BusyBox's
 * powertop reads them.
 */
static int procfs_gen_interrupts(struct procfs_text *t)
{
    int v, c;

    ap_str(t, "           ");
    for (c = 0; c < NR_CPUS; c++) {
        if (!cpu_table[c].online) {
            continue;
        }
        ap_str(t, "CPU");
        ap_u32(t, (uint32_t)c);
        ap_str_width(t, "", 7 - (c >= 10 ? 1 : 0) - (c >= 100 ? 1 : 0));
    }
    ap_ch(t, '\n');
    for (v = ISR_DEVICE_FIRST; v <= ISR_DEVICE_LAST; v++) {
        const char *source = isr_vector_source(v);
        int slot, named = 0, handlers = 0;

        for (slot = 0; slot < ISR_MAX_VECTOR_HANDLERS; slot++) {
            handlers += isr_vector_name(v, slot) != 0;
        }
        if (source == NULL || handlers == 0) {
            continue;
        }
        ap_u32_width(t, (uint32_t)v, 3);
        ap_str(t, ": ");
        for (c = 0; c < NR_CPUS; c++) {
            if (!cpu_table[c].online) {
                continue;
            }
            ap_u32_width(t, isr_vector_cpu_count(v, c), 10);
            ap_ch(t, ' ');
        }
        ap_ch(t, ' ');
        ap_str_width(t, source, 8);
        ap_str(t, "  ");
        for (slot = 0; slot < ISR_MAX_VECTOR_HANDLERS; slot++) {
            const char *name = isr_vector_name(v, slot);

            if (name == 0) {
                continue;
            }
            if (named++) {
                ap_str(t, ", ");
            }
            ap_str(t, name);
        }
        ap_ch(t, '\n');
    }
    ap_str(t, "SPU: ");
    ap_u32_width(t, isr_spurious_count(), 10);
    ap_str(t, "   spurious\n");
    ap_str(t, "FBK: ");
    ap_u32_width(t, usb_fallback_count(), 10);
    ap_str(t, "   usb fallback\n");
    return t->nomem ? -1 : t->len;
}

/** Render /proc/loop: a line for each attached device, with its size in
 * bytes, whether it takes writes, and the path it was attached by
 * (`loop_line`). A device nothing is attached to has no line, so the file
 * of a machine with no device attached is empty. */
static int procfs_gen_loop(struct procfs_text *t)
{
    char line[128];
    int i;

    for (i = 0; i < LOOP_DEVICES; i++) {
        if (loop_line(i, line, sizeof(line)) > 0) {
            ap_str(t, line);
        }
    }
    return t->nomem ? -1 : t->len;
}

/* The types /proc/filesystems lists ahead of those of `vfs_type_at`: /dev's,
 * devtmpfs, and proc. */
static const char *const procfs_fixed_types[] = {"devtmpfs", "proc"};

/** The types /proc/filesystems lists: the fixed ones, then every other type
 * mount(2) accepts (`vfs_type_at`), KRFFS volumes among them. The type of
 * the KRFFS root is not among them: the root is an image the kernel maps,
 * which mount(2) does not place. */
int procfs_filesystem_at(int idx, const char **name)
{
    const struct vfs_type *ty;
    int fixed = (int)(sizeof(procfs_fixed_types) / sizeof(procfs_fixed_types[0]));

    if (idx < 0) {
        return -1;
    }
    if (idx < fixed) {
        *name = procfs_fixed_types[idx];
        return 1;
    }
    ty = vfs_type_at(idx - fixed);
    if (!ty) {
        return -1;
    }
    *name = ty->name;
    return ty->nodev ? 1 : 0;
}

/** Render /proc/filesystems: a line for each type `procfs_filesystem_at`
 * gives, with `nodev` before one that stands on no device. */
static int procfs_gen_filesystems(struct procfs_text *t)
{
    const char *name;
    int nodev;
    int i;

    for (i = 0; (nodev = procfs_filesystem_at(i, &name)) >= 0; i++) {
        if (nodev) {
            ap_str(t, "nodev");
        }
        ap_ch(t, '\t');
        ap_str(t, name);
        ap_ch(t, '\n');
    }
    return t->nomem ? -1 : t->len;
}

/* The names Linux's drivers register the majors of character devices
 * under, a terminal's one by one. 240 is this kernel's own, and the other
 * majors from 234 to 254 are virtio consoles' ports (virtio_console.c). */
static const struct {
    uint16_t major;
    const char *name;
} procfs_char_majors[] = {
    {1, "mem"},       {5, "/dev/tty"}, {5, "/dev/console"}, {5, "/dev/ptmx"}, {10, "misc"},
    {13, "input"},    {14, "sound"},   {81, "video4linux"}, {89, "i2c"},      {136, "pts"},
    {202, "cpu/msr"}, {226, "drm"},    {229, "hvc"},        {239, "aux"},     {240, "rach2"},
    {242, "vfio"},    {254, "rtc"},
};

/** Append the line of the major `major` named `name`, as Linux's
 * chrdev_show and blkdev_show write it: the number in three columns. */
static void ap_major(struct procfs_text *t, uint32_t major, const char *name)
{
    ap_str(t, major < 10 ? "  " : major < 100 ? " " : "");
    ap_int(t, (int)major);
    ap_ch(t, ' ');
    ap_str(t, name);
    ap_ch(t, '\n');
}

/** Note the major of one character device (`devfs_each_char`) in the bits
 * at `arg`. */
static void procfs_major_met(const char *name, uint32_t major, uint32_t minor, void *arg)
{
    (void)name;
    (void)minor;
    if (major < 256) {
        ((uint8_t *)arg)[major / 8] |= (uint8_t)(1u << (major % 8));
    }
}

/** Render /proc/devices: the majors of the character devices /dev has and
 * of the terminals of /dev/pts, then those of the block devices, each with
 * its driver's name, by which systemd's DeviceAllow= names a class. */
static int procfs_gen_devices(struct procfs_text *t)
{
    uint8_t met[32];
    uint32_t major;
    unsigned int i;

    k_memset(met, 0, sizeof(met));
    devfs_each_char(procfs_major_met, met);
    procfs_major_met(NULL, 136, 0, met);
    ap_str(t, "Character devices:\n");
    for (major = 0; major < 256; major++) {
        int named = 0;

        if (!(met[major / 8] & (1u << (major % 8)))) {
            continue;
        }
        for (i = 0; i < sizeof(procfs_char_majors) / sizeof(procfs_char_majors[0]); i++) {
            if (procfs_char_majors[i].major == major) {
                ap_major(t, major, procfs_char_majors[i].name);
                named = 1;
            }
        }
        if (!named) {
            ap_major(t, major, "virtio-portsdev");
        }
    }
    ap_str(t, "\nBlock devices:\n");
    ap_major(t, 7, "loop");
    ap_major(t, 240, "disk");
    return t->nomem ? -1 : t->len;
}

/*
 * The network files, in the forms the programs that read them parse:
 * BusyBox's `route` reads eleven whitespace-separated fields with `fscanf`
 * and skips one header line; its `arp` reads six with `sscanf` and skips one
 * header line; and its `netstat` reads nine and rejects a line that yields
 * fewer. The columns Linux prints after the ninth are there too, for a
 * program that counts the fields of a line.
 */

/** Append `v` as `width` uppercase hex digits, most significant first. */
static void ap_hex(struct procfs_text *t, uint32_t v, int width)
{
    static const char digits[] = "0123456789ABCDEF";
    int i;

    for (i = width - 1; i >= 0; i--) {
        ap_ch(t, digits[(v >> (i * 4)) & 0xFu]);
    }
}

/**
 * Append the IPv4 address `ip`, in host order, as Linux's /proc writes one:
 * the hex of the word that has the address's bytes in network order, read
 * as a little-endian x86 reads it, so 127.0.0.1 is 0100007F. `route` and
 * `netstat` undo it the same way.
 */
static void ap_ip_hex(struct procfs_text *t, uint32_t ip)
{
    ap_hex(t,
           ((ip & 0xFFu) << 24) | ((ip & 0xFF00u) << 8) | ((ip >> 8) & 0xFF00u) |
               ((ip >> 24) & 0xFFu),
           8);
}

/**
 * Append the endpoint `a`, `port` of a socket of `family` as /proc/net's
 * socket files write one: for AF_INET the address as `ap_ip_hex` writes it,
 * and for AF_INET6 its four 32-bit words each as a little-endian x86 reads
 * it, so ::1 is 00000000000000000000000001000000, an IPv4 address in its
 * mapped form; then a colon and the port in four hex digits.
 */
static void ap_endpoint(struct procfs_text *t, int family, net_addr_t a, uint16_t port)
{
    uint8_t b[16];
    int w;

    if (family == AF_INET6) {
        net_addr_to6(a, b);
        for (w = 0; w < 16; w += 4) {
            ap_hex(t,
                   (uint32_t)b[w + 3] << 24 | (uint32_t)b[w + 2] << 16 | (uint32_t)b[w + 1] << 8 |
                       b[w],
                   8);
        }
    } else {
        ap_ip_hex(t, a.v4);
    }
    ap_ch(t, ':');
    ap_hex(t, port, 4);
}

/** Append the address `ip`, in host order, as dotted decimal, which
 * /proc/net/arp uses in place of hex. */
static void ap_ip_dotted(struct procfs_text *t, uint32_t ip)
{
    ap_u32(t, (ip >> 24) & 0xFFu);
    ap_ch(t, '.');
    ap_u32(t, (ip >> 16) & 0xFFu);
    ap_ch(t, '.');
    ap_u32(t, (ip >> 8) & 0xFFu);
    ap_ch(t, '.');
    ap_u32(t, ip & 0xFFu);
}

/** Copy the name of the reader's interface of index `index` into `name`, or
 * "" for none, inside a bracket, which a rename and the end of an interface
 * wait for. */
static void net_name_of(int index, char name[NETDEV_NAME_SIZE])
{
    uint32_t flags = net_enter();
    const struct netdev *nd = netdev_seen_by_index(index);

    name[0] = '\0';
    if (nd) {
        k_memcpy(name, nd->name, NETDEV_NAME_SIZE);
    }
    net_unlock(flags);
}

/** The index of the reader's interface `n`, from 0, or 0 past the last. */
static int net_index_at(int n)
{
    uint32_t flags = net_enter();
    const struct netdev *nd = netdev_seen_at(n);
    int index = nd ? nd->index : 0;

    net_unlock(flags);
    return index;
}

/** One line of /proc/net/route for `r`: the interface, the destination,
 * the gateway, RTF_UP with RTF_GATEWAY for a route through one, the metric
 * and the mask. */
static void ap_route(struct procfs_text *t, const struct netdev_rt *r)
{
    char name[NETDEV_NAME_SIZE];

    net_name_of(r->ifindex, name);
    ap_str(t, name);
    ap_ch(t, '\t');
    ap_ip_hex(t, r->dst);
    ap_ch(t, '\t');
    ap_ip_hex(t, r->gw);
    ap_str(t, r->gw ? "\t0003\t0\t0\t" : "\t0001\t0\t0\t");
    ap_u32(t, r->metric);
    ap_ch(t, '\t');
    ap_ip_hex(t, r->mask);
    ap_str(t, "\t0\t0\t0\n");
}

/**
 * Render /proc/net/route: each interface's default route, then the subnets
 * its addresses imply, then the routes programs added, in the columns
 * `route` and BusyBox's `ip` read.
 */
static int procfs_gen_netroute(struct procfs_text *t)
{
    struct netdev_rt r;
    int i, n, kind, index;

    ap_str(t, PROCFS_NETROUTE_HEADER);
    for (i = 0; (index = net_index_at(i)) != 0; i++) {
        for (kind = NETDEV_RT_DEFAULT; kind >= NETDEV_RT_LINK; kind--) {
            for (n = 0; netdev_route_at(n, &r); n++) {
                if (r.ifindex == index && r.kind == kind) {
                    ap_route(t, &r);
                }
            }
        }
    }
    for (n = 0; netdev_route_at(n, &r); n++) {
        if (r.kind == NETDEV_RT_ADDED) {
            ap_route(t, &r);
        }
    }
    return t->len;
}

/**
 * Render /proc/net/arp: what the cache holds for the interfaces of the
 * caller's network namespace, one line each, in Linux's columns, the address
 * padded to 16 characters and the hardware address in lowercase.
 *
 * The hardware type is 1, Ethernet, and the flag is 2, which is what `arp`
 * prints as a complete entry, or 6 for one set by hand as permanent; an
 * entry this cache holds at all is complete, since a pending one is not
 * stored.
 */
static int procfs_gen_netarp(struct procfs_text *t)
{
    static const char digits[] = "0123456789abcdef";
    struct arp_row rows[ARP_CACHE_SIZE];
    int n, i, b, start;

    ap_str(t, PROCFS_NETARP_HEADER);
    n = arp_snapshot(rows, ARP_CACHE_SIZE);
    for (i = 0; i < n; i++) {
        if (rows[i].ifindex == 0 || rows[i].ns != net_ns_here()) {
            continue;
        }
        start = t->len;
        ap_ip_dotted(t, rows[i].ip);
        while (t->len - start < 16 && !t->nomem) {
            ap_ch(t, ' ');
        }
        ap_str(t, rows[i].permanent ? " 0x1         0x6         " : " 0x1         0x2         ");
        for (b = 0; b < 6; b++) {
            if (b) {
                ap_ch(t, ':');
            }
            ap_ch(t, digits[rows[i].mac[b] >> 4]);
            ap_ch(t, digits[rows[i].mac[b] & 0xF]);
        }
        ap_str(t, "     *        ");
        ap_str(t, rows[i].iface);
        ap_ch(t, '\n');
    }
    return t->len;
}

/**
 * Render /proc/net/tcp, or with `family` AF_INET6 /proc/net/tcp6: the
 * connections of sockets of that family in the caller's network namespace,
 * in the columns netstat parses; -ENOMEM when the heap has no room for the
 * snapshot of the connections. An AF_INET6 socket's connection with an IPv4
 * peer is in tcp6, its addresses mapped.
 *
 * The state numbers are Linux's, which this stack's own enumeration does not
 * match, so they are mapped (`tcp_state_to_linux`): a reader prints the name
 * for the number it is given. `uid` and `inode` come from the block rather
 * than from its socket, which is cleared while a connection is still
 * closing. A listener's local address is the one it was bound to, 0.0.0.0
 * for one bound to INADDR_ANY. After Linux's columns each line has this
 * stack's own, as `struct tcp_row` describes them: the peer's window, the
 * congestion window, the bytes in flight and unsent, the two timers, and the
 * transmits the driver refused and for how long.
 */
static int procfs_gen_nettcp(struct procfs_text *t, int family)
{
    struct tcp_row *rows;
    int n = tcp_snapshot(&rows);
    int i, sl = 0;

    if (n < 0) {
        return -ENOMEM;
    }
    ap_str(t, family == AF_INET6 ? PROCFS_NETTCP6_HEADER : PROCFS_NETTCP_HEADER);
    for (i = 0; i < n; i++) {
        struct tcp_row row = rows[i];

        if ((row.family == AF_INET6) != (family == AF_INET6)) {
            continue;
        }
        ap_str(t, sl < 10 ? "   " : sl < 100 ? "  " : sl < 1000 ? " " : "");
        ap_u32(t, (uint32_t)sl++);
        ap_str(t, ": ");
        ap_endpoint(t, family, row.local_ip, row.local_port);
        ap_ch(t, ' ');
        ap_endpoint(t, family, row.remote_ip, row.remote_port);
        ap_ch(t, ' ');
        ap_hex(t, (uint32_t)tcp_state_to_linux(row.state), 2);
        ap_ch(t, ' ');
        ap_hex(t, row.txq, 8);
        ap_ch(t, ':');
        ap_hex(t, row.rxq, 8);
        ap_str(t, " 00:00000000 ");
        ap_hex(t, row.retransmits, 8); /* Linux's retrnsmt column */
        ap_ch(t, ' ');
        ap_u32(t, row.uid);
        ap_str(t, "        0 ");
        ap_u32(t, row.inode);
        ap_str(t, " 1 0000000000000000 100 0 0 10 0 wnd=");
        ap_u32(t, row.snd_wnd);
        ap_str(t, " cwnd=");
        ap_u32(t, row.cwnd);
        ap_str(t, " flight=");
        ap_u32(t, row.in_flight);
        ap_str(t, " unsent=");
        ap_u32(t, row.unsent);
        ap_str(t, " rto=");
        ap_u32(t, row.rto_timer);
        ap_str(t, " zwp=");
        ap_u32(t, row.zwp_timer);
        ap_str(t, " refused=");
        ap_u32(t, row.tx_refused);
        ap_str(t, " for=");
        ap_u32(t, row.refused_for);
        ap_ch(t, '\n');
    }
    kfree(rows);
    return t->len;
}

/**
 * Render /proc/net/udp or, for `type` SOCK_RAW, /proc/net/raw, or with
 * `family` AF_INET6 udp6 or raw6: the sockets of that family in the columns
 * of /proc/net/tcp, which netstat and ss parse the same way.
 *
 * The local address is the one the socket bound, 0.0.0.0 or :: for one
 * bound to the unspecified address or not bound at all. The state is
 * Linux's: 1, its TCP_ESTABLISHED, for a connected socket and 7, TCP_CLOSE,
 * for the rest. A raw socket's port is its protocol.
 */
static int procfs_gen_netdgram(struct procfs_text *t, int family, int type)
{
    struct socket_row *rows;
    int n = socket_snapshot(family, type, &rows);
    int i;

    if (n < 0) {
        return -ENOMEM;
    }
    ap_str(t, family == AF_INET6 ? PROCFS_NETUDP6_HEADER : PROCFS_NETUDP_HEADER);
    for (i = 0; i < n; i++) {
        uint16_t port = rows[i].local_port;

        if (type == SOCK_RAW && port == 0) {
            port = 255; /* IPPROTO_RAW, which the ioctl descriptor is opened with */
        }
        ap_str(t, i < 10 ? "    " : i < 100 ? "   " : i < 1000 ? "  " : " ");
        ap_u32(t, (uint32_t)i);
        ap_str(t, ": ");
        ap_endpoint(t, family, rows[i].local_ip, port);
        ap_ch(t, ' ');
        ap_endpoint(t, family, rows[i].connected ? rows[i].remote_ip : net_addr4(0),
                    (uint16_t)(rows[i].connected ? rows[i].remote_port : 0));
        ap_str(t, rows[i].connected ? " 01 00000000:" : " 07 00000000:");
        ap_hex(t, rows[i].rxq, 8);
        ap_str(t, " 00:00000000 00000000 ");
        ap_u32(t, rows[i].uid);
        ap_str(t, "        0 ");
        ap_u32(t, rows[i].inode);
        ap_str(t, " 2 00000000 0\n");
    }
    kfree(rows);
    return t->len;
}

/**
 * Render /proc/net/unix: the AF_UNIX sockets with a descriptor open, in
 * Linux's columns, which netstat reads with `sscanf`.
 *
 * The first column is the socket's kernel address, which Linux hides as
 * zeros from a reader without privilege; here it is zeros for everyone. A
 * listener has the flag `__SO_ACCEPTCON`, 0x10000, and the state is 3,
 * SS_CONNECTED, for a connected socket and 1, SS_UNCONNECTED, for the rest.
 * An abstract name is written with `@` for its leading NUL byte.
 */
static int procfs_gen_netunix(struct procfs_text *t)
{
    struct unix_row *rows;
    int n = unix_snapshot(&rows);
    int i;
    uint32_t k;

    if (n < 0) {
        return -ENOMEM;
    }
    ap_str(t, PROCFS_NETUNIX_HEADER);
    for (i = 0; i < n; i++) {
        ap_str(t, "00000000: ");
        ap_hex(t, rows[i].refs, 8);
        ap_str(t, " 00000000 ");
        ap_hex(t, rows[i].listening ? 0x10000u : 0, 8);
        ap_ch(t, ' ');
        ap_hex(t, (uint32_t)rows[i].type, 4);
        ap_str(t, rows[i].connected ? " 03 " : " 01 ");
        ap_u32(t, rows[i].inode);
        if (rows[i].name_len > 0) {
            int abstract = rows[i].path[0] == '\0';

            ap_ch(t, ' ');
            for (k = 0; k < rows[i].name_len && (abstract || rows[i].path[k] != '\0'); k++) {
                ap_ch(t, rows[i].path[k] != '\0' ? rows[i].path[k] : '@');
            }
        }
        ap_ch(t, '\n');
    }
    kfree(rows);
    return t->len;
}

/**
 * Render /proc/net/sockstat: the sockets in use, counted as Linux counts
 * them, which `ss -s` reads.
 *
 * `mem` is in pages: for TCP the control blocks and their receive rings, and
 * for UDP the datagrams queued to be read. Fragments are dropped on arrival,
 * so none is ever held.
 */
static int procfs_gen_netsockstat(struct procfs_text *t)
{
    struct tcp_counts tc;
    struct socket_row *rows;
    int udp = socket_snapshot(AF_INET, SOCK_DGRAM, &rows);
    uint32_t queued = 0;
    int i;

    if (udp < 0) {
        return -ENOMEM;
    }
    for (i = 0; i < udp; i++) {
        queued += rows[i].rxq;
    }
    kfree(rows);
    tcp_count(&tc);
    ap_str(t, "sockets: used ");
    ap_int(t, socket_count(0) + unix_count());
    ap_str(t, "\nTCP: inuse ");
    ap_int(t, tc.inuse);
    ap_str(t, " orphan ");
    ap_int(t, tc.orphan);
    ap_str(t, " tw ");
    ap_int(t, tc.tw);
    ap_str(t, " alloc ");
    ap_int(t, tc.alloc);
    ap_str(t, " mem ");
    ap_u32(t, (tc.bytes + PAGE_SIZE - 1) / PAGE_SIZE);
    ap_str(t, "\nUDP: inuse ");
    ap_int(t, udp);
    ap_str(t, " mem ");
    ap_u32(t, (queued + PAGE_SIZE - 1) / PAGE_SIZE);
    ap_str(t, "\nUDPLITE: inuse 0\nRAW: inuse ");
    ap_int(t, socket_count(SOCK_RAW));
    ap_str(t, "\nFRAG: inuse 0 memory 0\n");
    return t->len;
}

/** Append a space and `v`, one value of a /proc/net/snmp line. */
static void ap_mib(struct procfs_text *t, uint32_t v)
{
    ap_ch(t, ' ');
    ap_u32(t, v);
}

/**
 * Render /proc/net/snmp: of the MIB counters Linux keeps, the ones this
 * stack has (`net_mib`), a line of names and a line of values for each
 * group, in Linux's order, which `nstat` reads by name.
 *
 * Forwarding is 1, "a router", while the reader's network namespace's
 * net/ipv4/conf/all forwarding is on, else 2, as Linux's
 * snmp_seq_show_ipstats gives it. The retransmission bounds are Linux's
 * milliseconds; MaxConn is -1, since the number of connections has no fixed
 * limit, and CurrEstab counts ESTABLISHED and CLOSE_WAIT, as Linux does.
 */
static int procfs_gen_netsnmp(struct procfs_text *t)
{
    struct net_counts sum;
    const struct net_counts *m = &sum;
    struct tcp_counts tc;
    int32_t forwarding = 0;

    net_mib_read(&sum);
    tcp_count(&tc);
    (void)netconf4_conf_get(NETCONF4_CONF_ALL, NETCONF4_FORWARDING, &forwarding);
    ap_str(t, "Ip: Forwarding DefaultTTL InReceives InHdrErrors InAddrErrors ForwDatagrams"
              " InUnknownProtos InDiscards InDelivers OutRequests OutDiscards OutNoRoutes"
              " ReasmTimeout ReasmReqds ReasmOKs ReasmFails FragOKs FragFails FragCreates\nIp:");
    ap_mib(t, forwarding ? 1u : 2u);
    ap_mib(t, IP_TTL_DEFAULT);
    ap_mib(t, m->ip_in_receives);
    ap_mib(t, m->ip_in_hdr_errors);
    ap_mib(t, m->ip_in_addr_errors);
    ap_mib(t, m->ip_forw_datagrams);
    ap_mib(t, m->ip_in_unknown_protos);
    ap_mib(t, m->ip_in_discards);
    ap_mib(t, m->ip_in_delivers);
    ap_mib(t, m->ip_out_requests);
    ap_mib(t, m->ip_out_discards);
    ap_mib(t, m->ip_out_no_routes);
    ap_mib(t, m->ip_reasm_timeout);
    ap_mib(t, m->ip_reasm_reqds);
    ap_mib(t, m->ip_reasm_oks);
    ap_mib(t, m->ip_reasm_fails);
    ap_mib(t, m->ip_frag_oks);
    ap_mib(t, m->ip_frag_fails);
    ap_mib(t, m->ip_frag_creates);
    ap_str(t, "\nIcmp: InMsgs InErrors InDestUnreachs InTimeExcds InEchos InEchoReps"
              " OutMsgs OutDestUnreachs OutEchos OutEchoReps\nIcmp:");
    ap_mib(t, m->icmp_in_msgs);
    ap_mib(t, m->icmp_in_errors);
    ap_mib(t, m->icmp_in_dest_unreachs);
    ap_mib(t, m->icmp_in_time_excds);
    ap_mib(t, m->icmp_in_echos);
    ap_mib(t, m->icmp_in_echo_reps);
    ap_mib(t, m->icmp_out_msgs);
    ap_mib(t, m->icmp_out_dest_unreachs);
    ap_mib(t, m->icmp_out_echos);
    ap_mib(t, m->icmp_out_echo_reps);
    ap_str(t, "\nTcp: RtoAlgorithm RtoMin RtoMax MaxConn ActiveOpens PassiveOpens AttemptFails"
              " EstabResets CurrEstab InSegs OutSegs RetransSegs InErrs OutRsts\nTcp: 1");
    ap_mib(t, TCP_RTO_MIN * 1000u / TICK_HZ); /* ticks as milliseconds */
    ap_mib(t, TCP_RTO_MAX * 1000u / TICK_HZ);
    ap_str(t, " -1");
    ap_mib(t, m->tcp_active_opens);
    ap_mib(t, m->tcp_passive_opens);
    ap_mib(t, m->tcp_attempt_fails);
    ap_mib(t, m->tcp_estab_resets);
    ap_mib(t, (uint32_t)tc.estab);
    ap_mib(t, m->tcp_in_segs);
    ap_mib(t, m->tcp_out_segs);
    ap_mib(t, m->tcp_retrans_segs);
    ap_mib(t, m->tcp_in_errs);
    ap_mib(t, m->tcp_out_rsts);
    ap_str(t, "\nUdp: InDatagrams NoPorts InErrors OutDatagrams RcvbufErrors\nUdp:");
    ap_mib(t, m->udp_in_datagrams);
    ap_mib(t, m->udp_no_ports);
    ap_mib(t, m->udp_in_errors);
    ap_mib(t, m->udp_out_datagrams);
    ap_mib(t, m->udp_rcvbuf_errors);
    ap_ch(t, '\n');
    return t->len;
}

/**
 * Render /proc/net/netstat: of the TcpExt counters Linux keeps, the ones this
 * stack has (`net_mib`), a line of names and a line of values, in Linux's
 * order, which `nstat` reads by name: the segments of data received again
 * whole, the fast recoveries without SACK and with it and the segments they
 * sent again, the retransmission timeouts, the connections ended by data no
 * program will read, by a close with data unread and by the timeouts, the
 * segments dropped while a call had their socket, the
 * connections that skipped TIME_WAIT for a full table of them, the challenge
 * acknowledgements and SYNs challenged, the SYNs and SYN-ACKs sent again, the
 * answers to unacceptable segments held back, the keepalive probes, and the
 * probes of a larger segment lost and taken. Of the IpExt counters,
 * InNoRoutes, the datagrams this machine had no route to forward by.
 */
static int procfs_gen_netnetstat(struct procfs_text *t)
{
    struct net_counts sum;
    const struct net_counts *m = &sum;

    net_mib_read(&sum);
    ap_str(t, "TcpExt: DelayedACKLost TCPRenoRecovery TCPSackRecovery TCPFastRetrans "
              "TCPTimeouts TCPAbortOnData TCPAbortOnClose "
              "TCPAbortOnTimeout TCPBacklogDrop TCPTimeWaitOverflow TCPChallengeACK "
              "TCPSYNChallenge "
              "TCPSynRetrans TCPACKSkippedSynRecv "
              "TCPACKSkippedSeq TCPACKSkippedTimeWait TCPACKSkippedChallenge TCPKeepAlive "
              "TCPMTUPFail "
              "TCPMTUPSuccess\n"
              "TcpExt:");
    ap_mib(t, m->tcp_delayed_ack_lost);
    ap_mib(t, m->tcp_reno_recovery);
    ap_mib(t, m->tcp_sack_recovery);
    ap_mib(t, m->tcp_fast_retrans);
    ap_mib(t, m->tcp_timeouts);
    ap_mib(t, m->tcp_abort_on_data);
    ap_mib(t, m->tcp_abort_on_close);
    ap_mib(t, m->tcp_abort_on_timeout);
    ap_mib(t, m->tcp_backlog_drop);
    ap_mib(t, m->tcp_time_wait_overflow);
    ap_mib(t, m->tcp_challenge_ack);
    ap_mib(t, m->tcp_syn_challenge);
    ap_mib(t, m->tcp_syn_retrans);
    ap_mib(t, m->tcp_ack_skipped_syn_recv);
    ap_mib(t, m->tcp_ack_skipped_seq);
    ap_mib(t, m->tcp_ack_skipped_time_wait);
    ap_mib(t, m->tcp_ack_skipped_challenge);
    ap_mib(t, m->tcp_keepalive);
    ap_mib(t, m->tcp_mtup_fail);
    ap_mib(t, m->tcp_mtup_success);
    ap_str(t, "\nIpExt: InNoRoutes\nIpExt:");
    ap_mib(t, m->ip_in_no_routes);
    ap_ch(t, '\n');
    return t->len;
}

/** Append `v` as eight lowercase hex digits and `sep`, as /proc/net/stat's
 * files have each counter. */
static void ap_stat(struct procfs_text *t, uint32_t v, const char *sep)
{
    static const char digits[] = "0123456789abcdef";
    int i;

    for (i = 7; i >= 0; i--) {
        ap_ch(t, digits[(v >> (i * 4)) & 0xFu]);
    }
    ap_str(t, sep);
}

/**
 * Render /proc/net/stat/rt_cache and arp_cache, which iproute2's lnstat, rtstat
 * among its names, reads: Linux's heading and a line of hex counters for the
 * one processor. Of the route counters, the routes in the table, the datagrams
 * received and those for another host, and the lookups of the output path;
 * the hits are 0, since there is no cache of routes, and the broadcasts are
 * not counted apart. Of the neighbour counters, the mappings held, stored and
 * dropped, the lookups and hits, the resolutions that got no answer and the
 * datagrams dropped waiting for one, and the mappings refused for a full table.
 */
static int procfs_gen_netstat(struct procfs_text *t, int origin)
{
    struct arp_row rows[ARP_CACHE_SIZE];
    struct net_counts sum;
    struct netdev_rt r;
    int n;

    if (origin == SYNTH_PROC_NETSTAT_RT) {
        net_mib_read(&sum);
        for (n = 0; netdev_route_at(n, &r); n++) {
        }
        ap_str(t, "entries  in_hit   in_slow_tot in_slow_mc in_no_route in_brd   in_martian_dst "
                  "in_martian_src out_hit  out_slow_tot out_slow_mc gc_total gc_ignored "
                  "gc_goal_miss gc_dst_overflow in_hlist_search out_hlist_search\n");
        ap_stat(t, (uint32_t)n, "  ");
        ap_stat(t, 0, " ");
        ap_stat(t, sum.ip_in_receives, " ");
        ap_stat(t, 0, " ");
        ap_stat(t, sum.ip_in_addr_errors, " ");
        ap_stat(t, 0, " ");
        ap_stat(t, 0, " ");
        ap_stat(t, 0, "  ");
        ap_stat(t, 0, " ");
        ap_stat(t, sum.route_lookups, " ");
        for (n = 0; n < 6; n++) {
            ap_stat(t, 0, " ");
        }
        ap_stat(t, 0, " \n");
        return t->len;
    }
    ap_str(t, "entries  allocs   destroys hash_grows lookups  hits     res_failed "
              "rcv_probes_mcast rcv_probes_ucast periodic_gc_runs forced_gc_runs "
              "unresolved_discards table_fulls\n");
    ap_stat(t, (uint32_t)arp_snapshot(rows, ARP_CACHE_SIZE), " ");
    ap_stat(t, arp_stats.allocs, " ");
    ap_stat(t, arp_stats.destroys, " ");
    ap_stat(t, 0, "   ");
    ap_stat(t, arp_stats.lookups, " ");
    ap_stat(t, arp_stats.hits, " ");
    ap_stat(t, arp_stats.res_failed, "   ");
    ap_stat(t, 0, " ");
    ap_stat(t, 0, "   ");
    ap_stat(t, 0, " ");
    ap_stat(t, 0, " ");
    ap_stat(t, arp_stats.unres_discards, " ");
    ap_stat(t, arp_stats.table_fulls, "\n");
    return t->len;
}

/** Append `v` in decimal and spaces after it to `width` places: printf's
 * "%-Nu" for a column of N. */
static void ap_u32_left(struct procfs_text *t, uint32_t v, int width)
{
    uint32_t w = 1, rest;

    for (rest = v; rest >= 10u; rest /= 10u) {
        w++;
    }
    ap_u32(t, v);
    while ((int)w++ < width) {
        ap_ch(t, ' ');
    }
}

/**
 * Render /proc/net/packet: Linux's heading and a row for each bound packet
 * socket (`packet_snapshot`), in Linux's columns, which `ss -0` reads.
 *
 * The socket's kernel address is zeros, as Linux shows it to a reader
 * without privilege, as wide as a pointer. The type is SOCK_DGRAM or
 * SOCK_RAW; the protocol is the EtherType in hexadecimal; R, running, is 1
 * for a socket with a protocol, which is offered frames, and 0 for one
 * without; and Rmem is the bytes queued to be read. A socket not yet bound
 * is not listed, where Linux lists every packet socket.
 */
static int procfs_gen_netpacket(struct procfs_text *t)
{
    struct packet_row *rows;
    int n = packet_snapshot(&rows);
    int i;

    if (n < 0) {
        return -ENOMEM;
    }
    ap_left(t, "sk", (int)sizeof(void *) * 2 + 1);
    ap_str(t, "RefCnt Type Proto  Iface R Rmem   User   Inode\n");
    for (i = 0; i < n; i++) {
        ap_xlow(t, 0, (int)sizeof(void *) * 2);
        ap_ch(t, ' ');
        ap_u32_left(t, (uint32_t)rows[i].refs, 6);
        ap_ch(t, ' ');
        ap_u32_left(t, rows[i].raw ? SOCK_RAW : SOCK_DGRAM, 4);
        ap_ch(t, ' ');
        ap_xlow(t, rows[i].protocol, 4);
        ap_str(t, "   ");
        ap_u32_left(t, (uint32_t)rows[i].ifindex, 5);
        ap_str(t, rows[i].protocol != 0 ? " 1 " : " 0 ");
        ap_u32_left(t, rows[i].rmem, 6);
        ap_ch(t, ' ');
        ap_u32_left(t, rows[i].uid, 6);
        ap_ch(t, ' ');
        ap_u32_left(t, rows[i].inode, 6);
        ap_ch(t, '\n');
    }
    kfree(rows);
    return t->len;
}

/** Append the /proc/net/snmp6 line of the counter `name` of value `v`:
 * the name left-aligned in 32 columns, a tab and the value, as Linux
 * writes it. */
static void ap_mib6(struct procfs_text *t, const char *name, uint32_t v)
{
    ap_left(t, name, 32);
    ap_ch(t, '\t');
    ap_u32(t, v);
    ap_ch(t, '\n');
}

/**
 * Render /proc/net/snmp6: of the IPv6, ICMPv6 and UDP counters Linux keeps,
 * the ones this stack has (`net_mib6`), a line each, in Linux's order, which
 * `nstat` reads by name. Router advertisements, redirects and listener
 * queries are 0, since this machine sends none, even while it forwards.
 */
static int procfs_gen_netsnmp6(struct procfs_text *t)
{
    struct net_counts6 sum;
    const struct net_counts6 *m = &sum;

    net_mib6_read(&sum);
    ap_mib6(t, "Ip6InReceives", m->ip6_in_receives);
    ap_mib6(t, "Ip6InHdrErrors", m->ip6_in_hdr_errors);
    ap_mib6(t, "Ip6InTooBigErrors", m->ip6_in_too_big_errors);
    ap_mib6(t, "Ip6InNoRoutes", m->ip6_in_no_routes);
    ap_mib6(t, "Ip6InAddrErrors", m->ip6_in_addr_errors);
    ap_mib6(t, "Ip6InUnknownProtos", m->ip6_in_unknown_protos);
    ap_mib6(t, "Ip6InDiscards", m->ip6_in_discards);
    ap_mib6(t, "Ip6InDelivers", m->ip6_in_delivers);
    ap_mib6(t, "Ip6OutForwDatagrams", m->ip6_out_forw_datagrams);
    ap_mib6(t, "Ip6OutRequests", m->ip6_out_requests);
    ap_mib6(t, "Ip6OutDiscards", m->ip6_out_discards);
    ap_mib6(t, "Ip6OutNoRoutes", m->ip6_out_no_routes);
    ap_mib6(t, "Ip6ReasmTimeout", m->ip6_reasm_timeout);
    ap_mib6(t, "Ip6ReasmReqds", m->ip6_reasm_reqds);
    ap_mib6(t, "Ip6ReasmOKs", m->ip6_reasm_oks);
    ap_mib6(t, "Ip6ReasmFails", m->ip6_reasm_fails);
    ap_mib6(t, "Ip6FragOKs", m->ip6_frag_oks);
    ap_mib6(t, "Ip6FragFails", m->ip6_frag_fails);
    ap_mib6(t, "Ip6FragCreates", m->ip6_frag_creates);
    ap_mib6(t, "Ip6InMcastPkts", m->ip6_in_mcast_pkts);
    ap_mib6(t, "Ip6OutMcastPkts", m->ip6_out_mcast_pkts);
    ap_mib6(t, "Icmp6InMsgs", m->icmp6_in_msgs);
    ap_mib6(t, "Icmp6InErrors", m->icmp6_in_errors);
    ap_mib6(t, "Icmp6OutMsgs", m->icmp6_out_msgs);
    ap_mib6(t, "Icmp6InDestUnreachs", m->icmp6_in_dest_unreachs);
    ap_mib6(t, "Icmp6InPktTooBigs", m->icmp6_in_pkt_too_bigs);
    ap_mib6(t, "Icmp6InTimeExcds", m->icmp6_in_time_excds);
    ap_mib6(t, "Icmp6InParmProblems", m->icmp6_in_parm_problems);
    ap_mib6(t, "Icmp6InEchos", m->icmp6_in_echos);
    ap_mib6(t, "Icmp6InEchoReplies", m->icmp6_in_echo_replies);
    ap_mib6(t, "Icmp6InGroupMembQueries", m->icmp6_in_group_memb_queries);
    ap_mib6(t, "Icmp6InGroupMembResponses", m->icmp6_in_group_memb_responses);
    ap_mib6(t, "Icmp6InGroupMembReductions", m->icmp6_in_group_memb_reductions);
    ap_mib6(t, "Icmp6InRouterSolicits", m->icmp6_in_router_solicits);
    ap_mib6(t, "Icmp6InRouterAdvertisements", m->icmp6_in_router_advertisements);
    ap_mib6(t, "Icmp6InNeighborSolicits", m->icmp6_in_neighbor_solicits);
    ap_mib6(t, "Icmp6InNeighborAdvertisements", m->icmp6_in_neighbor_advertisements);
    ap_mib6(t, "Icmp6InRedirects", m->icmp6_in_redirects);
    ap_mib6(t, "Icmp6InMLDv2Reports", m->icmp6_in_mldv2_reports);
    ap_mib6(t, "Icmp6OutDestUnreachs", m->icmp6_out_dest_unreachs);
    ap_mib6(t, "Icmp6OutPktTooBigs", m->icmp6_out_pkt_too_bigs);
    ap_mib6(t, "Icmp6OutTimeExcds", m->icmp6_out_time_excds);
    ap_mib6(t, "Icmp6OutParmProblems", m->icmp6_out_parm_problems);
    ap_mib6(t, "Icmp6OutEchos", m->icmp6_out_echos);
    ap_mib6(t, "Icmp6OutEchoReplies", m->icmp6_out_echo_replies);
    ap_mib6(t, "Icmp6OutGroupMembQueries", 0);
    ap_mib6(t, "Icmp6OutGroupMembResponses", m->icmp6_out_group_memb_responses);
    ap_mib6(t, "Icmp6OutGroupMembReductions", m->icmp6_out_group_memb_reductions);
    ap_mib6(t, "Icmp6OutRouterSolicits", m->icmp6_out_router_solicits);
    ap_mib6(t, "Icmp6OutRouterAdvertisements", 0);
    ap_mib6(t, "Icmp6OutNeighborSolicits", m->icmp6_out_neighbor_solicits);
    ap_mib6(t, "Icmp6OutNeighborAdvertisements", m->icmp6_out_neighbor_advertisements);
    ap_mib6(t, "Icmp6OutRedirects", 0);
    ap_mib6(t, "Icmp6OutMLDv2Reports", m->icmp6_out_mldv2_reports);
    ap_mib6(t, "Udp6InDatagrams", m->udp6_in_datagrams);
    ap_mib6(t, "Udp6NoPorts", m->udp6_no_ports);
    ap_mib6(t, "Udp6InErrors", m->udp6_in_errors);
    ap_mib6(t, "Udp6OutDatagrams", m->udp6_out_datagrams);
    return t->len;
}

/** Append the IPv6 address `a` as /proc/net's IPv6 files write one: its
 * sixteen bytes as 32 lowercase hex digits, in network order. */
static void ap_ip6_hex(struct procfs_text *t, const uint8_t *a)
{
    static const char digits[] = "0123456789abcdef";
    int i;

    for (i = 0; i < IP6_ADDR_LEN; i++) {
        ap_ch(t, digits[a[i] >> 4]);
        ap_ch(t, digits[a[i] & 0xFu]);
    }
}

/** Append `v` as `width` lowercase hex digits and a space, as Linux's
 * IPv6 files write their numbers. */
static void ap_hex_fixed(struct procfs_text *t, uint32_t v, int width)
{
    static const char digits[] = "0123456789abcdef";
    int i;

    for (i = width - 1; i >= 0; i--) {
        ap_ch(t, digits[(v >> (i * 4)) & 0xFu]);
    }
    ap_ch(t, ' ');
}

/** Append `v` as two lowercase hex digits and a space. */
static void ap_hex2_lower(struct procfs_text *t, uint32_t v)
{
    ap_hex_fixed(t, v, 2);
}

/** Append the interface's name `name` right-aligned in eight columns, as
 * Linux's `%8s`, and the line's end. */
static void ap_ifname8(struct procfs_text *t, const char *name)
{
    int i;

    for (i = (int)k_strlen(name); i < 8; i++) {
        ap_ch(t, ' ');
    }
    ap_str(t, name);
    ap_ch(t, '\n');
}

/** Copy the address `k` of the reader's interface `n`, both from 0, into `*a`
 * with the interface's index and name, all in one bracket: 1, or 0 past the
 * interface's last address, or -1 past the last interface. */
static int net_addr6_at(int n, int k, struct netdev_addr6 *a, int *index,
                        char name[NETDEV_NAME_SIZE])
{
    uint32_t flags = net_enter();
    const struct netdev *nd = netdev_seen_at(n);
    int found = !nd ? -1 : k < nd->naddr6;

    if (found > 0) {
        *a = nd->addr6[k];
        *index = nd->index;
        k_memcpy(name, nd->name, NETDEV_NAME_SIZE);
    }
    net_unlock(flags);
    return found;
}

/**
 * Render /proc/net/if_inet6: an interface's IPv6 address a line, from a
 * copy taken under net_lock, in Linux's columns, which BusyBox's ifconfig
 * and net-tools read: the address, then in hex the interface's index, the
 * prefix's length, the scope as Linux's IPV6_ADDR_ bits (0x10 for ::1,
 * 0x20 link-local, 0x40 site-local and 0 global) and the IFA_F_ state,
 * then the interface's name.
 */
static int procfs_gen_netifinet6(struct procfs_text *t)
{
    struct netdev_addr6 a;
    char name[NETDEV_NAME_SIZE];
    int i, k, index, found = 0;

    for (i = 0; found >= 0; i++) {
        for (k = 0; (found = net_addr6_at(i, k, &a, &index, name)) > 0; k++) {
            ap_ip6_hex(t, a.addr);
            ap_ch(t, ' ');
            ap_hex2_lower(t, (uint32_t)index);
            ap_hex2_lower(t, a.prefix);
            ap_hex2_lower(t, a.scope == NETDEV_SCOPE_HOST   ? 0x10u
                             : a.scope == NETDEV_SCOPE_LINK ? 0x20u
                             : a.scope == NETDEV_SCOPE_SITE ? 0x40u
                                                            : 0u);
            ap_hex2_lower(t, a.flags);
            ap_ifname8(t, name);
        }
    }
    return t->len;
}

/* The route flags of /proc/net/ipv6_route, Linux's RTF_ bits: up, through
 * a gateway, a default router's, learned from a router advertisement, and
 * with a lifetime. */
#define PROCFS_RTF_UP        0x00000001u
#define PROCFS_RTF_GATEWAY   0x00000002u
#define PROCFS_RTF_DEFAULT   0x00010000u
#define PROCFS_RTF_ADDRCONF  0x00040000u
#define PROCFS_RTF_PREFIX_RT 0x00080000u
#define PROCFS_RTF_EXPIRES   0x00400000u

/**
 * Render /proc/net/ipv6_route: the IPv6 routes, each copied out under
 * net_lock (`route6_at`), a line each in Linux's columns, which BusyBox's
 * `route -A inet6` reads: the destination and its prefix's length, the
 * source and its length, which are always :: and 0, the next hop, :: for
 * on the link, then in eight hex digits the metric, the reference and use
 * counts, kept as 0, and the flags, then the interface's name.
 */
static int procfs_gen_netipv6route(struct procfs_text *t)
{
    struct route6_row r;
    char name[NETDEV_NAME_SIZE];
    uint32_t flags, rtf;
    int i, more;

    for (i = 0;; i++) {
        flags = net_lock();
        more = route6_at(i, &r);
        net_unlock(flags);
        if (!more) {
            break;
        }
        rtf = PROCFS_RTF_UP;
        if (!ip6_is_unspecified(r.gw)) {
            rtf |= PROCFS_RTF_GATEWAY;
        }
        if (r.learned) {
            rtf |= PROCFS_RTF_ADDRCONF |
                   (ip6_is_unspecified(r.gw) ? PROCFS_RTF_PREFIX_RT : PROCFS_RTF_DEFAULT);
        }
        if (r.expires != 0) {
            rtf |= PROCFS_RTF_EXPIRES;
        }
        ap_ip6_hex(t, r.dst);
        ap_ch(t, ' ');
        ap_hex2_lower(t, r.plen);
        ap_ip6_hex(t, ip6_any);
        ap_str(t, " 00 ");
        ap_ip6_hex(t, r.gw);
        ap_ch(t, ' ');
        ap_hex_fixed(t, r.metric, 8);
        ap_str(t, "00000000 00000000 ");
        ap_hex_fixed(t, rtf, 8);
        net_name_of(r.ifindex, name);
        ap_ifname8(t, name);
    }
    return t->len;
}

/**
 * Render /proc/net/softnet_stat as Linux 6.12's softnet_seq_show does
 * (net/core/net-procfs.c): a line for each processor online, of fifteen
 * eight-digit hex fields, the datagrams its loopback drains delivered, those
 * it dropped on a full backlog and its drains cut short at their budget,
 * then zeros where Linux keeps fields no longer counted and what RPS and the
 * flow limit count, the backlog's length, the processor's number, and the
 * backlog's length again in two parts, its input queue and its process
 * queue.
 */
static int procfs_gen_softnet(struct procfs_text *t)
{
    int c, f;

    for (c = 0; c < NR_CPUS; c++) {
        struct ip_softnet sn;
        uint32_t v[15];

        if (!cpu_table[c].online) {
            continue;
        }
        ip_loop_softnet(c, &sn);
        for (f = 0; f < 15; f++) {
            v[f] = 0;
        }
        v[0] = sn.processed;
        v[1] = sn.dropped;
        v[2] = sn.squeezed;
        v[11] = sn.input + sn.process;
        v[12] = (uint32_t)c;
        v[13] = sn.input;
        v[14] = sn.process;
        for (f = 0; f < 15; f++) {
            ap_xlow(t, v[f], 8);
            ap_ch(t, f < 14 ? ' ' : '\n');
        }
    }
    return t->nomem ? -1 : t->len;
}

/** Copy the name and the counts of the caller's radio `n`, from 0, in one
 * section of RCU, which the radio's end waits for: 1, or 0 past the last. */
static int net_radio_at(unsigned n, char name[NETDEV_NAME_SIZE], struct wlan_counters *c)
{
    struct wlan *wlan;

    rcu_read_lock();
    wlan = net_ns_seen() ? wlan_at(n) : 0;
    if (wlan) {
        netdev_name_copy(&wlan->netdev, name);
        wlan_get_counters(wlan, c);
    }
    rcu_read_unlock();
    return wlan != 0;
}

/** Render Linux's wireless statistics, with signed dBm signal and noise. */
static int procfs_gen_wireless(struct procfs_text *t)
{
    char name[NETDEV_NAME_SIZE];
    struct wlan_counters c;
    unsigned i;

    ap_str(t, "Inter-| sta-|   Quality        |   Discarded packets               | Missed | WE\n"
              " face | tus | link level noise |  nwid  crypt   frag  retry   misc | beacon | 22\n");
    for (i = 0; net_radio_at(i, name, &c); ++i) {
        ap_str(t, name);
        ap_str(t, ": 0000 ");
        ap_u32(t, c.quality);
        ap_str(t, ". ");
        ap_int(t, c.signal / 100);
        ap_str(t, ". ");
        ap_int(t, c.noise / 100);
        ap_str(t, ". 0 ");
        ap_u32(t, c.rx_decrypt_errors);
        ap_ch(t, ' ');
        ap_u32(t, c.rx_fragments);
        ap_ch(t, ' ');
        ap_u32(t, c.tx_retries);
        ap_ch(t, ' ');
        ap_u32(t, c.rx_dropped);
        ap_ch(t, ' ');
        ap_u32(t, c.missed_beacons);
        ap_ch(t, '\n');
    }
    return t->nomem ? -1 : t->len;
}

/** Render the /proc/net file of origin `origin`, one with a name from
 * `synth_net_name`: those `synth_net_file` gives and the two files of
 * /proc/net/stat. */
static int procfs_gen_net(struct procfs_text *t, int origin)
{
    switch (origin) {
    case SYNTH_PROC_NETWIRELESS:
        return procfs_gen_wireless(t);
    case SYNTH_PROC_NETSOFTNET:
        return procfs_gen_softnet(t);
    case SYNTH_PROC_NETPACKET:
        return procfs_gen_netpacket(t);
    case SYNTH_PROC_NETSNMP6:
        return procfs_gen_netsnmp6(t);
    case SYNTH_PROC_NETIFINET6:
        return procfs_gen_netifinet6(t);
    case SYNTH_PROC_NETIPV6RT:
        return procfs_gen_netipv6route(t);
    case SYNTH_PROC_NETSTAT_RT:
    case SYNTH_PROC_NETSTAT_ARP:
        return procfs_gen_netstat(t, origin);
    case SYNTH_PROC_NETUDP:
        return procfs_gen_netdgram(t, AF_INET, SOCK_DGRAM);
    case SYNTH_PROC_NETRAW:
        return procfs_gen_netdgram(t, AF_INET, SOCK_RAW);
    case SYNTH_PROC_NETTCP6:
        return procfs_gen_nettcp(t, AF_INET6);
    case SYNTH_PROC_NETUDP6:
        return procfs_gen_netdgram(t, AF_INET6, SOCK_DGRAM);
    case SYNTH_PROC_NETRAW6:
        return procfs_gen_netdgram(t, AF_INET6, SOCK_RAW);
    case SYNTH_PROC_NETUNIX:
        return procfs_gen_netunix(t);
    case SYNTH_PROC_NETSOCKSTAT:
        return procfs_gen_netsockstat(t);
    case SYNTH_PROC_NETNETSTAT:
        return procfs_gen_netnetstat(t);
    default:
        return procfs_gen_netsnmp(t);
    }
}

/* The files of /sys: the uevents of the PCI and USB devices, and the
 * attributes of the interfaces, the disk nodes, the clock, the processors
 * and the memory. */

int procfs_fd_is_sys(struct fd_entry *e)
{
    const struct procfs_file *pf = e ? (const struct procfs_file *)e->priv : 0;

    return pf && pf->origin_file == SYNTH_SYS_UEVENT;
}

int procfs_fd_stat_unlocked(const struct fd_entry *e)
{
    const struct procfs_file *pf = (const struct procfs_file *)e->priv;

    return e->type == FD_TYPE_PROC && pf;
}

uint32_t sysfs_ino(int node, int key, int file)
{
    if (node == SYSFS_REG) {
        return SYSFS_INO_REG + ((uint32_t)key & (SYSFS_NODES_MAX - 1u));
    }
    if (node >= SYSFS_WLAN_PHY && node <= SYSFS_WLAN_DRIVER)
        return 0x07000000u | ((uint32_t)(node - SYSFS_WLAN_PHY) << 20) | ((uint32_t)key << 8) |
               (uint32_t)file;
    if (SYSFS_IS_BLOCK(node)) {
        return SYSFS_INO_BLOCK | (uint32_t)(node - SYSFS_BLOCK) << 20 |
               ((uint32_t)key & 0xFFFu) << 8 | (uint32_t)file;
    }
    if (node == SYSFS_NET_IF || node == SYSFS_NET_STATS) {
        return SYSFS_INO_NET | (node == SYSFS_NET_STATS ? 0x800000u : 0u) |
               ((uint32_t)key & 0xFFFFu) << 8 | (uint32_t)file;
    }
    if (node == SYSFS_CPUN) {
        return SYSFS_INO_CPU | ((uint32_t)key & 0xFFFFu) << 8 | ((uint32_t)file & 0x7Fu);
    }
    if (node == SYSFS_CPU_TOPOLOGY) {
        return SYSFS_INO_CPU | ((uint32_t)key & 0xFFFFu) << 8 | 0x80u | ((uint32_t)file & 0x7Fu);
    }
    if (node == SYSFS_CPU_CACHE || node == SYSFS_CPU_CACHE_INDEX) {
        return SYSFS_INO_CACHE | (node == SYSFS_CPU_CACHE_INDEX ? 0x800000u : 0u) |
               ((uint32_t)key & 0x7FFFu) << 8 | ((uint32_t)file & 0xFFu);
    }
    if (node == SYSFS_BACKLIGHT) {
        return SYSFS_INO_BACKLIGHT | ((uint32_t)key & 0xFFFFu) << 8 | ((uint32_t)file & 0xFFu);
    }
    if (node == SYSFS_RFKILL) {
        return SYSFS_INO_RFKILL | ((uint32_t)key & 0xFFFFu) << 8 | ((uint32_t)file & 0xFFu);
    }
    if (node == SYSFS_PCI_DEVICE && file == 2) {
        return SYSFS_INO_PCI_LINK + (uint32_t)key;
    }
    if (node == SYSFS_PCI_DEVICE) {
        return SYSFS_INO_PCI + ((uint32_t)key << 8) + ((uint32_t)file & 0xFFu);
    }
    if (node == SYSFS_USB_DEVICE && file == 2) {
        return SYSFS_INO_FILE | (uint32_t)key;
    }
    if (node == SYSFS_USB_DEVICE) {
        return SYSFS_INO_USB | (file ? SYSFS_INO_FILE : 0u) | (uint32_t)key;
    }
    return SYSFS_INO_FIXED + (uint32_t)node + ((uint32_t)file << 8);
}

int sysfs_usb_key(const struct usb_sys_row *r)
{
    int key, k;

    if (r->bus < 1 || r->bus > 4 || r->depth < 1 || r->depth > 6 || r->ports[0] > 255) {
        return -1;
    }
    key = (r->bus - 1) << 28 | r->ports[0] << 20;
    for (k = 1; k < r->depth; k++) {
        if (r->ports[k] > 15) {
            return -1;
        }
        key |= r->ports[k] << (4 * (5 - k));
    }
    return key;
}

/*
 * The table of the disks is the big lock's. What /sys asks of it, by a name or
 * a key, takes that lock for the question, so that a walk, a stat or a listing
 * of /sys holds it for the names of the disks alone. A disk may go between two
 * questions, and the second then finds none; who needs both to be of one disk
 * holds the lock over them, as the classification of a path does
 * (`synth_classify_sys_disk`). A row of a USB device is copied under the
 * device's own mutex (`usb_core_row`), and the controllers are found once, at
 * boot.
 */

int sysfs_usb_pci_key(int key)
{
    return xhci_pci_address((key >> 28) & 3);
}

/** The entry of the USB device `key` in the USB stack's table, with its row
 * in `*r`, or -1 when the device is not there. */
static int sysfs_usb_find(int key, struct usb_sys_row *r)
{
    int i;

    for (i = 0; i < USB_MAX_DEVICES; i++) {
        if (usb_core_row(i, r) == 0 && sysfs_usb_key(r) == key) {
            return i;
        }
    }
    return -1;
}

/** Whether the PCI function `key` is one of the machine's, which the list of
 * them says (pci.h). */
static int sysfs_pci_real(int key)
{
    struct pci_identity id;

    return pci_identity(key, &id);
}

/** Whether the function `key` is the one the firmware's display ran on: the
 * first VGA function in bus order that decodes memory and I/O, as Linux's VGA
 * arbiter takes it. The first that is found stays the answer, as Linux's
 * default device does, whatever its driver does to the decoding later. */
static int sysfs_pci_boot_vga(int key)
{
    static int found = -1;
    struct pci_identity id;
    int n, k;

    for (n = 0; found < 0 && (k = pci_nth_key(n)) >= 0; n++) {
        if (pci_identity(k, &id) && (id.class >> 8) == 0x0300u &&
            (pci_read_config16((uint8_t)(k >> 8), (uint8_t)((k >> 3) & 31), (uint8_t)(k & 7),
                               0x04) &
             3u) == 3u) {
            found = k;
        }
    }
    return found == key;
}

/** Whether the PCI function `key` is there: a real one, or one a driver
 * reports (`sysfs_pci_virtual`). */
static int sysfs_pci_present(int key)
{
    return sysfs_pci_real(key) || sysfs_pci_virtual(key, NULL);
}

/**
 * The identity of the PCI function `key` into `*id`: the one a driver
 * reports for it (`sysfs_pci_virtual`), or else the list's (`pci_identity`).
 * boot_vga is 1 for the function `sysfs_pci_boot_vga` finds. 0, or -ENOENT
 * for a function that is not there.
 */
static int sysfs_pci_ident(int key, struct sysfs_pci_ident *id)
{
    struct pci_identity p;

    if (sysfs_pci_virtual(key, id)) {
        return 0;
    }
    if (!pci_identity(key, &p)) {
        return -ENOENT;
    }
    id->vendor = p.vendor;
    id->device = p.device;
    id->subsystem_vendor = p.subsystem_vendor;
    id->subsystem_device = p.subsystem_device;
    id->class = p.class;
    id->revision = p.revision;
    id->boot_vga = (p.class >> 8) == 0x0300u && sysfs_pci_boot_vga(key);
    return 0;
}

int sysfs_pci_is_vga(int key)
{
    struct sysfs_pci_ident id;

    return sysfs_pci_ident(key, &id) == 0 && (id.class >> 8) == 0x0300u;
}

/** The length of BAR `bar` of the function `key`, 0 for none, with whether it
 * is prefetchable memory in `*prefetch` (`pci_resource_size`). */
static uint64_t pci_bar_of(int key, int bar, int *prefetch)
{
    if (bar < 0 || bar >= SYSFS_PCI_BARS || !sysfs_pci_real(key)) {
        return 0;
    }
    return pci_resource_size((uint8_t)(key >> 8), (uint8_t)((key >> 3) & 31), (uint8_t)(key & 7),
                             bar, prefetch);
}

uint64_t sysfs_pci_bar_size(int key, int bar)
{
    int prefetch;

    return pci_bar_of(key, bar, &prefetch);
}

int sysfs_pci_attr_present(int key, int attr)
{
    int bar, prefetch;

    if (attr == SYSFS_PCI_BOOT_VGA) {
        return sysfs_pci_is_vga(key);
    }
    if (attr >= SYSFS_PCI_RESOURCE0 && attr < SYSFS_PCI_ATTRS) {
        bar = (attr - SYSFS_PCI_RESOURCE0) % SYSFS_PCI_BARS;
        if (pci_bar_of(key, bar, &prefetch) == 0) {
            return 0;
        }
        return attr < SYSFS_PCI_RESOURCE0_WC || (prefetch && arch_pte_wc() != PTE_NOCACHE);
    }
    return 1;
}

int sysfs_device_key(int node, int n)
{
    struct usb_sys_row r;
    int i, key, seen = 0;

    if (node == SYSFS_PCI_DEVICE) {
        key = pci_nth_key(n);
        if (key >= 0) {
            return key;
        }
        for (i = 0; pci_nth_key(i) >= 0; i++) {
        }
        n -= i;
        for (i = 0; (key = sysfs_pci_virtual_nth(i)) >= 0; i++) {
            if (!sysfs_pci_real(key) && n-- == 0) {
                return key;
            }
        }
        return -1;
    }
    if (node == SYSFS_CPUN) {
        for (i = 0; i < NR_CPUS; i++) {
            if (cpu_table[i].online && seen++ == n) {
                return i;
            }
        }
        return -1;
    }
    for (i = 0; i < USB_MAX_DEVICES; i++) {
        if (usb_core_row(i, &r) == 0 && (key = sysfs_usb_key(&r)) >= 0 && seen++ == n) {
            return key;
        }
    }
    return -1;
}

int sysfs_block_find(const char *name, int len, int disk)
{
    struct devfs_disk_row row;
    int i, k, got, found = -1;

    bkl_enter();
    for (i = 0; found < 0 && (got = devfs_disk_row(i, &row)) >= 0; i++) {
        if (got == 0 || (disk < 0 ? row.partno != 0 : row.partno == 0 || row.whole != disk)) {
            continue;
        }
        for (k = 0; k < len && row.name[k] == name[k]; k++) {
        }
        if (k == len && row.name[k] == '\0') {
            found = i;
        }
    }
    bkl_exit();
    return found;
}

int sysfs_block_devno(const char *name, int len)
{
    struct devfs_disk_row row;
    uint32_t major = 0, minor = 0, *at = &major;
    int i, got, found = -1;

    for (i = 0; i < len; i++) {
        if (name[i] == ':' && at == &major && i > 0) {
            at = &minor;
        } else if (name[i] >= '0' && name[i] <= '9' && *at < 100000u) {
            *at = *at * 10u + (uint32_t)(name[i] - '0');
        } else {
            return -1;
        }
    }
    if (at != &minor) {
        return -1;
    }
    bkl_enter();
    for (i = 0; found < 0 && (got = devfs_disk_row(i, &row)) >= 0; i++) {
        if (got == 1 && row.major == major && row.minor == minor) {
            found = i;
        }
    }
    bkl_exit();
    return found;
}

void sysfs_block_name(int key, char *out, int cap)
{
    struct devfs_disk_row row;
    int k;

    bkl_enter();
    for (k = 0; devfs_disk_row(key, &row) == 1 && row.name[k] && k < cap - 1; k++) {
        out[k] = row.name[k];
    }
    bkl_exit();
    if (cap > 0) {
        out[k] = '\0';
    }
}

int sysfs_block_whole(int key)
{
    struct devfs_disk_row row;
    int whole;

    bkl_enter();
    whole = devfs_disk_row(key, &row) == 1 ? row.whole : -1;
    bkl_exit();
    return whole;
}

/** `sysfs_block_loop` under the big lock. */
static int block_loop_of(int key)
{
    struct devfs_disk_row row;
    const char *p;
    int index = 0, autoclear;

    if (devfs_disk_row(key, &row) != 1 || row.partno || row.name[0] != 'l' || row.name[1] != 'o' ||
        row.name[2] != 'o' || row.name[3] != 'p' || !row.name[4]) {
        return -1;
    }
    for (p = row.name + 4; *p >= '0' && *p <= '9' && index < 1000; p++) {
        index = index * 10 + (*p - '0');
    }
    return !*p && loop_backing(index, &autoclear) ? index : -1;
}

int sysfs_block_loop(int key)
{
    int index;

    bkl_enter();
    index = block_loop_of(key);
    bkl_exit();
    return index;
}

/** Whether the strings `a` and `b` are the same. */
static int same_word(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/** Append the attribute `name` of a bound loop device's `loop` directory:
 * the backing file's path, its autoclear flag, and 0 for the offset, the
 * size limit, partition scanning and direct I/O, which this driver does not
 * have. */
static void ap_loopattr(struct procfs_text *t, int key, const char *name)
{
    int autoclear = 0;
    const char *path = loop_backing(sysfs_block_loop(key), &autoclear);

    if (same_word(name, "backing_file")) {
        ap_str(t, path ? path : "");
    } else {
        ap_u32(t, same_word(name, "autoclear") ? (uint32_t)autoclear : 0u);
    }
}

/**
 * Render the attribute `attr` of the /sys directory `node` of the disk node
 * `key`, as Linux's files of the same names give it for lsblk and the
 * programs like it: a disk's or a partition's numbers, size in 512-byte
 * sectors, first sector and number, a disk's range of minor numbers and
 * whether it is a removable stick, its uevent; its queue's sizes, a transfer
 * of at most 128 KiB, the discard its device takes, in 512-byte pieces, and
 * no scheduler; its device's model,
 * serial number and vendor, "USB" or "ATA"; and a loop device's `loop`
 * attributes (`ap_loopattr`). Another attribute of a disk, a partition or
 * a queue is 0, and a device's revision is empty. -ENOENT for no such
 * attribute or disk node.
 */
static int procfs_gen_blockattr(struct procfs_text *t, int node, int key, int attr)
{
    const char *name = sysfs_attr(node, attr);
    struct devfs_disk_row row;

    if (!name || devfs_disk_row(key, &row) != 1) {
        return -ENOENT;
    }
    if (same_word(name, "dev")) {
        ap_u32(t, row.major);
        ap_ch(t, ':');
        ap_u32(t, row.minor);
    } else if (same_word(name, "size")) {
        ap_u64(t, row.sectors);
    } else if (same_word(name, "start")) {
        ap_u64(t, row.start);
    } else if (same_word(name, "partition")) {
        ap_u32(t, (uint32_t)row.partno);
    } else if (same_word(name, "removable")) {
        ap_u32(t, (uint32_t)row.removable);
    } else if (same_word(name, "uevent")) {
        ap_str(t, "MAJOR=");
        ap_u32(t, row.major);
        ap_str(t, "\nMINOR=");
        ap_u32(t, row.minor);
        ap_str(t, "\nDEVNAME=");
        ap_str(t, row.name);
        ap_str(t, row.partno ? "\nDEVTYPE=partition\nPARTN=" : "\nDEVTYPE=disk");
        if (row.partno) {
            ap_u32(t, (uint32_t)row.partno);
        }
    } else if (node == SYSFS_BLOCK_DEV) {
        ap_str(t, same_word(name, "model")    ? row.model
                  : same_word(name, "serial") ? row.serial
                  : same_word(name, "vendor") ? (row.removable ? "USB" : "ATA")
                                              : "");
    } else if (node == SYSFS_BLOCK_LOOP) {
        ap_loopattr(t, key, name);
    } else if (same_word(name, "discard_max_bytes")) {
        ap_u64(t, row.discard_bytes);
    } else if (same_word(name, "discard_granularity")) {
        ap_u32(t, row.discard_bytes != 0 ? (uint32_t)BLOCK_SECTOR_SIZE : 0u);
    } else {
        static const char *const fixed[][2] = {{"range", "16"},
                                               {"ext_range", "256"},
                                               {"capability", "50"},
                                               {"scheduler", "[none]"},
                                               {"zoned", "none"},
                                               {"max_sectors_kb", "128"},
                                               {"nr_requests", "4"},
                                               {"read_ahead_kb", "128"},
                                               {"rotational", "1"},
                                               {"hw_sector_size", "512"},
                                               {"logical_block_size", "512"},
                                               {"physical_block_size", "512"},
                                               {"minimum_io_size", "512"}};
        int i;
        const char *text = "0";

        for (i = 0; i < (int)(sizeof(fixed) / sizeof(fixed[0])); i++) {
            if (same_word(name, fixed[i][0])) {
                text = fixed[i][1];
            }
        }
        ap_str(t, text);
    }
    ap_ch(t, '\n');
    return t->nomem ? -1 : t->len;
}

int sysfs_net_index(const char *name, int len)
{
    uint32_t flags = net_enter();
    const struct netdev *nd;
    int i, k, index = -1;

    for (i = 0; index < 0 && (nd = netdev_seen_at(i)) != NULL; i++) {
        for (k = 0; k < len && k < NETDEV_NAME_SIZE && nd->name[k] == name[k]; k++) {
        }
        if (k == len && (k == NETDEV_NAME_SIZE || nd->name[k] == '\0')) {
            index = nd->index;
        }
    }
    net_unlock(flags);
    return index;
}

void sysfs_net_name(int index, char *out, int cap)
{
    char name[NETDEV_NAME_SIZE];
    int k;

    net_name_of(index, name);
    for (k = 0; k < cap - 1 && k < NETDEV_NAME_SIZE && name[k] != '\0'; k++) {
        out[k] = name[k];
    }
    if (cap > 0) {
        out[k] = '\0';
    }
}

int sysfs_net_slot(int slot, char *name)
{
    uint32_t flags = net_enter();
    const struct netdev *nd;
    int i, index;

    for (i = 0; (nd = netdev_seen_at(i)) != NULL && netdev_slot(nd) != slot; i++) {
    }
    index = nd ? nd->index : -1;
    if (name) {
        name[0] = '\0';
        if (nd) {
            k_memcpy(name, nd->name, NETDEV_NAME_SIZE);
        }
    }
    net_unlock(flags);
    return index;
}

int sysfs_net_pci_key(int index)
{
    uint32_t flags = net_enter();
    const struct netdev *nd = netdev_seen_by_index(index);
    int key = nd ? nd->pci_key : -1;

    net_unlock(flags);
    return key;
}

/** Return the radio number of a visible interface, or -1. */
int sysfs_net_wiphy(int index)
{
    const struct wlan *wlan;
    uint32_t flags;
    int radio;

    rcu_read_lock();
    flags = net_enter();
    wlan = wlan_from_netdev(netdev_seen_by_index(index));
    net_unlock(flags);
    radio = wlan ? (int)wlan->radio->index : -1;
    rcu_read_unlock();
    return radio;
}

/** Return a visible radio's static driver name, or NULL. */
const char *sysfs_wlan_driver(int index)
{
    const struct wlan *wlan;
    const char *name;

    rcu_read_lock();
    wlan = net_ns_seen() ? wlan_by_index((unsigned)index) : 0;
    name = wlan ? wlan->radio->name : 0;
    rcu_read_unlock();
    return name;
}

/** Whether the disk node `key` is there and is one the directory `node` of
 * /sys is of: a partition for a partition's, a loop device with a file for a
 * `loop`. */
static int sysfs_block_exists(int node, int key)
{
    struct devfs_disk_row row;
    int there;

    bkl_enter();
    there = devfs_disk_row(key, &row) == 1 && (node == SYSFS_BLOCK_PART) == (row.partno != 0) &&
            (node != SYSFS_BLOCK_LOOP || block_loop_of(key) >= 0);
    bkl_exit();
    return there;
}

/** Whether the interface of index `index` is there. */
static int sysfs_net_exists(int index)
{
    uint32_t flags = net_enter();
    int there = netdev_seen_by_index(index) != NULL;

    net_unlock(flags);
    return there;
}

int sysfs_device_exists(int node, int key)
{
    struct usb_sys_row r;

    if (node >= SYSFS_WLAN_PHY && node <= SYSFS_WLAN_DRIVER)
        return sysfs_wlan_driver(key) != 0;
    if (SYSFS_IS_BLOCK(node)) {
        return sysfs_block_exists(node, key);
    }
    if (node == SYSFS_NET_IF || node == SYSFS_NET_STATS) {
        return sysfs_net_exists(key);
    }
    if (node == SYSFS_CPUN || node == SYSFS_CPU_TOPOLOGY) {
        return key >= 0 && key < NR_CPUS && cpu_table[key].online;
    }
    if (node == SYSFS_CPU_CACHE || node == SYSFS_CPU_CACHE_INDEX) {
        struct cpu_cache cache;
        int cpu = node == SYSFS_CPU_CACHE ? key : key >> 4;

        return cpu >= 0 && cpu < NR_CPUS && cpu_table[cpu].online &&
               cpuinfo_cache(cpu, node == SYSFS_CPU_CACHE ? 0 : key & 15, &cache);
    }
    if (node == SYSFS_BACKLIGHT) {
        return key >= 0 && key < backlight_count();
    }
    if (node == SYSFS_RFKILL) {
        return rfkill_present(key);
    }
    if (node == SYSFS_REG) {
        return sysfs_node_kind(key) != 0;
    }
    return node == SYSFS_PCI_DEVICE ? sysfs_pci_present(key) : sysfs_usb_find(key, &r) >= 0;
}

int sysfs_attr_present(int node, int attr)
{
    return node != SYSFS_DMI_ID || attr == SYSFS_DMI_MODALIAS || dmi_field(attr) != 0;
}

/**
 * Render the attribute `attr` of the cache directory `key`, processor
 * `key >> 4`'s cache `key & 15`, in the order `sysfs_attr` lists them, as
 * Linux's cacheinfo shows them: numbers, the sharing processors as a list
 * and a mask, the size in KB with a K, and the type by name. -ENOENT for a
 * cache or processor that is not there.
 */
static int procfs_gen_cache(struct procfs_text *t, int key, int attr)
{
    static const char *const types[] = {"", "Data", "Instruction", "Unified"};
    struct cpu_cache c;
    int cpu = key >> 4;

    if (cpu < 0 || cpu >= NR_CPUS || !cpu_table[cpu].online || !cpuinfo_cache(cpu, key & 15, &c) ||
        !sysfs_attr(SYSFS_CPU_CACHE_INDEX, attr)) {
        return -ENOENT;
    }
    if (attr == 5) {
        ap_cpu_set(t, c.shared);
    } else if (attr == 6) {
        ap_cpu_mask(t, c.shared);
    } else if (attr == 7) {
        ap_u64(t, (uint64_t)c.sets * c.line * c.partitions * c.ways >> 10);
        ap_ch(t, 'K');
    } else if (attr == 8) {
        ap_str(t, types[c.type & 3u]);
    } else {
        ap_u32(t, attr == 0   ? c.line
                  : attr == 1 ? c.id
                  : attr == 2 ? c.level
                  : attr == 3 ? c.sets
                  : attr == 4 ? c.partitions
                              : c.ways);
    }
    ap_ch(t, '\n');
    return t->len;
}

/**
 * Render /sys/class/dmi/id/modalias as Linux's dmi-id.c makes it: "dmi",
 * then for each field the table holds its prefix and its text with the
 * spaces, the colons and the bytes past ASCII taken out, each after a
 * colon, and a colon at the end.
 */
static void procfs_gen_modalias(struct procfs_text *t)
{
    static const struct {
        const char *prefix;
        int field;
    } fields[] = {
        {"bvn", DMI_BIOS_VENDOR}, {"bvr", DMI_BIOS_VERSION},        {"bd", DMI_BIOS_DATE},
        {"br", DMI_BIOS_RELEASE}, {"efr", DMI_EC_FIRMWARE_RELEASE}, {"svn", DMI_SYS_VENDOR},
        {"pn", DMI_PRODUCT_NAME}, {"pvr", DMI_PRODUCT_VERSION},     {"rvn", DMI_BOARD_VENDOR},
        {"rn", DMI_BOARD_NAME},   {"rvr", DMI_BOARD_VERSION},       {"cvn", DMI_CHASSIS_VENDOR},
        {"ct", DMI_CHASSIS_TYPE}, {"cvr", DMI_CHASSIS_VERSION},     {"sku", DMI_PRODUCT_SKU}};
    const char *v;
    int i, j;

    ap_str(t, "dmi");
    for (i = 0; i < (int)(sizeof(fields) / sizeof(fields[0])); i++) {
        if ((v = dmi_field(fields[i].field)) == 0) {
            continue;
        }
        ap_ch(t, ':');
        ap_str(t, fields[i].prefix);
        for (j = 0; v[j] != '\0'; j++) {
            if (v[j] > ' ' && v[j] < 127 && v[j] != ':') {
                ap_ch(t, v[j]);
            }
        }
    }
    ap_str(t, ":\n");
}

/**
 * Render the attribute `attr` of the NUMA node directories, the clock
 * source's or the DMI fields', `node` among SYSFS_NODE to SYSFS_DMI_ID: one
 * node, 0, which has every processor started and all the memory, at
 * distance 10 from itself; the clock sources Linux would name with a space
 * after each, and the one in use; and a DMI field's text. -ENOENT for a
 * field the firmware's table does not hold.
 */
static int procfs_gen_system(struct procfs_text *t, int node, int attr)
{
    const char *v;
    int i;

    if (node == SYSFS_NODE) {
        ap_str(t, "0\n");
    } else if (node == SYSFS_NODE0) {
        if (attr == 0) {
            ap_cpu_set(t, cpu_online_bits());
        } else if (attr == 1) {
            ap_cpu_mask(t, cpu_online_bits());
        } else {
            ap_str(t, "10");
        }
        ap_ch(t, '\n');
    } else if (node == SYSFS_CLOCKSOURCE0 && attr == 0) {
        for (i = 0; (v = timer_clocksource(i)) != 0; i++) {
            ap_str(t, v);
            ap_ch(t, ' ');
        }
        ap_ch(t, '\n');
    } else if (node == SYSFS_CLOCKSOURCE0) {
        ap_str(t, timer_clocksource(-1));
        ap_ch(t, '\n');
    } else if (attr == SYSFS_DMI_MODALIAS) {
        procfs_gen_modalias(t);
    } else if ((v = dmi_field(attr)) != 0) {
        ap_str(t, v);
        ap_ch(t, '\n');
    } else {
        return -ENOENT;
    }
    return t->len;
}

/** Append `v`, 0 to 99, as two decimal digits. */
static void ap_two(struct procfs_text *t, int32_t v)
{
    ap_ch(t, (char)('0' + v / 10 % 10));
    ap_ch(t, (char)('0' + v % 10));
}

/** Append `v` in hexadecimal, lowercase and without leading zeros, as
 * Linux's `%x` writes it. */
static void ap_hex_lower(struct procfs_text *t, uint32_t v)
{
    static const char digits[] = "0123456789abcdef";
    int shift = 28;

    while (shift > 0 && (v >> shift) == 0) {
        shift -= 4;
    }
    for (; shift >= 0; shift -= 4) {
        ap_ch(t, digits[(v >> shift) & 15u]);
    }
}

/* The policy words of /sys/kernel/mm/transparent_hugepage's `enabled`,
 * `defrag` and `shmem_enabled`, in Linux 6.12's order (huge_memory.c and
 * shmem.c). */
static const char *const thp_enabled_words[] = {"always", "madvise", "never", 0};
static const char *const thp_defrag_words[] = {"always",  "defer", "defer+madvise",
                                               "madvise", "never", 0};
static const char *const thp_shmem_words[] = {"always", "never", "within_size", "advise", "deny",
                                              "force",  0};

/* The order shmem_enabled_show lists its words in, as indexes above. */
static const int thp_shmem_order[] = {0, 2, 3, 1, 4, 5};

/** Append the word `words[i]` of each `order[k]`, the chosen one in
 * brackets, separated by spaces and ended by a newline. */
static void ap_choice(struct procfs_text *t, const char *const *words, const int *order, int n,
                      int chosen)
{
    int k;

    for (k = 0; k < n; k++) {
        int i = order ? order[k] : k;

        if (k > 0) {
            ap_ch(t, ' ');
        }
        if (i == chosen) {
            ap_ch(t, '[');
        }
        ap_str(t, words[i]);
        if (i == chosen) {
            ap_ch(t, ']');
        }
    }
    ap_ch(t, '\n');
}

/**
 * Render the attribute `attr` of /sys/kernel/mm/transparent_hugepage, in
 * `sysfs_system_attrs`' order: the policy words of `enabled` and `defrag`,
 * the flag `use_zero_page`, the page-directory mapping size, the words of
 * `shmem_enabled` and the flag `shrink_underused`, as Linux 6.12 writes
 * them. The length of the text.
 */
static int procfs_gen_thp(struct procfs_text *t, int attr)
{
    if (attr == 0) {
        ap_choice(t, thp_enabled_words, 0, 3, thp_policy.enabled);
    } else if (attr == 1) {
        ap_choice(t, thp_defrag_words, 0, 5, thp_policy.defrag);
    } else if (attr == 3) {
        /* PMD_SIZE: 2 MiB with 4-level paging, 4 MiB with i686's 2-level. */
#if ELF_CLASS == 2
        ap_u32(t, 2097152u);
#else
        ap_u32(t, 4194304u);
#endif
        ap_ch(t, '\n');
    } else if (attr == 4) {
        ap_choice(t, thp_shmem_words, thp_shmem_order, 6, thp_policy.shmem);
    } else {
        ap_ch(t, (attr == 2 ? thp_policy.zero_page : thp_policy.shrink_underused) ? '1' : '0');
        ap_ch(t, '\n');
    }
    return t->len;
}

/** Whether the string `s` is `word`, or, when `newline` is set, `word`
 * and one newline, as Linux's sysfs_streq compares them. */
static int thp_streq(const char *s, const char *word, int newline)
{
    while (*s != '\0' && *s == *word) {
        s++;
        word++;
    }
    return *word == '\0' && (*s == '\0' || (newline && *s == '\n' && s[1] == '\0'));
}

/** The index in `words` of the word `s` names as `thp_streq` compares it,
 * or -EINVAL. */
static int thp_word(const char *s, const char *const *words, int newline)
{
    int i;

    for (i = 0; words[i] != 0; i++) {
        if (thp_streq(s, words[i], newline)) {
            return i;
        }
    }
    return -EINVAL;
}

/** Whether the `n` decimal digits at `digits`, with no leading zero, name
 * a number above the one `max` spells. */
static int thp_over(const char *digits, int n, const char *max)
{
    int len = (int)k_strlen(max), i;

    if (n != len) {
        return n > len;
    }
    for (i = 0; i < n && digits[i] == max[i]; i++) {
    }
    return i < n && digits[i] > max[i];
}

/**
 * Parse `s` as Linux's kstrtoul in base 10: an optional `+`, decimal
 * digits and an optional newline. The value when it is 0 or 1; -ERANGE
 * when the digits pass 64 bits, which Linux's _kstrtoull finds before it
 * looks at what follows them, or when what is otherwise a number passes an
 * unsigned long; -EINVAL otherwise.
 */
static int thp_flag(const char *s)
{
    const char *digits;
    int n = 0;

    if (*s == '+') {
        s++;
    }
    while (*s == '0' && s[1] >= '0' && s[1] <= '9') {
        s++;
    }
    digits = s;
    while (s[n] >= '0' && s[n] <= '9') {
        n++;
    }
    if (thp_over(digits, n, "18446744073709551615")) {
        return -ERANGE;
    }
    if (n == 0 || !(s[n] == '\0' || (s[n] == '\n' && s[n + 1] == '\0'))) {
        return -EINVAL;
    }
#if ELF_CLASS != 2
    if (thp_over(digits, n, "4294967295")) {
        return -ERANGE;
    }
#endif
    return n == 1 && digits[0] <= '1' ? digits[0] - '0' : -EINVAL;
}

/** `text` as Linux's kstrtobool reads its first letters: 1 for y, t, 1 or
 * on, 0 for n, f, 0 or off, in either case, and -EINVAL otherwise. */
static int thp_bool(const char *text)
{
    char c = text[0] | 0x20, d = c == 'o' ? text[1] | 0x20 : 0;

    if (c == 'y' || c == 't' || text[0] == '1' || d == 'n') {
        return 1;
    }
    if (c == 'n' || c == 'f' || text[0] == '0' || d == 'f') {
        return 0;
    }
    return -EINVAL;
}

/** The index in `thp_shmem_words` of the `count` bytes of `text` as
 * Linux's shmem_enabled_store reads them: at most 15, a final newline
 * dropped, then one word exactly; -EINVAL otherwise. */
static int thp_shmem_word(char *text, uint32_t count)
{
    if (count + 1 > 16) {
        return -EINVAL;
    }
    if (count > 0 && text[count - 1] == '\n') {
        text[count - 1] = '\0';
    }
    return thp_word(text, thp_shmem_words, 0);
}

/** Whether the value `v` of the transparent_hugepage attribute `attr` is
 * one refused huge pages take no more (`thp_refuse`): anything but never
 * for `enabled` (0) and `defrag` (1), and anything but 0 for
 * `use_zero_page` (2). */
static int thp_store_refused(int attr, int v)
{
    if (!thp_refused()) {
        return 0;
    }
    switch (attr) {
    case 0:
        return v != THP_NEVER;
    case 1:
        return v != THP_DEFRAG_NEVER;
    case 2:
        return v != 0;
    default:
        return 0;
    }
}

/**
 * Take root's write of `count` bytes, `text`, NUL-terminated after them,
 * to the attribute `attr` of /sys/kernel/mm/transparent_hugepage, as
 * Linux 6.12's stores parse it: `enabled` and `defrag` a policy word with
 * at most one newline after it, `use_zero_page` 0 or 1 as kstrtoul reads
 * it (`thp_flag`), `shmem_enabled` as `thp_shmem_word` reads it, and
 * `shrink_underused` as `thp_bool` does. Once huge pages are refused
 * (`thp_refuse`), `enabled` and `defrag` take only never and `use_zero_page`
 * only 0. `count`, or -EINVAL or -ERANGE with nothing changed.
 */
static int32_t thp_store(int attr, char *text, uint32_t count)
{
    int *const flags[] = {&thp_policy.enabled,   &thp_policy.defrag,
                          &thp_policy.zero_page, 0,
                          &thp_policy.shmem,     &thp_policy.shrink_underused};
    int v;

    if (attr < 0 || attr > 5 || !flags[attr]) {
        return -EINVAL;
    }
    v = attr == 0   ? thp_word(text, thp_enabled_words, 1)
        : attr == 1 ? thp_word(text, thp_defrag_words, 1)
        : attr == 2 ? thp_flag(text)
        : attr == 4 ? thp_shmem_word(text, count)
                    : thp_bool(text);
    if (v < 0) {
        return v;
    }
    if (thp_store_refused(attr, v)) {
        return -EINVAL;
    }
    *flags[attr] = v;
    thp_policy_changed();
    return (int32_t)count;
}

/* The words of the khugepaged directory's files, in their order. */
static uint32_t *const khugepaged_words[] = {&thp_policy.alloc_sleep_ms,
                                             0,
                                             0,
                                             &thp_policy.max_ptes_none,
                                             &thp_policy.max_ptes_shared,
                                             &thp_policy.max_ptes_swap,
                                             0,
                                             &thp_policy.pages_to_scan,
                                             &thp_policy.scan_sleep_ms};

/**
 * Render the attribute `attr` of /sys/kernel/mm/transparent_hugepage/
 * khugepaged as Linux 6.12 writes it: each a decimal number and a newline,
 * `defrag` 0 or 1, and `full_scans` and `pages_collapsed` the counts since
 * the boot (thp.h). The length of the text.
 */
static int procfs_gen_khugepaged(struct procfs_text *t, int attr)
{
    ap_u32(t, attr == 1                      ? (uint32_t)thp_policy.scan_defrag
              : attr == SYSFS_KHP_FULL_SCANS ? thp_count(THP_FULL_SCANS)
              : attr == SYSFS_KHP_COLLAPSED  ? thp_count(THP_PAGES_COLLAPSED)
                                             : *khugepaged_words[attr]);
    ap_ch(t, '\n');
    return t->len;
}

/** Parse `s` as Linux's kstrtouint in base 10: an optional `+`, decimal
 * digits and an optional newline, at most 4294967295; 0 with the value in
 * `*v`, or -EINVAL. */
static int thp_uint(const char *s, uint32_t *v)
{
    const char *digits;
    uint32_t val = 0;
    int n = 0;

    if (*s == '+') {
        s++;
    }
    while (*s == '0' && s[1] >= '0' && s[1] <= '9') {
        s++;
    }
    digits = s;
    while (s[n] >= '0' && s[n] <= '9') {
        val = val * 10u + (uint32_t)(s[n] - '0');
        n++;
    }
    if (n == 0 || thp_over(digits, n, "4294967295") ||
        !(s[n] == '\0' || (s[n] == '\n' && s[n + 1] == '\0'))) {
        return -EINVAL;
    }
    *v = val;
    return 0;
}

/**
 * Take root's write of `count` bytes, `text`, NUL-terminated after them,
 * to the attribute `attr` of /sys/kernel/mm/transparent_hugepage/
 * khugepaged, as Linux 6.12's stores parse it: `defrag` 0 or 1 as
 * kstrtoul reads it (`thp_flag`); the sleeps and `pages_to_scan` a number
 * as kstrtouint reads it (`thp_uint`), `pages_to_scan` not 0; and the
 * three `max_ptes_` at most 511. Each wakes khugepaged. `count`, or
 * -EINVAL or -ERANGE with nothing changed.
 */
static int32_t khugepaged_store(int attr, char *text, uint32_t count)
{
    uint32_t v;
    int flag;

    if (attr == 1) {
        flag = thp_flag(text);
        if (flag < 0) {
            return flag;
        }
        thp_policy.scan_defrag = flag;
    } else if (attr < 0 || attr > 8 || !khugepaged_words[attr]) {
        return -EINVAL;
    } else {
        if (thp_uint(text, &v) != 0 ||
            (khugepaged_words[attr] == &thp_policy.pages_to_scan && v == 0) ||
            (attr >= 3 && attr <= 5 && v > 511u)) {
            return -EINVAL;
        }
        *khugepaged_words[attr] = v;
    }
    thp_policy_changed();
    return (int32_t)count;
}

/**
 * Render the attribute `attr` of /sys/class/rtc/rtc0, of its device's power
 * directory, of /sys/power, of /sys/devices/system/cpu or of
 * /sys/devices/system/memory and its block, `node`: the clock's date and
 * time in UTC and its seconds since 1970, its driver's name, that it set the
 * system's time at boot, and the wake alarm in seconds since 1970, nothing
 * when none is set, as Linux writes them; that the clock may wake the
 * machine; the one sleep state, suspend to idle, by its two names; the
 * highest processor number the kernel takes, NR_CPUS less one, and the
 * processors that may be, are and are online, which are the ones started,
 * as a list of ranges, with none offline; and the one memory block,
 * memory0, the size of all the memory the kernel manages, online and not
 * removable, which lsmem reads. -ENOENT for no such attribute, and -EIO
 * when the clock cannot be read.
 */
static int procfs_gen_sysattr(struct procfs_text *t, int node, int attr)
{
    rtc_time_t now;

    if (!sysfs_attr(node, attr)) {
        return -ENOENT;
    }
    if (node >= SYSFS_NODE && node <= SYSFS_DMI_ID) {
        return procfs_gen_system(t, node, attr);
    }
    if (node == SYSFS_THP) {
        return procfs_gen_thp(t, attr);
    }
    if (node == SYSFS_THP_KHUGEPAGED) {
        return procfs_gen_khugepaged(t, attr);
    }
    if (node == SYSFS_KERNEL) {
        ap_u32(t, sysfs_uevent_seqnum());
        ap_ch(t, '\n');
        return t->len;
    }
    if (node == SYSFS_CLASS_DRM) {
        /* Linux's drm_sysfs.c: the core's version and date. */
        ap_str(t, "drm 1.1.0 20060810\n");
        return t->len;
    }
    if (node == SYSFS_RTC_POWER) {
        ap_str(t, "enabled\n");
        return t->len;
    }
    if (node == SYSFS_POWER) {
        ap_str(t, attr == 0 ? "[s2idle]\n" : "freeze mem\n");
        return t->len;
    }
    if (node == SYSFS_CPU) {
        if (attr == 0) {
            ap_u32(t, NR_CPUS - 1);
        } else if (attr != 1) {
            ap_cpu_set(t, cpu_online_bits());
        }
        ap_ch(t, '\n');
        return t->len;
    }
    if (node == SYSFS_MEMORY) {
        ap_xlow(t, (unsigned long)frame_total_count(), 1);
        ap_str(t, "000\n"); /* a frame is 0x1000 bytes */
        return t->len;
    }
    if (node == SYSFS_MEMORY0) {
        static const char *const value[] = {"1\n", "00000000\n", "0\n", "online\n"};

        ap_str(t, value[attr]);
        return t->len;
    }
    if (attr == 2 || attr == 1) {
        ap_str(t, attr == 2 ? "rtc_cmos\n" : "1\n");
        return t->len;
    }
    if (attr == 5) {
        if (devfs_rtc_wakealarm() >= 0) {
            ap_u32(t, (uint32_t)devfs_rtc_wakealarm());
            ap_ch(t, '\n');
        }
        return t->len;
    }
    if (rtc_read_clock(&now) != 0) {
        return -EIO;
    }
    if (attr == 0) {
        ap_u32(t, (uint32_t)now.year);
        ap_ch(t, '-');
        ap_two(t, now.month);
        ap_ch(t, '-');
        ap_two(t, now.day);
    } else if (attr == 4) {
        ap_two(t, now.hour);
        ap_ch(t, ':');
        ap_two(t, now.minute);
        ap_ch(t, ':');
        ap_two(t, now.second);
    } else {
        ap_u32(t, (uint32_t)rtc_seconds_of(&now));
    }
    ap_ch(t, '\n');
    return t->len;
}

/** Append the hardware address `mac` as Linux's sysfs writes it, in
 * lowercase. */
static void ap_mac(struct procfs_text *t, const uint8_t *mac)
{
    static const char digits[] = "0123456789abcdef";
    int i;

    for (i = 0; i < 6; i++) {
        if (i) {
            ap_ch(t, ':');
        }
        ap_ch(t, digits[mac[i] >> 4]);
        ap_ch(t, digits[mac[i] & 15u]);
    }
}

/* What the files of /sys/class/net/IF say of an interface, copied in one
 * bracket (`netattr_copy`): the fields of `struct netdev` of the same names,
 * with its type and the length of its address. */
struct netattr {
    char name[NETDEV_NAME_SIZE];
    uint8_t mac[6];
    int index;
    int type;
    int addr_len;
    int loopback;
    int l3;
    int wlan;
    int up;
    int running;
    uint32_t mtu;
    /* Whether the driver can say what the link is, and what it said. */
    int known;
    struct netdev_link link;
};

/** Fill `*a` for the interface `nd`, which the caller holds. */
static void netattr_copy(struct netdev *nd, struct netattr *a)
{
    uint32_t flags;

    a->known = netdev_link(nd, &a->link);
    flags = net_enter();
    k_memcpy(a->name, nd->name, NETDEV_NAME_SIZE);
    k_memcpy(a->mac, nd->mac, sizeof(a->mac));
    a->index = nd->index;
    a->type = NETDEV_TYPE(nd);
    a->addr_len = NETDEV_ADDR_LEN(nd);
    a->loopback = nd->loopback;
    a->l3 = nd->l3;
    a->wlan = wlan_netdev_is(nd);
    a->up = nd->up;
    a->running = netdev_running(nd);
    a->mtu = nd->mtu;
    net_unlock(flags);
}

/** Append the station address `mac` of `a`, or nothing for an interface
 * whose address has no bytes, as Linux's sysfs_format_mac of `addr_len`. */
static void ap_lladdr(struct procfs_text *t, const struct netattr *a, const uint8_t *mac)
{
    if (a->addr_len) {
        ap_mac(t, mac);
    }
}

/** The text of /sys/class/net/IF/flags for `a`: Linux's `dev->flags` in
 * hex, those of its kind (`NETIF_KIND_FLAGS`) and IFF_UP. */
static const char *netattr_flags(const struct netattr *a)
{
    if (a->loopback) {
        return "0x9";
    }
    if (a->l3) {
        return a->up ? "0x1091" : "0x1090";
    }
    return a->up ? "0x1003" : "0x1002";
}

/** Append the file `attr` of /sys/class/net/IF/statistics for the interface
 * `nd`, which the caller holds. */
static void ap_netstat(struct procfs_text *t, const struct netdev *nd, int attr)
{
    struct netdev_counters c;
    struct netdev_stats n;
    uint64_t v[10];

    netdev_counters(nd, &c);
    netdev_stats_read(nd, &n);
    v[0] = c.tx_collisions;
    v[1] = c.rx_multicast;
    v[2] = n.rx_bytes;
    v[3] = n.rx_dropped;
    v[4] = n.rx_errors;
    v[5] = n.rx_packets;
    v[6] = n.tx_bytes;
    v[7] = n.tx_dropped;
    v[8] = c.tx_errors;
    v[9] = n.tx_packets;
    ap_u64(t, v[attr]);
}

/** Append the file `attr` of /sys/class/net/IF for the interface `a`. */
static void ap_netattr(struct procfs_text *t, const struct netattr *a, int attr)
{
    static const uint8_t broadcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    const struct netdev_link *link = &a->link;

    switch (attr) {
    case 0:
        ap_lladdr(t, a, a->mac);
        break;
    case 1:
        ap_u32(t, (uint32_t)a->addr_len);
        break;
    case 2:
        ap_lladdr(t, a, a->loopback ? a->mac : broadcast);
        break;
    case 3:
        ap_str(t, a->up && a->running ? "1" : "0");
        break;
    case 4:
        ap_str(t, "0x0");
        break;
    case 5:
        ap_str(t, !a->known || !a->up || link->full_duplex < 0 ? "unknown"
                  : link->full_duplex                          ? "full"
                                                               : "half");
        break;
    case 6:
        ap_str(t, netattr_flags(a));
        break;
    case 7:
    case 8:
        ap_u32(t, (uint32_t)a->index);
        break;
    case 9:
        ap_u32(t, a->mtu);
        break;
    case 10:
        ap_str(t, !a->up ? "down" : !a->known ? "unknown" : link->up ? "up" : "down");
        break;
    case 11:
        if (a->known && a->up && link->up && link->mbps != 0) {
            ap_u32(t, link->mbps);
        } else {
            ap_str(t, "-1");
        }
        break;
    case 12:
        ap_str(t, "1000");
        break;
    case 13:
        ap_u32(t, (uint32_t)a->type);
        break;
    default:
        if (a->wlan) {
            ap_str(t, "DEVTYPE=wlan\n");
        }
        ap_str(t, "INTERFACE=");
        ap_str(t, a->name);
        ap_str(t, "\nIFINDEX=");
        ap_u32(t, (uint32_t)a->index);
        break;
    }
}

/**
 * Render the attribute `attr` of /sys/class/net/IF, or of its `statistics`
 * when `node` is SYSFS_NET_STATS, of the interface `index`: what Linux's
 * files of the same names give. The link comes from the card where it can
 * say, and an interface down has no carrier, as on Linux; the MTU is the
 * Ethernet frame's, which the interface ioctls report too. `lo` has Linux's
 * loopback type, flags and MTU, and a broadcast address of zeros; an
 * interface of IP datagrams (`l3`) has the type none, Linux's tun flags and
 * an address and broadcast of no bytes. -ENOENT for no such interface or
 * attribute. The interface is held while its driver is asked.
 */
static int procfs_gen_netattr(struct procfs_text *t, int node, int index, int attr)
{
    struct netdev *nd = sysfs_attr(node, attr) ? netdev_index_get(index) : NULL;
    struct netattr a;

    if (!nd) {
        return -ENOENT;
    }
    if (node == SYSFS_NET_STATS) {
        ap_netstat(t, nd, attr);
        netdev_put(nd);
    } else {
        netattr_copy(nd, &a);
        netdev_put(nd);
        ap_netattr(t, &a, attr);
    }
    ap_ch(t, '\n');
    return t->len;
}

/** Append `v` in decimal with leading zeros to three digits, as `%03d`. */
static void ap_u32_3(struct procfs_text *t, uint32_t v)
{
    if (v < 100) {
        ap_ch(t, '0');
    }
    if (v < 10) {
        ap_ch(t, '0');
    }
    ap_u32(t, v);
}

/**
 * Render the uevent of the device `key` of `node`, the variables Linux
 * gives a device of that bus that the readers here use.
 *
 * A PCI function has its driver when one has it, its class, IDs and
 * subsystem IDs, its slot and its module alias. A USB device has its
 * product, the numbers of its bus and of itself, and its type last: `lsusb`
 * takes a uevent whose first line is the type for an interface's, and
 * Linux's first lines, the device node's numbers and name, are left out,
 * since no node of the device exists here. -ENOENT for a device that is not
 * there.
 */
static int procfs_gen_uevent(struct procfs_text *t, int node, int key)
{
    struct usb_sys_row r;
    struct sysfs_pci_ident id;
    char name[16];
    const char *drv, *owner;
    uint32_t cls, ids, sub;

    if (node == SYSFS_USB_DEVICE) {
        if (sysfs_usb_find(key, &r) < 0) {
            return -ENOENT;
        }
        ap_str(t, "PRODUCT=");
        ap_hex_lower(t, r.vendor);
        ap_ch(t, '/');
        ap_hex_lower(t, r.product);
        ap_ch(t, '/');
        ap_hex_lower(t, r.release);
        ap_str(t, "\nBUSNUM=");
        ap_u32_3(t, (uint32_t)r.bus);
        ap_str(t, "\nDEVNUM=");
        ap_u32_3(t, (uint32_t)r.devnum);
        ap_str(t, "\nDEVTYPE=usb_device\n");
        return t->len;
    }
    if (sysfs_pci_ident(key, &id) != 0) {
        return -ENOENT;
    }
    cls = id.class;
    ids = (uint32_t)id.vendor | (uint32_t)id.device << 16;
    sub = (uint32_t)id.subsystem_vendor | (uint32_t)id.subsystem_device << 16;
    synth_sys_device_name(SYSFS_PCI_DEVICE, key, name, sizeof(name));
    drv = sysfs_pci_driver(key);
    owner = pci_owner((uint8_t)(key >> 8), (uint8_t)key);
    if (!drv && owner && !same_word(owner, PCI_OWNER_KERNEL)) {
        drv = owner; /* vfio-pci, which shows itself bound */
    }
    if (drv) {
        ap_str(t, "DRIVER=");
        ap_str(t, drv);
        ap_ch(t, '\n');
    }
    ap_str(t, "PCI_CLASS=");
    ap_hex(t, cls, cls > 0xFFFFFu ? 6 : cls > 0xFFFFu ? 5 : 4);
    ap_str(t, "\nPCI_ID=");
    ap_hex(t, ids & 0xFFFFu, 4);
    ap_ch(t, ':');
    ap_hex(t, ids >> 16, 4);
    ap_str(t, "\nPCI_SUBSYS_ID=");
    ap_hex(t, sub & 0xFFFFu, 4);
    ap_ch(t, ':');
    ap_hex(t, sub >> 16, 4);
    ap_str(t, "\nPCI_SLOT_NAME=");
    ap_str(t, name);
    ap_str(t, "\nMODALIAS=pci:v");
    ap_hex(t, ids & 0xFFFFu, 8);
    ap_ch(t, 'd');
    ap_hex(t, ids >> 16, 8);
    ap_str(t, "sv");
    ap_hex(t, sub & 0xFFFFu, 8);
    ap_str(t, "sd");
    ap_hex(t, sub >> 16, 8);
    ap_str(t, "bc");
    ap_hex(t, cls >> 16, 2);
    ap_str(t, "sc");
    ap_hex(t, (cls >> 8) & 0xFFu, 2);
    ap_ch(t, 'i');
    ap_hex(t, cls & 0xFFu, 2);
    ap_ch(t, '\n');
    return t->len;
}

/** Append attribute `attr` of backlight `key` (display/backlight.h): its
 * length, or -ENODEV for a backlight that is gone. */
static int procfs_gen_backlight(struct procfs_text *t, int key, int attr)
{
    char text[32];
    int rc = backlight_show(key, attr, text, (int)sizeof(text));

    if (rc < 0) {
        return rc;
    }
    ap_str(t, text);
    return t->len;
}

/** Append attribute `attr` of radio switch `key` (rfkill.h): its length, or
 * -ENOENT for a switch that is gone. */
static int procfs_gen_rfkill(struct procfs_text *t, int key, int attr)
{
    char text[160];
    int len = rfkill_show(key, attr, text, (int)sizeof(text) - 1);

    if (len < 0) {
        return len;
    }
    text[len] = '\0';
    ap_str(t, text);
    return t->len;
}

/**
 * Render the attribute `attr` of processor `cpu`'s topology directory, in
 * the order `sysfs_attr` lists them: Linux's masks and lists of the
 * processors that share its core or package, and its ids. A cluster is a
 * core here and a die is a package, as on a processor whose cores keep
 * their own L2 and whose package has one die. -ENOENT for a processor not
 * started.
 */
static int procfs_gen_topology(struct procfs_text *t, int cpu, int attr)
{
    struct cpu_place place;
    uint64_t set;

    if (cpu < 0 || cpu >= NR_CPUS || !cpu_table[cpu].online ||
        !sysfs_attr(SYSFS_CPU_TOPOLOGY, attr)) {
        return -ENOENT;
    }
    cpuinfo_place(cpu, &place);
    if (attr == 2 || attr == 5) {
        ap_u32(t, place.core);
    } else if (attr == 10) {
        ap_u32(t, 0);
    } else if (attr == 13) {
        ap_u32(t, place.package);
    } else {
        /* Of each pair of mask and list, the list is the second. */
        static const signed char level[] = {CPUINFO_CORE,
                                            CPUINFO_CORE,
                                            -1,
                                            CPUINFO_CORE,
                                            CPUINFO_CORE,
                                            -1,
                                            CPUINFO_PACKAGE,
                                            CPUINFO_PACKAGE,
                                            CPUINFO_PACKAGE,
                                            CPUINFO_PACKAGE,
                                            -1,
                                            CPUINFO_PACKAGE,
                                            CPUINFO_PACKAGE,
                                            -1,
                                            CPUINFO_CORE,
                                            CPUINFO_CORE};
        static const char list[] = {0, 1, 0, 0, 1, 0, 0, 1, 0, 1, 0, 0, 1, 0, 0, 1};

        set = cpuinfo_siblings(cpu, level[attr]);
        if (list[attr]) {
            ap_cpu_set(t, set);
        } else {
            ap_cpu_mask(t, set);
        }
    }
    ap_ch(t, '\n');
    return t->len;
}

/** Render the attributes of a registered radio, with Linux's spelling, from a
 * copy of what the radio holds, since an append may sleep. */
static int procfs_gen_phy(struct procfs_text *t, int key, int attr)
{
    const struct wlan *wlan;
    const char *name = 0;
    uint8_t mac[6];

    rcu_read_lock();
    wlan = net_ns_seen() ? wlan_by_index((unsigned)key) : 0;
    if (wlan) {
        name = wlan->radio->name;
        k_memcpy(mac, wlan->radio->mac, sizeof(mac));
    }
    rcu_read_unlock();
    if (!name)
        return -ENOENT;
    switch (attr) {
    case 0:
        ap_u32(t, (unsigned)key);
        break;
    case 1:
        ap_str(t, "phy");
        ap_u32(t, (unsigned)key);
        break;
    case 2:
        ap_mac(t, mac);
        break;
    case 3:
        ap_str(t, "DEVTYPE=wlan\nDRIVER=");
        ap_str(t, name);
        break;
    default:
        return -ENOENT;
    }
    ap_ch(t, '\n');
    return t->nomem ? -1 : t->len;
}

/** Write the identity `id` into the configuration header `header` at the
 * offsets of its IDs, revision, class and subsystem IDs. */
static void pci_header_ident(uint8_t *header, const struct sysfs_pci_ident *id)
{
    header[0x00] = (uint8_t)id->vendor;
    header[0x01] = (uint8_t)(id->vendor >> 8);
    header[0x02] = (uint8_t)id->device;
    header[0x03] = (uint8_t)(id->device >> 8);
    header[0x08] = id->revision;
    header[0x09] = (uint8_t)id->class;
    header[0x0A] = (uint8_t)(id->class >> 8);
    header[0x0B] = (uint8_t)(id->class >> 16);
    header[0x2C] = (uint8_t)id->subsystem_vendor;
    header[0x2D] = (uint8_t)(id->subsystem_vendor >> 8);
    header[0x2E] = (uint8_t)id->subsystem_device;
    header[0x2F] = (uint8_t)(id->subsystem_device >> 8);
}

/**
 * Render the configuration space of the PCI function `key` as Linux's
 * `config` gives it: its 256 bytes, or 4096 when an ECAM window reaches its
 * extended space, read a dword at a time; only the 64 bytes of the header
 * to a reader without privilege, since some devices act on a read of their
 * own registers. A reported identity (`sysfs_pci_virtual`) replaces the
 * IDs in the header, and a reported function with no device behind it has
 * a type 0 header of zeros besides. -ENOENT for a function not there.
 */
static int procfs_gen_pciconfig(struct procfs_text *t, int key)
{
    uint8_t bus = (uint8_t)(key >> 8), dev = (uint8_t)((key >> 3) & 31), fn = (uint8_t)(key & 7);
    uint32_t size = 256, off, v;
    struct sysfs_pci_ident id;
    uint8_t header[256];
    int reported = sysfs_pci_virtual(key, &id), real = sysfs_pci_real(key);

    if (!real && !reported) {
        return -ENOENT;
    }
    if (real && pci_read_config32_ext(bus, dev, fn, 0x100) != 0xFFFFFFFFu) {
        size = 4096;
    }
    if (!proc_privileged(current_proc)) {
        size = 64;
    }
    k_memset(header, 0, sizeof(header));
    for (off = 0; real && off < size && off < 256; off += 4) {
        v = pci_read_config32(bus, dev, fn, (uint8_t)off);
        header[off] = (uint8_t)v;
        header[off + 1] = (uint8_t)(v >> 8);
        header[off + 2] = (uint8_t)(v >> 16);
        header[off + 3] = (uint8_t)(v >> 24);
    }
    if (reported) {
        pci_header_ident(header, &id);
    }
    for (off = 0; off < size && off < 256; off++) {
        ap_ch(t, (char)header[off]);
    }
    for (; off < size; off += 4) {
        v = pci_read_config32_ext(bus, dev, fn, (uint16_t)off);
        ap_ch(t, (char)(v & 0xFFu));
        ap_ch(t, (char)((v >> 8) & 0xFFu));
        ap_ch(t, (char)((v >> 16) & 0xFFu));
        ap_ch(t, (char)(v >> 24));
    }
    return t->len;
}

/**
 * Render the file `attr` of the PCI function `key`, a SYSFS_PCI_* past its
 * config, as Linux's pci-sysfs.c writes it: the IDs as 0x and four hex
 * digits, the class as 0x and six, the revision as 0x and two, and
 * boot_vga as 0 or 1, which only a VGA function has. -ENOENT for a
 * function, or a boot_vga, that is not there.
 */
static int procfs_gen_pciattr(struct procfs_text *t, int key, int attr)
{
    static const char digits[] = "0123456789abcdef";
    struct sysfs_pci_ident id;
    uint32_t v;
    int width = 4, i;

    if (sysfs_pci_ident(key, &id) != 0) {
        return -ENOENT;
    }
    if (attr == SYSFS_PCI_BOOT_VGA) {
        if ((id.class >> 8) != 0x0300u) {
            return -ENOENT;
        }
        ap_str(t, id.boot_vga ? "1\n" : "0\n");
        return t->len;
    }
    v = attr == SYSFS_PCI_VENDOR             ? id.vendor
        : attr == SYSFS_PCI_DEVICE_ID        ? id.device
        : attr == SYSFS_PCI_SUBSYSTEM_VENDOR ? id.subsystem_vendor
        : attr == SYSFS_PCI_SUBSYSTEM_DEVICE ? id.subsystem_device
        : attr == SYSFS_PCI_CLASS            ? id.class
                                             : id.revision;
    width = attr == SYSFS_PCI_CLASS ? 6 : attr == SYSFS_PCI_REVISION ? 2 : 4;
    ap_str(t, "0x");
    for (i = width - 1; i >= 0; i--) {
        ap_ch(t, digits[(v >> (i * 4)) & 0xFu]);
    }
    ap_ch(t, '\n');
    return t->len;
}

/** Append `v` to `t` as 0x and sixteen hex digits, as Linux's "0x%016llx". */
static void ap_hex64(struct procfs_text *t, uint64_t v)
{
    static const char digits[] = "0123456789abcdef";
    int i;

    ap_str(t, "0x");
    for (i = 15; i >= 0; i--) {
        ap_ch(t, digits[(unsigned)(v >> (i * 4)) & 0xFu]);
    }
}

/**
 * Render the `resource` file of the PCI function `key`, as Linux's
 * resource_show: a line for each resource, its start, end and flags in
 * hex (`pci_resource`), BARs 0 to 5 and the ROM, then the six of SR-IOV,
 * which no function here has, and for a bridge its four windows, which
 * Linux shows as 0 too. libpciaccess reads a BAR's size from it. A
 * function a driver reports has no BARs, so its lines are 0. -ENOENT for
 * a function that is not there.
 */
static int procfs_gen_pciresource(struct procfs_text *t, int key)
{
    uint8_t bus = (uint8_t)(key >> 8), dev = (uint8_t)((key >> 3) & 31), fn = (uint8_t)(key & 7);
    struct pci_resource r;
    int real = sysfs_pci_real(key), lines = 13, i;

    if (!sysfs_pci_present(key)) {
        return -ENOENT;
    }
    if (real && (pci_read_config8(bus, dev, fn, 0x0E) & 0x7F) != 0) {
        lines = 17;
    }
    for (i = 0; i < lines; i++) {
        r.start = 0;
        r.end = 0;
        r.flags = 0;
        if (real && i < PCI_RESOURCES) {
            pci_resource(bus, dev, fn, i, &r);
        }
        ap_hex64(t, r.start);
        ap_ch(t, ' ');
        ap_hex64(t, r.end);
        ap_ch(t, ' ');
        ap_hex64(t, r.flags);
        ap_ch(t, '\n');
    }
    return t->len;
}

/**
 * Render the registered attribute `handle` (sysfs.h) through its `show`,
 * into room that grows to what the show asks for, up to SYSFS_SHOW_MAX:
 * its length, or the show's error, -ENOMEM when the heap has no room.
 */
static int procfs_gen_regattr(struct procfs_text *t, int handle)
{
    int32_t want = 4096, got;

    for (;;) {
        if (procfs_text_room(t, t->len + want) != 0) {
            return -ENOMEM;
        }
        got = sysfs_node_show(handle, t->buf + t->len, (uint32_t)(t->cap - 1 - t->len));
        if (got < 0) {
            return got;
        }
        if (got <= t->cap - 1 - t->len) {
            t->len += got;
            return t->len;
        }
        if ((uint32_t)got > SYSFS_SHOW_MAX) {
            return -EFBIG;
        }
        want = got;
    }
}

/**
 * Whether the text of the /sys file `attr` of the node `node` is made under
 * the big lock: an attribute of a disk, whose table it guards, and the wake
 * alarm of the clock, a word beside a record. One a driver registered takes it
 * itself (`sysfs_node_show`). The others are words and constants, or have a
 * lock of their own: the PCI functions, the radio switches, the backlights and
 * the clock's registers a spinlock, a USB device its mutex, a radio its section
 * of RCU; an interface is held (`netdev_index_get`).
 */
static int sysfs_text_big(int node, int attr)
{
    return SYSFS_IS_BLOCK(node) || (node == SYSFS_RTC0 && attr == 5);
}

/**
 * Render the /sys file at the path `vp`: an attribute of a backlight, of a
 * disk node, of an interface, of a processor's topology or cache, or of a
 * fixed directory, a device's uevent, or a PCI function's config. `*key`
 * gets the backlight, the disk node, the interface, the processor or cache
 * or the device the file is for, which its descriptor keeps.
 */
static int procfs_gen_sysfile(struct procfs_text *t, const struct vpath *vp, int *key)
{
    if (vp->sysent == SYSFS_WLAN_PHY) {
        *key = vp->syskey;
        return procfs_gen_phy(t, vp->syskey, vp->procfile);
    }
    if (vp->sysent == SYSFS_BACKLIGHT) {
        *key = vp->syskey;
        return procfs_gen_backlight(t, vp->syskey, vp->procfile);
    }
    if (vp->sysent == SYSFS_RFKILL) {
        *key = vp->syskey;
        return procfs_gen_rfkill(t, vp->syskey, vp->procfile);
    }
    if (SYSFS_IS_BLOCK(vp->sysent)) {
        *key = vp->syskey;
        return procfs_gen_blockattr(t, vp->sysent, vp->syskey, vp->procfile);
    }
    if (vp->sysent == SYSFS_NET_IF || vp->sysent == SYSFS_NET_STATS) {
        *key = vp->syskey;
        return procfs_gen_netattr(t, vp->sysent, vp->syskey, vp->procfile);
    }
    if (vp->sysent == SYSFS_CPU_TOPOLOGY) {
        *key = vp->syskey;
        return procfs_gen_topology(t, vp->syskey, vp->procfile);
    }
    if (vp->sysent == SYSFS_CPU_CACHE_INDEX) {
        *key = vp->syskey;
        return procfs_gen_cache(t, vp->syskey, vp->procfile);
    }
    if (sysfs_attr(vp->sysent, vp->procfile)) {
        return procfs_gen_sysattr(t, vp->sysent, vp->procfile);
    }
    *key = vp->syskey;
    if (vp->sysent == SYSFS_REG) {
        return procfs_gen_regattr(t, vp->syskey);
    }
    if (vp->sysent == SYSFS_PCI_DEVICE && vp->procfile == SYSFS_PCI_CONFIG) {
        return procfs_gen_pciconfig(t, vp->syskey);
    }
    if (vp->sysent == SYSFS_PCI_DEVICE && vp->procfile == SYSFS_PCI_RESOURCE) {
        return procfs_gen_pciresource(t, vp->syskey);
    }
    if (vp->sysent == SYSFS_PCI_DEVICE && vp->procfile >= SYSFS_PCI_VENDOR) {
        return procfs_gen_pciattr(t, vp->syskey, vp->procfile);
    }
    return procfs_gen_uevent(t, vp->sysent, vp->syskey);
}

/* The operations of a descriptor of /proc or /sys. */

static int procfs_render(struct procfs_text *t, const struct vpath *vp, int pid, int *key,
                         const struct mount_view *view);
static int procfs_needs_pid(int kind);

/**
 * Make the snapshot of `f` again, from the path and the process its open
 * resolved: 0, or the generator's error, -ESRCH for a process that is gone
 * as Linux answers a read of its file, with the old text kept. The caller
 * holds the record's lock.
 */
static int procfs_regen(struct procfs_file *f)
{
    struct procfs_text text;
    int key = f->gen_pid;
    int len = procfs_render(&text, &f->vp, f->gen_pid, &key, f->view);

    if (len >= 0 && f->own.kept && procfs_held_pid(&f->own) < 0) {
        kfree(text.buf); /* it may be of the next process with the number */
        return -ESRCH;
    }
    if (len < 0) {
        return len == -ENOENT && procfs_needs_pid(f->vp.kind) ? -ESRCH : len;
    }
    kfree(f->data);
    f->data = text.buf;
    f->len = len;
    return 0;
}

static int sysctl_numeric(int entry);

/** `procfs_read` of the snapshot of `f` at the offset of `ofd`, under the
 * record's lock. */
static int32_t procfs_read_locked(struct procfs_file *f, struct open_file *ofd, char __user *buf,
                                  uint32_t count)
{
    uint32_t off, n, left;
    int rc;

    if (f->stale || (ofd->offset == 0 && !f->fresh)) {
        rc = procfs_regen(f);
        if (rc != 0) {
            return rc;
        }
    }
    f->fresh = 0;
    f->stale = 0;
    if (ofd->offset >= (uint64_t)f->len) {
        return 0;
    }
    off = (uint32_t)ofd->offset;
    n = (uint32_t)f->len - off < count ? (uint32_t)f->len - off : count;
    left = (uint32_t)copy_to_user_left(buf, f->data + off, n);
    if (left == n) {
        return n == 0 ? 0 : -EFAULT;
    }
    ofd->offset = off + (n - left);
    return (int32_t)(n - left);
}

/**
 * Read the snapshot from the description's offset, which moves past what
 * is read: the bytes read, 0 at its end, -EFAULT when none could be copied,
 * or the error of making it again. A read from offset 0 makes the snapshot
 * again unless it is the first read of the text an open or a read made, so
 * a reader that seeks back to the start, or reads with pread64 at 0, sees
 * the file as it is then, as Linux's seq_file files are made again. A text
 * the open left to the read (`stale`) is made at the first one, from any
 * offset.
 *
 * A numeric /proc/sys file reads nothing past offset 0, as on Linux
 * (`sysctl_numeric`), so that a reader taking a byte at a time gets only
 * the first.
 *
 * The record's lock is held from the making of the text to the end of its
 * copy, which may sleep in a fault, so that a sharer's read makes it again
 * before or after, and never under this one.
 */
static int32_t procfs_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    struct procfs_file *f = (struct procfs_file *)e->priv;
    int32_t rc;

    if (!f) {
        return 0;
    }
    if (f->origin_file == SYNTH_PROC_SYSCTL && e->ofd->offset != 0 &&
        sysctl_numeric(f->origin_pid)) {
        return 0;
    }
    mutex_lock(&f->lock);
    rc = procfs_read_locked(f, e->ofd, buf, count);
    mutex_unlock(&f->lock);
    return rc;
}

/** The write of a snapshot, which takes none: -EBADF. */
static int32_t procfs_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    (void)e;
    (void)buf;
    (void)count;
    return -EBADF;
}

/** POLLIN of `events`, with no wait queue, since a read never waits; but on
 * a table of mounts POLLERR and POLLPRI too when the namespace's mounts
 * changed since the last poll or the open, with the queue a change wakes, as
 * Linux's `mounts_poll` answers. */
static short procfs_poll(fd_entry_t *e, short events, struct wait_queue **wq)
{
    struct procfs_file *f = (struct procfs_file *)e->priv;
    struct mount_view *v = f ? f->view : NULL;
    short got = (short)(events & (v ? POLLIN | POLLRDNORM : POLLIN));

    if (wq) {
        *wq = v ? &v->ns->changed : NULL;
    }
    if (v && v->seen != v->ns->changes) {
        v->seen = v->ns->changes;
        got |= (short)(POLLERR | (events & POLLPRI));
    }
    return got;
}

/** -ENOTTY for every request. */
static int32_t procfs_ioctl(fd_entry_t *e, uint32_t request, uintptr_t arg)
{
    (void)e;
    (void)request;
    (void)arg;
    return -ENOTTY;
}

/** Free the descriptor's record and its text, drop its kept owner
 * (`procfs_owner_drop`), a mem descriptor's hold on its address space and
 * a /proc/sys/user descriptor's on its user namespace, and a table's on the
 * mounts it shows; at the description's last close. */
static void procfs_close(fd_entry_t *e)
{
    struct procfs_file *f = (struct procfs_file *)e->priv;
    if (f) {
        procfs_owner_drop(&f->own);
        e->priv = NULL;
        mm_unhold(f->mm);
        mount_view_free(f->view);
        ns_put(f->userns ? &f->userns->c : NULL);
        kfree(f->data);
        kfree(f);
    }
}

static const struct file_ops procfs_file_ops = {
    procfs_read, procfs_write, procfs_poll, procfs_ioctl, procfs_close, NULL, NULL, PROC_FREE};

static struct mm *procfs_mem_mm(const struct procfs_file *f);

/**
 * Whether the arguments of `mm`, on which the caller holds a user's count,
 * are as the program was given them, in `*start` and `*end`: their last
 * byte is the NUL of the last one. A program that set a title over them has
 * it elsewhere (`procfs_gen_cmdline`). Reads memory, which may sleep.
 */
static int cmdline_whole(struct mm *mm, uintptr_t *start, uintptr_t *end)
{
    char last = '\0';

    *start = mm->arg_start;
    *end = mm->arg_end;
    return paging_access(mm, *end - 1, &last, 1, PAGING_ACCESS_KILLABLE) != 0 || last == '\0';
}

/**
 * Copy to `buf`, at most `count` bytes, the strings of `mm` from `start` to
 * `end` past the description's offset, which moves past what is copied; a
 * page that cannot be read ends them there. Drops the user's count the
 * caller holds on `mm`. The bytes copied, 0 at the end, or -EFAULT when none
 * could be copied.
 */
static int32_t procfs_mm_strings(fd_entry_t *e, struct mm *mm, uintptr_t start, uintptr_t end,
                                 char __user *buf, uint32_t count)
{
    uint64_t off = e->ofd->offset;
    uint32_t done = 0;
    char piece[256];
    int rc = 0;

    if (end <= start || off >= end - start) {
        mm_put(mm);
        return 0;
    }
    start += (uintptr_t)off;
    while (done < count && start < end) {
        uint32_t n = count - done < sizeof(piece) ? count - done : (uint32_t)sizeof(piece);

        if (n > end - start) {
            n = (uint32_t)(end - start);
        }
        if (n > PAGE_SIZE - (start & (PAGE_SIZE - 1u))) {
            n = (uint32_t)(PAGE_SIZE - (start & (PAGE_SIZE - 1u)));
        }
        if (paging_access(mm, start, piece, n, PAGING_ACCESS_KILLABLE) != 0) {
            break;
        }
        if (copy_to_user(buf + done, piece, n) != 0) {
            rc = -EFAULT;
            break;
        }
        done += n;
        start += n;
    }
    mm_put(mm);
    e->ofd->offset = off + done;
    return done > 0 ? (int32_t)done : rc;
}

/**
 * Read /proc/<pid>/environ at the description's offset, from the memory of
 * the address space the open allowed as it is then and with no limit on its
 * length, as Linux's `environ_read` does (fs/proc/base.c in 6.12); empty
 * once nothing runs in that address space. The bytes read, 0 at the end, or
 * -EFAULT (`procfs_mm_strings`).
 */
static int32_t procfs_environ_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    struct mm *mm = procfs_mem_mm((const struct procfs_file *)e->priv);

    if (!mm) {
        return 0;
    }
    return procfs_mm_strings(e, mm, mm->env_start, mm->env_end, buf, count);
}

/**
 * Read /proc/<pid>/environ or cmdline at the description's offset, which
 * moves past what is read, from the memory of the process as it is then and
 * with no limit on its length, as Linux's `environ_read` and
 * `get_mm_cmdline` do (fs/proc/base.c in 6.12): a collector that looks for
 * the packages running programs use must see every string. The environment
 * is `procfs_environ_read`'s; the arguments are those of the process's
 * present address space. A title set over the arguments, and the name of a
 * process that has none, are read from a text (`procfs_gen_cmdline`). The
 * bytes read, 0 at the end, -ESRCH for the arguments of a process that is
 * gone, or -EFAULT when none could be copied.
 */
static int32_t procfs_strings_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    struct procfs_file *f = (struct procfs_file *)e->priv;
    uintptr_t start, end;
    process_t *p;
    struct mm *mm;

    if (f->origin_file == SYNTH_PROC_ENVIRON) {
        return procfs_environ_read(e, buf, count);
    }
    p = procfs_proc_ref(procfs_held_pid(&f->own));
    if (!p) {
        return -ESRCH;
    }
    mm = proc_get_mm(p);
    proc_ref_put(p);
    if (!mm || mm->arg_end <= mm->arg_start) {
        mm_put(mm);
        return procfs_read(e, buf, count);
    }
    if (!cmdline_whole(mm, &start, &end)) {
        mm_put(mm);
        return procfs_read(e, buf, count);
    }
    return procfs_mm_strings(e, mm, start, end, buf, count);
}

static const struct file_ops procfs_strings_ops = {
    procfs_strings_read, procfs_write, procfs_poll, procfs_ioctl,
    procfs_close,        NULL,         NULL,        PROC_FREE};

/** Whether `vp` is a file of a process whose reads go to the process's
 * memory (`procfs_strings_read`), and so has no text at its open. */
static int procfs_is_strings(const struct vpath *vp)
{
    return vp->kind == VNODE_PROC_FILE &&
           (vp->procfile == SYNTH_PROC_ENVIRON || vp->procfile == SYNTH_PROC_CMDLINE);
}

/** Read the PCI config file afresh at every offset, including pread. */
static int32_t procfs_pciconfig_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    struct procfs_file *f = (struct procfs_file *)e->priv;
    struct procfs_text t;
    uint64_t off = e->ofd->offset;
    uint32_t n = 0;
    int rc;

    procfs_text_init(&t);
    rc = procfs_gen_pciconfig(&t, f->origin_pid);
    if (rc >= 0 && !t.nomem && off < (uint32_t)t.len) {
        n = count < (uint32_t)t.len - (uint32_t)off ? count : (uint32_t)t.len - (uint32_t)off;
        if (copy_to_user(buf, t.buf + (uint32_t)off, n)) {
            rc = -EFAULT;
        }
    }
    kfree(t.buf);
    if (rc < 0 || t.nomem) {
        return t.nomem ? -ENOMEM : rc;
    }
    e->ofd->offset += n;
    return (int32_t)n;
}

/** Write the range with aligned accesses of its own width. Never write
 * back a dword read to merge a byte: status bits may clear on a one. */
static void pciconfig_store(int key, uint32_t off, const uint8_t *data, uint32_t count)
{
    uint8_t bus = (uint8_t)(key >> 8), dev = (uint8_t)((key >> 3) & 31), fn = (uint8_t)(key & 7);
    uint32_t n, value;

    while (count) {
        n = !(off & 3u) && count >= 4 ? 4u : !(off & 1u) && count >= 2 ? 2u : 1u;
        value = data[0];
        if (n >= 2) {
            value |= (uint32_t)data[1] << 8;
        }
        if (n == 4) {
            value |= (uint32_t)data[2] << 16 | (uint32_t)data[3] << 24;
            pci_write_config32_ext(bus, dev, fn, (uint16_t)off, value);
        } else if (n == 2) {
            pci_write_config16_ext(bus, dev, fn, (uint16_t)off, (uint16_t)value);
        } else {
            pci_write_config8_ext(bus, dev, fn, (uint16_t)off, (uint8_t)value);
        }
        off += n;
        data += n;
        count -= n;
    }
}

/** Write raw PCI config, cut at the function's end as Linux does. The
 * open checked privilege. Copy the range before touching any register. */
static int32_t procfs_pciconfig_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    struct procfs_file *f = (struct procfs_file *)e->priv;
    int key = f->origin_pid;
    uint8_t bus = (uint8_t)(key >> 8), dev = (uint8_t)((key >> 3) & 31), fn = (uint8_t)(key & 7);
    uint32_t size = 256, n;
    uint64_t off = e->ofd->offset;
    uint8_t *data;

    if (!sysfs_pci_real(key)) {
        return -ENODEV;
    }
    if (pci_read_config32_ext(bus, dev, fn, 0x100) != 0xFFFFFFFFu) {
        size = 4096;
    }
    if (off >= size || !count) {
        return 0;
    }
    n = count < size - (uint32_t)off ? count : size - (uint32_t)off;
    data = kmalloc(n);
    if (!data) {
        return -ENOMEM;
    }
    if (copy_from_user(data, buf, n)) {
        kfree(data);
        return -EFAULT;
    }
    pciconfig_store(key, (uint32_t)off, data, n);
    kfree(data);
    e->ofd->offset = off + n;
    return (int32_t)n;
}

static const struct file_ops procfs_pciconfig_ops = {procfs_pciconfig_read,
                                                     procfs_pciconfig_write,
                                                     procfs_poll,
                                                     procfs_ioctl,
                                                     procfs_close,
                                                     NULL,
                                                     NULL,
                                                     PROC_FREE};

/**
 * Whether the caller may open a /sys file, root's with the mode bits
 * `mode`, for access `acc` (0 read, 1 write, 2 both), as Linux's
 * generic_permission judges a sysfs file: by the owner's bits when its
 * file-system user id is root's, else by the others' bits; where they fall
 * short, CAP_DAC_OVERRIDE passes, and for a read CAP_DAC_READ_SEARCH, while
 * root's ids are mapped in its user namespace. Root's group is no help,
 * since these files give it no more than the others.
 */
static int sysfs_file_may(uint32_t mode, int acc)
{
    uint32_t want = acc == 0 ? 4u : acc == 1 ? 2u : 6u;
    uint32_t bits = current_fsuid() == 0 ? mode >> 6 : mode;

    if ((want & ~bits & 7u) == 0) {
        return 1;
    }
    if (!ns_ids_mapped(proc_userns(current_proc), 0, 0)) {
        return 0;
    }
    return cap_holds(current_proc, CAP_DAC_OVERRIDE) ||
           (acc == 0 && cap_holds(current_proc, CAP_DAC_READ_SEARCH));
}

/**
 * The access, as `sysfs_file_may` takes it, that an open with the flags
 * `flags` needs of a file's mode: its access mode's, with a write added for
 * O_TRUNC, as Linux's build_open_flags adds MAY_WRITE, although the
 * descriptor of O_RDONLY | O_TRUNC is still only read. 3 for the access
 * mode 3.
 */
static int sysfs_open_acc(int flags)
{
    int acc = flags & 3;

    return acc == 0 && (flags & PROCFS_O_TRUNC) ? 2 : acc;
}

/**
 * Whether the caller may open the /sys attribute `attr` of the node `node`
 * and the key `key` with the flags `flags`, whose access mode is 0 read,
 * 1 write, 2 both or 3 neither, as Linux judges the open of a kernfs file.
 * A direction the descriptor would have that the file does not support is
 * refused first, whatever capabilities the caller holds, as
 * kernfs_fop_open refuses it after generic_permission has let
 * CAP_DAC_OVERRIDE pass: a read of a file with no read bit or no show, a
 * write of one with no write bit or no store. `sysfs_file_may` then judges
 * the mode, for the access `sysfs_open_acc` gives: a registered
 * attribute's own, or a fixed one's (`sysfs_attr_mode`), whose directions
 * are a read and those `sysfs_attr_writable` gives it.
 */
static int sysfs_attr_may(int node, int key, int attr, int flags)
{
    int acc = flags & 3;

    if (acc == 3 || (acc != 1 && node == SYSFS_REG && !sysfs_node_readable(key)) ||
        (acc != 0 && !sysfs_file_writable(node, key, attr))) {
        return 0;
    }
    return sysfs_file_may(node == SYSFS_REG ? sysfs_node_mode(key) : sysfs_attr_mode(node, attr),
                          sysfs_open_acc(flags));
}

/** Open raw PCI config, root's with mode 0644 as Linux's, which any caller
 * reads and a write or O_TRUNC needs `sysfs_file_may` to allow. Each access
 * reaches the current registers, including a read at a nonzero offset. */
static int procfs_open_pciconfig(const struct vpath *vp, int flags)
{
    struct procfs_file *f;
    fd_entry_t *e;
    int acc = flags & 3, fd;

    if (acc == 3 || !sysfs_file_may(0644, sysfs_open_acc(flags))) {
        return -EACCES;
    }
    if (!sysfs_pci_present(vp->syskey)) {
        return -ENOENT;
    }
    f = procfs_file_new();
    if (!f) {
        return -ENOMEM;
    }
    f->origin_file = SYNTH_SYS_UEVENT;
    f->origin_task = SYSFS_PCI_DEVICE << 8 | SYSFS_PCI_CONFIG;
    f->origin_pid = vp->syskey;
    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        kfree(f);
        return fd;
    }
    e = fd_slot(current_proc->fds, fd);
    e->type = FD_TYPE_PROC;
    e->ops = &procfs_pciconfig_ops;
    e->priv = f;
    e->flags = acc == 0 ? FD_FLAG_READ : acc == 1 ? FD_FLAG_WRITE : FD_FLAG_READ | FD_FLAG_WRITE;
    if (flags & PROCFS_O_CLOEXEC) {
        e->flags |= FD_FLAG_CLOEXEC;
    }
    e->ofd->status_flags |= OFD_OPEN_STATUS(flags);
    fd_install(current_proc->fds, fd);
    return fd;
}

/* The resourceN and resourceN_wc files of a PCI function, as in pci-sysfs:
 * the descriptor's `procfs_file` has the function's key in `origin_pid` and
 * the file's `procfile` in the low byte of `origin_task`. */

/** The BAR of the resourceN descriptor `e` into `*r`, as `pci_resource`
 * reads it now, and its function's key into `*key`: its number, or -1. */
static int pcibar_of(fd_entry_t *e, struct pci_resource *r, int *key)
{
    struct procfs_file *f = (struct procfs_file *)e->priv;
    int attr = (int)(f->origin_task & 0xFFu);
    int bar = (attr - SYSFS_PCI_RESOURCE0) % SYSFS_PCI_BARS;

    *key = f->origin_pid;
    r->flags = 0;
    if (attr < SYSFS_PCI_RESOURCE0 || attr >= SYSFS_PCI_ATTRS ||
        !sysfs_pci_attr_present(*key, attr)) {
        return -1;
    }
    pci_resource((uint8_t)(*key >> 8), (uint8_t)((*key >> 3) & 31), (uint8_t)(*key & 7), bar, r);
    return bar;
}

/**
 * The bytes a read or write of `count` bytes at the description's offset in
 * the resourceN descriptor `e` reaches, as Linux's sysfs and pci_resource_io
 * judge them together, with the BAR into `*r`. sysfs clips the access to the
 * file, as long as the BAR: a read of none, or one at or past the end, gives
 * 0, a write at or past it -EFBIG, and a write clipped to none 0. A memory
 * BAR then has no read or write, -EIO, and pci_resource_io takes one port
 * access of 1, 2 or 4 bytes within the BAR as it reads now, -EINVAL for
 * another width or one past its end. The bytes to move, more than 0, or
 * the call's result: 0, -ENODEV for a function or BAR that is gone, -EFBIG,
 * -EIO or -EINVAL.
 */
static int32_t pcibar_span(fd_entry_t *e, uint32_t count, int write, struct pci_resource *r)
{
    uint64_t off = e->ofd->offset, size;
    int key, bar = pcibar_of(e, r, &key);

    if (bar < 0) {
        return -ENODEV;
    }
    if (count == 0 && !write) {
        return 0;
    }
    size = sysfs_pci_bar_size(key, bar);
    if (off >= size) {
        return write ? -EFBIG : 0;
    }
    if (count > size - off) {
        count = (uint32_t)(size - off);
    }
    if (count == 0) {
        return 0;
    }
    if (!(r->flags & PCI_IORESOURCE_IO)) {
        return -EIO;
    }
    if (off > r->end - r->start) {
        return 0;
    }
    if (count - 1u > r->end - r->start - off || (count != 1 && count != 2 && count != 4)) {
        return -EINVAL;
    }
    return (int32_t)count;
}

/**
 * Read or write `count` bytes, 1, 2 or 4, of the I/O BAR `r` at the
 * offset of the resourceN descriptor `e`, which `pcibar_span` has judged,
 * one port access of that width, as Linux's pci_resource_io: from `*value`
 * for a write, into it for a read. Moves the offset past them.
 */
static void pcibar_io(fd_entry_t *e, const struct pci_resource *r, uint32_t count, uint32_t *value,
                      int write)
{
    uint16_t port = (uint16_t)(r->start + e->ofd->offset);

    if (write) {
        if (count == 1) {
            pci_io_write8(port, (uint8_t)*value);
        } else if (count == 2) {
            pci_io_write16(port, (uint16_t)*value);
        } else {
            pci_io_write32(port, *value);
        }
    } else {
        *value = count == 1   ? pci_io_read8(port)
                 : count == 2 ? pci_io_read16(port)
                              : pci_io_read32(port);
    }
    e->ofd->offset += count;
}

/** read of a resourceN file, its bytes little-endian: the count, clipped
 * to the file, or `pcibar_span`'s result. */
static int32_t procfs_pcibar_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    struct pci_resource r;
    uint32_t value = 0;
    uint8_t bytes[4];
    int32_t n = pcibar_span(e, count, 0, &r);

    if (n <= 0) {
        return n;
    }
    pcibar_io(e, &r, (uint32_t)n, &value, 0);
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
    bytes[2] = (uint8_t)(value >> 16);
    bytes[3] = (uint8_t)(value >> 24);
    if (copy_to_user(buf, bytes, (uint32_t)n)) {
        e->ofd->offset -= (uint32_t)n;
        return -EFAULT;
    }
    return n;
}

/**
 * write of a resourceN file, its bytes little-endian: the count, clipped
 * to the file, `pcibar_span`'s result, or -EFAULT. As Linux's kernfs, the
 * first `count` bytes, up to a page, are copied before anything else is
 * judged, so that a source not readable to that length is -EFAULT with no
 * port written, though the access the file clips it to would read less.
 */
static int32_t procfs_pcibar_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    struct pci_resource r;
    uint8_t bytes[4] = {0, 0, 0, 0};
    uint8_t chunk[64];
    uint32_t value, done, len = count < PAGE_SIZE ? count : PAGE_SIZE;
    int32_t n;

    for (done = 0; done < len; done += sizeof(chunk)) {
        uint32_t piece = len - done < sizeof(chunk) ? len - done : sizeof(chunk);

        if (copy_from_user(chunk, buf + done, piece)) {
            return -EFAULT;
        }
        if (done == 0) {
            k_memcpy(bytes, chunk, piece < sizeof(bytes) ? piece : sizeof(bytes));
        }
    }
    n = pcibar_span(e, len, 1, &r);
    if (n <= 0) {
        return n;
    }
    value = (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 |
            (uint32_t)bytes[3] << 24;
    pcibar_io(e, &r, (uint32_t)n, &value, 1);
    return n;
}

/** The `page` of a resourceN mapping, whose object is the function's key
 * shifted left by 3 with the BAR's number: the physical address of the
 * BAR's page `pgoff` as the BAR reads now, or -1, and SIGBUS, once the
 * function or the BAR is gone or for a page past its end. */
static int pcibar_page(void *obj, uint32_t pgoff, uintptr_t *phys)
{
    uintptr_t v = (uintptr_t)obj;
    int key = (int)(v >> 3), bar = (int)(v & 7u);
    uint64_t size = sysfs_pci_bar_size(key, bar), at;
    struct pci_resource r;

    if ((uint64_t)pgoff * PAGE_SIZE >= size) {
        return -1;
    }
    pci_resource((uint8_t)(key >> 8), (uint8_t)((key >> 3) & 31), (uint8_t)(key & 7), bar, &r);
    at = r.start + (uint64_t)pgoff * PAGE_SIZE;
    if (!(r.flags & PCI_IORESOURCE_MEM) || at != (uint64_t)(uintptr_t)at) {
        return -1;
    }
    *phys = (uintptr_t)at;
    return 0;
}

/** The `put` of a resourceN mapping: the mapping holds no reference. */
static void pcibar_put(void *obj)
{
    (void)obj;
}

static const struct vm_device_ops pcibar_vm_ops = {pcibar_page, pcibar_put, NULL, 0, NULL, 0};

/**
 * mmap of a resourceN or resourceN_wc file, as Linux's pci_mmap_resource:
 * a shared mapping of the memory BAR's pages from the page offset,
 * uncached for resourceN and write-combining for resourceN_wc, mapped as
 * they are touched. -ENODEV for an I/O BAR, which x86 does not map, or a
 * function that is gone; -EINVAL for a range past the BAR's end, as
 * pci_mmap_fits refuses it, or a private mapping; -ENOMEM.
 */
static int32_t procfs_pcibar_mmap(fd_entry_t *e, struct vma *vma)
{
    struct procfs_file *f = (struct procfs_file *)e->priv;
    uint64_t pages = (vma->end - vma->start) / PAGE_SIZE, size;
    struct pci_resource r;
    int key, bar = pcibar_of(e, &r, &key);

    if (bar < 0 || !(r.flags & PCI_IORESOURCE_MEM)) {
        return -ENODEV;
    }
    size = (r.end - r.start) / PAGE_SIZE + 1u;
    if (vma->pgoff >= size || size - vma->pgoff < pages) {
        return -EINVAL;
    }
    return vm_device_map(
        vma, &pcibar_vm_ops, (void *)(uintptr_t)((uintptr_t)key << 3 | (uintptr_t)bar),
        (f->origin_task & 0xFFu) >= SYSFS_PCI_RESOURCE0_WC ? VM_PROT_WC : VM_PROT_UC);
}

static const struct file_ops procfs_pcibar_ops = {
    procfs_pcibar_read, procfs_pcibar_write, procfs_poll, procfs_ioctl,
    procfs_close,       procfs_pcibar_mmap,  NULL,        PROC_FREE | FILE_OPS_MMAP_UNLOCKED};

/** Open a resourceN or resourceN_wc file, root's with mode 0600 as
 * Linux's, for the access `sysfs_file_may` allows, a write for O_TRUNC
 * (`sysfs_open_acc`). -EACCES for another caller,
 * -ENOENT for a BAR without a length or a function that is not there,
 * -ENOMEM, or the descriptor's error. */
static int procfs_open_pcibar(const struct vpath *vp, int flags)
{
    struct procfs_file *f;
    fd_entry_t *e;
    int acc = flags & 3, fd;

    if (acc == 3 || !sysfs_file_may(0600, sysfs_open_acc(flags))) {
        return -EACCES;
    }
    if (!sysfs_pci_attr_present(vp->syskey, vp->procfile)) {
        return -ENOENT;
    }
    f = procfs_file_new();
    if (!f) {
        return -ENOMEM;
    }
    f->origin_file = SYNTH_SYS_UEVENT;
    f->origin_task = SYSFS_PCI_DEVICE << 8 | vp->procfile;
    f->origin_pid = vp->syskey;
    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        kfree(f);
        return fd;
    }
    e = fd_slot(current_proc->fds, fd);
    e->type = FD_TYPE_PROC;
    e->ops = &procfs_pcibar_ops;
    e->priv = f;
    e->flags = acc == 0 ? FD_FLAG_READ : acc == 1 ? FD_FLAG_WRITE : FD_FLAG_READ | FD_FLAG_WRITE;
    if (flags & PROCFS_O_CLOEXEC) {
        e->flags |= FD_FLAG_CLOEXEC;
    }
    e->ofd->status_flags |= OFD_OPEN_STATUS(flags);
    fd_install(current_proc->fds, fd);
    return fd;
}

/**
 * The address space a /proc/<pid>/mem descriptor may reach, with a user's
 * count taken for the caller, who drops it (`procfs_mm_put`), or NULL: the
 * one the open allowed, while anything still runs in it. The descriptor
 * keeps only its record (`mm_hold`), as Linux's file keeps the mm_struct
 * and a read takes mm_users only while it is not 0: the pages go when the
 * last thread that ran in them ends or executes another program, and a
 * program the process executes, one of other ids among them, is never
 * reached through a descriptor opened before.
 */
static struct mm *procfs_mem_mm(const struct procfs_file *f)
{
    return f->mm && mm_get_live(f->mm) ? f->mm : NULL;
}

/* The access of a /proc/<pid>/mem transfer: forced, and killable. */
#define MEM_ACCESS (PAGING_ACCESS_FORCE | PAGING_ACCESS_KILLABLE)

/**
 * Read or write `count` bytes of /proc/<pid>/mem at the descriptor's offset,
 * which is the address, through the address space the open allowed
 * (`procfs_mem_mm`), and move the offset past them, as GDB reads and writes
 * the memory of a tracee with pread64 and pwrite64. The access is forced,
 * as Linux's mem_rw forces it: a write reaches read-only program text, as a
 * tracer's does, and a PROT_NONE region is read (`paging_access`). A
 * transfer goes no further
 * than a page at a time, and all of a page or none of it is done, so one
 * that meets an address no region allows has done every byte before it:
 * those are returned and the offset moves past them. When none could be,
 * -EIO, -EFAULT for the caller's buffer, or -ENOMEM (`paging_access`); 0
 * once nothing runs in the address space; and -EIO for an offset past the
 * machine's addresses, or when SIGKILL ends the wait for the regions' lock,
 * as Linux's mem_rw gives it when access_remote_vm's killable take fails.
 * It has a user's count for the length of the call, which may sleep
 * bringing a page in while the process ends.
 */
static int32_t procfs_mem_access(fd_entry_t *e, char __user *dst, const char __user *src,
                                 uint32_t count, int write)
{
    struct procfs_file *f = (struct procfs_file *)e->priv;
    struct mm *mm = f ? procfs_mem_mm(f) : NULL;
    uintptr_t addr = (uintptr_t)e->ofd->offset;
    uint32_t done = 0;
    char buf[256];
    int rc = 0;

    if (!mm) {
        return 0;
    }
    if ((uint64_t)addr != e->ofd->offset) {
        mm_put(mm);
        return -EIO;
    }
    while (done < count) {
        uint32_t n = count - done < sizeof(buf) ? count - done : (uint32_t)sizeof(buf);

        if (n > PAGE_SIZE - (addr & (PAGE_SIZE - 1u))) {
            n = (uint32_t)(PAGE_SIZE - (addr & (PAGE_SIZE - 1u)));
        }
        if (write) {
            if (copy_from_user(buf, src + done, n) != 0) {
                rc = -EFAULT;
                break;
            }
            rc = paging_access(mm, addr, buf, n, MEM_ACCESS | PAGING_ACCESS_WRITE);
        } else {
            rc = paging_access(mm, addr, buf, n, MEM_ACCESS);
            if (rc == 0 && copy_to_user(dst + done, buf, n) != 0) {
                rc = -EFAULT;
            }
        }
        if (rc != 0) {
            rc = rc == -EINTR ? -EIO : rc; /* access_remote_vm's 0, mem_rw's -EIO */
            break;
        }
        done += n;
        addr += n;
    }
    mm_put(mm);
    e->ofd->offset = addr;
    return done > 0 ? (int32_t)done : rc;
}

/** The read of a mem descriptor (`procfs_mem_access`). */
static int32_t procfs_mem_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    return procfs_mem_access(e, buf, NULL, count, 0);
}

/** The write of a mem descriptor (`procfs_mem_access`). */
static int32_t procfs_mem_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    return procfs_mem_access(e, NULL, buf, count, 1);
}

static const struct file_ops procfs_mem_ops = {
    procfs_mem_read, procfs_mem_write, procfs_poll, procfs_ioctl, procfs_close, NULL, NULL,
    PROC_FREE};

int procfs_is_mem(const fd_entry_t *e)
{
    return e->type == FD_TYPE_PROC && e->priv &&
           ((const struct procfs_file *)e->priv)->origin_file == SYNTH_PROC_MEM;
}

/**
 * Open /proc/<pid>/mem for reading, writing or both: the caller is one
 * `procfs_may_read_mem` allows, as Linux's mm_access with
 * PTRACE_MODE_ATTACH_FSCREDS, past the file's mode of 0600. The
 * descriptor keeps the process's id, `pid` as `procfs_resolve_id` gave it
 * for the path `vp`, a hold on the record of the address space those checks
 * allowed, which keeps none of its memory, and no text; its offset is an
 * address. Returns the descriptor, -ENOENT for no process or address space,
 * -EACCES for an access mode of 3, O_CREAT or a caller refused, -ENOMEM, or
 * the error of allocating the descriptor.
 */
static int procfs_open_mem(const struct vpath *vp, int pid, int flags)
{
    process_t *p = get_process_ref((uint32_t)pid);
    struct procfs_file *f;
    struct mm *mm;
    fd_entry_t *e;
    int acc = flags & 3;
    int fd, may = 0;

    mm = NULL;
    if (p && proc_exec_read_lock(p) == 0) {
        mm = proc_hold_mm(p);
        may = procfs_may_read_mem(p);
        proc_exec_read_unlock(p);
    }
    proc_ref_put(p);
    if (!mm) {
        return -ENOENT;
    }
    if (acc == 3 || (flags & 0100 /* O_CREAT */) || !may) {
        mm_unhold(mm);
        return -EACCES;
    }
    f = procfs_file_new();
    if (!f) {
        mm_unhold(mm);
        return -ENOMEM;
    }
    f->origin_pid = pid;
    f->origin_file = SYNTH_PROC_MEM;
    f->origin_task = vp->tid != 0 ? procfs_resolve_pid(vp->pid, vp->view.pidns_ino) : 0;
    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        mm_unhold(mm);
        kfree(f);
        return fd;
    }
    f->mm = mm;
    e = fd_slot(current_proc->fds, fd);
    e->type = FD_TYPE_PROC;
    e->node = NULL;
    e->sock = NULL;
    e->ops = &procfs_mem_ops;
    e->priv = f;
    f->vp.view = vp->view;
    procfs_own(&f->own, vp, pid);
    e->ofd->offset = 0;
    e->flags = acc == 0 ? FD_FLAG_READ : acc == 1 ? FD_FLAG_WRITE : (FD_FLAG_READ | FD_FLAG_WRITE);
    if (flags & PROCFS_O_CLOEXEC) {
        e->flags |= FD_FLAG_CLOEXEC;
    }
    e->ofd->status_flags |= OFD_OPEN_STATUS(flags);
    fd_install(current_proc->fds, fd);
    return fd;
}

/**
 * Render /proc/audio, whose text `audio_proc_text` writes from one snapshot:
 * its length, or -1 with `nomem` set when the heap has no room. The text
 * published is as long as the pass that wrote it said, and a pass that
 * needed more room than the snapshot's first measure runs again with it.
 */
/**
 * Render the file of /proc/asound numbered `file` (audio/asound.h): the
 * cards, a card's id, or one of the HDMI card's ELD files. -ENOENT for a
 * file the cards no longer have.
 */
static int procfs_gen_asound(struct procfs_text *t, int file)
{
    int n = asound_text(file, NULL, 0);
    int m;

    while (n >= 0) {
        if (procfs_text_room(t, t->len + n) < 0)
            return -1;
        m = asound_text(file, t->buf + t->len, n);
        if (m <= n) {
            n = m;
            break;
        }
        n = m;
    }
    if (n < 0)
        return n;
    t->len += n;
    return t->len;
}

static int procfs_gen_audio(struct procfs_text *t)
{
    static struct mutex report = PROCFS_MUTEX("audio_report");
    int n, m;

    mutex_lock(&report);
    n = audio_proc_text(NULL, 0);
    for (;;) {
        if (procfs_text_room(t, t->len + n) < 0) {
            mutex_unlock(&report);
            return -1;
        }
        m = audio_proc_text(t->buf + t->len, n);
        if (m <= n)
            break;
        n = m;
    }
    mutex_unlock(&report);
    t->len += m;
    return t->len;
}

/** Give a process node Linux's task_dump_owner ownership (procfs.h). */
int procfs_pid_owner(int pid, uint32_t mode, uint32_t *uid, uint32_t *gid)
{
    const struct cred *c;
    process_t *p;
    uint32_t flags;
    int own;

    rcu_read_lock();
    p = procfs_proc(pid);
    if (!p) {
        rcu_read_unlock();
        return -ENOENT;
    }
    *uid = 0;
    *gid = 0;
    flags = task_lock(p);
    own = p->mm && p->mm->dumpable == 1u;
    task_unlock(p, flags);
    if (mode == 0040555u || own) {
        c = proc_cred(p);
        *uid = c->euid;
        *gid = c->egid;
    }
    rcu_read_unlock();
    return 0;
}

/** The owner of oom_score_adj and the other process files, mode 0644. */
int procfs_oom_owner(int pid, uint32_t *uid, uint32_t *gid)
{
    return procfs_pid_owner(pid, 0100644u, uid, gid);
}

/**
 * Name in `node` the node `vp` names whose inode keeps the owner its lookup
 * set (struct synth_owner): its kind, its file or descriptor, the process or
 * thread `id` that `procfs_resolve_id` gave, and for a thread's node its
 * process. Returns 1, or 0 for an untracked node. A process directory and
 * its ns directory keep the task identity for dynamic ownership
 * (`pid_getattr`, fs/proc/base.c:2007, 3436 and 3767, and
 * fs/proc/namespaces.c:195).
 */
static int procfs_node_of(const struct vpath *vp, int id, int node[4])
{
    switch (vp->kind) {
    case VNODE_PROC_FILE:
        if (synth_net_name(vp->procfile) != NULL) {
            return 0;
        }
        node[1] = vp->procfile;
        break;
    case VNODE_PROC_FDINFO:
    case VNODE_PROC_FD_LINK:
    case VNODE_PROC_NS_LINK:
        node[1] = vp->procfd;
        break;
    case VNODE_PROC_PID:
        if (synth_self_link(vp))
            return 0;
        node[1] = 0;
        break;
    case VNODE_PROC_NS_DIR:
    case VNODE_PROC_FD_DIR:
    case VNODE_PROC_FDINFO_DIR:
    case VNODE_PROC_TASK_DIR:
    case VNODE_PROC_EXE:
    case VNODE_PROC_CWD:
    case VNODE_PROC_ROOT:
        node[1] = 0;
        break;
    default:
        return 0;
    }
    node[0] = vp->kind;
    node[2] = id;
    node[3] = vp->tid != 0 ? procfs_resolve_pid(vp->pid, vp->view.pidns_ino) : 0;
    return 1;
}

/** Whether the nodes `a` and `b` (`procfs_node_of`) are one. */
static int procfs_same_node(const int a[4], const int b[4])
{
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3];
}

/* A revalidation that loses a slot detaches all open references to that
 * inode together. A later lookup of the number starts a new inode. */
static uint64_t procfs_detached_serial;

/**
 * Give every kept owner of the node `node` (`procfs_node_of`) the owner
 * Linux's lookup gives its inode, task_dump_owner's for the inode's mode:
 * the effective IDs of the process or thread `node[2]` for the fdinfo and
 * task directories, mode 0555, and for the fd directory, files and links
 * while it is dumpable, and root otherwise (`procfs_pid_owner`). Linux sets it
 * when the lookup makes the inode and again at each walk that finds the
 * dentry (fs/proc/base.c:1895, 2693 and 2066, fs/proc/fd.c:393 and 161). A
 * descriptor's link takes its mode from the descriptor then as well
 * (`procfs_fd_link_mode`), and keeps the one it had once the descriptor is
 * closed.
 */
static int procfs_set_owner(const int node[4])
{
    struct synth_owner *o;
    uint32_t mode = 0100644u;
    uint32_t uid = 0, gid = 0, flags;

    if (node[0] == VNODE_PROC_PID) {
        mode = 0040555u;
    } else if (node[0] == VNODE_PROC_NS_DIR) {
        mode = 0040511u;
    } else if (node[0] == VNODE_PROC_FD_DIR) {
        mode = 0040500u;
    } else if (node[0] == VNODE_PROC_FDINFO_DIR || node[0] == VNODE_PROC_TASK_DIR) {
        mode = 0040555u;
    } else if (node[0] == VNODE_PROC_EXE || node[0] == VNODE_PROC_CWD ||
               node[0] == VNODE_PROC_ROOT || node[0] == VNODE_PROC_FD_LINK ||
               node[0] == VNODE_PROC_NS_LINK) {
        mode = 0120777u;
    }
    if (node[0] == VNODE_PROC_FD_LINK || node[0] == VNODE_PROC_FDINFO) {
        uint32_t fd_mode;

        if (procfs_fd_link_mode(node[2], node[1], &fd_mode) != 0) {
            uint64_t serial;

            flags = spin_lock_irqsave(&procfs_owned_lock);
            serial = ++procfs_detached_serial;
            for (o = procfs_owned; o; o = o->next) {
                if (!o->detached && procfs_same_node(o->node, node) && procfs_held_pid(o) >= 0) {
                    o->detached = serial;
                }
            }
            spin_unlock_irqrestore(&procfs_owned_lock, flags);
            return -ENOENT;
        }
        mode = node[0] == VNODE_PROC_FD_LINK ? fd_mode : 0100444u;
    }
    if (procfs_pid_owner(node[2], mode, &uid, &gid) != 0) {
        return 0;
    }
    flags = spin_lock_irqsave(&procfs_owned_lock);
    for (o = procfs_owned; o; o = o->next) {
        if (!o->detached && procfs_same_node(o->node, node) && procfs_held_pid(o) >= 0) {
            o->uid = uid;
            o->gid = gid;
            if (node[0] == VNODE_PROC_FD_LINK) {
                o->mode = mode;
            }
        }
    }
    spin_unlock_irqrestore(&procfs_owned_lock, flags);
    return 0;
}

/** Whether there is a process or thread `pid`, with its serial (process.h)
 * in `*serial`, which is 0 for none. */
static int procfs_serial(int pid, uint64_t *serial)
{
    const process_t *p;

    rcu_read_lock();
    p = procfs_proc(pid);
    *serial = p ? p->serial : 0;
    rcu_read_unlock();
    return p != NULL;
}

void procfs_owner_chown(const struct vpath *vp, const struct synth_owner *held, uint32_t uid,
                        uint32_t gid)
{
    struct synth_owner *o;
    int node[4];
    uint64_t detached = 0, serial;
    uint32_t flags;

    if (held && held->kept) {
        k_memcpy(node, held->node, sizeof(node));
        detached = held->detached;
    } else if (procfs_resolve_id(vp) < 0 || !procfs_node_of(vp, procfs_resolve_id(vp), node)) {
        return;
    }
    if (held && held->kept) {
        serial = held->serial;
    } else if (!procfs_serial(node[2], &serial)) {
        return;
    }
    flags = spin_lock_irqsave(&procfs_owned_lock);
    for (o = procfs_owned; o; o = o->next) {
        if (o->serial == serial && o->detached == detached && procfs_same_node(o->node, node)) {
            o->uid = uid != (uint32_t)-1 ? uid : o->uid;
            o->gid = gid != (uint32_t)-1 ? gid : o->gid;
        }
    }
    spin_unlock_irqrestore(&procfs_owned_lock, flags);
}

int procfs_fd_link_mode(int pid, int fd, uint32_t *mode)
{
    process_t *p = procfs_proc_ref(pid);
    fd_entry_t copy;
    int open = p && fd_peek(p, fd, &copy, 0) == 0;

    proc_ref_put(p);
    if (!open) {
        return -ENOENT;
    }
    *mode = 0120000u;
    if (!(copy.flags & FD_FLAG_PATH) && (copy.flags & FD_FLAG_READ)) {
        *mode |= 0500u;
    }
    if (!(copy.flags & FD_FLAG_PATH) && (copy.flags & FD_FLAG_WRITE)) {
        *mode |= 0300u;
    }
    return 0;
}

uint32_t procfs_fd_link_ino(const struct vpath *vp, int id)
{
    struct synth_owner *o;
    uint64_t previous = 0;
    uint32_t live = 0, flags;
    int node[4];

    if (!procfs_node_of(vp, id, node)) {
        return procfs_ino_node(vp, id);
    }
    flags = spin_lock_irqsave(&procfs_owned_lock);
    for (o = procfs_owned; o && !live; o = o->next) {
        if (procfs_same_node(o->node, node)) {
            if (!o->detached && procfs_held_pid(o) < 0) {
                o->detached = ++procfs_detached_serial;
            }
            if (!o->detached) {
                live = o->ino;
            } else if (o->detached > previous) {
                previous = o->detached;
            }
        }
    }
    spin_unlock_irqrestore(&procfs_owned_lock, flags);
    if (live) {
        return live;
    }
    return previous ? 0x80000000u | (uint32_t)previous : procfs_ino_node(vp, id);
}

/** Put `o`, which nothing else reaches yet, on the list of kept owners. */
static void owner_list(struct synth_owner *o)
{
    uint32_t flags = spin_lock_irqsave(&procfs_owned_lock);

    o->kept = 1;
    o->next = procfs_owned;
    procfs_owned = o;
    spin_unlock_irqrestore(&procfs_owned_lock, flags);
}

/**
 * Put `o`, the record of a descriptor just opened on `vp` for the process
 * or thread `id`, on `procfs_owned` when its node's inode keeps its owner,
 * and give it and the node's other kept owners the owner of this lookup.
 */
static void procfs_own(struct synth_owner *o, const struct vpath *vp, int id)
{
    uint64_t serial;

    if (!procfs_serial(id, &serial) || o->kept || !procfs_node_of(vp, id, o->node)) {
        return;
    }
    o->serial = serial;
    if (vp->kind == VNODE_PROC_FD_LINK) {
        o->ino = procfs_fd_link_ino(vp, id);
    } else {
        o->ino = procfs_ino_node(vp, id);
    }
    owner_list(o);
    if (procfs_set_owner(o->node) != 0) {
        procfs_owner_drop(o);
    }
}

void procfs_owner_keep(struct synth_owner *o, const struct vpath *vp)
{
    int id = procfs_resolve_id(vp);

    if (id >= 0) {
        procfs_own(o, vp, id);
    }
}

void procfs_owner_copy(struct synth_owner *to, const struct synth_owner *from)
{
    *to = *from;
    owner_list(to);
}

void procfs_owner_drop(struct synth_owner *o)
{
    struct synth_owner **pp = &procfs_owned;
    uint32_t flags;

    if (!o->kept) {
        return;
    }
    flags = spin_lock_irqsave(&procfs_owned_lock);
    while (*pp && *pp != o) {
        pp = &(*pp)->next;
    }
    if (*pp == o) {
        *pp = o->next;
    }
    o->kept = 0;
    spin_unlock_irqrestore(&procfs_owned_lock, flags);
}

int procfs_lookup_owner(const struct vpath *vp)
{
    int node[4];
    int id = procfs_resolve_id(vp);

    if (id >= 0 && procfs_node_of(vp, id, node)) {
        return procfs_set_owner(node);
    }
    if (vp->kind == VNODE_PROC_FD_LINK || vp->kind == VNODE_PROC_FDINFO) {
        return -ENOENT;
    }
    return 0;
}

int procfs_fd_owner(struct fd_entry *e, uint32_t *uid, uint32_t *gid)
{
    const struct procfs_file *f;

    if (!e || e->type != FD_TYPE_PROC || !e->priv) {
        return -1;
    }
    f = (const struct procfs_file *)e->priv;
    if (!f->own.kept) {
        return -1;
    }
    *uid = f->own.uid;
    *gid = f->own.gid;
    return f->origin_file == SYNTH_PROC_OOM_ADJ || f->origin_file == SYNTH_PROC_COMM ||
           f->origin_file == SYNTH_PROC_SCHED || f->origin_file == SYNTH_PROC_AUTOGROUP ||
           procfs_is_idmap(f->origin_file);
}

int procfs_fdinfo_access(const struct fd_entry *e, int use_real)
{
    const struct synth_owner *own = NULL;
    int may;

    if (e->priv) {
        if (e->type == FD_TYPE_PROC) {
            own = &((const struct procfs_file *)e->priv)->own;
        } else if (e->type == FD_TYPE_SYNTH_PATH) {
            own = &((const struct synth_path *)e->priv)->own;
        } else if (e->type == FD_TYPE_SYNTH_DIR) {
            own = &((const struct synth_dir *)e->priv)->own;
        }
    }
    if (!own || !own->kept ||
        (own->node[0] != VNODE_PROC_FDINFO && own->node[0] != VNODE_PROC_FDINFO_DIR)) {
        return 0;
    }
    may = procfs_may_read_as(own->node[2], use_real); /* before the look: a reaped one is gone */
    if (procfs_held_pid(own) < 0) {
        return -ESRCH;
    }
    return may ? 0 : -EACCES;
}

int procfs_fd_writable(struct fd_entry *e)
{
    const struct procfs_file *f;

    if (!e || e->type != FD_TYPE_PROC || !e->priv) {
        return 0;
    }
    f = (const struct procfs_file *)e->priv;
    if (f->origin_file == SYNTH_SYS_UEVENT) {
        if (f->origin_task >> 8 == SYSFS_REG) {
            return sysfs_node_writable(f->origin_pid) ? (int)sysfs_node_mode(f->origin_pid) : 0;
        }
        return sysfs_attr_writable(f->origin_task >> 8, f->origin_task & 255) ? 0644 : 0;
    }
    if (f->origin_file == SYNTH_PROC_IRQ_AFFINITY) {
        return f->origin_task == 0 ? 0644 : 0444;
    }
    if (f->origin_file == SYNTH_PROC_ACPI_CALL) {
        return 0600;
    }
    if (f->origin_file == SYNTH_PROC_ASOUND && asound_mode(f->origin_pid) == 0644) {
        return 0644;
    }
    if (f->origin_file == SYNTH_PROC_SYSCTL) {
        return (int)synth_sys_mode(f->origin_pid);
    }
    return 0;
}

/** Whether `c` is a space as Linux's `isspace` has it: a space, a tab, a
 * newline, a vertical tab, a form feed, a carriage return, or the byte 0xa0,
 * the no-break space of Latin-1, whose classes Linux's table has. */
static int oom_space(char c)
{
    return c == ' ' || (c >= '\t' && c <= '\r') || (unsigned char)c == 0xA0;
}

/** The value of the digit `c` in any base up to 16, or 16 for none. */
static uint32_t oom_digit(char c)
{
    if (c >= '0' && c <= '9') {
        return (uint32_t)(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
        return (uint32_t)(c - 'a') + 10u;
    }
    if (c >= 'A' && c <= 'F') {
        return (uint32_t)(c - 'A') + 10u;
    }
    return 16u;
}

/**
 * Read the integer of the NUL-ended text `s` into `*v` as Linux's
 * oom_score_adj reads a write, `kstrtoint` in base 0 of the text with its
 * spaces stripped at both ends: a sign, then a decimal number, a hexadecimal
 * one after `0x` or an octal one after `0`. 0, -EINVAL for text that is no
 * such number, or -ERANGE for a number an int does not hold.
 *
 * The whole text is read before the number is judged, as `kstrtoint` reads
 * it through a conversion wider than an int, which a write's 12 bytes cannot
 * pass: text that is no number is EINVAL however many digits it begins with.
 */
static int oom_parse(const char *s, int32_t *v)
{
    const char *end = s + k_strlen(s);
    uint32_t base = 10, mag = 0, limit = 0x7FFFFFFFu, d;
    int neg = 0, digits = 0, over = 0;

    while (oom_space(*s)) {
        s++;
    }
    while (end > s && oom_space(end[-1])) {
        end--;
    }
    if (*s == '-' || *s == '+') {
        neg = *s == '-';
        s++;
    }
    if (neg) {
        limit = 0x80000000u;
    }
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X') && oom_digit(s[2]) < 16u) {
        base = 16;
        s += 2;
    } else if (s[0] == '0') {
        base = 8;
    }
    for (; s < end; s++, digits++) {
        d = oom_digit(*s);
        if (d >= base) {
            return -EINVAL;
        }
        if (over || mag > (limit - d) / base) {
            over = 1;
        } else {
            mag = mag * base + d;
        }
    }
    if (digits == 0) {
        return -EINVAL;
    }
    if (over) {
        return -ERANGE;
    }
    *v = neg ? (int32_t)(0u - mag) : (int32_t)mag;
    return 0;
}

/** The kernel's id of the process or thread whose `oom_score_adj`, `comm`,
 * `sched` or `autogroup` `f` opened, while that process lives: -1 once it
 * has been reaped, even when its id has gone to another process since, as
 * Linux's `get_proc_task` finds no task in the inode's struct pid. */
static int procfs_file_pid(const struct procfs_file *f)
{
    return procfs_held_pid(&f->own);
}

/**
 * Read /proc/<pid>/oom_score_adj: the adjustment of the process the
 * descriptor was opened on, as it is at this read, and a newline, from the
 * descriptor's offset, which moves past what is read. -ESRCH once the
 * process has been reaped, even when its id has gone to another since.
 */
static int32_t procfs_oom_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    struct procfs_file *f = (struct procfs_file *)e->priv;
    process_t *p = f ? procfs_proc_ref(procfs_file_pid(f)) : NULL;
    uint32_t off = e->ofd->offset > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)e->ofd->offset;
    struct procfs_text t;
    uint32_t n = 0;

    if (!p) {
        return -ESRCH;
    }
    procfs_text_init(&t);
    ap_int(&t, p->tg->oom_score_adj);
    proc_ref_put(p);
    ap_ch(&t, '\n');
    if (t.nomem) {
        kfree(t.buf);
        return -ENOMEM;
    }
    if (off < (uint32_t)t.len) {
        n = (uint32_t)t.len - off < count ? (uint32_t)t.len - off : count;
        if (copy_to_user(buf, t.buf + off, n) != 0) {
            kfree(t.buf);
            return -EFAULT;
        }
    }
    kfree(t.buf);
    e->ofd->offset = off + n;
    return (int32_t)n;
}

/**
 * Write /proc/<pid>/oom_score_adj: the first 12 bytes of `buf` are an
 * integer from -1000 to 1000, as `oom_parse` reads it, which becomes the
 * adjustment of the process's thread group and of every other process that
 * shares its address space (`mem_oom_adjust`). A value below the group's
 * floor, `oom_score_adj_min`, needs a caller with CAP_SYS_RESOURCE, whose
 * write sets the floor as well, as on Linux. The bytes taken, at most 12,
 * or -EFAULT, -EINVAL for text that is no integer or one out of the range,
 * -ERANGE for one an int does not hold, -ESRCH once the process has been
 * reaped, or -EACCES. One write at a time, as Linux's `oom_adj_mutex` has it,
 * since the floor is judged before the adjustment is set.
 */
static int32_t procfs_oom_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    static struct mutex oom_adj_mutex = PROCFS_MUTEX("oom_adj_mutex");
    struct procfs_file *f = (struct procfs_file *)e->priv;
    char text[13];
    uint32_t n = count < sizeof(text) - 1u ? count : (uint32_t)sizeof(text) - 1u;
    process_t *p;
    int32_t v;
    int rc;

    k_memset(text, 0, sizeof(text));
    if (copy_from_user(text, buf, n) != 0) {
        return -EFAULT;
    }
    rc = oom_parse(text, &v);
    if (rc != 0) {
        return rc;
    }
    if (v < OOM_SCORE_ADJ_MIN || v > OOM_SCORE_ADJ_MAX) {
        return -EINVAL;
    }
    p = f ? procfs_proc_ref(procfs_file_pid(f)) : NULL;
    if (!p) {
        return -ESRCH;
    }
    mutex_lock(&oom_adj_mutex);
    rc = mem_oom_adjust(p, v);
    mutex_unlock(&oom_adj_mutex);
    proc_ref_put(p);
    return rc != 0 ? rc : (int32_t)n;
}

static const struct file_ops procfs_oom_ops = {
    procfs_oom_read, procfs_oom_write, procfs_poll, procfs_ioctl, procfs_close, NULL, NULL,
    PROC_FREE};

/** Which of the user namespace's files `file` is, NS_MAP_ (proc/ns.h). */
static int idmap_which(int file)
{
    return file == SYNTH_PROC_GID_MAP     ? NS_MAP_GID
           : file == SYNTH_PROC_SETGROUPS ? NS_MAP_SETGROUPS
                                          : NS_MAP_UID;
}

/** /proc/<pid>/uid_map, gid_map or setgroups, `file`: the maps of the
 * process's user namespace as the reader sees them (`ns_map_text`). */
static int procfs_gen_idmap(struct procfs_text *t, process_t *p, int file)
{
    char *text;

    text = kmalloc(NS_MAP_TEXT_MAX);
    if (!text) {
        t->nomem = 1;
        return t->len;
    }
    rcu_read_lock();
    ns_map_text(proc_userns(p), idmap_which(file), current_proc, text, NS_MAP_TEXT_MAX);
    rcu_read_unlock();
    ap_str(t, text);
    kfree(text);
    return t->len;
}

/** Read a user namespace's file, a `comm`, a `sched` or an `autogroup`
 * opened for writing as well: its text at this read, from the description's
 * offset; -ESRCH once the process has been reaped. */
static int32_t procfs_idmap_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    struct procfs_file *f = (struct procfs_file *)e->priv;
    uint32_t off = e->ofd->offset > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)e->ofd->offset;
    struct procfs_text t;
    uint32_t n = 0;
    int idmap = f->origin_file != SYNTH_PROC_COMM && f->origin_file != SYNTH_PROC_SCHED &&
                f->origin_file != SYNTH_PROC_AUTOGROUP;
    process_t *p = procfs_proc_ref(idmap ? f->origin_pid : procfs_file_pid(f));
    int rc;

    if (!p) {
        return -ESRCH;
    }
    procfs_text_init(&t);
    rc = f->origin_file == SYNTH_PROC_COMM        ? procfs_gen_comm(&t, p)
         : f->origin_file == SYNTH_PROC_SCHED     ? procfs_gen_sched(&t, p)
         : f->origin_file == SYNTH_PROC_AUTOGROUP ? procfs_gen_autogroup(&t, p)
                                                  : procfs_gen_idmap(&t, p, f->origin_file);
    proc_ref_put(p);
    if (rc < 0 || t.nomem) {
        kfree(t.buf);
        return t.nomem ? -ENOMEM : -ESRCH;
    }
    if (off < (uint32_t)t.len) {
        n = (uint32_t)t.len - off < count ? (uint32_t)t.len - off : count;
        if (copy_to_user(buf, t.buf + off, n) != 0) {
            kfree(t.buf);
            return -EFAULT;
        }
    }
    kfree(t.buf);
    e->ofd->offset = off + n;
    return (int32_t)n;
}

/* The bytes a write of a map must stay under, a page, as on Linux. */
#define IDMAP_WRITE_MAX 4096u

/** Write a user namespace's map or its setgroups, as `ns_map_write` takes
 * it, from the `count` bytes of `buf`, fewer than IDMAP_WRITE_MAX, at
 * offset 0: what `ns_map_write` returns, -EINVAL at another offset or for
 * a page or more, -EFAULT, -ENOMEM, or -ESRCH once the process has been
 * reaped. */
static int32_t procfs_idmap_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    struct procfs_file *f = (struct procfs_file *)e->priv;
    process_t *p = procfs_proc_ref(f->origin_pid);
    struct ns_common *ns;
    char *text;
    int32_t rc;

    if (!p) {
        return -ESRCH;
    }
    ns = ns_of(p, NS_USER);
    proc_ref_put(p);
    if (e->ofd->offset != 0 || count >= IDMAP_WRITE_MAX) {
        ns_put(ns);
        return -EINVAL;
    }
    text = kmalloc(count + 1u);
    if (!text) {
        rc = -ENOMEM;
    } else if (copy_from_user(text, buf, count) != 0) {
        rc = -EFAULT;
    } else {
        rc = ns_map_write((struct userns *)ns, idmap_which(f->origin_file), text, count,
                          current_proc);
    }
    kfree(text);
    ns_put(ns);
    return rc;
}

static const struct file_ops procfs_idmap_ops = {
    procfs_idmap_read, procfs_idmap_write, procfs_poll, procfs_ioctl, procfs_close, NULL, NULL,
    PROC_FREE};

/**
 * Write /proc/<pid>/comm or /proc/<pid>/task/<tid>/comm as Linux's
 * `comm_write` does: the first 15 bytes of `buf`, NUL-padded, become the
 * thread's name, whatever they hold, a newline included. Only a thread of
 * the writer's own thread group is renamed. `count`, all of it taken even
 * when cut, or -EFAULT, -EINVAL for a thread of another group, or -ESRCH
 * once the thread has been reaped.
 */
static int32_t procfs_comm_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    struct procfs_file *f = (struct procfs_file *)e->priv;
    char name[sizeof(((process_t *)0)->comm)];
    uint32_t n = count < sizeof(name) - 1u ? count : (uint32_t)sizeof(name) - 1u;
    process_t *p;
    int rc = 0;

    k_memset(name, 0, sizeof(name));
    if (copy_from_user(name, buf, n) != 0) {
        return -EFAULT;
    }
    p = procfs_proc_ref(procfs_file_pid(f));
    if (!p) {
        return -ESRCH;
    }
    if (p->tg != current_proc->tg) {
        rc = -EINVAL;
    } else {
        k_memcpy(p->comm, name, sizeof(name));
    }
    proc_ref_put(p);
    return rc != 0 ? rc : (int32_t)count;
}

static const struct file_ops procfs_comm_ops = {
    procfs_idmap_read, procfs_comm_write, procfs_poll, procfs_ioctl, procfs_close, NULL, NULL,
    PROC_FREE};

/** Write /proc/<pid>/sched or /proc/<pid>/task/<tid>/sched as Linux's
 * `sched_write` does: whatever `buf` holds, the thread's schedstats are
 * cleared (`procfs_sched_clear`). `count`, or -ESRCH once the thread has
 * been reaped. */
static int32_t procfs_sched_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    struct procfs_file *f = (struct procfs_file *)e->priv;
    int rc = procfs_sched_clear(procfs_file_pid(f));

    (void)buf;
    return rc != 0 ? rc : (int32_t)count;
}

static const struct file_ops procfs_sched_ops = {
    procfs_idmap_read, procfs_sched_write, procfs_poll, procfs_ioctl, procfs_close, NULL, NULL,
    PROC_FREE};

/* Linux's PROC_NUMBUF, the bytes of a number written to a /proc/<pid> file
 * with its NUL. */
#define PROCFS_NUMBUF 13

/**
 * Set the nice value of the session group of the process `e` names, as a
 * write to /proc/<pid>/autogroup does on Linux 6.12 (`sched_autogroup_write`,
 * fs/proc/base.c:1550-1579): the first 12 bytes, with the white space
 * around them taken off, are an int by kstrtoint with base 0, which
 * `autogroup_nice` checks and stores. The bytes taken, `count` clamped to
 * 12 as Linux clamps it before the copy, whatever the offset, which stays;
 * -EINVAL or -ERANGE for text that is no such int, -ESRCH once the
 * process has been reaped, -EFAULT, or `autogroup_nice`'s error.
 */
static int32_t procfs_autogroup_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    struct procfs_file *f = (struct procfs_file *)e->priv;
    char text[PROCFS_NUMBUF];
    uint32_t n = count < PROCFS_NUMBUF - 1 ? count : PROCFS_NUMBUF - 1;
    char *cmp = text, *end;
    long long v;
    process_t *p;
    int rc;

    k_memset(text, 0, sizeof(text));
    if (copy_from_user(text, buf, n) != 0) {
        return -EFAULT;
    }
    while (*cmp == ' ' || (*cmp >= '\t' && *cmp <= '\r')) {
        cmp++;
    }
    end = cmp + k_strlen(cmp);
    while (end > cmp && (end[-1] == ' ' || (end[-1] >= '\t' && end[-1] <= '\r'))) {
        *--end = '\0';
    }
    rc = k_strtoll(cmp, (size_t)(end - cmp), &v);
    if (rc != 0) {
        return rc;
    }
    if (v < -0x7FFFFFFFLL - 1 || v > 0x7FFFFFFFLL) {
        return -ERANGE;
    }
    p = procfs_proc_ref(procfs_file_pid(f));
    if (!p) {
        return -ESRCH;
    }
    rc = autogroup_nice(p, (int)v);
    proc_ref_put(p);
    return rc != 0 ? rc : (int32_t)n;
}

static const struct file_ops procfs_autogroup_ops = {
    procfs_idmap_read, procfs_autogroup_write, procfs_poll, procfs_ioctl, procfs_close, NULL, NULL,
    PROC_FREE};

/**
 * Open /proc/<pid>/uid_map, gid_map, setgroups, comm or sched, `file` of
 * the path `vp`, for writing, or for reading and writing. Who may write a
 * map is the namespace's rule (`ns_map_write`), checked at the write, which
 * must be at the start; a `comm` or a `sched`, whose mode is 0644, takes a
 * writer that owns it (`procfs_oom_owner`) or a privileged one, checked
 * here. -EACCES for an access mode of 3 or a writer who may not, and
 * -ENOENT for no such process.
 */
static int procfs_open_idmap(const struct vpath *vp, int file, int pid, int flags)
{
    struct procfs_file *f;
    fd_entry_t *e;
    uint32_t uid, gid;
    int acc = flags & 3;
    int fd;

    if (acc == 3) {
        return -EACCES;
    }
    if (procfs_oom_owner(pid, &uid, &gid) != 0) {
        return -ENOENT;
    }
    if ((file == SYNTH_PROC_COMM || file == SYNTH_PROC_SCHED || file == SYNTH_PROC_AUTOGROUP) &&
        !proc_capable(current_proc, CAP_DAC_OVERRIDE) && current_fsuid() != uid) {
        return -EACCES;
    }
    f = procfs_file_new();
    if (!f) {
        return -ENOMEM;
    }
    f->origin_pid = pid;
    f->origin_file = file;
    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        kfree(f);
        return fd;
    }
    e = fd_slot(current_proc->fds, fd);
    e->type = FD_TYPE_PROC;
    e->node = NULL;
    e->sock = NULL;
    e->ops = file == SYNTH_PROC_COMM        ? &procfs_comm_ops
             : file == SYNTH_PROC_SCHED     ? &procfs_sched_ops
             : file == SYNTH_PROC_AUTOGROUP ? &procfs_autogroup_ops
                                            : &procfs_idmap_ops;
    e->priv = f;
    f->vp.view = vp->view;
    procfs_own(&f->own, vp, pid);
    e->ofd->offset = 0;
    e->flags = acc == 1 ? FD_FLAG_WRITE : (FD_FLAG_READ | FD_FLAG_WRITE);
    if (flags & PROCFS_O_CLOEXEC) {
        e->flags |= FD_FLAG_CLOEXEC;
    }
    e->ofd->status_flags |= OFD_OPEN_STATUS(flags);
    fd_install(current_proc->fds, fd);
    return fd;
}

/**
 * Open /proc/<pid>/oom_score_adj for reading, writing or both; O_CREAT and
 * O_TRUNC are taken as they are for a file that exists, which is what a
 * shell's redirection asks for. Writing needs a privileged caller or one
 * whose effective user ID owns the file (`procfs_oom_owner`), whose mode is
 * 0644. The descriptor holds the process, `pid` as `procfs_resolve_id`
 * gave it for the path `vp` (`procfs_own`), and no text: each read and
 * write reaches the adjustment as it is then, and none reaches another
 * process that takes the id after this one is reaped.
 */
static int procfs_open_oom(const struct vpath *vp, int pid, int flags)
{
    struct procfs_file *f;
    fd_entry_t *e;
    uint32_t uid, gid;
    int acc = flags & 3;
    int fd;

    if (acc == 3) {
        return -EACCES;
    }
    if (procfs_oom_owner(pid, &uid, &gid) != 0) {
        return -ENOENT;
    }
    if (acc != 0 && !proc_capable(current_proc, CAP_DAC_OVERRIDE) && current_fsuid() != uid) {
        return -EACCES;
    }
    f = procfs_file_new();
    if (!f) {
        return -ENOMEM;
    }
    f->origin_pid = pid;
    f->origin_file = SYNTH_PROC_OOM_ADJ;
    f->origin_task = vp->tid != 0 ? procfs_resolve_pid(vp->pid, vp->view.pidns_ino) : 0;
    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        kfree(f);
        return fd;
    }
    e = fd_slot(current_proc->fds, fd);
    e->type = FD_TYPE_PROC;
    e->node = NULL;
    e->sock = NULL;
    e->ops = &procfs_oom_ops;
    e->priv = f;
    f->vp.view = vp->view;
    procfs_own(&f->own, vp, pid);
    e->ofd->offset = 0;
    e->flags = acc == 0 ? FD_FLAG_READ : acc == 1 ? FD_FLAG_WRITE : (FD_FLAG_READ | FD_FLAG_WRITE);
    if (flags & PROCFS_O_CLOEXEC) {
        e->flags |= FD_FLAG_CLOEXEC;
    }
    e->ofd->status_flags |= OFD_OPEN_STATUS(flags);
    fd_install(current_proc->fds, fd);
    return fd;
}

/* The bytes of a write that Linux's sysctl handlers read, PAGE_SIZE - 1. */
#define SYSCTL_WRITE_MAX 4095u

/* The characters of a number that Linux's `proc_get_long` reads, its sign
 * among them, TMPBUFLEN - 1; one that fills them all is refused. */
#define SYSCTL_NUMBER_MAX 21u

/**
 * Read the digits of a number in base 0 from `tmp`, NUL-ended, at `*at`, as
 * Linux's `strtoul_lenient` reads them: octal after a 0, hexadecimal after
 * 0x and a hexadecimal digit, else decimal. Moves `*at` past them. Returns
 * the number, with `*over` set when an unsigned long does not hold it.
 */
static unsigned long sysctl_digits(const char *tmp, uint32_t *at, int *over)
{
    uint32_t i = *at, base = 10, d;
    unsigned long mag = 0;

    if (tmp[i] == '0') {
        base = 8;
        if ((tmp[i + 1] == 'x' || tmp[i + 1] == 'X') && oom_digit(tmp[i + 2]) < 16u) {
            base = 16;
            i += 2;
        }
    }
    for (; (d = oom_digit(tmp[i])) < base; i++) {
        if (mag > (~0ul - d) / base) {
            *over = 1;
        } else {
            mag = mag * base + d;
        }
    }
    *at = i;
    return mag;
}

/** Move `*at` past the spaces, as `isspace` has them, of the `len` bytes
 * at `s`, as Linux's `proc_skip_spaces` does. */
static void sysctl_skip(const char *s, uint32_t len, uint32_t *at)
{
    while (*at < len && oom_space(s[*at])) {
        (*at)++;
    }
}

/**
 * Read a number from the `len` bytes at `s`, from `*at`, short of `len`, as
 * Linux 6.12's `proc_get_long` reads one with the separators of
 * `proc_wspace_sep` (kernel/sysctl.c): a minus, unless it is the last byte;
 * a digit, which begins a number in base 0, octal after a 0 and
 * hexadecimal after 0x, read in an unsigned long; fewer than
 * SYSCTL_NUMBER_MAX characters with the sign; then a space, a tab, a
 * newline or the end. Moves `*at` past it. Returns 0, with the magnitude in
 * `*mag` and 1 in `*neg` for a minus, or -EINVAL, overflow among its
 * causes.
 */
static int sysctl_get_long(const char *s, uint32_t len, uint32_t *at, unsigned long *mag, int *neg)
{
    char tmp[SYSCTL_NUMBER_MAX + 1];
    uint32_t n = len - *at < SYSCTL_NUMBER_MAX ? len - *at : SYSCTL_NUMBER_MAX, i = 0;
    int over = 0;

    k_memcpy(tmp, s + *at, n);
    tmp[n] = '\0';
    *neg = tmp[0] == '-' && len - *at > 1;
    i = (uint32_t)*neg;
    if (tmp[i] < '0' || tmp[i] > '9') {
        return -EINVAL;
    }
    *mag = sysctl_digits(tmp, &i, &over);
    if (over || i == SYSCTL_NUMBER_MAX) {
        return -EINVAL;
    }
    if (*at + i < len && s[*at + i] != ' ' && s[*at + i] != '\t' && s[*at + i] != '\n') {
        return -EINVAL;
    }
    *at += i;
    return 0;
}

/* The most seconds a file read by `proc_dointvec_jiffies` takes, of either
 * sign, INT_MAX / HZ: as many as the kernel's clock counts in 31 bits. */
#define SYSCTL_SECONDS_MAX (0x7FFFFFFF / TICK_HZ)

/* The /proc/sys files whose values are their owners' int variables: the
 * family of each one's handler in Linux 6.12.115 and the range a write must
 * fall in, its `extra1` and `extra2`, or an int's whole range where it has
 * none (kernel/sysctl.c, mm/util.c, fs/file_table.c, fs/namei.c,
 * mm/page-writeback.c, kernel/watchdog.c, kernel/hung_task.c, kernel/panic.c,
 * kernel/locking/lockdep.c, fs/notify/inotify/inotify_user.c,
 * net/ipv4/sysctl_net_ipv4.c, net/core/sysctl_net_core.c,
 * kernel/sched/core.c). The procfs
 * Readme has the table of every numeric file and its handler.
 */
static const struct {
    int entry;
    int *var;
    int kind; /* SYSCTL_INT, SYSCTL_UINT or SYSCTL_ULONG */
    int min;
    int max;
} sysctl_ints[] = {
    {SYNTH_SYS_PID_MAX, &pid_max, SYSCTL_INT, PID_MAX_MIN, PID_MAX_LIMIT},
    {SYNTH_SYS_INOTIFY_QUEUED, &inotify_max_queued_events, SYSCTL_INT, 0, 0x7FFFFFFF},
    {SYNTH_SYS_INOTIFY_INSTANCES, &inotify_max_user_instances, SYSCTL_ULONG, 0, 0x7FFFFFFF},
    {SYNTH_SYS_INOTIFY_WATCHES, &inotify_max_user_watches, SYSCTL_ULONG, 0, 0x7FFFFFFF},
    {SYNTH_SYS_MAX_MAP_COUNT, &vm_max_map_count, SYSCTL_INT, 0, 0x7FFFFFFF},
    {SYNTH_SYS_OVERCOMMIT_MEMORY, &vm_overcommit_memory, SYSCTL_INT, 0, 2},
    {SYNTH_SYS_SWAPPINESS, &vm_swappiness, SYSCTL_INT, 0, 200},
    {SYNTH_SYS_PAGE_CLUSTER, &vm_page_cluster, SYSCTL_INT, 0, 31},
    {SYNTH_SYS_OVERFLOWGID, &ns_overflowgid, SYSCTL_INT, 0, 65535},
    {SYNTH_SYS_OVERFLOWUID, &ns_overflowuid, SYSCTL_INT, 0, 65535},
    {SYNTH_SYS_NR_OPEN, &fd_nr_open, SYSCTL_UINT, FD_NR_OPEN_MIN, FD_NR_OPEN_MAX},
    {SYNTH_SYS_RANDOMIZE_VA_SPACE, &randomize_va_space, SYSCTL_INT, -0x7FFFFFFF - 1, 0x7FFFFFFF},
    {SYNTH_SYS_TCP_KEEPALIVE_TIME, &tcp_keepalive_time, SYSCTL_INT, -SYSCTL_SECONDS_MAX,
     SYSCTL_SECONDS_MAX},
    {SYNTH_SYS_TCP_KEEPALIVE_TIME + 1, &tcp_keepalive_intvl, SYSCTL_INT, -SYSCTL_SECONDS_MAX,
     SYSCTL_SECONDS_MAX},
    {SYNTH_SYS_TCP_KEEPALIVE_TIME + 2, &tcp_keepalive_probes, SYSCTL_UINT, 0, 255},
    {SYNTH_SYS_TCP_KEEPALIVE_TIME + 3, &tcp_mtu_probing, SYSCTL_UINT, 0, 255},
    {SYNTH_SYS_TCP_RETRIES2, &tcp_retries2, SYSCTL_UINT, 0, 255},
    {SYNTH_SYS_PANIC, &panic_timeout, SYSCTL_INT, -0x7FFFFFFF - 1, 0x7FFFFFFF},
    {SYNTH_SYS_PANIC_ON_OOPS, &panic_on_oops, SYSCTL_INT, -0x7FFFFFFF - 1, 0x7FFFFFFF},
    {SYNTH_SYS_WATCHDOG, &watchdog_user_enabled, SYSCTL_INT, 0, 1},
    {SYNTH_SYS_WATCHDOG + 1, &watchdog_softlockup_user_enabled, SYSCTL_INT, 0, 1},
    {SYNTH_SYS_NMI_WATCHDOG, &watchdog_hardlockup_user_enabled, SYSCTL_INT, 0, 1},
    {SYNTH_SYS_WATCHDOG + 3, &watchdog_thresh, SYSCTL_INT, 0, 60},
    {SYNTH_SYS_WATCHDOG + 4, &softlockup_panic, SYSCTL_INT, 0, 1},
    {SYNTH_SYS_WATCHDOG + 5, &hardlockup_panic, SYSCTL_INT, 0, 1},
    {SYNTH_SYS_WATCHDOG + 6, &sysctl_softlockup_all_cpu_backtrace, SYSCTL_INT, 0, 1},
    {SYNTH_SYS_WATCHDOG + 7, &sysctl_hardlockup_all_cpu_backtrace, SYSCTL_INT, 0, 1},
    {SYNTH_SYS_WATCHDOG + 8, &sysctl_hung_task_all_cpu_backtrace, SYSCTL_INT, 0, 1},
    {SYNTH_SYS_WATCHDOG + 9, &sysctl_hung_task_panic, SYSCTL_INT, 0, 1},
    {SYNTH_SYS_WATCHDOG + 10, &sysctl_hung_task_check_count, SYSCTL_INT, 0, 0x7FFFFFFF},
    {SYNTH_SYS_HUNG_TASK_WARNINGS, &sysctl_hung_task_warnings, SYSCTL_INT, -1, 0x7FFFFFFF},
    {SYNTH_SYS_PROTECTED_FIFOS, &vfs_protected_fifos, SYSCTL_INT, 0, 2},
    {SYNTH_SYS_PROTECTED_FIFOS + 1, &vfs_protected_hardlinks, SYSCTL_INT, 0, 1},
    {SYNTH_SYS_PROTECTED_FIFOS + 2, &vfs_protected_regular, SYSCTL_INT, 0, 2},
    {SYNTH_SYS_PROTECTED_SYMLINKS, &vfs_protected_symlinks, SYSCTL_INT, 0, 1},
    {SYNTH_SYS_DIRTY_BACKGROUND_RATIO, &dirty_background_ratio, SYSCTL_INT, 0, 100},
    {SYNTH_SYS_DIRTY_EXPIRE, &dirty_expire_interval, SYSCTL_INT, 0, 0x7FFFFFFF},
    {SYNTH_SYS_DIRTY_RATIO, &vm_dirty_ratio, SYSCTL_INT, 0, 100},
    {SYNTH_SYS_DIRTY_WRITEBACK, &dirty_writeback_interval, SYSCTL_INT, -0x7FFFFFFF - 1, 0x7FFFFFFF},
    {SYNTH_SYS_DIRTYTIME_EXPIRE, &dirtytime_expire_interval, SYSCTL_INT, 0, 0x7FFFFFFF},
    {SYNTH_SYS_LOCK_STAT, &sleep_lock_stat, SYSCTL_INT, -0x7FFFFFFF - 1, 0x7FFFFFFF},
    {SYNTH_SYS_NETDEV_MAX_BACKLOG, &netdev_max_backlog, SYSCTL_INT, -0x7FFFFFFF - 1, 0x7FFFFFFF},
    {SYNTH_SYS_NETDEV_BUDGET, &netdev_budget, SYSCTL_INT, -0x7FFFFFFF - 1, 0x7FFFFFFF},
    {SYNTH_SYS_NETDEV_BUDGET_USECS, &netdev_budget_usecs, SYSCTL_INT, 2 * 1000000 / TICK_HZ,
     0x7FFFFFFF},
    {SYNTH_SYS_SCHED_SCHEDSTATS, &fair_schedstats, SYSCTL_INT, 0, 1}};

/** The value of the scheduler's /proc/sys file `entry`, from
 * SYNTH_SYS_SCHED_AUTOGROUP to SYNTH_SYS_SCHED_RT_RUNTIME, as the
 * scheduler holds it. */
static int sysctl_sched_value(int entry)
{
    int period, runtime;

    switch (entry) {
    case SYNTH_SYS_SCHED_AUTOGROUP:
        return autogroup_enabled();
    case SYNTH_SYS_SCHED_RR_TIMESLICE:
        return sched_rr_timeslice_ms();
    default:
        sched_rt_bandwidth(&period, &runtime);
        return entry == SYNTH_SYS_SCHED_RT_PERIOD ? period : runtime;
    }
}

/**
 * Store `v`, written to the scheduler's /proc/sys file `entry`, as Linux
 * 6.12's handlers do: kernel/sched_autogroup_enabled takes 0 or 1
 * (`proc_dointvec_minmax`, kernel/sched/autogroup.c:12-21);
 * sched_rr_timeslice_ms takes any int, of which one at or below 0 restores
 * the default (`sched_rr_handler`, kernel/sched/rt.c:2966-2987);
 * sched_rt_period_us takes 1 to INT_MAX and sched_rt_runtime_us -1 to the
 * period, and either is refused when it would leave the runtime, other
 * than -1, above the period (`sched_rt_handler`, rt.c:2906-2964), under a
 * mutex as there, since a write of one is judged beside the other and stores
 * both. 0 or -EINVAL, which changes nothing.
 */
static int sysctl_sched_store(int entry, int32_t v)
{
    static struct mutex rt_mutex = PROCFS_MUTEX("sched_rt_sysctl");
    int period, runtime, rc;

    switch (entry) {
    case SYNTH_SYS_SCHED_AUTOGROUP:
        if (v < 0 || v > 1) {
            return -EINVAL;
        }
        autogroup_set_enabled((int)v);
        return 0;
    case SYNTH_SYS_SCHED_RR_TIMESLICE:
        sched_set_rr_timeslice_ms((int)v);
        return 0;
    default:
        break;
    }
    mutex_lock(&rt_mutex);
    sched_rt_bandwidth(&period, &runtime);
    if (entry == SYNTH_SYS_SCHED_RT_PERIOD) {
        rc = v < 1 ? -EINVAL : sched_set_rt_bandwidth((int)v, runtime);
    } else {
        rc = v < -1 || v > period ? -EINVAL : sched_set_rt_bandwidth(period, (int)v);
    }
    mutex_unlock(&rt_mutex);
    return rc;
}

/** The index in `sysctl_ints` of the /proc/sys file `entry`, or -1. */
static int sysctl_int(int entry)
{
    int i;

    for (i = 0; i < (int)(sizeof(sysctl_ints) / sizeof(sysctl_ints[0])); i++) {
        if (sysctl_ints[i].entry == entry) {
            return i;
        }
    }
    return -1;
}

/**
 * Store `v`, written to the /proc/sys file `entry`, in the variable of its
 * row of `sysctl_ints`: -EINVAL out of the row's range; a scheduler's file
 * as `sysctl_sched_store` takes it; and for another file without a row, 0,
 * its only value, is taken and any other is -EINVAL. A
 * write that changes `watchdog`, `soft_watchdog`, `nmi_watchdog` or
 * `watchdog_thresh` restarts the lockup detectors, as Linux's
 * `proc_watchdog_common` and `proc_watchdog_thresh` do (kernel/watchdog.c,
 * :1034-1050): before the store as well as after it, so that a tick in
 * between reads the new value against timestamps touched at the first
 * restart, and a timer that checked the generation before the first and
 * reads the new value sees it moved and returns (`watchdog_timer_fn`), as
 * Linux stores the threshold only once the timers have stopped
 * (:867-880), and one write at a time, as its `watchdog_mutex` has it; and a
 * write of the hung-task detector's timeout or interval
 * wakes it. A write of vm/dirty_background_ratio clears
 * dirty_background_bytes, and one that changes vm/dirty_ratio clears
 * dirty_bytes, as Linux's `dirty_background_ratio_handler` and
 * `dirty_ratio_handler` do (mm/page-writeback.c); a write of a vm setting
 * wakes the flusher, as Linux's `dirty_writeback_centisecs_handler` does,
 * for a look with the new value. 0 on success.
 */
static int sysctl_int_write(int entry, int32_t v)
{
    static struct mutex watchdog_mutex = PROCFS_MUTEX("watchdog_mutex");
    int i, old, detector;

    i = sysctl_int(entry);
    if (i < 0 && entry >= SYNTH_SYS_SCHED_AUTOGROUP && entry <= SYNTH_SYS_SCHED_RT_RUNTIME) {
        return sysctl_sched_store(entry, v);
    }
    if (i < 0) {
        return v == 0 ? 0 : -EINVAL;
    }
    if (v < sysctl_ints[i].min || v > sysctl_ints[i].max) {
        return -EINVAL;
    }
    detector = entry >= SYNTH_SYS_WATCHDOG && entry <= SYNTH_SYS_WATCHDOG + 3;
    if (detector) {
        mutex_lock(&watchdog_mutex);
    }
    old = *sysctl_ints[i].var;
    if (detector && old != (int)v) {
        watchdog_reconfigure();
    }
    *sysctl_ints[i].var = (int)v;
    if (detector) {
        if (old != (int)v) {
            watchdog_reconfigure();
        }
        mutex_unlock(&watchdog_mutex);
    }
    if (entry == SYNTH_SYS_DIRTY_BACKGROUND_RATIO) {
        dirty_background_bytes = 0;
    } else if (entry == SYNTH_SYS_DIRTY_RATIO && old != (int)v) {
        vm_dirty_bytes = 0;
    }
    if (entry >= SYNTH_SYS_DIRTY_BACKGROUND_BYTES && entry <= SYNTH_SYS_DIRTYTIME_EXPIRE) {
        writeback_kick();
    }
    return 0;
}

/** Append a random UUID of version 4 as Linux's kernel/random files give
 * one: 36 characters in five groups of hexadecimal digits. */
static void ap_uuid(struct procfs_text *t, const uint8_t *b)
{
    static const char digits[] = "0123456789abcdef";
    int i;

    for (i = 0; i < 16; i++) {
        uint8_t v = b[i];

        if (i == 6) {
            v = (uint8_t)((v & 0x0Fu) | 0x40u);
        } else if (i == 8) {
            v = (uint8_t)((v & 0x3Fu) | 0x80u);
        }
        if (i == 4 || i == 6 || i == 8 || i == 10) {
            ap_ch(t, '-');
        }
        ap_ch(t, digits[v >> 4]);
        ap_ch(t, digits[v & 15u]);
    }
}

/** The `which` of nd6.h, or of netconf.h, whose values are the same, for
 * the net/ipv6/conf or net/ipv4/conf directory `dir`, a number
 * `synth_sys_ipv6` or `synth_sys_ipv4` gave: `all`, `default`, or the index
 * of the interface in that slot, -ENODEV when there is none. */
static int sysctl_ipv6_which(int dir)
{
    int index;

    if (dir <= SYNTH_CONF_DEFAULT) {
        return dir == SYNTH_CONF_ALL ? ND6_CONF_ALL : ND6_CONF_DEFAULT;
    }
    index = sysfs_net_slot(dir - SYNTH_CONF_DEFAULT, NULL);
    return index > 0 ? index : -ENODEV;
}

/* The ND6_ setting of each SYNTH_IPV6_ file but stable_secret. */
static const int sysctl_ipv6_keys[SYNTH_IPV6_KEYS] = {
    ND6_ACCEPT_RA,         ND6_AUTOCONF,
    ND6_DISABLE_IPV6,      ND6_FORWARDING,
    ND6_HOP_LIMIT,         ND6_KEEP_ADDR_ON_DOWN,
    ND6_MAX_ADDRESSES,     ND6_MTU,
    ND6_RA_DEFRTR_METRIC,  ND6_RTR_SOLICIT_INTERVAL,
    ND6_RTR_SOLICITS,      -1,
    ND6_TEMP_PREFERED_LFT, ND6_TEMP_VALID_LFT,
    ND6_USE_TEMPADDR};

/* The NETCONF4_ setting of each SYNTH_IPV4_ file. */
static const int sysctl_ipv4_keys[SYNTH_IPV4_KEYS] = {NETCONF4_PROMOTE_SECONDARIES,
                                                      NETCONF4_FORWARDING};

typedef char ipv4_which_fits
    [(NETCONF4_CONF_ALL == ND6_CONF_ALL && NETCONF4_CONF_DEFAULT == ND6_CONF_DEFAULT) ? 1 : -1];

/* The length of a stable secret's text as Linux's `%pI6` writes it, eight
 * groups of four hexadecimal digits, and the most of it a write leaves,
 * IPV6_MAX_STRLEN less the terminator (net/ipv6/addrconf.c). */
#define SECRET_TEXT_LEN 39u
#define SECRET_TEXT_MAX 45u

/** Write the address `a` into `out`, of at least SECRET_TEXT_LEN + 1
 * bytes, as Linux's `%pI6` writes it: eight groups of four lowercase
 * hexadecimal digits, each but the last followed by a colon. */
static void secret_format(const uint8_t *a, char *out)
{
    static const char hex[] = "0123456789abcdef";
    int i, n = 0;

    for (i = 0; i < IP6_ADDR_LEN; i++) {
        out[n++] = hex[a[i] >> 4];
        out[n++] = hex[a[i] & 15];
        if ((i & 1) != 0 && i < IP6_ADDR_LEN - 1) {
            out[n++] = ':';
        }
    }
    out[n] = '\0';
}

/**
 * The text of the net/ipv6/conf file `key` of the directory `dir`,
 * appended to `t`: the setting, ra_defrtr_metric unsigned, as Linux's
 * `proc_douintvec_minmax` gives it, or the stable secret as Linux's
 * `addrconf_sysctl_stable_secret` writes it (`secret_format`).
 * Returns 0, -EIO for a secret not written, as Linux reads one, or -ENODEV
 * for an interface gone.
 */
static int sysctl_ipv6_text(struct procfs_text *t, int dir, int key)
{
    int which = sysctl_ipv6_which(dir);
    uint8_t secret[IP6_ADDR_LEN];
    char text[SECRET_TEXT_LEN + 1];
    int32_t v;
    int rc;

    if (which == -ENODEV) {
        return which;
    }
    if (key == SYNTH_IPV6_STABLE_SECRET) {
        rc = nd6_secret_get(which, secret);
        if (rc == 0) {
            secret_format(secret, text);
            ap_str(t, text);
            ap_ch(t, '\n');
        }
        return rc;
    }
    rc = nd6_conf_get(which, sysctl_ipv6_keys[key], &v);
    if (rc == 0 && key == SYNTH_IPV6_RA_DEFRTR_METRIC) {
        ap_u32(t, (uint32_t)v);
        ap_ch(t, '\n');
    } else if (rc == 0) {
        ap_int(t, (int)v);
        ap_ch(t, '\n');
    }
    return rc;
}

/** Append the value of the registered /proc/sys file `entry`
 * (`sysctl_register`), for a reader of the user namespace `uns`, or the
 * caller's when `uns` is NULL: 1, or 0 for another file. */
static int sysctl_def_text(struct procfs_text *t, int entry, struct userns *uns)
{
    const struct sysctl_def *def = synth_sys_def(entry);
    long v;

    if (!def) {
        return 0;
    }
    v = def->get(uns ? uns : proc_userns(current_proc));
    if (v < 0) {
        ap_ch(t, '-');
        ap_ulong(t, 0ul - (unsigned long)v);
    } else {
        ap_ulong(t, (unsigned long)v);
    }
    ap_ch(t, '\n');
    return 1;
}

/** Append the host name of the caller's UTS namespace, or with `domain` its
 * domain name. */
static void ap_uts(struct procfs_text *t, int domain)
{
    char name[65];

    uts_names(proc_utsns(current_proc), domain ? NULL : name, domain ? name : NULL);
    ap_str(t, name);
}

/** Append the value of the /proc/sys file `entry` when it is one of a
 * namespace's: kernel/hostname and domainname of the caller's UTS
 * namespace, user/max_mnt_namespaces of the user namespace `uns`, or of
 * the caller's when `uns` is NULL, or kernel/ns_last_pid of the caller's
 * PID namespace: 1, or 0 for another file. */
static int sysctl_ns_text(struct procfs_text *t, int entry, struct userns *uns)
{
    if (entry == SYNTH_SYS_HOSTNAME) {
        ap_uts(t, 0);
    } else if (entry == SYNTH_SYS_DOMAINNAME) {
        ap_uts(t, 1);
    } else if (entry == SYNTH_SYS_MAX_MNT_NAMESPACES) {
        ap_int(t, ns_max_mnt(uns ? uns : proc_userns(current_proc)));
    } else if (entry == SYNTH_SYS_NS_LAST_PID) {
        ap_u32(t, pidns_last_pid());
    } else {
        return 0;
    }
    ap_ch(t, '\n');
    return 1;
}

/** Append the value of the /proc/sys file `entry` when it is an unsigned
 * long or fs/pipe-max-size: 1, or 0 for another file. */
static int sysctl_ulong_text(struct procfs_text *t, int entry)
{
    unsigned long v;

    switch (entry) {
    case SYNTH_SYS_FILE_MAX:
        v = fd_file_max;
        break;
    case SYNTH_SYS_HUNG_TASK_TIMEOUT:
        v = sysctl_hung_task_timeout_secs;
        break;
    case SYNTH_SYS_HUNG_TASK_INTERVAL:
        v = sysctl_hung_task_check_interval_secs;
        break;
    case SYNTH_SYS_DIRTY_BACKGROUND_BYTES:
        v = dirty_background_bytes;
        break;
    case SYNTH_SYS_DIRTY_BYTES:
        v = vm_dirty_bytes;
        break;
    case SYNTH_SYS_PIPE_MAX_SIZE:
        v = pipe_max_size;
        break;
    case SYNTH_SYS_PIPE_USER_PAGES_HARD:
        v = pipe_user_pages_hard;
        break;
    case SYNTH_SYS_PIPE_USER_PAGES_SOFT:
        v = pipe_user_pages_soft;
        break;
    default:
        return 0;
    }
    ap_ulong(t, v);
    ap_ch(t, '\n');
    return 1;
}

/**
 * Append the value of the file `entry` of net/ipv4/conf, or of
 * net/ipv4/ip_forward, which is conf/all/forwarding, of the reader's network
 * namespace: 1 with `*rc` 0 or the negative errno `netconf4_conf_get` gives,
 * or 0 for another entry.
 */
static int sysctl_ipv4_text(struct procfs_text *t, int entry, int *rc)
{
    int32_t v = 0;
    int dir, key, which;

    if (entry == SYNTH_SYS_IP_FORWARD) {
        which = NETCONF4_CONF_ALL;
        key = NETCONF4_FORWARDING;
    } else if (synth_sys_ipv4(entry, &dir, &key) && key >= 0) {
        which = sysctl_ipv6_which(dir);
        key = sysctl_ipv4_keys[key];
    } else {
        return 0;
    }
    *rc = which == -ENODEV ? which : netconf4_conf_get(which, key, &v);
    if (*rc == 0) {
        ap_int(t, (int)v);
        ap_ch(t, '\n');
    }
    return 1;
}

/** Copy kernel/random/boot_id to `out`: drawn by the first reader, under a
 * lock as Linux's bootid_spinlock, so that two first readers see one. */
static void boot_id_get(uint8_t out[16])
{
    static struct spinlock lock = SPINLOCK_INIT_NAMED("boot_id");
    static uint8_t id[16];
    static int drawn;
    uint32_t flags = spin_lock_irqsave(&lock);

    if (!drawn) {
        krandom_bytes(id, sizeof(id));
        drawn = 1;
    }
    k_memcpy(out, id, sizeof(id));
    spin_unlock_irqrestore(&lock, flags);
}

/**
 * The text a read of the /proc/sys file `entry` gives, appended to `t`. It
 * needs no big lock: a value is a word, read once, or has a lock of its own, as
 * the settings of the interfaces have the network's.
 *
 * fs/file-nr is Linux's three figures: the open file descriptions, 0 for
 * the freed ones Linux keeps, and fs/file-max. kernel/random/boot_id is
 * drawn once, at its first read, and stays for the boot;
 * kernel/random/uuid is drawn anew for each read, as Linux draws it. Both
 * come from the kernel's generator, whatever its seed, since neither is a
 * key. A file of net/ipv6/conf is `sysctl_ipv6_text`'s, and one of
 * net/ipv4/conf and ip_forward `sysctl_ipv4_text`'s. A file of user is
 * the user namespace `uns`'s, or the caller's when `uns` is NULL.
 *
 * Returns 0, or a negative errno: -EIO for a stable secret not written.
 */
static int procfs_sysctl_text(struct procfs_text *t, int entry, struct userns *uns)
{
    uint8_t uuid[16];
    int i = sysctl_int(entry);
    int dir, key, rc;

    if (synth_sys_ipv6(entry, &dir, &key) && key >= 0) {
        return sysctl_ipv6_text(t, dir, key);
    }
    if (sysctl_ipv4_text(t, entry, &rc)) {
        return rc;
    }
    if (sysctl_def_text(t, entry, uns) || sysctl_ns_text(t, entry, uns)) {
        return 0;
    } else if (entry >= SYNTH_SYS_WATCHDOG && entry <= SYNTH_SYS_NMI_WATCHDOG) {
        ap_int(t, watchdog_sysctl_value(entry - SYNTH_SYS_WATCHDOG));
        ap_ch(t, '\n');
    } else if (i >= 0) {
        ap_int(t, *sysctl_ints[i].var);
        ap_ch(t, '\n');
    } else if (entry >= SYNTH_SYS_SCHED_AUTOGROUP && entry <= SYNTH_SYS_SCHED_RT_RUNTIME) {
        ap_int(t, sysctl_sched_value(entry));
        ap_ch(t, '\n');
    } else if (entry == SYNTH_SYS_IP_LOCAL_PORT_RANGE) {
        uint32_t r = net_port_range;

        ap_u32(t, NET_PORT_LOW(r));
        ap_ch(t, '\t');
        ap_u32(t, NET_PORT_HIGH(r));
        ap_ch(t, '\n');
    } else if (sysctl_ulong_text(t, entry)) {
        return 0;
    } else if (entry == SYNTH_SYS_FILE_NR) {
        ap_ulong(t, fd_files_open());
        ap_str(t, "\t0\t");
        ap_ulong(t, fd_file_max);
        ap_ch(t, '\n');
    } else if (entry == SYNTH_SYS_BOOT_ID || entry == SYNTH_SYS_UUID) {
        if (entry == SYNTH_SYS_BOOT_ID) {
            boot_id_get(uuid);
        } else {
            krandom_bytes(uuid, sizeof(uuid));
        }
        ap_uuid(t, uuid);
        ap_ch(t, '\n');
    } else {
        ap_str(t, synth_sys_text(entry));
    }
    return 0;
}

/**
 * Whether the /proc/sys file `entry` is a number, read and written by one
 * of Linux's numeric handlers (`sysctl_kind`), and not a string, read by
 * `proc_dostring` as kernel/hostname and domainname, kernel/random's
 * boot_id and uuid and net/ipv6/conf's stable_secret are, and as the fixed
 * texts that hold more than digits, signs and tabs are: kernel/ostype,
 * osrelease and core_pattern.
 */
static int sysctl_numeric(int entry)
{
    const char *text;
    int dir, key;

    if (synth_sys_ipv6(entry, &dir, &key)) {
        return key >= 0 && key != SYNTH_IPV6_STABLE_SECRET;
    }
    if (synth_sys_ipv4(entry, &dir, &key)) {
        return key >= 0;
    }
    if (synth_sys_def(entry)) {
        return 1;
    }
    if (entry == SYNTH_SYS_HOSTNAME || entry == SYNTH_SYS_DOMAINNAME ||
        entry == SYNTH_SYS_BOOT_ID || entry == SYNTH_SYS_UUID) {
        return 0;
    }
    text = synth_sys_text(entry);
    if (!text) {
        return 0;
    }
    for (; *text; text++) {
        if ((*text < '0' || *text > '9') && *text != '-' && *text != '\t' && *text != '\n') {
            return 0;
        }
    }
    return 1;
}

/**
 * The family of Linux 6.12's handler of the writable numeric /proc/sys file
 * `entry`, SYSCTL_INT, SYSCTL_UINT or SYSCTL_ULONG: a row's of
 * `sysctl_ints`; `proc_doulongvec_minmax` for fs/file-max, the pipe page
 * limits, vm's byte counts, user/max_mnt_namespaces and the hung-task
 * timeout and interval (`proc_dohung_task_timeout_secs`);
 * `proc_dopipe_max_size`, which is `proc_douintvec`'s, for
 * fs/pipe-max-size; `proc_douintvec_minmax` for net/ipv6/conf's
 * ra_defrtr_metric; and `proc_dointvec` or its `_minmax` for every other.
 */
static int sysctl_kind(int entry)
{
    int dir, key, i = sysctl_int(entry);

    if (i >= 0) {
        return sysctl_ints[i].kind;
    }
    if (synth_sys_def(entry)) {
        return synth_sys_def(entry)->kind;
    }
    if (synth_sys_ipv6(entry, &dir, &key)) {
        return key == SYNTH_IPV6_RA_DEFRTR_METRIC ? SYSCTL_UINT : SYSCTL_INT;
    }
    switch (entry) {
    case SYNTH_SYS_FILE_MAX:
    case SYNTH_SYS_PIPE_USER_PAGES_HARD:
    case SYNTH_SYS_PIPE_USER_PAGES_SOFT:
    case SYNTH_SYS_DIRTY_BACKGROUND_BYTES:
    case SYNTH_SYS_DIRTY_BYTES:
    case SYNTH_SYS_MAX_MNT_NAMESPACES:
    case SYNTH_SYS_HUNG_TASK_TIMEOUT:
    case SYNTH_SYS_HUNG_TASK_INTERVAL:
        return SYSCTL_ULONG;
    case SYNTH_SYS_PIPE_MAX_SIZE:
        return SYSCTL_UINT;
    default:
        return SYSCTL_INT;
    }
}

/** The directory right under /proc/sys that holds the entry `entry`, or
 * `entry` itself when it is one. */
static int sysctl_top(int entry)
{
    int up;

    while ((up = synth_sys_parent(entry)) > 0) {
        entry = up;
    }
    return entry;
}

/* The access a /proc/sys check asks for, Linux's MAY_WRITE and MAY_READ. */
#define SYSCTL_MAY_WRITE 2
#define SYSCTL_MAY_READ  4

/**
 * Whether the current process may have the access `op`, of SYSCTL_MAY_,
 * to the /proc/sys file `entry`, of the mode `synth_sys_mode` gives, as
 * Linux's sysctl_perm judges it at the open and at each read and write. A
 * file of net gives every class its owner's bits to a holder of
 * CAP_NET_ADMIN (`net_ctl_permissions`), in the first user namespace,
 * which owns the one set of values the stack keeps; a file of user does to
 * a holder of CAP_SYS_RESOURCE in the user namespace `uns` whose limit it
 * is, the one the descriptor's open found, or the caller's when `uns` is
 * NULL, and gives the others read alone (`set_permissions`). Then
 * `test_perm`: an effective uid of 0 takes the owner's bits, an effective
 * or supplementary gid of 0 the group's, any other caller the others'.
 * Capabilities count only as said, so root that dropped them still
 * writes, and a setuid process does not. Returns 1 or 0.
 */
static int sysctl_may(int entry, unsigned op, const struct userns *uns)
{
    const process_t *p = current_proc;
    const struct cred *c = p->cred;
    unsigned mode = synth_sys_mode(entry);
    int top = sysctl_top(entry);
    uint32_t i;

    if (top == SYNTH_SYS_NET && ns_capable(p, NULL, CAP_NET_ADMIN)) {
        mode = ((mode >> 6) & 7) * 0111;
    } else if (top == SYNTH_SYS_USER) {
        if (!uns) {
            uns = proc_userns(p);
        }
        mode = ns_capable(p, uns, CAP_SYS_RESOURCE) ? ((mode >> 6) & 7) * 0111 : 0444;
    }
    if (c->euid == 0) {
        mode >>= 6;
    } else {
        int root_group = c->egid == 0;

        for (i = 0; i < c->ngroups && !root_group; i++) {
            root_group = c->groups[i] == 0;
        }
        if (root_group) {
            mode >>= 3;
        }
    }
    return (op & ~mode & 7) == 0;
}

/**
 * Read a /proc/sys file: its value at this read, from the description's
 * offset, or -EPERM once the reader may no longer read it
 * (`proc_sys_call_handler`). A numeric file reads nothing past
 * offset 0, as Linux's numeric handlers give a read at any other offset
 * nothing (`__do_proc_dointvec`, `__do_proc_douintvec`,
 * `__do_proc_doulongvec_minmax`), so that a read after a write on one
 * descriptor ends at once.
 */
static int32_t procfs_sysctl_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    struct procfs_file *f = (struct procfs_file *)e->priv;
    uint32_t off = e->ofd->offset > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)e->ofd->offset;
    struct procfs_text t;
    uint32_t n = 0;
    int rc;

    if (!sysctl_may(f->origin_pid, SYSCTL_MAY_READ, f->userns)) {
        return -EPERM;
    }
    if (off != 0 && sysctl_numeric(f->origin_pid)) {
        return 0;
    }
    procfs_text_init(&t);
    rc = procfs_sysctl_text(&t, f->origin_pid, f->userns);
    if (rc != 0 || t.nomem) {
        kfree(t.buf);
        return rc != 0 ? rc : -ENOMEM;
    }
    if (off < (uint32_t)t.len) {
        n = (uint32_t)t.len - off < count ? (uint32_t)t.len - off : count;
        if (copy_to_user(buf, t.buf + off, n) != 0) {
            kfree(t.buf);
            return -EFAULT;
        }
    }
    kfree(t.buf);
    e->ofd->offset = off + n;
    return (int32_t)n;
}

/** Whether `bytes` round up to more pages than an unsigned int counts,
 * which Linux's dirty byte settings refuse with ERANGE, keeping the value
 * they had (`dirty_bytes_handler`, mm/page-writeback.c:560). The count is
 * taken without Linux's addition, which wraps for a value within a page of
 * ULONG_MAX and lets it through. */
static int dirty_bytes_too_many(unsigned long bytes)
{
    uint64_t pages = (uint64_t)bytes / PAGE_SIZE + (bytes % PAGE_SIZE != 0);

    return pages > (uint64_t)0xFFFFFFFFu;
}

/**
 * Store `v`, written to the /proc/sys file `entry` whose value is an
 * unsigned long and whose handler is `proc_doulongvec_minmax`: fs/file-max,
 * up to LONG_MAX; fs/pipe-user-pages-hard and fs/pipe-user-pages-soft, any;
 * vm/dirty_background_bytes from 1 and vm/dirty_bytes from two pages, as
 * Linux's minimums are, and up to what rounds to 2^32 - 1 pages
 * (`dirty_bytes_too_many`), which clear dirty_background_ratio and, when
 * changed, dirty_ratio, and wake the flusher
 * (`dirty_background_bytes_handler`, `dirty_bytes_handler`,
 * mm/page-writeback.c); kernel/hung_task_timeout_secs and
 * hung_task_check_interval_secs up to `hung_task_timeout_max`, LONG_MAX /
 * HZ, which wake the detector (`proc_dohung_task_timeout_secs`). Returns 1
 * with 0, -EINVAL or -ERANGE in `*rc`, or 0 for any other file.
 */
static int sysctl_ulong_store(int entry, unsigned long v, int *rc)
{
    *rc = 0;
    switch (entry) {
    case SYNTH_SYS_FILE_MAX:
        if (v > (~0ul >> 1)) {
            *rc = -EINVAL;
        } else {
            fd_file_max = v;
        }
        return 1;
    case SYNTH_SYS_HUNG_TASK_TIMEOUT:
    case SYNTH_SYS_HUNG_TASK_INTERVAL:
        if (v > hung_task_timeout_max) {
            *rc = -EINVAL;
            return 1;
        }
        if (entry == SYNTH_SYS_HUNG_TASK_TIMEOUT) {
            sysctl_hung_task_timeout_secs = v;
        } else {
            sysctl_hung_task_check_interval_secs = v;
        }
        watchdog_sysctl_changed();
        return 1;
    case SYNTH_SYS_PIPE_USER_PAGES_HARD:
        pipe_user_pages_hard = v;
        return 1;
    case SYNTH_SYS_PIPE_USER_PAGES_SOFT:
        pipe_user_pages_soft = v;
        return 1;
    case SYNTH_SYS_DIRTY_BACKGROUND_BYTES:
        *rc = v < 1ul ? -EINVAL : dirty_bytes_too_many(v) ? -ERANGE : 0;
        if (*rc == 0) {
            dirty_background_bytes = v;
            dirty_background_ratio = 0;
            writeback_kick();
        }
        return 1;
    case SYNTH_SYS_DIRTY_BYTES:
        *rc = v < 2ul * PAGE_SIZE                              ? -EINVAL
              : v != vm_dirty_bytes && dirty_bytes_too_many(v) ? -ERANGE
                                                               : 0;
        if (*rc == 0) {
            if (v != vm_dirty_bytes) {
                vm_dirty_ratio = 0;
            }
            vm_dirty_bytes = v;
            writeback_kick();
        }
        return 1;
    default:
        return 0;
    }
}

/**
 * Store `v` in the file `entry` of net/ipv6/conf, through `nd6_conf_set`,
 * or of net/ipv4/conf, through `netconf4_conf_set`, or in net/ipv4/ip_forward,
 * which is `all`'s forwarding, with the result in `*rc`: -ENODEV for an
 * interface gone, and -EINVAL for a value outside the range `nd6_conf_set`
 * takes. Returns 1 for such a file, else 0.
 */
static int sysctl_conf_store(int entry, int32_t v, int *rc)
{
    int dir, key, which;

    if (synth_sys_ipv6(entry, &dir, &key)) {
        which = sysctl_ipv6_which(dir);
        *rc = which == -ENODEV ? which : nd6_conf_set(which, sysctl_ipv6_keys[key], v);
        return 1;
    }
    if (synth_sys_ipv4(entry, &dir, &key)) {
        which = sysctl_ipv6_which(dir);
        *rc = which == -ENODEV ? which : netconf4_conf_set(which, sysctl_ipv4_keys[key], v);
        return 1;
    }
    if (entry == SYNTH_SYS_IP_FORWARD) {
        *rc = netconf4_conf_set(NETCONF4_CONF_ALL, NETCONF4_FORWARDING, v);
        return 1;
    }
    return 0;
}

/**
 * Store the magnitude `mag`, negated when `neg` is 1, written to the
 * registered /proc/sys file `def` (`sysctl_register`) for a writer of the
 * user namespace `uns`, or the caller's when `uns` is NULL: -EINVAL for a
 * value outside `min` to `max`, or what its `set` returns.
 */
static int sysctl_def_store(const struct sysctl_def *def, unsigned long mag, int neg,
                            struct userns *uns)
{
    long v;

    if (neg && mag != 0) {
        /* -mag, which is at least LONG_MIN when mag - 1 is at most LONG_MAX. */
        if (def->min >= 0 || mag - 1ul > (unsigned long)-(def->min + 1)) {
            return -EINVAL;
        }
        v = -(long)(mag - 1ul) - 1;
    } else {
        if (def->max < 0 || mag > (unsigned long)def->max) {
            return -EINVAL;
        }
        v = (long)mag;
    }
    if (v < def->min || v > def->max) {
        return -EINVAL;
    }
    return def->set(uns ? uns : proc_userns(current_proc), v);
}

/**
 * Store the number written to the numeric /proc/sys file `entry`, of the
 * handler family `kind`, given as its magnitude `mag` and 1 in `neg` for a
 * minus, as Linux's handler of the file converts and stores it.
 *
 * SYSCTL_UINT and SYSCTL_ULONG refuse a minus, -0 among them. A
 * SYSCTL_UINT file refuses more than UINT_MAX, but fs/pipe-max-size, whose
 * own conversion refuses more than 2^31 and rounds the rest as Linux's
 * `round_pipe_size` does, so that 0 or 1 sets a page; net/ipv6/conf's
 * ra_defrtr_metric takes 1 to UINT_MAX. A SYSCTL_ULONG file of
 * `sysctl_ulong_store`'s is that function's; user/max_mnt_namespaces is
 * the limit of the user namespace `uns`, or the caller's when `uns` is
 * NULL, from 0 to INT_MAX (`ns_set_max_mnt`). A SYSCTL_INT file takes
 * INT_MIN to INT_MAX, as `do_proc_dointvec_conv` does: kernel/ns_last_pid
 * sets the last number of the caller's PID namespace
 * (`pidns_set_last_pid`), -EPERM unless the caller is privileged over that
 * namespace and -EINVAL out of 0 to pid_max, and a file of net/ipv6/conf
 * or net/ipv4/conf is `sysctl_conf_store`'s. A row of
 * `sysctl_ints` of any family is `sysctl_int_write`'s, -EINVAL out of the
 * row's range. Returns 0, -EINVAL, or the error named.
 */
static int sysctl_num_store(int entry, int kind, unsigned long mag, int neg, struct userns *uns)
{
    int rc, i = sysctl_int(entry);
    int32_t v;

    if (neg && kind != SYSCTL_INT) {
        return -EINVAL;
    }
    if (synth_sys_def(entry)) {
        return sysctl_def_store(synth_sys_def(entry), mag, neg, uns);
    }
    if (kind == SYSCTL_ULONG && sysctl_ulong_store(entry, mag, &rc)) {
        return rc;
    }
    if (entry == SYNTH_SYS_PIPE_MAX_SIZE) {
        if (mag > 0x80000000ul) {
            return -EINVAL;
        }
        pipe_max_size = pipe_round_size((uint32_t)mag);
        return 0;
    }
    /* More than UINT_MAX, which only a 64-bit unsigned long holds. */
    if (kind == SYSCTL_UINT && (mag >> 16) >> 16 != 0) {
        return -EINVAL;
    }
    if (kind != SYSCTL_INT && i >= 0) {
        return mag > (unsigned long)sysctl_ints[i].max ? -EINVAL
                                                       : sysctl_int_write(entry, (int32_t)mag);
    }
    if (entry == SYNTH_SYS_MAX_MNT_NAMESPACES) {
        if (!uns) {
            uns = proc_userns(current_proc);
        }
        return mag > 0x7FFFFFFFul ? -EINVAL : ns_set_max_mnt(uns, (int32_t)mag);
    }
    if (kind == SYSCTL_INT && (neg ? mag > 0x80000000ul : mag > 0x7FFFFFFFul)) {
        return -EINVAL;
    }
    v = neg ? (int32_t)(0u - (uint32_t)mag) : (int32_t)(uint32_t)mag;
    if (sysctl_conf_store(entry, v, &rc)) {
        return rc;
    }
    if (entry == SYNTH_SYS_NS_LAST_PID) {
        return pidns_set_last_pid(v);
    }
    return sysctl_int_write(entry, v);
}

/**
 * Do what Linux's handler of the numeric /proc/sys file `entry` does
 * besides its store, for a write that succeeds and stores nothing: an
 * empty one, or one past offset 0, which Linux takes whole and ignores, as
 * `sysctl_writes_strict` is 1 (`proc_first_pos_non_zero_ignore`), and for
 * net/ipv6/conf's forwarding and disable_ipv6 a write whose number is
 * refused. vm/dirty_background_ratio clears dirty_background_bytes and
 * dirty_background_bytes clears dirty_background_ratio
 * (`dirty_background_ratio_handler`, `dirty_background_bytes_handler`); a
 * hung-task setting wakes the detector (`proc_dohung_task_timeout_secs`);
 * forwarding and disable_ipv6 store their value again, which `all` gives
 * to `default` and every interface (`addrconf_sysctl_forward`,
 * `addrconf_sysctl_disable`, net/ipv6/addrconf.c, which store and pass on
 * the value they had when `proc_dointvec` fails and return 0).
 */
static void sysctl_num_kept(int entry)
{
    int dir, key, which;
    int32_t old;

    if (entry == SYNTH_SYS_DIRTY_BACKGROUND_RATIO) {
        dirty_background_bytes = 0;
    } else if (entry == SYNTH_SYS_DIRTY_BACKGROUND_BYTES) {
        dirty_background_ratio = 0;
    } else if (entry == SYNTH_SYS_HUNG_TASK_TIMEOUT || entry == SYNTH_SYS_HUNG_TASK_INTERVAL) {
        watchdog_sysctl_changed();
    } else if (synth_sys_ipv6(entry, &dir, &key) &&
               (key == SYNTH_IPV6_FORWARDING || key == SYNTH_IPV6_DISABLE)) {
        which = sysctl_ipv6_which(dir);
        if (which != -ENODEV && nd6_conf_get(which, sysctl_ipv6_keys[key], &old) == 0) {
            (void)nd6_conf_set(which, sysctl_ipv6_keys[key], old);
        }
    }
}

/** Whether a refused number written to the /proc/sys file `entry` is
 * nonetheless a success, as for net/ipv6/conf's forwarding and
 * disable_ipv6 (`sysctl_num_kept`). */
static int sysctl_refusal_kept(int entry)
{
    int dir, key;

    return synth_sys_ipv6(entry, &dir, &key) &&
           (key == SYNTH_IPV6_FORWARDING || key == SYNTH_IPV6_DISABLE);
}

/**
 * Store the numbers written to net/ipv4/ip_local_port_range, the text of
 * `n` bytes at `text` from `*at`, as Linux 6.12's `ipv4_local_port_range`
 * takes them through `proc_dointvec_minmax`: one or two numbers, each from
 * 1 to 65535, separated by spaces, the first the range's low end and the
 * second its high end, a lone number keeping the high end; the range is
 * then set unless its high end is below its low end or its low end below
 * 1024 (`net_port_range_set`). `*at` is left past the last number read.
 * Returns 0, or -EINVAL, which changes nothing.
 */
static int sysctl_port_range_store(const char *text, uint32_t n, uint32_t *at)
{
    uint32_t r = net_port_range;
    unsigned long v[2], mag;
    int i, neg, rc;

    v[0] = NET_PORT_LOW(r);
    v[1] = NET_PORT_HIGH(r);
    for (i = 0; i < 2; i++) {
        sysctl_skip(text, n, at);
        if (*at == n) {
            break;
        }
        rc = sysctl_get_long(text, n, at, &mag, &neg);
        if (rc != 0) {
            return rc;
        }
        if (neg || mag < 1ul || mag > 65535ul) {
            return -EINVAL;
        }
        v[i] = mag;
    }
    return i == 0 ? -EINVAL : net_port_range_set((int)v[0], (int)v[1]);
}

/**
 * Write the numeric /proc/sys file `entry` through `e`, `count` bytes at
 * `buf`, as Linux 6.12's handler of the file takes them.
 *
 * An empty write, or one at an offset past 0, stores nothing and returns
 * `count`, moving the offset by it (`sysctl_num_kept`). Otherwise the first
 * SYSCTL_WRITE_MAX bytes are read: spaces, which must not be all of them;
 * a number (`sysctl_get_long`), stored as the file's handler stores it
 * (`sysctl_num_store`), a file of user in the descriptor's user namespace,
 * or ip_local_port_range's one or two (`sysctl_port_range_store`); and the
 * spaces after it, while whatever follows
 * them is left. A SYSCTL_UINT file then returns `count` and leaves the
 * offset where it was (`do_proc_douintvec_w`), so that each write on one
 * descriptor is read from offset 0; any other returns the bytes up to the
 * end of the spaces after the number, and every byte past those read, and
 * moves the offset by them (`__do_proc_dointvec`,
 * `__do_proc_doulongvec_minmax`). Returns that count, or -EINVAL, -EFAULT,
 * -ENOMEM or the store's error, which moves nothing.
 */
static int32_t sysctl_num_write(fd_entry_t *e, int entry, const char __user *buf, uint32_t count)
{
    struct procfs_file *f = (struct procfs_file *)e->priv;
    uint32_t n = count < SYSCTL_WRITE_MAX ? count : SYSCTL_WRITE_MAX, at = 0;
    int kind = sysctl_kind(entry), neg = 0, rc;
    unsigned long mag = 0;
    char *text;

    if (count == 0 || e->ofd->offset != 0) {
        sysctl_num_kept(entry);
        e->ofd->offset += count;
        return (int32_t)count;
    }
    text = kmalloc(n + 1);
    if (!text) {
        return -ENOMEM;
    }
    if (copy_from_user(text, buf, n) != 0) {
        kfree(text);
        return -EFAULT;
    }
    sysctl_skip(text, n, &at);
    if (entry == SYNTH_SYS_IP_LOCAL_PORT_RANGE) {
        rc = sysctl_port_range_store(text, n, &at);
    } else {
        rc = at == n ? -EINVAL : sysctl_get_long(text, n, &at, &mag, &neg);
        if (rc == 0) {
            rc = sysctl_num_store(entry, kind, mag, neg, f->userns);
        }
    }
    sysctl_skip(text, n, &at);
    kfree(text);
    if (rc != 0 && rc != -ENODEV && sysctl_refusal_kept(entry)) {
        sysctl_num_kept(entry);
        return (int32_t)count;
    }
    if (rc != 0) {
        return rc;
    }
    if (kind == SYSCTL_UINT) {
        return (int32_t)count;
    }
    e->ofd->offset += count - (n - at);
    return (int32_t)(count - (n - at));
}

/** Whether `c` is a byte of an IPv6 address's text as Linux's `in6_pton`
 * reads one with no delimiter, which ends the text at any other byte: a
 * hexadecimal digit, a colon or a dot. */
static int secret_char(char c)
{
    char lower = (char)(c | 0x20);

    return (c >= '0' && c <= '9') || (lower >= 'a' && lower <= 'f') || c == ':' || c == '.';
}

/**
 * Write the stable_secret of the net/ipv6/conf directory `dir` through
 * `e`, `count` bytes at `buf`, as Linux 6.12's
 * `addrconf_sysctl_stable_secret` takes them: -EIO for `all`, which has
 * none. The secret's text as a read gives it (`secret_format`), all zeros
 * while none is written, is changed as `proc_dostring` changes a string,
 * `sysctl_writes_strict` being 1: from the description's offset, when that
 * is within the text, the written bytes up to the first newline or NUL
 * replace the rest, the whole at most SECRET_TEXT_MAX bytes, and the
 * offset moves by `count`; for an empty write, or at an offset past the
 * text, the text and the offset stay as they were. The text up to its
 * first byte that is no part of an address (`secret_char`) then becomes
 * the secret, so that the last two leave it as it was and mark it
 * written; -EIO for text that is no address. Returns `count`, -ENODEV for
 * an interface gone, or -EFAULT, each of the errors moving nothing.
 */
static int32_t sysctl_secret_write(fd_entry_t *e, int dir, const char __user *buf, uint32_t count)
{
    uint8_t secret[IP6_ADDR_LEN];
    char text[SECRET_TEXT_MAX + 1];
    uint64_t off = e->ofd->offset;
    int splice = count != 0 && off <= SECRET_TEXT_LEN;
    int which = sysctl_ipv6_which(dir), rc;
    uint32_t len, n, i;

    if (which == -ENODEV || which == ND6_CONF_ALL) {
        return which == ND6_CONF_ALL ? -EIO : which;
    }
    if (nd6_secret_get(which, secret) != 0) {
        k_memset(secret, 0, sizeof(secret));
    }
    secret_format(secret, text);
    if (splice) {
        len = (uint32_t)off;
        n = count < SECRET_TEXT_MAX - len ? count : SECRET_TEXT_MAX - len;
        if (copy_from_user(text + len, buf, n) != 0) {
            return -EFAULT;
        }
        for (i = 0; i < n && text[len] != '\n' && text[len] != '\0'; i++) {
            len++;
        }
        text[len] = '\0';
    }
    for (n = 0; secret_char(text[n]); n++) {
    }
    if (ip6_parse(text, n, secret) != 0) {
        return -EIO;
    }
    rc = nd6_secret_set(which, secret);
    if (rc != 0) {
        return rc;
    }
    if (splice) {
        e->ofd->offset = off + count;
    }
    return (int32_t)count;
}

/**
 * Write a /proc/sys file, as Linux's sysctl handlers take one.
 *
 * An empty write changes nothing and returns 0 (`_proc_do_string` and the
 * numeric handlers, which return at once when there is nothing to write),
 * except what `sysctl_num_kept` names for a numeric file.
 * kernel/hostname and kernel/domainname become the text up to its first
 * newline, at most 64 bytes, as sethostname(2) and setdomainname(2) would
 * set them; the whole count is taken. net/ipv6/conf's stable_secret is
 * `sysctl_secret_write`'s. Any other file is a number, which
 * `sysctl_num_write` takes as the file's handler does, and which a file of
 * `sysctl_ints` stores in its owner's variable, which the owner reads at
 * its next use. -EFAULT for a buffer the caller cannot read. The caller has
 * seen to the right to write.
 */
static int32_t sysctl_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    struct procfs_file *f = (struct procfs_file *)e->priv;
    char text[65];
    uint32_t n = count < 64u ? count : 64u;
    uint32_t len = 0;
    int dir, key;

    if (sysctl_numeric(f->origin_pid)) {
        return sysctl_num_write(e, f->origin_pid, buf, count);
    }
    if (synth_sys_ipv6(f->origin_pid, &dir, &key) && key == SYNTH_IPV6_STABLE_SECRET) {
        return sysctl_secret_write(e, dir, buf, count);
    }
    if (count == 0) {
        return 0;
    }
    k_memset(text, 0, sizeof(text));
    if (copy_from_user(text, buf, n) != 0) {
        return -EFAULT;
    }
    if (f->origin_pid == SYNTH_SYS_HOSTNAME || f->origin_pid == SYNTH_SYS_DOMAINNAME) {
        while (len < n && text[len] != '\n' && text[len] != '\0') {
            len++;
        }
        if (f->origin_pid == SYNTH_SYS_HOSTNAME) {
            uts_set_hostname(text, len);
        } else {
            uts_set_domainname(text, len);
        }
        return (int32_t)count;
    }
    return -EINVAL;
}

/** The write of a /proc/sys file: -EPERM once the writer may no longer write
 * it, else `sysctl_write`. Most values are a word, stored whole, which its
 * owner reads at its next use, as on Linux; a store of more has a lock of its
 * owner's. */
static int32_t procfs_sysctl_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    struct procfs_file *f = (struct procfs_file *)e->priv;

    return sysctl_may(f->origin_pid, SYSCTL_MAY_WRITE, f->userns) ? sysctl_write(e, buf, count)
                                                                  : -EPERM;
}

static const struct file_ops procfs_sysctl_ops = {
    procfs_sysctl_read, procfs_sysctl_write, procfs_poll, procfs_ioctl, procfs_close, NULL, NULL,
    PROC_FREE};

/** Read a writable /sys attribute opened for writing as well: its value at
 * this read, from the description's offset. */
static int32_t procfs_sysattr_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    struct procfs_file *f = (struct procfs_file *)e->priv;
    uint32_t off = e->ofd->offset > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)e->ofd->offset;
    struct procfs_text t;
    uint32_t n = 0;
    int len, big = sysfs_text_big(f->origin_task >> 8, f->origin_task & 255) && !bkl_held();

    if (big) {
        bkl_enter();
    }
    procfs_text_init(&t);
    len = f->origin_task >> 8 == SYSFS_BACKLIGHT
              ? procfs_gen_backlight(&t, f->origin_pid, f->origin_task & 255)
          : f->origin_task >> 8 == SYSFS_RFKILL
              ? procfs_gen_rfkill(&t, f->origin_pid, f->origin_task & 255)
          : f->origin_task >> 8 == SYSFS_REG
              ? procfs_gen_regattr(&t, f->origin_pid)
              : procfs_gen_sysattr(&t, f->origin_task >> 8, f->origin_task & 255);
    if (big) {
        bkl_exit();
    }
    if (len < 0 || t.nomem) {
        kfree(t.buf);
        return len < 0 ? len : -ENOMEM;
    }
    if (off < (uint32_t)t.len) {
        n = (uint32_t)t.len - off < count ? (uint32_t)t.len - off : count;
        if (copy_to_user(buf, t.buf + off, n) != 0) {
            kfree(t.buf);
            return -EFAULT;
        }
    }
    kfree(t.buf);
    e->ofd->offset = off + n;
    return (int32_t)n;
}

/** Whether the `len` bytes at `s` are the word `word`. */
static int sysattr_is(const char *s, uint32_t len, const char *word)
{
    uint32_t i;

    for (i = 0; i < len && word[i] == s[i]; i++) {
    }
    return i == len && word[i] == '\0';
}

/**
 * Take a write of the `count` bytes at `text`, NUL-terminated, to rtc0's
 * wakealarm, as Linux's wakealarm_store (drivers/rtc/sysfs.c:152-213):
 * the clock read first; then seconds since 1970, `+N` for N seconds from
 * now, or `+=N` to move a set alarm N seconds later, the number read as
 * kstrtos64 with base 0 reads it (`k_strtoll`). A time after now, or any
 * push, sets the alarm: -EBUSY while one is set but for a push, and
 * -EINVAL for a push with none set or to a time before 1970, which
 * Linux's rtc_valid_tm refuses (drivers/rtc/lib.c:161-172); a push to a
 * time not after now raises the alarm at once. Any other time disables it.
 * The count, -EIO when the clock cannot be read, the parse's error, or the
 * error of `devfs_rtc_set_wakealarm`.
 */
static int32_t wakealarm_store(const char *text, uint32_t count)
{
    const char *p = text;
    rtc_time_t now_tm;
    long long alarm;
    int64_t now, set;
    int adjust = 0, push = 0;
    int32_t rc;

    if (rtc_read_clock(&now_tm) != 0) {
        return -EIO;
    }
    now = rtc_seconds_of(&now_tm);
    if (*p == '+') {
        p++;
        if (*p == '=') {
            p++;
            push = 1;
        } else {
            adjust = 1;
        }
    }
    rc = k_strtoll(p, count - (uint32_t)(p - text), &alarm);
    if (rc != 0) {
        return rc;
    }
    /* The sums wrap, as Linux's time64_t arithmetic does. */
    if (adjust) {
        alarm = (long long)((uint64_t)alarm + (uint64_t)now);
    }
    if (alarm > now || push) {
        set = devfs_rtc_wakealarm();
        if (set >= 0 && !push) {
            return -EBUSY;
        }
        if (set < 0 && push) {
            return -EINVAL;
        }
        if (push) {
            alarm = (long long)((uint64_t)alarm + (uint64_t)set);
            if (alarm < 0) {
                return -EINVAL;
            }
        }
        rc = devfs_rtc_set_wakealarm(alarm);
    } else {
        rc = devfs_rtc_set_wakealarm(-1);
    }
    return rc != 0 ? rc : (int32_t)count;
}

/**
 * Send the uevent `action` of the device `key` of `node`, whose uevent file
 * is the attribute `attr`, with the lines of `env` (or none for NULL), the
 * device's variables and its subsystem, as Linux's kobject_uevent_env sends
 * a device's. 0, -ENOENT for a device that is gone, -ENOMEM or -E2BIG.
 */
static int32_t procfs_sys_uevent(int node, int key, int attr, const char *action, const char *env)
{
    char path[96];
    const char *subsystem = node == SYSFS_PCI_DEVICE   ? "pci"
                            : node == SYSFS_USB_DEVICE ? "usb"
                            : node == SYSFS_NET_IF     ? "net"
                            : node == SYSFS_WLAN_PHY   ? "ieee80211"
                            : node == SYSFS_RFKILL     ? "rfkill"
                                                       : "block";
    struct procfs_text vars;
    struct vpath vp;
    int32_t rc;
    int got = key;

    k_memset(&vp, 0, sizeof(vp));
    vp.kind = VNODE_SYS_FILE;
    vp.sysent = node;
    vp.syskey = key;
    vp.procfile = attr;
    procfs_text_init(&vars);
    rc = procfs_gen_sysfile(&vars, &vp, &got);
    if (rc >= 0 && vars.nomem) {
        rc = -ENOMEM;
    }
    if (rc >= 0) {
        synth_sys_path(node, key, path, (int)sizeof(path));
        rc = sysfs_uevent_path(path, subsystem, action, env, vars.buf, (uint32_t)vars.len);
    }
    kfree(vars.buf);
    return rc < 0 ? rc : 0;
}

/**
 * Take a write of the `count` bytes at `text` to the uevent `attr` of the
 * device `key` of `node` (`sysfs_attr_uevent`), as Linux's
 * dev_uevent_store: the action and its arguments (`sysfs_uevent_parse`) are
 * sent as that uevent with the device's variables, so that udev's coldplug
 * hears the device. `count`, -EINVAL, -ENOENT for a device that is gone,
 * or -ENOMEM.
 */
static int32_t procfs_uevent_write(int node, int key, int attr, const char *text, uint32_t count)
{
    char env[SYSFS_SYNTH_ENV_MAX], action[8];
    int32_t rc = sysfs_uevent_parse(text, count, action, env);

    if (rc == 0) {
        rc = procfs_sys_uevent(node, key, attr, action, env);
    }
    return rc < 0 ? rc : (int32_t)count;
}

int32_t sysfs_pci_uevent(int key, const char *action)
{
    return procfs_sys_uevent(SYSFS_PCI_DEVICE, key, SYSFS_PCI_UEVENT, action, NULL);
}

/**
 * Give the `count` bytes at `text`, NUL-terminated, to the store of the
 * writable /sys attribute of `f`, each of which parses them with its own
 * limits. A registered attribute (sysfs.h) takes them as written, through
 * its `store`, and a uevent file as `procfs_uevent_write` does; the
 * transparent_hugepage files go to `thp_store`. A backlight's brightness
 * and bl_power take what `backlight_store` takes, and a radio switch's
 * soft and state what `rfkill_store` takes, with their errors, given the
 * text whole, as Linux gives the buffer to kstrtoul, which takes one
 * newline; rtc0's wakealarm goes whole to `wakealarm_store`.
 * /sys/power/state has its final newlines and spaces cut, then takes
 * `freeze` or
 * `mem`, both suspend to idle, which the write waits in until a wake
 * event, or has the error of `suspend_to_idle`; another state is -EINVAL.
 * The count taken, or -errno.
 */
static int32_t procfs_sysattr_store(const struct procfs_file *f, char *text, uint32_t count)
{
    int node = f->origin_task >> 8, attr = f->origin_task & 255;
    uint32_t n = count;
    int32_t rc;

    if (node == SYSFS_REG) {
        return sysfs_node_store(f->origin_pid, text, count);
    }
    if (sysfs_attr_uevent(node, attr)) {
        return procfs_uevent_write(node, f->origin_pid, attr, text, count);
    }
    if (node == SYSFS_THP) {
        return thp_store(attr, text, count);
    }
    if (node == SYSFS_THP_KHUGEPAGED) {
        return khugepaged_store(attr, text, count);
    }
    if (node == SYSFS_BACKLIGHT) {
        rc = backlight_store(f->origin_pid, attr, text, (int)count);
        return rc != 0 ? rc : (int32_t)count;
    }
    if (node == SYSFS_RFKILL) {
        rc = rfkill_store(f->origin_pid, attr, text, (int)count);
        return rc != 0 ? rc : (int32_t)count;
    }
    if (node != SYSFS_POWER) {
        return wakealarm_store(text, count);
    }
    while (n > 0 && (text[n - 1] == '\n' || text[n - 1] == ' ')) {
        text[--n] = '\0';
    }
    if (!sysattr_is(text, n, "freeze") && !sysattr_is(text, n, "mem")) {
        return -EINVAL;
    }
    rc = suspend_to_idle();
    return rc != 0 ? rc : (int32_t)count;
}

/** Whether the store of an attribute of the /sys directory `node` runs under
 * the big lock: a registered one's, which a driver gave, a disk's uevent, whose
 * variables are read from the disks' table, a radio switch's and the clock's
 * alarm. The others are words, or have a lock of their own. */
static int sysattr_store_big(int node)
{
    return node == SYSFS_REG || SYSFS_IS_BLOCK(node) || node == SYSFS_RFKILL || node == SYSFS_RTC0;
}

/**
 * Write a writable /sys attribute, as Linux's kernfs writes a sysfs file:
 * the first PAGE_SIZE bytes at most of the `count` at `buf` go to the
 * attribute's store (`procfs_sysattr_store`), NUL-terminated, so that a
 * longer write is taken in part, and the description's offset moves past
 * the count the store took, as kernfs_fop_write_iter moves it, so that a
 * read through the same descriptor starts there. An empty write is 0 with
 * no store called, as Linux's sysfs_kf_write answers it. The count taken,
 * or -EFAULT, -ENOMEM or the store's error.
 */
static int32_t procfs_sysattr_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    const struct procfs_file *f = (const struct procfs_file *)e->priv;
    char *text;
    int32_t rc;
    int big;

    if (count == 0) {
        return 0;
    }
    if (count > PAGE_SIZE) {
        count = PAGE_SIZE;
    }
    text = kmalloc(count + 1u);
    if (!text) {
        return -ENOMEM;
    }
    if (copy_from_user(text, buf, count) != 0) {
        rc = -EFAULT;
    } else {
        text[count] = '\0';
        big = sysattr_store_big(f->origin_task >> 8) && !bkl_held();
        if (big) {
            bkl_enter();
        }
        rc = procfs_sysattr_store(f, text, count);
        if (big) {
            bkl_exit();
        }
    }
    kfree(text);
    if (rc > 0) {
        e->ofd->offset += (uint32_t)rc;
    }
    return rc;
}

static const struct file_ops procfs_sysattr_ops = {procfs_sysattr_read,
                                                   procfs_sysattr_write,
                                                   procfs_poll,
                                                   procfs_ioctl,
                                                   procfs_close,
                                                   NULL,
                                                   NULL,
                                                   PROC_FREE};

/**
 * Open the writable attribute `attr` of the /sys directory `node` of the
 * device `key` for writing, or for reading and writing, as `sysfs_attr_may`
 * judges the access: by the directions the file supports, then against its
 * mode, owned by root, a registered attribute's own (`sysfs_node_mode`) and
 * 0644 for a fixed one's, as `procfs_fd_writable` reports them. -EACCES
 * for an access it refuses. Each read and write reaches
 * the value as it is then. The descriptor is a sysfs one, with the node and
 * the attribute in `origin_task` and the key in `origin_pid`, as a snapshot
 * of a /sys file has them.
 */
static int procfs_open_sysattr(int node, int key, int attr, int flags)
{
    struct procfs_file *f;
    fd_entry_t *e;
    int acc = flags & 3;
    int fd;

    if (!sysfs_attr_may(node, key, attr, flags)) {
        return -EACCES;
    }
    f = procfs_file_new();
    if (!f) {
        return -ENOMEM;
    }
    f->origin_file = SYNTH_SYS_UEVENT;
    f->origin_task = node << 8 | attr;
    f->origin_pid = key;
    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        kfree(f);
        return fd;
    }
    e = fd_slot(current_proc->fds, fd);
    e->type = FD_TYPE_PROC;
    e->node = NULL;
    e->sock = NULL;
    e->ops = &procfs_sysattr_ops;
    e->priv = f;
    e->ofd->offset = 0;
    e->flags = acc == 1 ? FD_FLAG_WRITE : (FD_FLAG_READ | FD_FLAG_WRITE);
    if (flags & PROCFS_O_CLOEXEC) {
        e->flags |= FD_FLAG_CLOEXEC;
    }
    e->ofd->status_flags |= OFD_OPEN_STATUS(flags);
    fd_install(current_proc->fds, fd);
    return fd;
}

/** Read the result of the last ACPI call (`acpi_call_result`) and its NUL,
 * as Linux's acpi_call gives them, from the description's offset, which
 * moves past what is read: the bytes read, 0 at the end, or -EFAULT. */
static int32_t procfs_acpicall_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    char text[ACPI_CALL_MAX];
    uint32_t off = e->ofd->offset > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)e->ofd->offset;
    uint32_t len = (uint32_t)acpi_call_result(text, (int)sizeof(text)) + 1;
    uint32_t n = 0;

    if (off < len) {
        n = len - off < count ? len - off : count;
        if (copy_to_user(buf, text + off, n) != 0) {
            return -EFAULT;
        }
    }
    e->ofd->offset = off + n;
    return (int32_t)n;
}

/** Evaluate the method a write names (`acpi_call_write`), the whole count
 * taken: the count, -EINVAL for a request of ACPI_CALL_MAX bytes or more,
 * -EFAULT, or the call's error. */
static int32_t procfs_acpicall_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    char text[ACPI_CALL_MAX];
    int rc;

    (void)e;
    if (count >= sizeof(text)) {
        return -EINVAL;
    }
    if (copy_from_user(text, buf, count) != 0) {
        return -EFAULT;
    }
    text[count] = '\0';
    rc = acpi_call_write(text, count);
    return rc != 0 ? rc : (int32_t)count;
}

static const struct file_ops procfs_acpicall_ops = {procfs_acpicall_read,
                                                    procfs_acpicall_write,
                                                    procfs_poll,
                                                    procfs_ioctl,
                                                    procfs_close,
                                                    NULL,
                                                    NULL,
                                                    FILE_OPS_ENDS_UNLOCKED};

/* The bytes a write open of an ELD file takes, as Linux's
 * snd_info_text_entry_write takes at most 16 KiB. */
#define ASOUND_WRITE_MAX (16u * 1024u)

/** Read an ELD file open for reading and writing, its text made afresh at
 * each read. */
static int32_t procfs_asound_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    struct procfs_file *f = (struct procfs_file *)e->priv;
    struct procfs_text t;
    uint64_t off = e->ofd->offset;
    uint32_t n = 0;
    int rc;

    procfs_text_init(&t);
    rc = procfs_gen_asound(&t, f->origin_pid);
    if (rc >= 0 && !t.nomem && off < (uint32_t)t.len) {
        n = count < (uint32_t)t.len - (uint32_t)off ? count : (uint32_t)t.len - (uint32_t)off;
        if (copy_to_user(buf, t.buf + (uint32_t)off, n)) {
            rc = -EFAULT;
        }
    }
    kfree(t.buf);
    if (rc < 0 || t.nomem) {
        return t.nomem ? -ENOMEM : rc;
    }
    e->ofd->offset += n;
    return (int32_t)n;
}

/**
 * Keep the bytes written to an ELD file at the description's offset, as
 * Linux's snd_info_text_entry_write keeps them for the release: the count,
 * -EIO past ASOUND_WRITE_MAX, -ENOMEM or -EFAULT. The record's lock is held,
 * as Linux's holds the entry's `access`, since two writes at offsets of their
 * own make one text.
 */
static int32_t procfs_asound_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    struct procfs_file *f = (struct procfs_file *)e->priv;
    uint64_t off = e->ofd->offset;
    int32_t rc = (int32_t)count;

    if (off > ASOUND_WRITE_MAX || count > ASOUND_WRITE_MAX - (uint32_t)off) {
        return -EIO;
    }
    mutex_lock(&f->lock);
    if (!f->data) {
        f->data = (char *)kzalloc(ASOUND_WRITE_MAX);
    }
    if (!f->data) {
        rc = -ENOMEM;
    } else if (copy_from_user(f->data + (uint32_t)off, buf, count) != 0) {
        rc = -EFAULT;
    } else {
        if ((uint32_t)off + count > (uint32_t)f->len) {
            f->len = (int)((uint32_t)off + count);
        }
        e->ofd->offset = off + count;
    }
    mutex_unlock(&f->lock);
    return rc;
}

/** Apply what was written to the ELD file, as Linux's
 * snd_info_text_entry_release calls the entry's write, then free the
 * descriptor's record; at the description's last close. */
static void procfs_asound_close(fd_entry_t *e)
{
    struct procfs_file *f = (struct procfs_file *)e->priv;

    if (f && f->data && f->len > 0) {
        (void)asound_write(f->origin_pid, f->data, f->len);
    }
    procfs_close(e);
}

static const struct file_ops procfs_asound_ops = {procfs_asound_read,
                                                  procfs_asound_write,
                                                  procfs_poll,
                                                  procfs_ioctl,
                                                  procfs_asound_close,
                                                  NULL,
                                                  NULL,
                                                  PROC_FREE};

/**
 * Open the file of /proc/asound numbered `file` for writing, alone or with
 * reading: an ELD file, mode 0644 and owned by root, and a privileged
 * caller, or -EACCES. O_CREAT and O_TRUNC are taken as they are for a file
 * that exists, which a shell's redirection asks for. The ELD takes what was
 * written at the last close.
 */
static int procfs_open_asound(int file, int flags)
{
    struct procfs_file *f;
    fd_entry_t *e;
    int acc = flags & 3;
    int fd;

    if (acc == 3 || asound_mode(file) != 0644 || !proc_privileged(current_proc)) {
        return -EACCES;
    }
    f = procfs_file_new();
    if (!f) {
        return -ENOMEM;
    }
    f->origin_file = SYNTH_PROC_ASOUND;
    f->origin_pid = file;
    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        kfree(f);
        return fd;
    }
    e = fd_slot(current_proc->fds, fd);
    e->type = FD_TYPE_PROC;
    e->node = NULL;
    e->sock = NULL;
    e->ops = &procfs_asound_ops;
    e->priv = f;
    e->ofd->offset = 0;
    e->flags = acc == 1 ? FD_FLAG_WRITE : (FD_FLAG_READ | FD_FLAG_WRITE);
    if (flags & PROCFS_O_CLOEXEC) {
        e->flags |= FD_FLAG_CLOEXEC;
    }
    e->ofd->status_flags |= OFD_OPEN_STATUS(flags);
    fd_install(current_proc->fds, fd);
    return fd;
}

/**
 * Open /proc/acpi/call, which needs a privileged caller, as its mode, 0600
 * and owned by root, says. O_CREAT and O_TRUNC are taken as they are for a
 * file that exists, which a shell's redirection asks for. A write evaluates
 * a method and a read gives the result of the last.
 */
static int procfs_open_acpicall(int flags)
{
    struct procfs_file *f;
    fd_entry_t *e;
    int acc = flags & 3;
    int fd;

    if (acc == 3 || !proc_privileged(current_proc)) {
        return -EACCES;
    }
    f = procfs_file_new();
    if (!f) {
        return -ENOMEM;
    }
    f->origin_file = SYNTH_PROC_ACPI_CALL;
    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        kfree(f);
        return fd;
    }
    e = fd_slot(current_proc->fds, fd);
    e->type = FD_TYPE_PROC;
    e->node = NULL;
    e->sock = NULL;
    e->ops = &procfs_acpicall_ops;
    e->priv = f;
    e->ofd->offset = 0;
    e->flags = acc == 0 ? FD_FLAG_READ : acc == 1 ? FD_FLAG_WRITE : (FD_FLAG_READ | FD_FLAG_WRITE);
    if (flags & PROCFS_O_CLOEXEC) {
        e->flags |= FD_FLAG_CLOEXEC;
    }
    e->ofd->status_flags |= OFD_OPEN_STATUS(flags);
    fd_install(current_proc->fds, fd);
    return fd;
}

/** Read the affinity mask afresh, in Linux's comma-separated 32-bit
 * hexadecimal words, from the description's byte offset. */
static int32_t procfs_irq_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    struct procfs_file *f = e->priv;
    uint64_t requested, effective, mask;
    char text[19];
    unsigned int high, low, digit;
    uint32_t n = 0, off, take;
    int shift, rc, started = 0;

    rc = pci_irq_affinity(f->origin_pid, &requested, &effective);
    if (rc) {
        return rc;
    }
    mask = f->origin_task ? effective : requested;
    high = (uint32_t)(mask >> 32);
    low = (uint32_t)mask;
    for (shift = high ? 60 : 28; shift >= 0; shift -= 4) {
        if (shift == 28 && high) {
            text[n++] = ',';
        }
        digit = shift >= 32 ? (high >> (shift - 32)) & 15u : (low >> shift) & 15u;
        if (digit || started || shift == 0) {
            text[n++] = "0123456789abcdef"[digit];
            started = 1;
        }
    }
    text[n++] = '\n';
    off = e->ofd->offset > n ? n : (uint32_t)e->ofd->offset;
    take = count < n - off ? count : n - off;
    if (copy_to_user(buf, text + off, take)) {
        return -EFAULT;
    }
    e->ofd->offset += take;
    return (int32_t)take;
}

/** Parse one or two hexadecimal mask words and migrate the interrupt.
 * effective_affinity is read-only, as on Linux. */
static int32_t procfs_irq_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    struct procfs_file *f = e->priv;
    char text[32];
    uint64_t mask = 0, high = 0;
    uint32_t i, digit, digits = 0, words = 0;
    int rc;

    if (f->origin_task) {
        return -EACCES;
    }
    if (!count || count >= sizeof(text)) {
        return -EINVAL;
    }
    if (copy_from_user(text, buf, count)) {
        return -EFAULT;
    }
    for (i = 0; i < count && oom_space(text[i]); i++) {
    }
    for (; i < count && !oom_space(text[i]); i++) {
        if (text[i] == ',') {
            if (!digits || digits > 8 || words++) {
                return -EINVAL;
            }
            high = mask;
            mask = 0;
            digits = 0;
            continue;
        }
        digit = oom_digit(text[i]);
        if (digit > 15 || ++digits > (words ? 8u : 16u)) {
            return -EINVAL;
        }
        mask = (mask << 4) | digit;
    }
    if (!digits) {
        return -EINVAL;
    }
    for (; i < count; i++) {
        if (!oom_space(text[i])) {
            return -EINVAL;
        }
    }
    if (words) {
        mask |= high << 32;
    }
    rc = pci_irq_set_affinity(f->origin_pid, mask ? mask : ~(uint64_t)0);
    return rc ? rc : (int32_t)count;
}

static const struct file_ops procfs_irq_ops = {
    procfs_irq_read, procfs_irq_write, procfs_poll, procfs_ioctl, procfs_close, NULL, NULL,
    PROC_FREE};

/** Open a live message's affinity file. Writes require the initial user
 * namespace's root privileges; effective_affinity accepts reads only. */
static int procfs_open_irq(const struct vpath *vp, int flags)
{
    struct procfs_file *f;
    fd_entry_t *e;
    int fd, acc = flags & 3;

    if (!procfs_irq_exists(vp->pid)) {
        return -ENOENT;
    }
    if (acc == 3 || (acc && (vp->procfile || !proc_privileged(current_proc)))) {
        return -EACCES;
    }
    f = procfs_file_new();
    if (!f) {
        return -ENOMEM;
    }
    f->origin_file = SYNTH_PROC_IRQ_AFFINITY;
    f->origin_pid = vp->pid;
    f->origin_task = vp->procfile;
    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        kfree(f);
        return fd;
    }
    e = fd_slot(current_proc->fds, fd);
    e->type = FD_TYPE_PROC;
    e->node = NULL;
    e->sock = NULL;
    e->ops = &procfs_irq_ops;
    e->priv = f;
    e->ofd->offset = 0;
    e->flags = acc == 0 ? FD_FLAG_READ : acc == 1 ? FD_FLAG_WRITE : FD_FLAG_READ | FD_FLAG_WRITE;
    if (flags & PROCFS_O_CLOEXEC) {
        e->flags |= FD_FLAG_CLOEXEC;
    }
    e->ofd->status_flags |= OFD_OPEN_STATUS(flags);
    fd_install(current_proc->fds, fd);
    return fd;
}

/**
 * Open a /proc/sys file, -EACCES unless `sysctl_may` grants the access the
 * flags ask, as Linux's proc_sys_permission does: a read for O_RDONLY, a
 * write for O_WRONLY or O_TRUNC, both for O_RDWR. kernel/ns_last_pid,
 * whose mode is 0666 as on Linux, opens for anyone and checks its writer at
 * each write (`pidns_set_last_pid`); each read gives the cursor of the
 * reader's PID namespace at that read, as Linux's pid_ns_ctl_handler reads
 * it, even through a descriptor another process opened. O_CREAT and
 * O_TRUNC are taken as they are for a file that exists, which is what a
 * shell's redirection and BusyBox's `sysctl -w` ask for. Each read and
 * write reaches the value as it is then, and checks the access again.
 */
static int procfs_open_sysctl(int entry, int flags)
{
    struct procfs_file *f;
    fd_entry_t *e;
    int acc = flags & 3;
    unsigned op = acc == 0   ? SYSCTL_MAY_READ
                  : acc == 1 ? SYSCTL_MAY_WRITE
                             : SYSCTL_MAY_READ | SYSCTL_MAY_WRITE;
    int fd;

    if (flags & 01000 /* O_TRUNC */) {
        op |= SYSCTL_MAY_WRITE;
    }
    if (acc == 3 || !sysctl_may(entry, op, NULL)) {
        return -EACCES;
    }
    f = procfs_file_new();
    if (!f) {
        return -ENOMEM;
    }
    f->origin_pid = entry;
    f->origin_file = SYNTH_PROC_SYSCTL;
    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        kfree(f);
        return fd;
    }
    if (sysctl_top(entry) == SYNTH_SYS_USER) {
        /* A user namespace's first member is its ns_common. */
        f->userns = (struct userns *)ns_of(current_proc, NS_USER);
    }
    e = fd_slot(current_proc->fds, fd);
    e->type = FD_TYPE_PROC;
    e->node = NULL;
    e->sock = NULL;
    e->ops = &procfs_sysctl_ops;
    e->priv = f;
    e->ofd->offset = 0;
    e->flags = acc == 0 ? FD_FLAG_READ : acc == 1 ? FD_FLAG_WRITE : (FD_FLAG_READ | FD_FLAG_WRITE);
    if (flags & PROCFS_O_CLOEXEC) {
        e->flags |= FD_FLAG_CLOEXEC;
    }
    e->ofd->status_flags |= OFD_OPEN_STATUS(flags);
    fd_install(current_proc->fds, fd);
    return fd;
}

#if defined(__x86_64__) && !defined(RACH2_HOSTTEST)
/**
 * Append the interrupt counts of the VM `vm` for its descriptor's fdinfo:
 * the controller in the kernel, then a line for each I/O APIC pin and each
 * vCPU's vector with a count, the counts in the order of enum
 * kvm_pin_step and enum kvm_vec_step. The caller holds the VM.
 */
static void procfs_kvm_irqs(struct procfs_text *t, void *vm)
{
    static const char *const pin_names[KVM_PIN_STEPS] = {" raised ", " coalesced ", " held ",
                                                         " delivered ", " missed "};
    static const char *const vec_names[KVM_VEC_STEPS] = {" accepted ", " dropped ", " acked ",
                                                         " injected ", " saved ",   " eoi "};
    struct kvm_irq_row row;
    uint32_t pos = 0, i;

    ap_str(t, "kvm_irqchip:\t");
    ap_str(t, kvm_vm_irqchip_name(vm));
    ap_ch(t, '\n');
    while (kvm_vm_irq_row(vm, &pos, &row)) {
        if (row.pin) {
            ap_str(t, "kvm_ioapic_pin:\t");
            ap_u32(t, row.index);
        } else {
            ap_str(t, "kvm_vcpu_vector:\t");
            ap_u32(t, row.vcpu);
            ap_ch(t, ' ');
            ap_u32(t, row.index);
        }
        for (i = 0; i < (row.pin ? (uint32_t)KVM_PIN_STEPS : (uint32_t)KVM_VEC_STEPS); i++) {
            ap_str(t, row.pin ? pin_names[i] : vec_names[i]);
            ap_u32(t, row.counts[i]);
        }
        ap_ch(t, '\n');
    }
}
#endif

/**
 * The text of /proc/PID/fdinfo/N, descriptor `fd` of process `pid`: its offset,
 * its flags in octal, the access mode with O_APPEND, O_NONBLOCK, O_SYNC's bits,
 * O_PATH, O_CLOEXEC and a thread pidfd's O_EXCL, the id of its mount, 0 for an
 * object on none, and its inode number, the four lines Linux gives first. Its
 * length, or -ENOENT for a descriptor that is not open. A dma-buf also gives
 * its supplied name, a pidfd its Pid and NSpid lines, seen from the PID
 * namespace `pidns_ino` of the mount (`pidfd_fdinfo_ids`), and a KVM VM its
 * interrupt counts. The entry is copied under its table's lock with a hold on
 * what it names (`fd_peek_hold`), since its owner may close it meanwhile, as
 * Linux's `seq_show` takes the file under `file_lock` (fs/proc/fd.c:39-46), and
 * every line is of that one file.
 */
static int procfs_gen_fdinfo(struct procfs_text *t, int pid, int fd, uint32_t pidns_ino)
{
    process_t *p = procfs_proc_ref(pid);
    fd_entry_t copy;
    const fd_entry_t *e = &copy;
    char pos[24], name[DMA_BUF_NAME_LEN];
    uint32_t flags, mnt_id;
    uint64_t ino;
    int32_t ids[NS_LEVELS];
    int named = 0;
    int nids, i, open = p && fd_peek_hold(p, fd, &copy) == 0;
#if defined(__x86_64__) && !defined(RACH2_HOSTTEST)
    void *vm;
#endif

    proc_ref_put(p);
    if (!open) {
        return -ENOENT;
    }
    if (is_dma_buf_file(e)) {
        named = dma_buf_name(e->priv, name);
    }
    nids = pidfd_fdinfo_ids(e, pidns_ino, ids);
#if defined(__x86_64__) && !defined(RACH2_HOSTTEST)
    vm = kvm_vm_irq_hold(e);
#endif
    flags = fd_access_mode(e);
    if (e->ofd) {
        flags |=
            e->ofd->status_flags & (OFD_EXCL | OFD_APPEND | OFD_NONBLOCK | OFD_SYNC | OFD_DIRECT);
    }
    if (e->flags & FD_FLAG_PATH) {
        flags |= 010000000u;
    }
    if (e->flags & FD_FLAG_CLOEXEC) {
        flags |= 02000000u;
    }
    diskinfo_u64_dec(pos, (int)sizeof(pos), e->ofd ? e->ofd->offset : 0);
    ap_str(t, "pos:\t");
    ap_str(t, pos);
    ap_str(t, "\nflags:\t0");
    ap_num_width(t, (int32_t)flags, 0, 1);
    ap_ch(t, '\n');
    if (fd_stat_ids(&copy, &mnt_id, &ino) == 0) {
        ap_str(t, "mnt_id:\t");
        ap_u32(t, mnt_id);
        diskinfo_u64_dec(pos, (int)sizeof(pos), ino);
        ap_str(t, "\nino:\t");
        ap_str(t, pos);
        ap_ch(t, '\n');
    }
    fd_peek_drop(&copy);
    if (named) {
        ap_str(t, "name:\t");
        ap_str(t, name);
        ap_ch(t, '\n');
    }
    if (nids) {
        ap_str(t, "Pid:\t");
        ap_int(t, ids[0]);
        ap_str(t, "\nNSpid:\t");
        for (i = 0; i < nids; i++) {
            if (i) {
                ap_ch(t, '\t');
            }
            ap_int(t, ids[i]);
        }
        ap_ch(t, '\n');
    }
#if defined(__x86_64__) && !defined(RACH2_HOSTTEST)
    if (vm) {
        procfs_kvm_irqs(t, vm);
        kvm_vm_irq_done(vm);
    }
#endif
    return t->nomem ? -1 : t->len;
}

/** `procfs_gen_pid_file` of the process or thread `p`, which the caller
 * holds: its `cmdline` for a kind with no generator of its own. */
static int proc_file_text(struct procfs_text *t, process_t *p, const struct vpath *vp)
{
    switch (vp->procfile) {
    case SYNTH_PROC_STAT:
        return procfs_gen_stat(t, p, vp->tid == 0);
    case SYNTH_PROC_MAPS:
        return procfs_gen_maps(t, p);
    case SYNTH_PROC_SMAPS:
        return procfs_gen_smaps(t, p);
    case SYNTH_PROC_NUMA_MAPS:
        return procfs_gen_numa_maps(t, p);
    case SYNTH_PROC_STATUS:
        return procfs_gen_status(t, p);
    case SYNTH_PROC_STATM:
        return procfs_gen_statm(t, p);
    case SYNTH_PROC_AUXV:
        return procfs_gen_auxv(t, p);
    case SYNTH_PROC_COMM:
        return procfs_gen_comm(t, p);
    case SYNTH_PROC_LIMITS:
        return procfs_gen_limits(t, p);
    case SYNTH_PROC_CHILDREN:
        return procfs_gen_children(t, p);
    case SYNTH_PROC_SYSCALL:
        return procfs_gen_syscall(t, p);
    case SYNTH_PROC_WCHAN:
        return procfs_gen_wchan(t, p);
    case SYNTH_PROC_SCHEDSTAT:
        return procfs_gen_schedstat(t, p);
    case SYNTH_PROC_SCHED:
        return procfs_gen_sched(t, p);
    case SYNTH_PROC_AUTOGROUP:
        return procfs_gen_autogroup(t, p);
    default:
        if (synth_proc_def(vp->procfile)) {
            int rc = synth_proc_def(vp->procfile)->show(t, p);

            return rc < 0 ? rc : t->len;
        }
        return procfs_is_idmap(vp->procfile) ? procfs_gen_idmap(t, p, vp->procfile)
                                             : procfs_gen_cmdline(t, p);
    }
}

/**
 * Write into `t` the text of the file of a process that `vp` names, the
 * process or thread `pid` as `procfs_resolve_id` gave it, with that one held
 * meanwhile, as Linux's proc_single_show holds it. Returns the text's length,
 * -ENOENT once it is gone, or a negative error from the generator.
 */
static int procfs_gen_pid_file(struct procfs_text *t, int pid, const struct vpath *vp)
{
    process_t *p = procfs_proc_ref(pid);
    int rc = p ? proc_file_text(t, p, vp) : -ENOENT;

    proc_ref_put(p);
    return rc;
}

/** Render /proc/disk into `t`: the record and the disks, within
 * PROCFS_MAX_DISK bytes. Returns the length, 0 when the heap had no room,
 * or -EOVERFLOW for a text that filled the bound. */
static int procfs_gen_disk(struct procfs_text *t)
{
    int len;

    if (procfs_text_room(t, PROCFS_MAX_DISK) != 0) {
        return 0;
    }
    len = diskinfo_format(diskinfo_get(), t->buf, PROCFS_MAX_DISK);
    len += diskinfo_format_disks(t->buf + len, PROCFS_MAX_DISK - len);
    if (len >= PROCFS_MAX_DISK - 1) {
        klog(KLOG_ERR, "procfs", "/proc/disk: text exceeds its %d-byte bound, refusing",
             PROCFS_MAX_DISK);
        return -EOVERFLOW;
    }
    return len;
}

#ifdef RACH2_LOCKDEP
/* The most /proc/lockdep holds, its classes and their orders; the text is
 * cut there. */
#define PROCFS_MAX_LOCKDEP 131072

/** Render /proc/lockdep, when `classes`, or /proc/lockdep_stats, from the
 * lock-order checker (lib/lockdep.h). */
static int procfs_gen_lockdep(struct procfs_text *t, int classes)
{
    int cap = classes ? PROCFS_MAX_LOCKDEP : 1024;

    if (procfs_text_room(t, t->len + cap) != 0) {
        return -ENOMEM;
    }
    t->len += classes ? lockdep_proc_text(t->buf + t->len, cap)
                      : lockdep_stats_text(t->buf + t->len, cap);
    return t->len;
}
#endif

/**
 * Render the file of /proc/bus/input that `file` names, EVDEV_PROC_DEVICES
 * or EVDEV_PROC_HANDLERS: its length, or -1 with `nomem` set when the heap
 * has no room. A pass that found the text longer than its room, as a
 * device published while the room was taken can make it, runs again with
 * the new length.
 */
static int procfs_gen_bus_input(struct procfs_text *t, int file)
{
    uint32_t n = evdev_proc_text(file, NULL, 0), m;

    for (;;) {
        if (procfs_text_room(t, t->len + (int)n) < 0) {
            return -1;
        }
        m = evdev_proc_text(file, t->buf + t->len, n);
        if (m <= n) {
            break;
        }
        n = m;
    }
    t->len += (int)m;
    return t->len;
}

/** Whether `kind` is /proc/audio, a file of /proc/asound or one of
 * /proc/bus/input: a file of a device driver's tables. */
static int procfs_is_device_text(int kind)
{
    return kind == VNODE_PROC_AUDIO || kind == VNODE_PROC_ASOUND || kind == VNODE_PROC_BUS_INPUT;
}

/** Render /proc/audio, or the file of /proc/asound or /proc/bus/input `vp`
 * names, whose number `*key` gets for the descriptor's `origin_pid`. */
static int procfs_gen_device_text(struct procfs_text *t, const struct vpath *vp, int *key)
{
    if (vp->kind == VNODE_PROC_AUDIO) {
        return procfs_gen_audio(t);
    }
    *key = vp->pid;
    if (vp->kind == VNODE_PROC_BUS_INPUT) {
        return procfs_gen_bus_input(t, vp->pid);
    }
    return procfs_gen_asound(t, vp->pid);
}

/** Whether a file of kind `kind` is one of a process, whose process must be
 * there at the open; 0 for the files of /proc outside /proc/<pid> and for
 * those of /sys. */
static int procfs_needs_pid(int kind)
{
    static const int global[] = {
        VNODE_PROC_CMDLINE,       VNODE_PROC_DISK,        VNODE_PROC_NET_DEV,
        VNODE_PROC_UPTIME,        VNODE_PROC_STAT_SYS,    VNODE_PROC_MEMINFO,
        VNODE_PROC_CPUINFO,       VNODE_PROC_LOADAVG,     VNODE_PROC_DISKSTATS,
        VNODE_PROC_VERSION,       VNODE_PROC_PARTITIONS,  VNODE_PROC_VMSTAT,
        VNODE_PROC_SLABINFO,      VNODE_PROC_SWAPS,       VNODE_PROC_LOCKS,
        VNODE_PROC_SYS_FILE,      VNODE_PROC_MOUNTS,      VNODE_PROC_USB,
        VNODE_PROC_AUDIO,         VNODE_PROC_FILESYSTEMS, VNODE_PROC_LOOP,
        VNODE_PROC_INTERRUPTS,    VNODE_PROC_CONSOLE,     VNODE_PROC_NET_ROUTE,
        VNODE_PROC_NET_ARP,       VNODE_PROC_NET_TCP,     VNODE_PROC_NET_FILE,
        VNODE_PROC_IRQ_FILE,      VNODE_SYS_FILE,         VNODE_PROC_SYSVIPC,
        VNODE_PROC_ACPI_CALL,     VNODE_PROC_FS_LOCKWAIT, VNODE_PROC_LOCKDEP,
        VNODE_PROC_LOCKDEP_STATS, VNODE_PROC_ASOUND,      VNODE_PROC_BUS_INPUT,
        VNODE_PROC_DEVICES,       VNODE_PROC_PRESSURE_IO, VNODE_PROC_PRESSURE_MEM,
        VNODE_PROC_PRESSURE_CPU};
    uint32_t i;

    for (i = 0; i < sizeof(global) / sizeof(global[0]); i++) {
        if (kind == global[i]) {
            return 0;
        }
    }
    return 1;
}

/** Render /proc/pressure/io (mm/psi.h). */
static int procfs_gen_pressure_io(struct procfs_text *t)
{
    (void)psi_show(t, PSI_IO);
    return t->len;
}

/** Render /proc/pressure/memory. */
static int procfs_gen_pressure_mem(struct procfs_text *t)
{
    (void)psi_show(t, PSI_MEM);
    return t->len;
}

/** Render /proc/pressure/cpu. */
static int procfs_gen_pressure_cpu(struct procfs_text *t)
{
    (void)psi_show(t, PSI_CPU);
    return t->len;
}

/* The files of the whole system whose text a generator makes from nothing but
 * `t`, by the kind of their node, and whether it runs under the big lock: for
 * the disks and the loop devices, whose tables that lock guards. The other
 * texts are counts, each read by itself, or are copied under a lock of their
 * data's own. */
static const struct {
    int kind;
    int (*gen)(struct procfs_text *t);
    int big;
} procfs_plain[] = {{VNODE_PROC_DISK, procfs_gen_disk, 1},
                    {VNODE_PROC_NET_DEV, procfs_gen_netdev, 0},
                    {VNODE_PROC_UPTIME, procfs_gen_uptime, 0},
                    {VNODE_PROC_STAT_SYS, procfs_gen_statsys, 0},
                    {VNODE_PROC_MEMINFO, procfs_gen_meminfo, 0},
                    {VNODE_PROC_LOADAVG, procfs_gen_loadavg, 0},
                    {VNODE_PROC_DISKSTATS, procfs_gen_diskstats, 1},
                    {VNODE_PROC_PARTITIONS, procfs_gen_partitions, 1},
                    {VNODE_PROC_VMSTAT, procfs_gen_vmstat, 0},
                    {VNODE_PROC_SLABINFO, procfs_gen_slabinfo, 0},
                    {VNODE_PROC_LOCKS, procfs_gen_locks, 0},
                    {VNODE_PROC_FS_LOCKWAIT, procfs_gen_lockwait, 0},
                    {VNODE_PROC_PRESSURE_IO, procfs_gen_pressure_io, 0},
                    {VNODE_PROC_PRESSURE_MEM, procfs_gen_pressure_mem, 0},
                    {VNODE_PROC_PRESSURE_CPU, procfs_gen_pressure_cpu, 0},
                    {VNODE_PROC_CPUINFO, procfs_gen_cpuinfo, 0},
                    {VNODE_PROC_USB, procfs_gen_usb, 0},
                    {VNODE_PROC_LOOP, procfs_gen_loop, 1},
                    {VNODE_PROC_INTERRUPTS, procfs_gen_interrupts, 0},
                    {VNODE_PROC_CONSOLE, procfs_gen_console, 0},
                    {VNODE_PROC_FILESYSTEMS, procfs_gen_filesystems, 0},
                    {VNODE_PROC_DEVICES, procfs_gen_devices, 0},
                    {VNODE_PROC_NET_ROUTE, procfs_gen_netroute, 0},
                    {VNODE_PROC_NET_ARP, procfs_gen_netarp, 0}};

/** The row of `procfs_plain` for a node of `kind`, or -1. */
static int procfs_plain_row(int kind)
{
    size_t i;

    for (i = 0; i < sizeof(procfs_plain) / sizeof(procfs_plain[0]); i++) {
        if (procfs_plain[i].kind == kind) {
            return (int)i;
        }
    }
    return -1;
}

/**
 * Whether the text of the file `vp` is made under the big lock: a file of the
 * whole system by its row of `procfs_plain` and a /sys file by
 * `sysfs_text_big`. Those of /proc/net are copied under the network's locks, a
 * radio's counts in a section of RCU, those of System V IPC, of
 * /proc/bus/input, of the swap areas and of the sound cards under locks of
 * their own. The files of a process are made with the process held, under its
 * own locks, a descriptor's with what it names held, and the lock checker's
 * under the checker's.
 */
static int procfs_text_big(const struct vpath *vp)
{
    int row = procfs_plain_row(vp->kind);

    if (row >= 0) {
        return procfs_plain[row].big;
    }
    switch (vp->kind) {
    case VNODE_PROC_CMDLINE:
    case VNODE_PROC_VERSION:
    case VNODE_PROC_LOCKDEP:
    case VNODE_PROC_LOCKDEP_STATS:
    case VNODE_PROC_BUS_INPUT:
    case VNODE_PROC_AUDIO:
    case VNODE_PROC_ASOUND:
    case VNODE_PROC_SYSVIPC:
    case VNODE_PROC_SWAPS:
    case VNODE_PROC_NET_TCP:
    case VNODE_PROC_NET_FILE:
    case VNODE_PROC_SYS_FILE:
        return 0;
    case VNODE_SYS_FILE:
        return sysfs_text_big(vp->sysent, vp->procfile);
    default:
        return !procfs_needs_pid(vp->kind);
    }
}

/**
 * Write into `t` the text of the /proc or /sys file `vp` names, the process
 * or thread `pid` as `procfs_resolve_id` gave it for a file of a process.
 * `*key` gets what the descriptor's `origin_pid` keeps when it is not `pid`:
 * the entry of a /proc/sys file, or the key of a /sys file. Returns the
 * text's length, -EOVERFLOW for a /proc/disk past its bound, or a negative
 * error from the generator; the caller frees the text either way.
 */
static int procfs_gen_text(struct procfs_text *t, const struct vpath *vp, int pid, int *key)
{
    int row = procfs_plain_row(vp->kind);
    int len;

    if (row >= 0) {
        len = procfs_plain[row].gen(t);
    } else if (vp->kind == VNODE_PROC_CMDLINE) {
        /* The boot line and a newline, as Linux's /proc/cmdline has it. */
        const char *line = kcmdline_get();
        ap_str(t, line);
        ap_ch(t, '\n');
        len = t->len;
    } else if (vp->kind == VNODE_PROC_FDINFO) {
        len = procfs_gen_fdinfo(t, pid, vp->procfd, vp->view.pidns_ino);
#ifdef RACH2_LOCKDEP
    } else if (vp->kind == VNODE_PROC_LOCKDEP || vp->kind == VNODE_PROC_LOCKDEP_STATS) {
        len = procfs_gen_lockdep(t, vp->kind == VNODE_PROC_LOCKDEP);
#endif
    } else if (vp->kind == VNODE_PROC_SWAPS) {
        len = procfs_gen_swaps(t);
    } else if (vp->kind == VNODE_PROC_VERSION) {
        /* Linux's "Linux version", then uname's release and version. */
        ap_str(t, UTS_SYSNAME " version " UTS_RELEASE " " UTS_VERSION "\n");
        len = t->len;
    } else if (vp->kind == VNODE_PROC_SYS_FILE) {
        len = procfs_sysctl_text(t, vp->sysent, NULL);
        len = len < 0 ? len : t->len;
        *key = vp->sysent;
    } else if (procfs_is_device_text(vp->kind)) {
        len = procfs_gen_device_text(t, vp, key);
    } else if (vp->kind == VNODE_PROC_NET_TCP) {
        len = procfs_gen_nettcp(t, AF_INET);
    } else if (vp->kind == VNODE_PROC_NET_FILE) {
        len = procfs_gen_net(t, vp->procfile);
    } else if (vp->kind == VNODE_PROC_SYSVIPC) {
        len = procfs_gen_sysvipc(t, vp->procfile);
    } else if (vp->kind == VNODE_SYS_FILE) {
        len = procfs_gen_sysfile(t, vp, key);
    } else {
        len = procfs_gen_pid_file(t, pid, vp);
    }
    return len;
}

/**
 * Render the file `vp` names into `t`, as `procfs_gen_text` does, which this
 * starts, or a table of mounts for its `view`: its length, with the text in
 * `t->buf` for the caller to free, or a negative error with nothing to free,
 * -ENOMEM when the heap ran out. It takes the big lock for a text
 * `procfs_text_big` names, and for a table of mounts the lock of their tree.
 */
static int procfs_render(struct procfs_text *t, const struct vpath *vp, int pid, int *key,
                         const struct mount_view *view)
{
    int big = !view && procfs_text_big(vp) && !bkl_held();
    int len;

    if (big) {
        bkl_enter();
    }
    procfs_text_init(t);
    if (view) {
        vfs_tree_lock();
        len = vp->kind == VNODE_PROC_FILE && vp->procfile == SYNTH_PROC_MOUNTINFO
                  ? procfs_gen_mountinfo(t, view)
                  : procfs_gen_mounts(t, view);
        vfs_tree_unlock();
    } else {
        len = procfs_gen_text(t, vp, pid, key);
    }
    if (big) {
        bkl_exit();
    }
    /* -1 from a generator that ran out of heap is not -EPERM. */
    if (len < 0 || t->nomem) {
        kfree(t->buf);
        t->buf = NULL;
    }
    if (t->nomem) {
        klog(KLOG_ERR, "procfs", "%s: no memory for the text", procfs_kind_name(vp));
        return -ENOMEM;
    }
    return len;
}

/**
 * Open the file `vp` names, of process `pid` when it is one of a process,
 * through the open of its own when it has one: oom_score_adj, a write of an
 * ID map or comm, mem, a /proc/sys file, the ACPI call file, a write of
 * an ELD file of /proc/asound, a PCI function's config and BAR files, and a
 * write of a /sys attribute.
 * Returns 1 with the open's answer in `*fd`, or 0 for a file with none.
 */
static int procfs_open_own(const struct vpath *vp, int pid, int flags, int *fd)
{
    int acc = flags & 3;

    if (vp->kind == VNODE_PROC_IRQ_FILE) {
        *fd = procfs_open_irq(vp, flags);
    } else if (vp->kind == VNODE_PROC_FILE && vp->procfile == SYNTH_PROC_OOM_ADJ) {
        *fd = procfs_open_oom(vp, pid, flags);
    } else if (vp->kind == VNODE_PROC_FILE &&
               (procfs_is_idmap(vp->procfile) || vp->procfile == SYNTH_PROC_COMM ||
                vp->procfile == SYNTH_PROC_SCHED || vp->procfile == SYNTH_PROC_AUTOGROUP) &&
               acc != 0) {
        *fd = procfs_open_idmap(vp, vp->procfile, pid, flags);
    } else if (vp->kind == VNODE_PROC_FILE && vp->procfile == SYNTH_PROC_MEM) {
        *fd = procfs_open_mem(vp, pid, flags);
    } else if (vp->kind == VNODE_PROC_SYS_FILE) {
        *fd = procfs_open_sysctl(vp->sysent, flags);
    } else if (vp->kind == VNODE_PROC_ACPI_CALL) {
        *fd = procfs_open_acpicall(flags);
    } else if (vp->kind == VNODE_PROC_ASOUND && acc != 0) {
        *fd = procfs_open_asound(vp->pid, flags);
    } else if (vp->kind == VNODE_SYS_FILE && vp->sysent == SYSFS_PCI_DEVICE &&
               (vp->procfile == SYSFS_PCI_CONFIG || vp->procfile >= SYSFS_PCI_RESOURCE0)) {
        *fd = vp->procfile == SYSFS_PCI_CONFIG ? procfs_open_pciconfig(vp, flags)
                                               : procfs_open_pcibar(vp, flags);
    } else if (vp->kind == VNODE_SYS_FILE &&
               sysfs_file_writable(vp->sysent, vp->syskey, vp->procfile) && acc != 0) {
        *fd = procfs_open_sysattr(vp->sysent, vp->syskey, vp->procfile, flags);
    } else {
        return 0;
    }
    return 1;
}

/**
 * Whether a read open of the file `vp`, with the flags `flags`, is refused
 * for being a /sys file whose mode the caller may not read, or with
 * O_TRUNC may not also write, as `sysfs_file_may` judges it: a fixed
 * attribute by its mode (`sysfs_attr_mode`), so a private DMI one by
 * 0400, and a registered attribute as `sysfs_attr_may` judges it, which
 * also refuses a write-only one.
 */
static int sysfs_read_refused(const struct vpath *vp, int flags)
{
    if (vp->kind != VNODE_SYS_FILE) {
        return 0;
    }
    if (vp->sysent == SYSFS_REG) {
        return sysfs_node_kind(vp->syskey) == SYSFS_NODE_ATTR &&
               !sysfs_attr_may(SYSFS_REG, vp->syskey, vp->procfile, flags & ~3);
    }
    return !sysfs_file_may(sysfs_attr_mode(vp->sysent, vp->procfile), sysfs_open_acc(flags & ~3));
}

/** Judge the open of process `pid`'s environ or cmdline, whose reads go to
 * its memory (`procfs_strings_read`): 0, with the address space of an
 * environ held in `f`, taken before any sleep, as it was judged; -ENOENT for
 * a process that is gone, or -EACCES (`procfs_may_read_mem`). */
static int procfs_open_strings(struct procfs_file *f, const struct vpath *vp, int pid)
{
    process_t *p;
    int rc;

    if (vp->procfile != SYNTH_PROC_ENVIRON) {
        return 0;
    }
    p = procfs_proc_ref(pid);
    if (!p) {
        return -ENOENT;
    }
    rc = procfs_trace_begin(p, 0);
    if (rc == 0) {
        f->mm = proc_hold_mm(p);
        proc_exec_read_unlock(p);
    }
    proc_ref_put(p);
    return rc;
}

/** Note in `f` what the file `vp` of process `pid` is made from, with the
 * generator's `key`, so that a later read can make it again. */
static void procfs_note_origin(struct procfs_file *f, const struct vpath *vp, int pid, int key)
{
    const struct procfs_global *g = procfs_global_find(vp->kind, 0);

    f->vp = *vp;
    f->gen_pid = pid;
    f->origin_pid = key;
    f->origin_task = vp->tid != 0 ? procfs_resolve_pid(vp->pid, vp->view.pidns_ino) : 0;
    if (g) {
        f->origin_file = g->origin;
    } else if (vp->kind == VNODE_PROC_SYS_FILE) {
        f->origin_file = SYNTH_PROC_SYSCTL;
    } else if (vp->kind == VNODE_SYS_FILE) {
        f->origin_file = SYNTH_SYS_UEVENT;
        f->origin_task = vp->sysent << 8 | vp->procfile;
    } else {
        f->origin_file = vp->procfile;
    }
}

/** Whether the file `vp` is a table of mounts. */
static int procfs_is_mounts(const struct vpath *vp)
{
    return vp->kind == VNODE_PROC_MOUNTS ||
           (vp->kind == VNODE_PROC_FILE &&
            (vp->procfile == SYNTH_PROC_PIDMOUNTS || vp->procfile == SYNTH_PROC_MOUNTINFO));
}

/**
 * Whether the open of `vp` leaves the text to the first read, as Linux's
 * seq_file makes it there: a file of the whole system, a table of mounts,
 * which is made from the namespace the open took, so that a mount made
 * between the open and the read is in it, as fusermount3's check of a mount
 * from a namespace of its own needs, and a file of a process whose open
 * asks only for the process. The open of any other makes the text, since it
 * answers what the generator refuses: the caller's right to the process's
 * memory, as Linux's `proc_maps_open` judges it, a descriptor or a device
 * that has gone; or since the text is of the opener's namespaces, as the
 * network's, System V's and the ID maps'.
 */
static int procfs_text_at_read(const struct vpath *vp)
{
    switch (vp->kind) {
    case VNODE_PROC_FILE:
        break;
    case VNODE_PROC_NET_DEV:
    case VNODE_PROC_NET_ROUTE:
    case VNODE_PROC_NET_ARP:
        return 0;
    default:
        return procfs_is_mounts(vp) || procfs_plain_row(vp->kind) >= 0;
    }
    switch (vp->procfile) {
    case SYNTH_PROC_CMDLINE:
    case SYNTH_PROC_ENVIRON:
    case SYNTH_PROC_PIDMOUNTS:
    case SYNTH_PROC_MOUNTINFO:
    case SYNTH_PROC_STAT:
    case SYNTH_PROC_STATUS:
    case SYNTH_PROC_STATM:
    case SYNTH_PROC_COMM:
    case SYNTH_PROC_LIMITS:
    case SYNTH_PROC_CHILDREN:
    case SYNTH_PROC_SYSCALL:
    case SYNTH_PROC_WCHAN:
    case SYNTH_PROC_SCHEDSTAT:
    case SYNTH_PROC_SCHED:
    case SYNTH_PROC_AUTOGROUP:
        return 1;
    default:
        return synth_proc_def(vp->procfile) != NULL;
    }
}

/** Let go of what `f`, whose open is refused, has. */
static void procfs_file_drop(struct procfs_file *f)
{
    mm_unhold(f->mm);
    mount_view_free(f->view);
    kfree(f->data);
    kfree(f);
}

/** Fill the new `f` for an open of `vp`, a file of process `pid` when it is
 * one of a process: what its text is made from, and the text unless the
 * first read makes it (`procfs_text_at_read`). 0, or the open's error. */
static int procfs_open_text(struct procfs_file *f, const struct vpath *vp, int pid)
{
    struct procfs_text text;
    int len = 0, key = pid;

    text.buf = NULL;
    f->stale = procfs_text_at_read(vp);
    if (procfs_is_strings(vp)) {
        len = procfs_open_strings(f, vp, pid);
    } else if (procfs_is_mounts(vp)) {
        len = vp->kind == VNODE_PROC_MOUNTS ? mount_view_new(current_proc, &f->view)
                                            : mount_view_of(pid, &f->view);
    } else if (!f->stale) {
        len = procfs_render(&text, vp, pid, &key, NULL);
    }
    if (len < 0) {
        return len;
    }
    f->data = text.buf;
    f->len = len;
    f->fresh = 1;
    procfs_note_origin(f, vp, pid, key);
    return 0;
}

int procfs_open_big(const struct vpath *vp)
{
    return vp->kind == VNODE_PROC_ACPI_CALL;
}

/**
 * The checks of the flags are in the order that gives the errno of a
 * regular file that exists: O_CREAT with O_EXCL is -EEXIST first, then
 * O_DIRECTORY -ENOTDIR, then -EACCES for a file of a process whose mode
 * the caller lacks (`procfs_owner_may_open`). The files a write reaches
 * then go to opens of their own (`procfs_open_own`), and any other write or
 * create is -EACCES, as is a read of a /sys file that
 * `sysfs_read_refused` refuses.
 *
 * `/proc/disk` is rendered from the record taken at boot, so reading it
 * issues no command to the device. `diskinfo_format` truncates to the size
 * it is given, so a read of a text that reached it is -EOVERFLOW.
 */
int procfs_open(const struct vpath *vp, int flags)
{
    int pid = 0;
    struct procfs_file *f = NULL;
    fd_entry_t *e;
    int fd, len;

    if (procfs_needs_pid(vp->kind)) {
        pid = procfs_resolve_id(vp);
        if (pid < 0) {
            return -ENOENT;
        }
    }
    if ((flags & 0100 /* O_CREAT */) && (flags & 0200 /* O_EXCL */)) {
        return -EEXIST;
    }
    if (flags & 0200000 /* O_DIRECTORY */) {
        return -ENOTDIR;
    }
    if (vp->kind == VNODE_PROC_FILE && !procfs_owner_may_open(pid, vp->procfile, flags)) {
        return -EACCES;
    }
    if (procfs_open_own(vp, pid, flags, &fd)) {
        return fd;
    }
    if ((flags & 3) != 0 || (flags & 0100 /* O_CREAT */)) {
        return -EACCES;
    }
    if (sysfs_read_refused(vp, flags)) {
        return -EACCES;
    }

    f = procfs_file_new();
    if (!f) {
        return -ENOMEM;
    }
    len = procfs_open_text(f, vp, pid);
    if (len < 0) {
        procfs_file_drop(f);
        return len;
    }

    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        procfs_file_drop(f);
        return fd;
    }
    e = fd_slot(current_proc->fds, fd);
    e->type = FD_TYPE_PROC;
    e->node = NULL;
    e->sock = NULL;
    e->ops = procfs_is_strings(vp) ? &procfs_strings_ops : &procfs_file_ops;
    e->priv = f;
    f->vp.view = vp->view;
    procfs_own(&f->own, vp, pid);
    e->ofd->offset = 0;
    e->flags = FD_FLAG_READ;
    if (flags & PROCFS_O_CLOEXEC) {
        e->flags |= FD_FLAG_CLOEXEC;
    }
    e->ofd->status_flags |= OFD_OPEN_STATUS(flags);
    fd_install(current_proc->fds, fd);
    return fd;
}
