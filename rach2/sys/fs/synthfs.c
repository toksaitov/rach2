/*
 * synthfs.c: the classifier of the paths of /dev, /proc and /sys, the
 * /proc/sys table, and the paths of the synthetic directories, as synthfs.h
 * describes them.
 */

#include "synthfs.h"

#include "../display/backlight.h"
#include "../rfkill.h"
#include "sysfs.h"
#include "procfs.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "devtree.h"
#include "../dmi.h"
#include "../watchdog.h"
#include "../audio/asound.h"
#include "../evdev.h"

/* A path component as a (pointer, length) slice; the path is not modified. */
struct comp {
    const char *s;
    int len;
};

/* The components of the deepest path under /dev, /proc or /sys: a
 * connector's attribute below a PCI function, as
 * /sys/devices/pci0000:00/0000:00:02.0/drm/card0/card0-Virtual-1/edid, has
 * eight, and a driver's entries may go two deeper. A path is split into one
 * more than this, so a longer one is counted past every depth a rule
 * accepts and answers ENOENT or ENOTDIR, where one cut at this depth would
 * name a shorter path. */
#define SYNTH_MAXC 10

/* The links a path below /sys may go through to a fixed directory with
 * more of the path after it, each of which classifies a new path. */
#define SYNTH_SYS_HOPS 6

/**
 * Split `path` at its slashes into at most `max` components in `c`,
 * skipping empty ones, so that leading, trailing and doubled slashes make
 * none. Returns the count; a path of more components has the rest left
 * unread and counts `max`. The caller passes one more than the deepest path
 * a rule accepts, so a longer path is refused and not cut short.
 */
static int synth_split(const char *path, struct comp *c, int max)
{
    int n = 0;
    const char *p = path;

    while (*p && n < max) {
        const char *start;
        while (*p == '/') {
            p++;
        }
        if (!*p) {
            break;
        }
        start = p;
        while (*p && *p != '/') {
            p++;
        }
        c[n].s = start;
        c[n].len = (int)(p - start);
        n++;
    }
    return n;
}

/** Whether the component `c` equals the string `lit`. */
static int comp_eq(struct comp c, const char *lit)
{
    int i;
    for (i = 0; i < c.len; i++) {
        if (lit[i] == '\0' || c.s[i] != lit[i]) {
            return 0;
        }
    }
    return lit[c.len] == '\0';
}

/** The decimal number the component `c` spells, or -1 when it is empty, has
 * a character that is not a digit or a zero before its first other digit, as
 * Linux's `name_to_int` (fs/proc/util.c) refuses one, or is past 2147483639, so
 * that a long /proc/<n> cannot wrap. */
static int comp_uint(struct comp c)
{
    int v = 0;
    int i;

    if (c.len == 0 || (c.len > 1 && c.s[0] == '0')) {
        return -1;
    }
    for (i = 0; i < c.len; i++) {
        if (c.s[i] < '0' || c.s[i] > '9') {
            return -1;
        }
        if (v > 214748363) {
            return -1;
        }
        v = v * 10 + (c.s[i] - '0');
    }
    return v;
}

/** Copy the component `c` into `vp->name`, NUL-terminated and cut to 268
 * bytes. */
static void synth_copy_name(struct vpath *vp, struct comp c)
{
    int i;
    int n = c.len;

    if (n > (int)sizeof(vp->name) - 1) {
        n = (int)sizeof(vp->name) - 1;
    }
    for (i = 0; i < n; i++) {
        vp->name[i] = c.s[i];
    }
    vp->name[n] = '\0';
}

/* The row of /dev/cpu, whose rows are each processor's, /dev/cpu/N, for
 * the devices of the processor, as Linux's msr and cpuid drivers make them. */
#define SYNTH_ROW_CPU 3
#define CPU_ROW(n)    {"cpu/" #n, 0xF01u + (n), 0, SYNTH_ROW_CPU},

/* The directories of /dev (synthfs.h). The inodes of those of /dev itself
 * are from 5, below devfs's table from 16; those of /dev/cpu are
 * from 0xF00, above the table's and the disk nodes' last and below the
 * slaves of /dev/pts, from 0x1000 (devfs.h has the whole layout). One row
 * for each of the NR_CPUS processors. /dev/net, which holds the tap device,
 * and /dev/virtio-ports, which holds the names of a virtio console's ports,
 * follow, so that the rows before them keep their numbers. */
static const struct synth_dev_dir synth_dev_dirs[] = {
    {"input", 5u, 1, -1},
    {"dri", 6u, 0, -1},
    {"vfio", 7u, 0, -1},
    {"cpu", 0xF00u, 0, -1},
    CPU_ROW(0) CPU_ROW(1) CPU_ROW(2) CPU_ROW(3) CPU_ROW(4) CPU_ROW(5) CPU_ROW(6) CPU_ROW(7)
        CPU_ROW(8) CPU_ROW(9) CPU_ROW(10) CPU_ROW(11) CPU_ROW(12) CPU_ROW(13) CPU_ROW(14)
            CPU_ROW(15) CPU_ROW(16) CPU_ROW(17) CPU_ROW(18) CPU_ROW(19) CPU_ROW(20) CPU_ROW(21)
                CPU_ROW(22) CPU_ROW(23) CPU_ROW(24) CPU_ROW(25) CPU_ROW(26) CPU_ROW(27) CPU_ROW(28)
                    CPU_ROW(29) CPU_ROW(30) CPU_ROW(31) CPU_ROW(32) CPU_ROW(33) CPU_ROW(34)
                        CPU_ROW(35) CPU_ROW(36) CPU_ROW(37) CPU_ROW(38) CPU_ROW(39) CPU_ROW(40)
                            CPU_ROW(41) CPU_ROW(42) CPU_ROW(43) CPU_ROW(44) CPU_ROW(45) CPU_ROW(46)
                                CPU_ROW(47) CPU_ROW(48) CPU_ROW(49) CPU_ROW(50) CPU_ROW(51)
                                    CPU_ROW(52) CPU_ROW(53) CPU_ROW(54) CPU_ROW(55) CPU_ROW(56)
                                        CPU_ROW(57) CPU_ROW(58) CPU_ROW(59) CPU_ROW(60) CPU_ROW(61)
                                            CPU_ROW(62) CPU_ROW(63){"net", 8u, 0, -1},
    {"virtio-ports", 9u, 0, -1}};

#define SYNTH_DEV_DIRS ((int)(sizeof(synth_dev_dirs) / sizeof(synth_dev_dirs[0])))

int synth_dev_dir_count(void)
{
    return SYNTH_DEV_DIRS;
}

const struct synth_dev_dir *synth_dev_dir_at(int n)
{
    return n >= 0 && n < SYNTH_DEV_DIRS ? &synth_dev_dirs[n] : NULL;
}

int synth_dev_dir_find(const char *name, int len)
{
    int i, k;

    for (i = 0; i < SYNTH_DEV_DIRS; i++) {
        const char *d = synth_dev_dirs[i].name;

        for (k = 0; k < len && d[k] == name[k]; k++) {
        }
        if (k == len && d[k] == '\0') {
            return i;
        }
    }
    return -1;
}

const char *synth_dev_dir_leaf(const struct synth_dev_dir *d)
{
    const char *leaf = d->name, *p;

    for (p = d->name; *p; p++) {
        if (*p == '/') {
            leaf = p + 1;
        }
    }
    return leaf;
}

int synth_dev_dir_child(int parent, const char *leaf, int len)
{
    int i, k;

    for (i = 0; i < SYNTH_DEV_DIRS; i++) {
        const char *d = synth_dev_dir_leaf(&synth_dev_dirs[i]);

        if (synth_dev_dirs[i].parent != parent) {
            continue;
        }
        for (k = 0; k < len && d[k] == leaf[k]; k++) {
        }
        if (k == len && d[k] == '\0') {
            return i;
        }
    }
    return -1;
}

/** Classify the components `c` of `n` below row `row` of /dev's directories:
 * the directory, and a device in it as the device of /dev named by the
 * directory, a slash and its name, which devfs decides whether it exists. */
static int synth_classify_dev_dir(int row, const struct comp *c, int n, struct vpath *vp)
{
    const char *dir = synth_dev_dirs[row].name;
    int i, k, sub;

    if (n == 0) {
        vp->kind = VNODE_DEV_SUBDIR;
        vp->devdir = row;
        return vp->kind;
    }
    sub = synth_dev_dir_child(row, c[0].s, c[0].len);
    if (sub >= 0) {
        return synth_classify_dev_dir(sub, c + 1, n - 1, vp);
    }
    for (i = 0; dir[i] != '\0'; i++) {
        vp->name[i] = dir[i];
    }
    vp->name[i++] = '/';
    for (k = 0; k < c[0].len && i < (int)sizeof(vp->name) - 1; k++) {
        vp->name[i++] = c[0].s[k];
    }
    vp->name[i] = '\0';
    vp->kind = n == 1 ? VNODE_DEV : VNODE_ENOTDIR;
    return vp->kind;
}

/** Append the string `s` to `out` at `*pos`, as far as `cap` bytes leave
 * room for a NUL, which the caller writes. */
static void synth_put(char *out, int cap, int *pos, const char *s)
{
    while (*s && *pos < cap - 1) {
        out[*pos] = *s++;
        (*pos)++;
    }
}

/** Append the decimal `v` to `out` at `*pos`, as `synth_put` appends. */
static void synth_put_uint(char *out, int cap, int *pos, unsigned int v)
{
    char tmp[12];
    int n = 0;

    if (v == 0) {
        if (*pos < cap - 1) {
            out[(*pos)++] = '0';
        }
        return;
    }
    while (v) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n && *pos < cap - 1) {
        out[(*pos)++] = tmp[--n];
    }
}

/** Append /proc/<pid>, or /proc/<pid>/task/<tid> for a thread's directory,
 * as `synth_put` appends. */
static void synth_put_proc(char *out, int cap, int *pos, int pid, int tid)
{
    synth_put(out, cap, pos, "/proc/");
    synth_put_uint(out, cap, pos, (unsigned int)pid);
    if (tid != 0) {
        synth_put(out, cap, pos, "/task/");
        synth_put_uint(out, cap, pos, (unsigned int)tid);
    }
}

/* The largest System V segment and the most pages of them, as Linux's
 * defaults give both on each width, ULONG_MAX less 16 MiB, and as
 * ipc/sysv.c takes them. */
#if defined(__x86_64__)
#define SYSCTL_SHMMAX "18446744073692774399\n"
#else
#define SYSCTL_SHMMAX "4278190079\n"
#endif

/* The /proc/sys table (synthfs.h): the limits of io/inotify.c, and the kernel's
 * name, its release, the bound of its process IDs, the name it gives a core
 * file (proc/coredump.h), and the host and domain names of the reader's UTS
 * namespace, whose texts procfs reads when the file is opened; the limits of
 * System V IPC (ipc/sysv.c), which util-linux's ipcs reads; IPv4 forwarding,
 * which this stack does not do; the limits of POSIX message queues
 * (ipc/mqueue.c); the overcommit policy (mm/commit.h); the swap's weight
 * against the file pages (mm/swap.h); the regions a process may map (mm/vm.h);
 * the ids an unmapped id reads as (proc/ns.h); the boot's UUID and a new one
 * for each open; the bounds of descriptors and open files and the count of
 * those open (fs/fd.h); whether exec randomizes a new image's layout (mm/vm.h);
 * net/ipv6/conf and net/ipv4/conf, whose entries follow the table's
 * (`synth_sys_ipv6`, `synth_sys_ipv4`); TCP's keepalive defaults, black-hole
 * detection and give-up (tcp.h); Linux 6.12's highest capability, 40, and FIPS
 * mode, off, which libcap and libgcrypt read; the mount namespaces a user may
 * own, the limit of the reader's user namespace (proc/ns.h); the largest pipe
 * an unprivileged F_SETPIPE_SZ makes and the limits of one user's pipe pages
 * (ipc/pipe.h); what a panic does once its record is out and whether an oops
 * panics (panic.h); the settings of the lockup detectors (watchdog.h); the
 * write-back's thresholds and periods (bcache.h, writeback.h); whether the
 * sleeping locks time their holds (fs/sleeplock.h); the loopback backlog's
 * limit (ip.h); the last process ID the reader's PID namespace gave out
 * (proc/ns.h); the budgets of a drain of the loopback backlog (ip.h); whether
 * the scheduler keeps its statistics (proc/fair.h); whether it schedules
 * sessions as groups, RR's slice and the real-time bandwidth (proc/autogroup.h,
 * proc/sched.h); net/ipv4/conf's directory (netconf.h); and the pages a swap
 * fault reads (mm/swap.h). An entry whose text is empty is procfs's, which
 * reads its value when the file is opened. A new entry goes at the end, so that
 * the indices SYNTH_SYS_ names stay the same.
 */
static const struct {
    int parent;
    const char *name;
    const char *text;
} sysents[] = {{-1, "sys", 0},
               {0, "fs", 0},
               {1, "inotify", 0},
               {2, "max_queued_events", ""},
               {2, "max_user_instances", ""},
               {2, "max_user_watches", ""},
               {0, "kernel", 0},
               {6, "ostype", "Linux\n"},
               {6, "osrelease", "6.18.0-rach2\n"},
               {6, "pid_max", ""},
               {6, "core_pattern", "core\n"},
               {6, "hostname", ""},
               {6, "domainname", ""},
               {6, "msgmax", "8192\n"},
               {6, "msgmnb", "16384\n"},
               {6, "msgmni", "64\n"},
               {6, "sem", "32000\t2048000\t500\t64\n"},
               {6, "shmall", SYSCTL_SHMMAX},
               {6, "shmmax", SYSCTL_SHMMAX},
               {6, "shmmni", "64\n"},
               {0, "net", 0},
               {20, "ipv4", 0},
               {21, "ip_forward", ""},
               {1, "mqueue", 0},
               {23, "msg_default", "10\n"},
               {23, "msg_max", "10\n"},
               {23, "msgsize_default", "8192\n"},
               {23, "msgsize_max", "8192\n"},
               {23, "queues_max", "256\n"},
               {0, "vm", 0},
               {29, "overcommit_memory", ""},
               {29, "swappiness", ""},
               {29, "max_map_count", ""},
               {6, "overflowgid", ""},
               {6, "overflowuid", ""},
               {6, "random", 0},
               {35, "boot_id", ""},
               {35, "uuid", ""},
               {1, "nr_open", ""},
               {1, "file-max", ""},
               {1, "file-nr", ""},
               {6, "randomize_va_space", ""},
               {20, "ipv6", 0},
               {42, "conf", 0},
               {21, "tcp_keepalive_time", ""},
               {21, "tcp_keepalive_intvl", ""},
               {21, "tcp_keepalive_probes", ""},
               {21, "tcp_mtu_probing", ""},
               {21, "tcp_retries2", ""},
               {6, "cap_last_cap", "40\n"},
               {0, "crypto", 0},
               {50, "fips_enabled", "0\n"},
               {0, "user", 0},
               {52, "max_mnt_namespaces", ""},
               {1, "pipe-max-size", ""},
               {1, "pipe-user-pages-hard", ""},
               {1, "pipe-user-pages-soft", ""},
               {6, "panic", ""},
               {6, "panic_on_oops", ""},
               {6, "watchdog", ""},
               {6, "soft_watchdog", ""},
               {6, "nmi_watchdog", ""},
               {6, "watchdog_thresh", ""},
               {6, "softlockup_panic", ""},
               {6, "hardlockup_panic", ""},
               {6, "softlockup_all_cpu_backtrace", ""},
               {6, "hardlockup_all_cpu_backtrace", ""},
               {6, "hung_task_all_cpu_backtrace", ""},
               {6, "hung_task_panic", ""},
               {6, "hung_task_check_count", ""},
               {6, "hung_task_timeout_secs", ""},
               {6, "hung_task_check_interval_secs", ""},
               {6, "hung_task_warnings", ""},
               {1, "protected_fifos", ""},
               {1, "protected_hardlinks", ""},
               {1, "protected_regular", ""},
               {1, "protected_symlinks", ""},
               {29, "dirty_background_bytes", ""},
               {29, "dirty_background_ratio", ""},
               {29, "dirty_bytes", ""},
               {29, "dirty_expire_centisecs", ""},
               {29, "dirty_ratio", ""},
               {29, "dirty_writeback_centisecs", ""},
               {29, "dirtytime_expire_seconds", ""},
               {6, "lock_stat", ""},
               {20, "core", 0},
               {85, "netdev_max_backlog", ""},
               {6, "ns_last_pid", ""},
               {85, "netdev_budget", ""},
               {85, "netdev_budget_usecs", ""},
               {6, "sched_schedstats", ""},
               {6, "sched_autogroup_enabled", ""},
               {6, "sched_rr_timeslice_ms", ""},
               {6, "sched_rt_period_us", ""},
               {6, "sched_rt_runtime_us", ""},
               {21, "ip_local_port_range", ""},
               {21, "conf", 0},
               {29, "page-cluster", ""},
               {21, "tcp_rmem", ""},
               {21, "tcp_wmem", ""},
               {21, "tcp_mem", ""},
               {21, "tcp_moderate_rcvbuf", ""},
               {21, "tcp_abort_on_overflow", ""},
               {85, "somaxconn", ""},
               {21, "tcp_timestamps", ""}};

/* The entries of the table. */
#define SYNTH_SYS_TABLE ((int)(sizeof(sysents) / sizeof(sysents[0])))

/* net/ipv6/conf's directories, `all`, `default` and one for each slot of
 * an interface, named as `sysfs_net_slot` names it, and the files of
 * each, in the order of SYNTH_IPV6_*. Each directory is an entry after the
 * table's, followed by an entry for each of its files. */
static const char *const ipv6_dirs[2] = {"all", "default"};
static const char *const ipv6_files[SYNTH_IPV6_KEYS] = {"accept_ra",
                                                        "autoconf",
                                                        "disable_ipv6",
                                                        "forwarding",
                                                        "hop_limit",
                                                        "keep_addr_on_down",
                                                        "max_addresses",
                                                        "mtu",
                                                        "ra_defrtr_metric",
                                                        "router_solicitation_interval",
                                                        "router_solicitations",
                                                        "stable_secret",
                                                        "temp_prefered_lft",
                                                        "temp_valid_lft",
                                                        "use_tempaddr"};

/* net/ipv4/conf's files, in the order of SYNTH_IPV4_*. Its directories,
 * named as net/ipv6/conf's are, follow net/ipv6/conf's entries. */
static const char *const ipv4_files[SYNTH_IPV4_KEYS] = {"promote_secondaries", "forwarding"};

/* The entries of net/ipv6/conf, and the first of net/ipv4/conf. */
#define SYNTH_IPV6_ENTRIES (SYNTH_IPV6_DIRS * (1 + SYNTH_IPV6_KEYS))
#define SYNTH_IPV4_FIRST   (SYNTH_SYS_TABLE + SYNTH_IPV6_ENTRIES)

/* The first registered entry, after net/ipv4/conf's (`sysctl_register`). */
#define SYNTH_SYS_REGISTERED (SYNTH_IPV4_FIRST + SYNTH_IPV6_DIRS * (1 + SYNTH_IPV4_KEYS))

/* The registered entries, in the order registered: a file with its
 * definition, or a directory, with none, that a file's path needed. */
static struct {
    int parent;
    const char *name;
    const struct sysctl_def *def;
} sysregs[SYNTH_SYS_REGISTERED_MAX];

/* The registered entries, and the bytes of their names in `sysreg_names`,
 * since a name is a part of its definition's path and is kept apart. */
static int sysreg_count;
static char sysreg_names[SYNTH_SYS_REGISTERED_MAX][32];

int synth_sys_count(void)
{
    return SYNTH_SYS_REGISTERED + sysreg_count;
}

/** The registered entry `entry` is, from 0, or -1 for another. */
static int sysreg_of(int entry)
{
    entry -= SYNTH_SYS_REGISTERED;
    return entry >= 0 && entry < sysreg_count ? entry : -1;
}

const struct sysctl_def *synth_sys_def(int entry)
{
    int r = sysreg_of(entry);

    return r < 0 ? 0 : sysregs[r].def;
}

/** The entry named by the `len` bytes at `name` in the directory entry
 * `parent`, or -1. */
static int sys_child(int parent, const char *name, int len)
{
    char room[NETDEV_NAME_SIZE];
    struct comp c;
    int i;

    c.s = name;
    c.len = len;
    for (i = 1; i < synth_sys_count(); i++) {
        if (synth_sys_parent(i) == parent && synth_sys_name(i, room) &&
            comp_eq(c, synth_sys_name(i, room))) {
            return i;
        }
    }
    return -1;
}

/** Add the entry named by the `len` bytes at `name` under `parent`, a file
 * of `def` or a directory when `def` is NULL: its index, or -ENOSPC. */
static int sys_add(int parent, const char *name, int len, const struct sysctl_def *def)
{
    int r = sysreg_count;

    if (r >= SYNTH_SYS_REGISTERED_MAX) {
        return -ENOSPC;
    }
    k_memcpy(sysreg_names[r], name, (uint32_t)len);
    sysreg_names[r][len] = '\0';
    sysregs[r].parent = parent;
    sysregs[r].name = sysreg_names[r];
    sysregs[r].def = def;
    sysreg_count++;
    return SYNTH_SYS_REGISTERED + r;
}

int sysctl_register(const struct sysctl_def *def)
{
    const char *p = def->path, *end;
    int at = 0, len, i;

    if ((def->mode & 0444) == 0 ||
        (def->kind != SYSCTL_INT && def->kind != SYSCTL_UINT && def->kind != SYSCTL_ULONG)) {
        return -EINVAL;
    }
    for (;;) {
        for (end = p; *end != '\0' && *end != '/'; end++) {
        }
        len = (int)(end - p);
        if (len == 0 || len >= (int)sizeof(sysreg_names[0])) {
            return -EINVAL;
        }
        i = sys_child(at, p, len);
        if (*end == '\0') {
            return i >= 0 ? -EEXIST : sys_add(at, p, len, def) < 0 ? -ENOSPC : 0;
        }
        if (i >= 0 && synth_sys_text(i)) {
            return -EEXIST;
        }
        if (i < 0 && (i = sys_add(at, p, len, 0)) < 0) {
            return i;
        }
        at = i;
        p = end + 1;
    }
}

/** Whether `at`, an entry counted from the first of a tree of directories
 * of `keys` files each, falls among its `SYNTH_IPV6_DIRS` directories:
 * 1 with the directory's number in `*dir` and the file's index in `*key`,
 * -1 for the directory itself, or 0. */
static int conf_tree(int at, int keys, int *dir, int *key)
{
    if (at < 0 || at >= SYNTH_IPV6_DIRS * (1 + keys)) {
        return 0;
    }
    *dir = at / (1 + keys);
    *key = at % (1 + keys) - 1;
    return 1;
}

/** The name of the directory `dir` of net/ipv6/conf or net/ipv4/conf, as
 * `synth_sys_name` gives it. */
static const char *conf_dir_name(int dir, char room[NETDEV_NAME_SIZE])
{
    if (dir <= SYNTH_CONF_DEFAULT) {
        return ipv6_dirs[dir];
    }
    (void)sysfs_net_slot(dir - SYNTH_CONF_DEFAULT, room);
    return room;
}

int synth_sys_ipv6(int entry, int *dir, int *key)
{
    return conf_tree(entry - SYNTH_SYS_TABLE, SYNTH_IPV6_KEYS, dir, key);
}

int synth_sys_ipv4(int entry, int *dir, int *key)
{
    return conf_tree(entry - SYNTH_IPV4_FIRST, SYNTH_IPV4_KEYS, dir, key);
}

/** Whether `entry` falls in net/ipv6/conf or net/ipv4/conf: 1 with the
 * entry of the directory it is in in `*up` and the file's index in `*key`,
 * -1 for one of the directories, whether or not its slot has an interface;
 * or 0. It asks for no interface's name, which a search of the whole table
 * would otherwise look up for each of hundreds of entries. */
static int conf_place(int entry, int *up, int *key)
{
    int at = entry - SYNTH_SYS_TABLE, conf = SYNTH_SYS_IPV6_CONF, keys = SYNTH_IPV6_KEYS;

    if (entry >= SYNTH_IPV4_FIRST) {
        at = entry - SYNTH_IPV4_FIRST;
        conf = SYNTH_SYS_IPV4_CONF;
        keys = SYNTH_IPV4_KEYS;
    }
    if (at < 0 || at >= SYNTH_IPV6_DIRS * (1 + keys)) {
        return 0;
    }
    *key = at % (1 + keys) - 1;
    *up = *key >= 0 ? entry - 1 - *key : conf;
    return 1;
}

int synth_sys_of_interfaces(int entry)
{
    int up, key;

    return entry == SYNTH_SYS_IPV6_CONF || entry == SYNTH_SYS_IPV4_CONF ||
           conf_place(entry, &up, &key);
}

/* The entries outside a range of `synth_sys_writable`'s that take a write. */
static const int sys_writable_lone[] = {SYNTH_SYS_HOSTNAME,
                                        SYNTH_SYS_DOMAINNAME,
                                        SYNTH_SYS_IP_FORWARD,
                                        SYNTH_SYS_NR_OPEN,
                                        SYNTH_SYS_FILE_MAX,
                                        SYNTH_SYS_RANDOMIZE_VA_SPACE,
                                        SYNTH_SYS_MAX_MNT_NAMESPACES,
                                        SYNTH_SYS_PANIC,
                                        SYNTH_SYS_PANIC_ON_OOPS,
                                        SYNTH_SYS_LOCK_STAT,
                                        SYNTH_SYS_NETDEV_MAX_BACKLOG,
                                        SYNTH_SYS_NS_LAST_PID,
                                        SYNTH_SYS_NETDEV_BUDGET,
                                        SYNTH_SYS_NETDEV_BUDGET_USECS,
                                        SYNTH_SYS_SCHED_SCHEDSTATS,
                                        SYNTH_SYS_PID_MAX,
                                        SYNTH_SYS_SCHED_AUTOGROUP,
                                        SYNTH_SYS_SCHED_RR_TIMESLICE,
                                        SYNTH_SYS_SCHED_RT_PERIOD,
                                        SYNTH_SYS_SCHED_RT_RUNTIME,
                                        SYNTH_SYS_IP_LOCAL_PORT_RANGE,
                                        SYNTH_SYS_OVERCOMMIT_MEMORY,
                                        SYNTH_SYS_SWAPPINESS,
                                        SYNTH_SYS_PAGE_CLUSTER,
                                        SYNTH_SYS_TCP_RMEM,
                                        SYNTH_SYS_TCP_WMEM,
                                        SYNTH_SYS_TCP_MEM,
                                        SYNTH_SYS_TCP_MODERATE_RCVBUF,
                                        SYNTH_SYS_TCP_ABORT_ON_OVERFLOW,
                                        SYNTH_SYS_SOMAXCONN,
                                        SYNTH_SYS_TCP_TIMESTAMPS};

int synth_sys_writable(int entry)
{
    const struct sysctl_def *def = synth_sys_def(entry);
    int up, key;
    unsigned i;

    if (def) {
        return def->set != 0 && (def->mode & 0222) != 0;
    }
    if (conf_place(entry, &up, &key)) {
        return key >= 0;
    }
    for (i = 0; i < sizeof(sys_writable_lone) / sizeof(sys_writable_lone[0]); i++) {
        if (entry == sys_writable_lone[i]) {
            return 1;
        }
    }
    return (entry >= SYNTH_SYS_INOTIFY_QUEUED && entry <= SYNTH_SYS_INOTIFY_WATCHES) ||
           (entry >= SYNTH_SYS_MAX_MAP_COUNT && entry <= SYNTH_SYS_OVERFLOWUID) ||
           (entry >= SYNTH_SYS_PIPE_MAX_SIZE && entry <= SYNTH_SYS_PIPE_USER_PAGES_SOFT) ||
           (entry >= SYNTH_SYS_WATCHDOG && entry <= SYNTH_SYS_HUNG_TASK_WARNINGS &&
            (entry != SYNTH_SYS_NMI_WATCHDOG || watchdog_hardlockup_available())) ||
           (entry >= SYNTH_SYS_TCP_KEEPALIVE_TIME && entry <= SYNTH_SYS_TCP_RETRIES2) ||
           (entry >= SYNTH_SYS_PROTECTED_FIFOS && entry <= SYNTH_SYS_DIRTYTIME_EXPIRE);
}

unsigned synth_sys_mode(int entry)
{
    int dir, key;

    if (synth_sys_ipv6(entry, &dir, &key) && key == SYNTH_IPV6_STABLE_SECRET) {
        return 0600;
    }
    if (entry == SYNTH_SYS_NS_LAST_PID) {
        return 0666;
    }
    if (synth_sys_def(entry)) {
        return synth_sys_def(entry)->mode & (synth_sys_writable(entry) ? 0777u : 0555u);
    }
    return synth_sys_writable(entry) ? 0644 : 0444;
}

/* The files of /proc/net after the first four, by origin and name. */
static const struct {
    int origin;
    const char *name;
} netfiles[] = {{SYNTH_PROC_NETUDP, "udp"},
                {SYNTH_PROC_NETRAW, "raw"},
                {SYNTH_PROC_NETUNIX, "unix"},
                {SYNTH_PROC_NETSOCKSTAT, "sockstat"},
                {SYNTH_PROC_NETSNMP, "snmp"},
                {SYNTH_PROC_NETPACKET, "packet"},
                {SYNTH_PROC_NETSNMP6, "snmp6"},
                {SYNTH_PROC_NETIFINET6, "if_inet6"},
                {SYNTH_PROC_NETIPV6RT, "ipv6_route"},
                {SYNTH_PROC_NETTCP6, "tcp6"},
                {SYNTH_PROC_NETUDP6, "udp6"},
                {SYNTH_PROC_NETRAW6, "raw6"},
                {SYNTH_PROC_NETNETSTAT, "netstat"},
                {SYNTH_PROC_NETWIRELESS, "wireless"},
                {SYNTH_PROC_NETSOFTNET, "softnet_stat"},
                {SYNTH_PROC_NETSTAT_RT, "stat/rt_cache"},
                {SYNTH_PROC_NETSTAT_ARP, "stat/arp_cache"}};

/* The files of `netfiles` directly in /proc/net, the ones before stat's. */
#define SYNTH_NET_FILES 15

int synth_net_slot(int origin)
{
    int i;

    for (i = 0; i < (int)(sizeof(netfiles) / sizeof(netfiles[0])); i++) {
        if (netfiles[i].origin == origin) {
            return i;
        }
    }
    return -1;
}

const char *synth_net_name(int origin)
{
    int i = synth_net_slot(origin);

    return i < 0 ? 0 : netfiles[i].name;
}

int synth_net_file(int n)
{
    return n >= 0 && n < SYNTH_NET_FILES ? netfiles[n].origin : 0;
}

const char *synth_sys_name(int entry, char room[NETDEV_NAME_SIZE])
{
    int dir, key;

    if (synth_sys_ipv6(entry, &dir, &key)) {
        return key < 0 ? conf_dir_name(dir, room) : ipv6_files[key];
    }
    if (synth_sys_ipv4(entry, &dir, &key)) {
        return key < 0 ? conf_dir_name(dir, room) : ipv4_files[key];
    }
    if (sysreg_of(entry) >= 0) {
        return sysregs[sysreg_of(entry)].name;
    }
    return entry >= 0 && entry < SYNTH_SYS_TABLE ? sysents[entry].name : 0;
}

/** `synth_sys_parent`, but for the directory of an interface's slot that has
 * no interface, whose parent is given all the same; its name is empty. */
static int sys_parent_any(int entry)
{
    int up, key;

    if (conf_place(entry, &up, &key)) {
        return up;
    }
    if (sysreg_of(entry) >= 0) {
        return sysregs[sysreg_of(entry)].parent;
    }
    return entry >= 0 && entry < SYNTH_SYS_TABLE ? sysents[entry].parent : -1;
}

int synth_sys_parent(int entry)
{
    char room[NETDEV_NAME_SIZE];
    int up, key;

    if (conf_place(entry, &up, &key) && key < 0 && synth_sys_name(entry, room)[0] == '\0') {
        return -1;
    }
    return sys_parent_any(entry);
}

int synth_sys_nth(int dir, int n)
{
    int conf = synth_sys_of_interfaces(dir), i;

    /* The entries of the interfaces' settings, some thousand, are in no other
     * directory. */
    for (i = 1; i < synth_sys_count();
         i = i + 1 == SYNTH_SYS_TABLE && !conf ? SYNTH_SYS_REGISTERED : i + 1) {
        if (sys_parent_any(i) == dir && synth_sys_parent(i) == dir && n-- == 0) {
            return i;
        }
    }
    return -1;
}

const char *synth_sys_text(int entry)
{
    int up, key;

    if (conf_place(entry, &up, &key)) {
        return key < 0 ? 0 : "";
    }
    if (sysreg_of(entry) >= 0) {
        return sysregs[sysreg_of(entry)].def ? "" : 0;
    }
    return entry >= 0 && entry < SYNTH_SYS_TABLE ? sysents[entry].text : 0;
}

/** Append the path of the /proc/sys entry `entry`, or /proc/sys for an
 * index past the table, as `synth_put` appends. */
static void synth_put_sys(char *out, int cap, int *pos, int entry)
{
    char room[NETDEV_NAME_SIZE];

    if (entry < 0 || entry >= synth_sys_count()) {
        synth_put(out, cap, pos, "/proc/sys");
        return;
    }
    if (synth_sys_parent(entry) < 0) {
        synth_put(out, cap, pos, "/proc");
    } else {
        synth_put_sys(out, cap, pos, synth_sys_parent(entry));
    }
    synth_put(out, cap, pos, "/");
    synth_put(out, cap, pos, synth_sys_name(entry, room));
}

/** The path of a directory of /proc whose entries are fixed, /proc/acpi,
 * /proc/fs, and /proc/bus or its input, by its `kind` and `pid` as the
 * classifier gives them; NULL for another. */
static const char *synth_fixed_proc_dir(int kind, int pid)
{
    switch (kind) {
    case VNODE_PROC_ACPI_DIR:
        return "/proc/acpi";
    case VNODE_PROC_FS_DIR:
        return "/proc/fs";
    case VNODE_PROC_PRESSURE_DIR:
        return "/proc/pressure";
    case VNODE_PROC_BUS_DIR:
        return pid < 0 ? "/proc/bus" : "/proc/bus/input";
    default:
        return NULL;
    }
}

void synth_dir_path(int kind, int pid, int tid, char *out, int cap)
{
    int pos = 0;

    if (cap <= 0) {
        return;
    }
    if (kind == VNODE_SYS_DIR) {
        synth_sys_path(pid, tid, out, cap);
        return;
    }
    if (kind == VNODE_DEV_MADE) {
        devtree_path(pid, out, cap);
        return;
    }
    if (kind == VNODE_DEV_DIR) {
        synth_put(out, cap, &pos, "/dev");
    } else if (kind == VNODE_PTS_DIR) {
        synth_put(out, cap, &pos, "/dev/pts");
    } else if (kind == VNODE_DEV_SUBDIR && synth_dev_dir_at(pid)) {
        synth_put(out, cap, &pos, "/dev/");
        synth_put(out, cap, &pos, synth_dev_dirs[pid].name);
    } else if (kind == VNODE_PROC_IRQ_DIR) {
        synth_put(out, cap, &pos, "/proc/irq");
        if (pid >= 0) {
            synth_put(out, cap, &pos, "/");
            synth_put_uint(out, cap, &pos, (unsigned int)pid);
        }
    } else if (synth_fixed_proc_dir(kind, pid)) {
        synth_put(out, cap, &pos, synth_fixed_proc_dir(kind, pid));
    } else if (kind == VNODE_PROC_ASOUND_DIR) {
        synth_put(out, cap, &pos, "/proc/asound");
        if (pid >= 0) {
            synth_put(out, cap, &pos, "/card");
            synth_put_uint(out, cap, &pos, (unsigned int)pid);
        }
    } else if (kind == VNODE_PROC_DIR) {
        synth_put(out, cap, &pos, "/proc");
    } else if (kind == VNODE_PROC_NET_DIR) {
        synth_put(out, cap, &pos, "/proc/net");
    } else if (kind == VNODE_PROC_NET_STAT_DIR) {
        synth_put(out, cap, &pos, "/proc/net/stat");
    } else if (kind == VNODE_PROC_SYSVIPC_DIR) {
        synth_put(out, cap, &pos, "/proc/sysvipc");
    } else if (kind == VNODE_PROC_SYS_DIR) {
        synth_put_sys(out, cap, &pos, pid);
    } else if (kind == VNODE_PROC_PID) {
        synth_put_proc(out, cap, &pos, pid, tid);
    } else if (kind == VNODE_PROC_FD_DIR) {
        synth_put_proc(out, cap, &pos, pid, tid);
        synth_put(out, cap, &pos, "/fd");
    } else if (kind == VNODE_PROC_NS_DIR) {
        synth_put_proc(out, cap, &pos, pid, tid);
        synth_put(out, cap, &pos, "/ns");
    } else if (kind == VNODE_PROC_FDINFO_DIR) {
        synth_put_proc(out, cap, &pos, pid, tid);
        synth_put(out, cap, &pos, "/fdinfo");
    } else if (kind == VNODE_PROC_TASK_DIR) {
        synth_put(out, cap, &pos, "/proc/");
        synth_put_uint(out, cap, &pos, (unsigned int)pid);
        synth_put(out, cap, &pos, "/task");
    } else {
        synth_put(out, cap, &pos, "/");
    }
    out[pos] = '\0';
}

void synth_vpath_dir(const struct vpath *vp, char *out, int cap)
{
    int at = vp->pid;

    if (vp->kind == VNODE_SYS_DIR || vp->kind == VNODE_SYS_LINK) {
        synth_sys_path(vp->sysent, vp->syskey, out, cap);
        return;
    }
    if (vp->kind == VNODE_PROC_SYS_DIR) {
        at = vp->sysent;
    } else if (vp->kind == VNODE_DEV_SUBDIR) {
        at = vp->devdir;
    } else if (vp->kind == VNODE_DEV_MADE) {
        at = vp->syskey;
    }
    synth_dir_path(vp->kind, at, vp->tid, out, cap);
}

/* The registered files of a process (`proc_file_register`). */
static const struct proc_file_def *proc_regs[SYNTH_PROC_REGISTERED_MAX];
static int proc_reg_count;

const struct proc_file_def *synth_proc_def(int procfile)
{
    procfile -= SYNTH_PROC_REGISTERED;
    return procfile >= 0 && procfile < proc_reg_count ? proc_regs[procfile] : 0;
}

/** The kind of the registered file of a process named `name`, or 0. */
static int synth_pid_registered(struct comp name)
{
    int i;

    for (i = 0; i < proc_reg_count; i++) {
        if (comp_eq(name, proc_regs[i]->name)) {
            return SYNTH_PROC_REGISTERED + i;
        }
    }
    return 0;
}

static int synth_pid_file(struct comp name, int task);

int proc_file_register(const struct proc_file_def *def)
{
    struct comp c;

    c.s = def->name;
    c.len = (int)k_strlen(def->name);
    if (synth_pid_file(c, 0) || synth_pid_file(c, 1)) {
        return -EEXIST;
    }
    if (proc_reg_count >= SYNTH_PROC_REGISTERED_MAX) {
        return -ENOSPC;
    }
    proc_regs[proc_reg_count++] = def;
    return 0;
}

/** The kind of the /proc/<pid> file `name`, or 0; `task` is 0 in a
 * thread's directory under `task`, which alone has `children`, as on
 * Linux. A registered file is in both (`proc_file_register`). */
static int synth_pid_file(struct comp name, int task)
{
    static const struct {
        const char *name;
        int kind;
    } files[] = {{"stat", SYNTH_PROC_STAT},
                 {"cmdline", SYNTH_PROC_CMDLINE},
                 {"maps", SYNTH_PROC_MAPS},
                 {"smaps", SYNTH_PROC_SMAPS},
                 {"numa_maps", SYNTH_PROC_NUMA_MAPS},
                 {"status", SYNTH_PROC_STATUS},
                 {"statm", SYNTH_PROC_STATM},
                 {"auxv", SYNTH_PROC_AUXV},
                 {"environ", SYNTH_PROC_ENVIRON},
                 {"comm", SYNTH_PROC_COMM},
                 {"mounts", SYNTH_PROC_PIDMOUNTS},
                 {"mem", SYNTH_PROC_MEM},
                 {"oom_score_adj", SYNTH_PROC_OOM_ADJ},
                 {"limits", SYNTH_PROC_LIMITS},
                 {"mountinfo", SYNTH_PROC_MOUNTINFO},
                 {"uid_map", SYNTH_PROC_UID_MAP},
                 {"gid_map", SYNTH_PROC_GID_MAP},
                 {"setgroups", SYNTH_PROC_SETGROUPS},
                 {"syscall", SYNTH_PROC_SYSCALL},
                 {"wchan", SYNTH_PROC_WCHAN},
                 {"schedstat", SYNTH_PROC_SCHEDSTAT},
                 {"sched", SYNTH_PROC_SCHED}};
    uint32_t i;

    for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        if (comp_eq(name, files[i].name)) {
            return files[i].kind;
        }
    }
    if (task && comp_eq(name, "autogroup")) {
        return SYNTH_PROC_AUTOGROUP;
    }
    if (!task && comp_eq(name, "children")) {
        return SYNTH_PROC_CHILDREN;
    }
    return synth_pid_registered(name);
}

/* The names of /proc/<pid>/ns's links, in the order of proc/ns.h's NS_
 * kinds. */
static const char *const ns_names[] = {"user", "pid", "mnt", "net", "uts", "ipc", "cgroup"};

const char *synth_ns_name(int kind)
{
    return kind >= 0 && kind < (int)(sizeof(ns_names) / sizeof(ns_names[0])) ? ns_names[kind] : 0;
}

/** Classify /proc/<pid>/ns, `c[1]` of the `n` components from the pid, and
 * with a third component its link of that kind, which leads to no
 * directory. */
static int synth_classify_ns(const struct comp *c, int n, struct vpath *vp)
{
    int k;

    if (n == 2) {
        vp->kind = VNODE_PROC_NS_DIR;
        return vp->kind;
    }
    for (k = 0; synth_ns_name(k) && !comp_eq(c[2], synth_ns_name(k)); k++) {
    }
    if (!synth_ns_name(k)) {
        vp->kind = VNODE_ENOENT;
        return vp->kind;
    }
    vp->procfd = k;
    vp->kind = n == 3 ? VNODE_PROC_NS_LINK : VNODE_ENOTDIR;
    return vp->kind;
}

/**
 * Classify the part of a /proc path from its pid component on: `c[0]` is
 * the pid, already in `vp->pid`, and `n` counts the components from it. A
 * thread's directory under `task` is classified as the process's directory
 * with the thread's id in `vp->tid`: it has the files of /proc/<tid>, the
 * thread's own where a thread has any, and `children` in place of a `task`
 * of its own (`task` is 0 then). No thread has id 0, which is the kernel's
 * idle context. A path past a file, or past `exe`, which leads to the
 * program's file, is VNODE_ENOTDIR.
 */
static int synth_classify_pid(const struct comp *c, int n, struct vpath *vp, int task)
{
    int f = n >= 2 ? synth_pid_file(c[1], task) : 0;

    if (n == 1) {
        vp->kind = VNODE_PROC_PID;
        return vp->kind;
    }
    if (n > 2 && (f != 0 || comp_eq(c[1], "exe"))) {
        vp->kind = VNODE_ENOTDIR;
        return vp->kind;
    }
    if (n == 2 && comp_eq(c[1], "exe")) {
        vp->kind = VNODE_PROC_EXE;
        return vp->kind;
    }
    if (n == 2 && comp_eq(c[1], "cwd")) {
        vp->kind = VNODE_PROC_CWD;
        return vp->kind;
    }
    if (n == 2 && comp_eq(c[1], "root")) {
        vp->kind = VNODE_PROC_ROOT;
        return vp->kind;
    }
    if (f != 0) {
        vp->kind = VNODE_PROC_FILE;
        vp->procfile = f;
        return vp->kind;
    }
    if (comp_eq(c[1], "fd")) {
        if (n == 2) {
            vp->kind = VNODE_PROC_FD_DIR;
            return vp->kind;
        }
        if (n == 3) {
            int fd = comp_uint(c[2]);
            if (fd < 0) {
                vp->kind = VNODE_ENOENT;
                return vp->kind;
            }
            vp->procfd = fd;
            vp->kind = VNODE_PROC_FD_LINK;
            return vp->kind;
        }
    }
    if (comp_eq(c[1], "fdinfo")) {
        if (n == 2) {
            vp->kind = VNODE_PROC_FDINFO_DIR;
            return vp->kind;
        }
        vp->procfd = comp_uint(c[2]);
        vp->kind = vp->procfd < 0 ? VNODE_ENOENT : n == 3 ? VNODE_PROC_FDINFO : VNODE_ENOTDIR;
        return vp->kind;
    }
    if (comp_eq(c[1], "ns")) {
        return synth_classify_ns(c, n, vp);
    }
    if (task && comp_eq(c[1], "task")) {
        int tid;

        if (n == 2) {
            vp->kind = VNODE_PROC_TASK_DIR;
            return vp->kind;
        }
        tid = comp_uint(c[2]);
        if (tid <= 0) {
            vp->kind = VNODE_ENOENT;
            return vp->kind;
        }
        vp->tid = tid;
        return synth_classify_pid(c + 2, n - 2, vp, 0);
    }
    vp->kind = VNODE_ENOENT;
    return vp->kind;
}

/** Classify the components `c` of `n` below /proc/sys by the table. */
static int synth_classify_sys(const struct comp *c, int n, struct vpath *vp)
{
    char room[NETDEV_NAME_SIZE];
    int at = 0, i, k;

    for (k = 0; k < n; k++) {
        if (synth_sys_text(at)) {
            vp->kind = VNODE_ENOTDIR;
            return vp->kind;
        }
        for (i = 1; i < synth_sys_count() &&
                    !(sys_parent_any(i) == at && comp_eq(c[k], synth_sys_name(i, room)));
             i++) {
        }
        if (i == synth_sys_count()) {
            vp->kind = VNODE_ENOENT;
            return vp->kind;
        }
        at = i;
    }
    vp->sysent = at;
    vp->kind = synth_sys_text(at) ? VNODE_PROC_SYS_FILE : VNODE_PROC_SYS_DIR;
    return vp->kind;
}

/**
 * /dev/fd, /dev/fd/N, /dev/stdin, /dev/stdout and /dev/stderr, which Linux
 * makes links to /proc/self/fd and its first three entries: here they are
 * those nodes of the caller, classified as /proc/self/fd and its links are.
 * Returns 1 with `vp` filled for one of them, 0 for any other /dev path.
 */
static int synth_classify_dev_fd(const struct comp *c, int n, struct vpath *vp)
{
    static const char *const std[] = {"stdin", "stdout", "stderr"};
    int i;

    vp->pid = SYNTH_PID_SELF;
    if (comp_eq(c[1], "fd")) {
        if (n == 2) {
            vp->kind = VNODE_PROC_FD_DIR;
        } else {
            vp->procfd = comp_uint(c[2]);
            vp->kind = vp->procfd < 0 ? VNODE_ENOENT : n == 3 ? VNODE_PROC_FD_LINK : VNODE_ENOTDIR;
        }
        return 1;
    }
    for (i = 0; i < 3; i++) {
        if (comp_eq(c[1], std[i])) {
            vp->kind = n == 2 ? VNODE_PROC_FD_LINK : VNODE_ENOTDIR;
            vp->procfd = i;
            return 1;
        }
    }
    vp->pid = 0;
    return 0;
}

/** The kind of the file of /proc named `name` that belongs to no process,
 * or VNODE_ENOENT. */
static int synth_global_file(struct comp name)
{
    static const struct {
        const char *name;
        int kind;
    } files[] = {{"uptime", VNODE_PROC_UPTIME},
                 {"stat", VNODE_PROC_STAT_SYS},
                 {"meminfo", VNODE_PROC_MEMINFO},
                 {"cpuinfo", VNODE_PROC_CPUINFO},
                 {"loadavg", VNODE_PROC_LOADAVG},
                 {"diskstats", VNODE_PROC_DISKSTATS},
                 {"version", VNODE_PROC_VERSION},
                 {"partitions", VNODE_PROC_PARTITIONS},
                 {"vmstat", VNODE_PROC_VMSTAT},
                 {"slabinfo", VNODE_PROC_SLABINFO},
                 {"swaps", VNODE_PROC_SWAPS},
                 {"locks", VNODE_PROC_LOCKS},
                 {"interrupts", VNODE_PROC_INTERRUPTS},
                 {"console", VNODE_PROC_CONSOLE},
                 {"mounts", VNODE_PROC_MOUNTS},
                 {"audio", VNODE_PROC_AUDIO},
                 {"usb", VNODE_PROC_USB},
                 {"filesystems", VNODE_PROC_FILESYSTEMS},
                 {"devices", VNODE_PROC_DEVICES},
#ifdef RACH2_LOCKDEP
                 {"lockdep", VNODE_PROC_LOCKDEP},
                 {"lockdep_stats", VNODE_PROC_LOCKDEP_STATS},
#endif
                 {"loop", VNODE_PROC_LOOP}};
    unsigned i;

    for (i = 0; i < sizeof(files) / sizeof(files[0]); i++)
        if (comp_eq(name, files[i].name))
            return files[i].kind;
    return VNODE_ENOENT;
}

/** The value of hexadecimal digit `ch`, lowercase as sysfs writes it, or -1. */
static int hex_digit(char ch)
{
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    return ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : -1;
}

/** The key of the PCI function named `name`, 0000:BB:DD.F, or -1. */
static int sys_pci_key(struct comp name)
{
    static const char shape[] = "0000:xx:xx.x";
    int i, v[5], bus, dev;

    if (name.len != 12) {
        return -1;
    }
    for (i = 0; i < 12; i++) {
        if (shape[i] != 'x' && name.s[i] != shape[i]) {
            return -1;
        }
    }
    v[0] = hex_digit(name.s[5]);
    v[1] = hex_digit(name.s[6]);
    v[2] = hex_digit(name.s[8]);
    v[3] = hex_digit(name.s[9]);
    v[4] = hex_digit(name.s[11]);
    for (i = 0; i < 5; i++) {
        if (v[i] < 0) {
            return -1;
        }
    }
    bus = v[0] * 16 + v[1];
    dev = v[2] * 16 + v[3];
    return dev < 32 && v[4] < 8 ? bus << 8 | dev << 3 | v[4] : -1;
}

/** The key of the USB device named `name`, B-P with .P for each hub, or -1. */
static int sys_usb_key(struct comp name)
{
    int i = 0, part = 0, v = 0, key = 0, digits = 0;

    for (;; i++) {
        if (i < name.len && name.s[i] >= '0' && name.s[i] <= '9') {
            v = v * 10 + (name.s[i] - '0');
            if (++digits > 3) {
                return -1;
            }
            continue;
        }
        if (digits == 0 || v == 0 || (part == 0 && v > 4) || (part == 1 && v > 255) ||
            (part > 1 && v > 15) || part > 6) {
            return -1;
        }
        key |= part == 0 ? (v - 1) << 28 : part == 1 ? v << 20 : v << (4 * (6 - part));
        if (i == name.len) {
            return part > 0 ? key : -1;
        }
        if (name.s[i] != (part == 0 ? '-' : '.')) {
            return -1;
        }
        part++;
        v = 0;
        digits = 0;
    }
}

void synth_sys_device_name(int node, int key, char *out, int cap)
{
    static const char hex[] = "0123456789abcdef";
    int pos = 0, shift;

    if (cap <= 0) {
        return;
    }
    if (node == SYSFS_PCI_DEVICE) {
        char text[13] = "0000:00:00.0";

        text[5] = hex[(key >> 12) & 15];
        text[6] = hex[(key >> 8) & 15];
        text[8] = hex[((key >> 3) & 31) >> 4];
        text[9] = hex[(key >> 3) & 15];
        text[11] = hex[key & 7];
        synth_put(out, cap, &pos, text);
    } else {
        synth_put_uint(out, cap, &pos, ((unsigned int)(key >> 28) & 3u) + 1u);
        synth_put(out, cap, &pos, "-");
        synth_put_uint(out, cap, &pos, (unsigned int)(key >> 20) & 255u);
        for (shift = 16; shift >= 0 && ((key >> shift) & 15) != 0; shift -= 4) {
            synth_put(out, cap, &pos, ".");
            synth_put_uint(out, cap, &pos, (unsigned int)(key >> shift) & 15u);
        }
    }
    out[pos] = '\0';
}

/** The attribute files of a processor's cache, of the NUMA node
 * directories, of the clock source and of the DMI fields, as `sysfs_attr`
 * lists them, or NULL for another node. */
static const char *const *sysfs_system_attrs(int node)
{
    /* In the order of procfs.c's procfs_gen_cache. */
    static const char *const cache[] = {"coherency_line_size",
                                        "id",
                                        "level",
                                        "number_of_sets",
                                        "physical_line_partition",
                                        "shared_cpu_list",
                                        "shared_cpu_map",
                                        "size",
                                        "type",
                                        "ways_of_associativity",
                                        0};
    static const char *const node_states[] = {"has_cpu", "has_memory", "has_normal_memory",
                                              "online",  "possible",   0};
    static const char *const node0[] = {"cpulist", "cpumap", "distance", 0};
    static const char *const clocksource[] = {"available_clocksource", "current_clocksource", 0};
    static const char *const thp[] = {
        "enabled",          "defrag", "use_zero_page", "hpage_pmd_size", "shmem_enabled",
        "shrink_underused", 0};
    static const char *const khugepaged[] = {"alloc_sleep_millisecs",
                                             "defrag",
                                             "full_scans",
                                             "max_ptes_none",
                                             "max_ptes_shared",
                                             "max_ptes_swap",
                                             "pages_collapsed",
                                             "pages_to_scan",
                                             "scan_sleep_millisecs",
                                             0};
    /* In the order of dmi.h's DMI_ fields, then modalias. */
    static const char *const dmi[] = {
        "bios_vendor",         "bios_version",      "bios_date",     "bios_release",
        "ec_firmware_release", "sys_vendor",        "product_name",  "product_version",
        "product_serial",      "product_uuid",      "product_sku",   "product_family",
        "board_vendor",        "board_name",        "board_version", "board_serial",
        "board_asset_tag",     "chassis_vendor",    "chassis_type",  "chassis_version",
        "chassis_serial",      "chassis_asset_tag", "modalias",      0};

    return node == SYSFS_CPU_CACHE_INDEX  ? cache
           : node == SYSFS_NODE           ? node_states
           : node == SYSFS_NODE0          ? node0
           : node == SYSFS_CLOCKSOURCE0   ? clocksource
           : node == SYSFS_THP            ? thp
           : node == SYSFS_THP_KHUGEPAGED ? khugepaged
           : node == SYSFS_DMI_ID         ? dmi
                                          : 0;
}

const char *sysfs_attr(int node, int n)
{
    static const char *const attrs[] = {"address",      "addr_len", "broadcast", "carrier",
                                        "dev_id",       "duplex",   "flags",     "ifindex",
                                        "iflink",       "mtu",      "operstate", "speed",
                                        "tx_queue_len", "type",     "uevent",    0};
    static const char *const stats[] = {"collisions", "multicast",  "rx_bytes", "rx_dropped",
                                        "rx_errors",  "rx_packets", "tx_bytes", "tx_dropped",
                                        "tx_errors",  "tx_packets", 0};
    static const char *const rtc[] = {"date", "hctosys",   "name", "since_epoch",
                                      "time", "wakealarm", 0};
    static const char *const wakeup[] = {"wakeup", 0};
    static const char *const power[] = {"mem_sleep", "state", 0};
    static const char *const cpu[] = {"kernel_max", "offline", "online", "possible", "present", 0};
    /* In the order of procfs.c's procfs_gen_topology. */
    static const char *const topology[] = {"cluster_cpus",
                                           "cluster_cpus_list",
                                           "cluster_id",
                                           "core_cpus",
                                           "core_cpus_list",
                                           "core_id",
                                           "core_siblings",
                                           "core_siblings_list",
                                           "die_cpus",
                                           "die_cpus_list",
                                           "die_id",
                                           "package_cpus",
                                           "package_cpus_list",
                                           "physical_package_id",
                                           "thread_siblings",
                                           "thread_siblings_list",
                                           0};
    static const char *const memory[] = {"block_size_bytes", 0};
    static const char *const block[] = {"online", "phys_index", "removable", "state", 0};
    static const char *const disk[] = {
        "alignment_offset", "capability", "dev",  "ext_range", "hidden", "range",
        "removable",        "ro",         "size", "uevent",    0};
    static const char *const part[] = {
        "alignment_offset", "dev", "partition", "ro", "size", "start", "uevent", 0};
    static const char *const queue[] = {"discard_granularity",
                                        "discard_max_bytes",
                                        "hw_sector_size",
                                        "logical_block_size",
                                        "max_sectors_kb",
                                        "minimum_io_size",
                                        "nr_requests",
                                        "optimal_io_size",
                                        "physical_block_size",
                                        "read_ahead_kb",
                                        "rotational",
                                        "scheduler",
                                        "zoned",
                                        0};
    static const char *const device[] = {"model", "rev", "serial", "vendor", 0};
    static const char *const loop[] = {"autoclear", "backing_file", "dio", "offset",
                                       "partscan",  "sizelimit",    0};
    /* In the order of backlight.h's BACKLIGHT_ attributes. */
    static const char *const backlight[] = {"actual_brightness", "bl_power", "brightness",
                                            "max_brightness",    "type",     0};
    static const char *const phy[] = {"index", "name", "macaddress", "uevent", 0};
    static const char *const kernel[] = {"uevent_seqnum", 0};
    static const char *const drm[] = {"version", 0};
    /* In the order of rfkill.h's RFKILL_ATTR_ numbers. */
    static const char *const rfkill[] = {"hard",       "hard_block_reasons",
                                         "index",      "name",
                                         "persistent", "soft",
                                         "state",      "type",
                                         "uevent",     0};
    const char *const *list = node == SYSFS_WLAN_PHY       ? phy
                              : node == SYSFS_RFKILL       ? rfkill
                              : node == SYSFS_NET_IF       ? attrs
                              : node == SYSFS_NET_STATS    ? stats
                              : node == SYSFS_RTC0         ? rtc
                              : node == SYSFS_RTC_POWER    ? wakeup
                              : node == SYSFS_POWER        ? power
                              : node == SYSFS_CPU          ? cpu
                              : node == SYSFS_CPU_TOPOLOGY ? topology
                              : node == SYSFS_MEMORY       ? memory
                              : node == SYSFS_MEMORY0      ? block
                              : node == SYSFS_BLOCK_DISK   ? disk
                              : node == SYSFS_BLOCK_PART   ? part
                              : node == SYSFS_BLOCK_QUEUE  ? queue
                              : node == SYSFS_BLOCK_DEV    ? device
                              : node == SYSFS_BLOCK_LOOP   ? loop
                              : node == SYSFS_BACKLIGHT    ? backlight
                              : node == SYSFS_KERNEL       ? kernel
                              : node == SYSFS_CLASS_DRM    ? drm
                                                           : sysfs_system_attrs(node);
    int i;

    for (i = 0; list && list[i] && i < n; i++) {
    }
    return list && n >= 0 ? list[i] : 0;
}

int sysfs_attr_private(int node, int attr)
{
    return node == SYSFS_DMI_ID && (attr == DMI_PRODUCT_SERIAL || attr == DMI_PRODUCT_UUID ||
                                    attr == DMI_BOARD_SERIAL || attr == DMI_CHASSIS_SERIAL);
}

uint32_t sysfs_attr_mode(int node, int attr)
{
    return sysfs_attr_writable(node, attr) ? 0644u : sysfs_attr_private(node, attr) ? 0400u : 0444u;
}

int sysfs_attr_uevent(int node, int attr)
{
    const char *name = sysfs_attr(node, attr);
    const char *uevent = "uevent";
    int i;

    if (node == SYSFS_PCI_DEVICE || node == SYSFS_USB_DEVICE) {
        return attr == 0;
    }
    for (i = 0; name && name[i] == uevent[i] && name[i] != '\0'; i++) {
    }
    return name && name[i] == uevent[i];
}

int sysfs_attr_writable(int node, int attr)
{
    return (node == SYSFS_RTC0 && attr == 5) || (node == SYSFS_POWER && attr == 1) ||
           sysfs_attr_uevent(node, attr) ||
           (node == SYSFS_PCI_DEVICE && attr == SYSFS_PCI_CONFIG) ||
           (node == SYSFS_BACKLIGHT && (attr == BACKLIGHT_POWER || attr == BACKLIGHT_BRIGHTNESS)) ||
           (node == SYSFS_RFKILL && (attr == RFKILL_ATTR_SOFT || attr == RFKILL_ATTR_STATE)) ||
           (node == SYSFS_THP && attr != SYSFS_THP_PMD_SIZE) ||
           (node == SYSFS_THP_KHUGEPAGED && attr != SYSFS_KHP_FULL_SCANS &&
            attr != SYSFS_KHP_COLLAPSED);
}

int sysfs_file_writable(int node, int key, int attr)
{
    return node == SYSFS_REG ? sysfs_node_writable(key) : sysfs_attr_writable(node, attr);
}

const char *sysfs_pci_attr(int attr)
{
    static const char *const names[SYSFS_PCI_ATTRS] = {"uevent",           0,
                                                       "config",           "vendor",
                                                       "device",           "subsystem_vendor",
                                                       "subsystem_device", "class",
                                                       "revision",         "boot_vga",
                                                       "resource",         "resource0",
                                                       "resource1",        "resource2",
                                                       "resource3",        "resource4",
                                                       "resource5",        "resource0_wc",
                                                       "resource1_wc",     "resource2_wc",
                                                       "resource3_wc",     "resource4_wc",
                                                       "resource5_wc"};

    return attr >= 0 && attr < SYSFS_PCI_ATTRS ? names[attr] : 0;
}

/** The part of a disk node's /sys path below the disk's directory: its
 * `queue`'s, its `device`'s, a loop device's `loop`'s, or none. */
static const char *block_subdir(int node)
{
    return node == SYSFS_BLOCK_QUEUE  ? "/queue"
           : node == SYSFS_BLOCK_DEV  ? "/device"
           : node == SYSFS_BLOCK_LOOP ? "/loop"
                                      : "";
}

/** Move `*pos` past the name a writer put at `out[*pos]`, as far as `cap`
 * bytes leave room for a NUL. */
static void synth_skip_name(const char *out, int cap, int *pos)
{
    while (*pos < cap - 1 && out[*pos] != '\0') {
        (*pos)++;
    }
}

/** Append the /sys path of the disk node `node` with `key` to `out` at
 * `*pos`, as `synth_put` appends: its disk's directory below /sys/block, a
 * partition's below that, and the part `block_subdir` names. */
static void synth_sys_block_path(int node, int key, char *out, int cap, int *pos)
{
    synth_put(out, cap, pos, "/sys/block/");
    sysfs_block_name(sysfs_block_whole(key), out + *pos, cap - *pos);
    synth_skip_name(out, cap, pos);
    if (node == SYSFS_BLOCK_PART) {
        synth_put(out, cap, pos, "/");
        sysfs_block_name(key, out + *pos, cap - *pos);
        synth_skip_name(out, cap, pos);
    }
    synth_put(out, cap, pos, block_subdir(node));
}

/** Append at *pos in out, of cap bytes, the path of the radio node `node`
 * with key `key`: the class of the radio switches or one switch, or the
 * class of the radios, one radio, its device or its device's driver. */
static void synth_sys_radio_path(int node, int key, char *out, int cap, int *pos)
{
    if (node == SYSFS_CLASS_RFKILL || node == SYSFS_RFKILL) {
        synth_put(out, cap, pos, "/sys/class/rfkill");
        if (node == SYSFS_RFKILL) {
            synth_put(out, cap, pos, "/rfkill");
            synth_put_uint(out, cap, pos, (unsigned)key);
        }
        return;
    }
    synth_put(out, cap, pos, "/sys/class/ieee80211");
    if (node != SYSFS_CLASS_IEEE80211) {
        synth_put(out, cap, pos, "/phy");
        synth_put_uint(out, cap, pos, (unsigned)key);
    }
    if (node >= SYSFS_WLAN_DEVICE) {
        synth_put(out, cap, pos, "/device");
    }
    if (node == SYSFS_WLAN_DRIVER) {
        synth_put(out, cap, pos, "/");
        synth_put(out, cap, pos, sysfs_wlan_driver(key) ? sysfs_wlan_driver(key) : "wireless");
    }
}

/** The path of a registered entry, of a fixed directory numbered from
 * SYSFS_KERNEL, or of a processor's caches, into `out` of `cap` bytes: 1,
 * with nothing written when `cap` is not positive, or 0 for any other
 * node. */
static int synth_sys_later_path(int node, int key, char *out, int cap)
{
    static const char *const later[] = {
        "/sys/kernel",           "/sys/kernel/debug", "/sys/class/drm",           "/sys/dev/char",
        "/sys/devices/platform", "/sys/bus/platform", "/sys/bus/platform/devices"};
    static const char *const system[] = {"/sys/devices/system/node",
                                         "/sys/devices/system/node/node0",
                                         "/sys/devices/system/clocksource",
                                         "/sys/devices/system/clocksource/clocksource0",
                                         "/sys/class/dmi",
                                         "/sys/class/dmi/id"};
    int pos = 0;

    if (cap <= 0) {
        return 1;
    }
    if (node == SYSFS_REG) {
        sysfs_node_path(key, out, cap);
        return 1;
    }
    if (node == SYSFS_CPU_CACHE || node == SYSFS_CPU_CACHE_INDEX) {
        synth_put(out, cap, &pos, "/sys/devices/system/cpu/cpu");
        synth_put_uint(out, cap, &pos,
                       (unsigned int)(node == SYSFS_CPU_CACHE_INDEX ? key >> 4 : key));
        synth_put(out, cap, &pos, "/cache");
        if (node == SYSFS_CPU_CACHE_INDEX) {
            synth_put(out, cap, &pos, "/index");
            synth_put_uint(out, cap, &pos, (unsigned int)(key & 15));
        }
    } else if (node == SYSFS_KERNEL_MM || node == SYSFS_THP || node == SYSFS_THP_KHUGEPAGED) {
        synth_put(out, cap, &pos, "/sys/kernel/mm");
        if (node != SYSFS_KERNEL_MM) {
            synth_put(out, cap, &pos, "/transparent_hugepage");
        }
        if (node == SYSFS_THP_KHUGEPAGED) {
            synth_put(out, cap, &pos, "/khugepaged");
        }
    } else if (node >= SYSFS_NODE && node <= SYSFS_DMI_ID) {
        synth_put(out, cap, &pos, system[node - SYSFS_NODE]);
    } else if (node >= SYSFS_KERNEL && node <= SYSFS_PLATFORM_LINKS) {
        synth_put(out, cap, &pos, later[node - SYSFS_KERNEL]);
    } else {
        return 0;
    }
    out[pos] = '\0';
    return 1;
}

/** Append the part of the /sys path of the device `key` of `node`,
 * SYSFS_PCI_DEVICE or SYSFS_USB_DEVICE, below /sys/devices/pci0000:00 to
 * `out` at `*pos`, as `synth_put` appends: a PCI function's name, and a USB
 * device's after its controller's function's, which Linux has it below. */
static void synth_sys_device_path(int node, int key, char *out, int cap, int *pos)
{
    int pci = node == SYSFS_USB_DEVICE ? sysfs_usb_pci_key(key) : -1;

    synth_put(out, cap, pos, "/");
    if (pci >= 0) {
        synth_sys_device_name(SYSFS_PCI_DEVICE, pci, out + *pos, cap - *pos);
        synth_skip_name(out, cap, pos);
        synth_put(out, cap, pos, "/");
    }
    synth_sys_device_name(node, key, out + *pos, cap - *pos);
}

void synth_sys_path(int node, int key, char *out, int cap)
{
    static const char *const paths[] = {"/sys",
                                        "/sys/bus",
                                        "/sys/bus/pci",
                                        "/sys/bus/usb",
                                        "/sys/bus/pci/devices",
                                        "/sys/bus/usb/devices",
                                        "/sys/devices",
                                        "/sys/devices/pci0000:00"};
    int pos = 0;

    if (synth_sys_later_path(node, key, out, cap)) {
        return;
    }
    if (SYSFS_IS_RADIO(node)) {
        synth_sys_radio_path(node, key, out, cap, &pos);
        out[pos] = '\0';
        return;
    }
    if (SYSFS_IS_BLOCK(node)) {
        synth_sys_block_path(node, key, out, cap, &pos);
        out[pos] = '\0';
        return;
    }
    if (node == SYSFS_CLASS_BACKLIGHT || node == SYSFS_BACKLIGHT) {
        synth_put(out, cap, &pos, "/sys/class/backlight");
        if (node == SYSFS_BACKLIGHT && backlight_name(key)) {
            synth_put(out, cap, &pos, "/");
            synth_put(out, cap, &pos, backlight_name(key));
        }
        out[pos] = '\0';
        return;
    }
    if (node == SYSFS_CPUN || node == SYSFS_CPU_TOPOLOGY) {
        synth_put(out, cap, &pos, "/sys/devices/system/cpu/cpu");
        synth_put_uint(out, cap, &pos, (unsigned int)key);
        synth_put(out, cap, &pos, node == SYSFS_CPU_TOPOLOGY ? "/topology" : "");
        out[pos] = '\0';
        return;
    }
    if (node >= SYSFS_SYSTEM) {
        synth_put(out, cap, &pos,
                  node == SYSFS_SYSTEM   ? "/sys/devices/system"
                  : node == SYSFS_CPU    ? "/sys/devices/system/cpu"
                  : node == SYSFS_MEMORY ? "/sys/devices/system/memory"
                                         : "/sys/devices/system/memory/memory0");
        out[pos] = '\0';
        return;
    }
    if (node >= SYSFS_BLOCK) {
        synth_put(out, cap, &pos,
                  node == SYSFS_BLOCK ? "/sys/block"
                  : node == SYSFS_DEV ? "/sys/dev"
                                      : "/sys/dev/block");
        out[pos] = '\0';
        return;
    }
    if (node >= SYSFS_CLASS && node != SYSFS_NET_IF && node != SYSFS_NET_STATS) {
        static const char *const fixed[] = {"/sys/class",
                                            "/sys/class/net",
                                            0,
                                            0,
                                            "/sys/class/rtc",
                                            "/sys/class/rtc/rtc0",
                                            "/sys/class/rtc/rtc0/device",
                                            "/sys/class/rtc/rtc0/device/power",
                                            "/sys/power"};

        synth_put(out, cap, &pos, node <= SYSFS_POWER ? fixed[node - SYSFS_CLASS] : "/sys");
        out[pos] = '\0';
        return;
    }
    if (node == SYSFS_NET_IF || node == SYSFS_NET_STATS) {
        synth_put(out, cap, &pos, "/sys/class/net/");
        sysfs_net_name(key, out + pos, cap - pos);
        synth_skip_name(out, cap, &pos);
        synth_put(out, cap, &pos, node == SYSFS_NET_STATS ? "/statistics" : "");
        out[pos] = '\0';
        return;
    }
    if (node == SYSFS_PCI_DEVICE || node == SYSFS_USB_DEVICE) {
        synth_put(out, cap, &pos, paths[SYSFS_PCI_ROOT]);
        synth_sys_device_path(node, key, out, cap, &pos);
        return;
    }
    synth_put(out, cap, &pos, node >= 0 && node <= SYSFS_PCI_ROOT ? paths[node] : "/sys");
    out[pos] = '\0';
}

/** The target of the device link `vp`, relative as Linux writes it, into
 * `out` of `cap` bytes; returns its length. */
static int synth_sys_link(const struct vpath *vp, char *out, int cap)
{
    char path[128];
    const char *up = SYSFS_IS_BLOCK(vp->sysent) ? "../.." : "../../..";
    int n = 0, i;

    synth_sys_path(vp->sysent, vp->syskey, path, (int)sizeof(path));
    if (vp->sysent == SYSFS_WLAN_PHY || vp->sysent == SYSFS_WLAN_DRIVER) {
        for (i = 0; path[i] && n < cap; ++i)
            out[n++] = path[i];
        return n;
    }
    for (i = 0; up[i] != '\0' && n < cap; i++) {
        out[n++] = up[i];
    }
    for (i = 4; path[i] != '\0' && n < cap; i++) {
        out[n++] = path[i];
    }
    return n;
}

/** The text of the /sys link `vp` into `out` of `cap` bytes: a registered
 * link's (`sysfs_link_text`), or a device's (`synth_sys_link`); its length,
 * or -ENOENT for a device or a target that is gone. */
int synth_sys_readlink(const struct vpath *vp, char *out, int cap)
{
    if (vp->sysreg) {
        return sysfs_link_text(vp->sysreg, out, cap);
    }
    if (SYSFS_KEYED(vp->sysent) && !sysfs_device_exists(vp->sysent, vp->syskey)) {
        return -ENOENT;
    }
    return synth_sys_link(vp, out, cap);
}

static int synth_classify_sysfs_fixed(const struct comp *c, int n, struct vpath *vp);

/** The file of a PCI function's directory named `name`, SYSFS_PCI_*, or -1. */
static int sys_pci_attr_of(struct comp name)
{
    int attr;

    for (attr = 0; attr < SYSFS_PCI_ATTRS; attr++) {
        if (sysfs_pci_attr(attr) && comp_eq(name, sysfs_pci_attr(attr))) {
            return attr;
        }
    }
    return -1;
}

/** A device's node, SYSFS_PCI_DEVICE or SYSFS_USB_DEVICE, at `c` of `n`
 * components below its parent `dir`: SYSFS_PCI_LINKS or SYSFS_PCI_ROOT for
 * a PCI function, and SYSFS_USB_LINKS or SYSFS_PCI_DEVICE, its controller's
 * function, for a USB device. The node is the link or directory, its
 * uevent, a PCI function's other files (`sysfs_pci_attr`), its `subsystem`,
 * a link to /sys/bus/pci, which a path goes on through, or the directory of
 * a USB device of the function's controller, which Linux has below the
 * controller, and udev's path_id reads the device's PCI path from. */
static int synth_classify_sys_device(const struct comp *c, int n, int dir, struct vpath *vp)
{
    static const struct comp bus_pci[2] = {{"bus", 3}, {"pci", 3}};
    struct comp via[SYNTH_MAXC + 1];
    int pci = dir == SYSFS_PCI_LINKS || dir == SYSFS_PCI_ROOT;
    int key = pci ? sys_pci_key(c[0]) : sys_usb_key(c[0]);
    int i;

    if (key < 0) {
        vp->kind = VNODE_ENOENT;
        return vp->kind;
    }
    vp->sysent = pci ? SYSFS_PCI_DEVICE : SYSFS_USB_DEVICE;
    vp->syskey = key;
    if (n == 1) {
        vp->kind =
            dir == SYSFS_PCI_LINKS || dir == SYSFS_USB_LINKS ? VNODE_SYS_LINK : VNODE_SYS_DIR;
    } else if (pci && sys_pci_attr_of(c[1]) >= 0) {
        vp->procfile = sys_pci_attr_of(c[1]);
        vp->kind = n == 2 ? VNODE_SYS_FILE : VNODE_ENOTDIR;
    } else if (!pci && comp_eq(c[1], "uevent")) {
        vp->procfile = 0;
        vp->kind = n == 2 ? VNODE_SYS_FILE : VNODE_ENOTDIR;
    } else if (pci && comp_eq(c[1], "subsystem")) {
        via[0] = bus_pci[0];
        via[1] = bus_pci[1];
        for (i = 2; i < n; i++) {
            via[i] = c[i];
        }
        vp->syskey = 0;
        synth_classify_sysfs_fixed(via, n, vp);
        if (n == 2) {
            vp->kind = VNODE_SYS_LINK;
        }
    } else if (pci && sys_usb_key(c[1]) >= 0 && sysfs_usb_pci_key(sys_usb_key(c[1])) == key) {
        return synth_classify_sys_device(c + 1, n - 1, SYSFS_PCI_DEVICE, vp);
    } else {
        vp->kind = VNODE_ENOENT;
    }
    return vp->kind;
}

/** The attribute of `node` named `name`, by its place in the list, or -1. */
static int sys_net_attr_of(int node, struct comp name)
{
    int i;

    for (i = 0; sysfs_attr(node, i); i++) {
        if (comp_eq(name, sysfs_attr(node, i))) {
            return i;
        }
    }
    return -1;
}

/** Classify a radio's directory and its device and driver links. */
static int synth_classify_phy(const struct comp *c, int n, int phy, struct vpath *vp)
{
    int attr;
    const char *driver = sysfs_wlan_driver(phy);

    vp->syskey = phy;
    vp->sysent = SYSFS_WLAN_PHY;
    vp->kind = VNODE_SYS_DIR;
    if (!n)
        return vp->kind;
    if (comp_eq(c[0], "device")) {
        vp->sysent = SYSFS_WLAN_DEVICE;
        if (n == 1)
            return vp->kind;
        if (comp_eq(c[1], "driver") || (driver && comp_eq(c[1], driver))) {
            vp->sysent = SYSFS_WLAN_DRIVER;
            vp->kind =
                n == 2 ? (comp_eq(c[1], "driver") ? VNODE_SYS_LINK : VNODE_SYS_DIR) : VNODE_ENOENT;
            return vp->kind;
        }
    } else if ((attr = sys_net_attr_of(SYSFS_WLAN_PHY, c[0])) >= 0) {
        vp->procfile = attr;
        vp->kind = n == 1 ? VNODE_SYS_FILE : VNODE_ENOTDIR;
        return vp->kind;
    }
    vp->kind = VNODE_ENOENT;
    return vp->kind;
}

/**
 * The node at `c` of `n` components below /sys/class/net: an interface's
 * directory by its name, an attribute file or its statistics directory and
 * theirs, or its `device`, the link to its card, and that card's uevent
 * and config through the link. What is below the name is found by the index the
 * name gave, which no later interface has.
 */
static int synth_classify_sys_net(const struct comp *c, int n, struct vpath *vp)
{
    int index = sysfs_net_index(c[0].s, c[0].len);
    int node = SYSFS_NET_IF, at = 1, phy;

    vp->kind = VNODE_ENOENT;
    if (index < 0) {
        return vp->kind;
    }
    vp->sysent = SYSFS_NET_IF;
    vp->syskey = index;
    if (n >= 2 && (comp_eq(c[1], "phy80211") || comp_eq(c[1], "device")) &&
        (phy = sysfs_net_wiphy(index)) >= 0) {
        if (comp_eq(c[1], "device"))
            return synth_classify_phy(c + 1, n - 1, phy, vp);
        synth_classify_phy(c + 2, n - 2, phy, vp);
        if (n == 2)
            vp->kind = VNODE_SYS_LINK;
        return vp->kind;
    }
    if (n >= 2 && comp_eq(c[1], "device")) {
        vp->sysent = SYSFS_PCI_DEVICE;
        vp->syskey = sysfs_net_pci_key(index);
        if (vp->syskey < 0) {
            vp->kind = VNODE_ENOENT;
        } else if (n == 2) {
            vp->kind = VNODE_SYS_LINK;
        } else if (comp_eq(c[2], "uevent") || comp_eq(c[2], "config")) {
            vp->procfile = comp_eq(c[2], "config") ? SYSFS_PCI_CONFIG : 0;
            vp->kind = n == 3 ? VNODE_SYS_FILE : VNODE_ENOTDIR;
        }
        return vp->kind;
    }
    if (n >= 2 && comp_eq(c[1], "statistics")) {
        node = SYSFS_NET_STATS;
        vp->sysent = node;
        at = 2;
    }
    if (n == at) {
        vp->kind = VNODE_SYS_DIR;
    } else if (n == at + 1 && sys_net_attr_of(node, c[at]) >= 0) {
        vp->kind = VNODE_SYS_FILE;
        vp->procfile = sys_net_attr_of(node, c[at]);
    } else if (n > at + 1 && sys_net_attr_of(node, c[at]) >= 0) {
        vp->kind = VNODE_ENOTDIR;
    }
    return vp->kind;
}

/** The processor number a component `cpuN` names, N written without a
 * leading zero, or -1; whether that processor is started is for the caller
 * to ask, as for every keyed directory. */
static int sys_cpu_of(struct comp c)
{
    struct comp digits;

    if (c.len < 4 || c.s[0] != 'c' || c.s[1] != 'p' || c.s[2] != 'u' ||
        (c.s[3] == '0' && c.len > 4)) {
        return -1;
    }
    digits.s = c.s + 3;
    digits.len = c.len - 3;
    return comp_uint(digits);
}

/** The M of a cache's directory `indexM`, 0 to 15 with no leading zero,
 * or -1; whether the processor has that cache is for the caller to ask. */
static int sys_index_of(struct comp c)
{
    struct comp digits;
    int m;

    if (c.len < 6 || c.len > 7 ||
        !(c.s[0] == 'i' && c.s[1] == 'n' && c.s[2] == 'd' && c.s[3] == 'e' && c.s[4] == 'x') ||
        (c.s[5] == '0' && c.len > 6)) {
        return -1;
    }
    digits.s = c.s + 5;
    digits.len = c.len - 5;
    m = comp_uint(digits);
    return m > 15 ? -1 : m;
}

/**
 * The node at `c` of `n` components below the fixed directory `node`, the
 * clock's class, the DMI class, the sleep states' directory or
 * /sys/devices/system: the directories under it by their names, as `chain`
 * gives them, a processor's by its number and its caches' by theirs, and
 * at the end an attribute file of the last.
 */
static int synth_classify_sys_fixed(const struct comp *c, int n, int node, struct vpath *vp)
{
    static const struct {
        int parent;
        const char *name;
        int child;
    } chain[] = {{SYSFS_CLASS_RTC, "rtc0", SYSFS_RTC0},
                 {SYSFS_RTC0, "device", SYSFS_RTC_DEVICE},
                 {SYSFS_RTC_DEVICE, "power", SYSFS_RTC_POWER},
                 {SYSFS_SYSTEM, "cpu", SYSFS_CPU},
                 {SYSFS_SYSTEM, "memory", SYSFS_MEMORY},
                 {SYSFS_MEMORY, "memory0", SYSFS_MEMORY0},
                 {SYSFS_CPUN, "topology", SYSFS_CPU_TOPOLOGY},
                 {SYSFS_CPUN, "cache", SYSFS_CPU_CACHE},
                 {SYSFS_SYSTEM, "node", SYSFS_NODE},
                 {SYSFS_NODE, "node0", SYSFS_NODE0},
                 {SYSFS_SYSTEM, "clocksource", SYSFS_CLOCKSOURCE},
                 {SYSFS_CLOCKSOURCE, "clocksource0", SYSFS_CLOCKSOURCE0},
                 {SYSFS_CLASS_DMI, "id", SYSFS_DMI_ID}};
    int i, at = 0, cpu;

    while (at < n) {
        if (node == SYSFS_CPU && (cpu = sys_cpu_of(c[at])) >= 0) {
            node = SYSFS_CPUN;
            vp->syskey = cpu;
            at++;
            continue;
        }
        if (node == SYSFS_CPU_CACHE && (cpu = sys_index_of(c[at])) >= 0) {
            node = SYSFS_CPU_CACHE_INDEX;
            vp->syskey = vp->syskey << 4 | cpu;
            at++;
            continue;
        }
        for (i = 0; i < (int)(sizeof(chain) / sizeof(chain[0])); i++) {
            if (chain[i].parent == node && comp_eq(c[at], chain[i].name)) {
                break;
            }
        }
        if (i == (int)(sizeof(chain) / sizeof(chain[0]))) {
            break;
        }
        node = chain[i].child;
        at++;
    }
    vp->sysent = node;
    if (at == n) {
        vp->kind = VNODE_SYS_DIR;
    } else if (sys_net_attr_of(node, c[at]) >= 0) {
        vp->kind = at + 1 == n ? VNODE_SYS_FILE : VNODE_ENOTDIR;
        vp->procfile = sys_net_attr_of(node, c[at]);
    } else {
        vp->kind = VNODE_ENOENT;
    }
    return vp->kind;
}

/** The directory `node` of the disk node `key`, or with one more
 * component its attribute file of that name. */
static int synth_classify_sys_attr(const struct comp *c, int n, int node, int key, struct vpath *vp)
{
    int attr = n >= 1 ? sys_net_attr_of(node, c[0]) : -1;

    vp->sysent = node;
    vp->syskey = key;
    if (n == 0) {
        vp->kind = VNODE_SYS_DIR;
    } else {
        vp->kind = attr < 0 ? VNODE_ENOENT : n == 1 ? VNODE_SYS_FILE : VNODE_ENOTDIR;
        vp->procfile = attr;
    }
    return vp->kind;
}

/** Classify the components `c` of `n` in the directory of the disk node
 * `key`: a partition's attributes, or a whole disk's, its `queue` and
 * `device`, a loop device's `loop`, and its partitions' directories. */
static int synth_classify_block_dir(const struct comp *c, int n, int key, struct vpath *vp)
{
    int part;

    if (sysfs_block_whole(key) != key) {
        return synth_classify_sys_attr(c, n, SYSFS_BLOCK_PART, key, vp);
    }
    if (n >= 1 && comp_eq(c[0], "loop") && sysfs_block_loop(key) >= 0) {
        return synth_classify_sys_attr(c + 1, n - 1, SYSFS_BLOCK_LOOP, key, vp);
    }
    if (n >= 1 && (comp_eq(c[0], "queue") || comp_eq(c[0], "device"))) {
        return synth_classify_sys_attr(
            c + 1, n - 1, comp_eq(c[0], "queue") ? SYSFS_BLOCK_QUEUE : SYSFS_BLOCK_DEV, key, vp);
    }
    if (n >= 1 && (part = sysfs_block_find(c[0].s, c[0].len, key)) >= 0) {
        return synth_classify_sys_attr(c + 1, n - 1, SYSFS_BLOCK_PART, part, vp);
    }
    return synth_classify_sys_attr(c, n, SYSFS_BLOCK_DISK, key, vp);
}

/** Classify the components `c` of `n`, at least one, below a directory that has
 * an entry for each disk: by its name in /sys/block, or with `dev` by its
 * MAJOR:MINOR in /sys/dev/block. A key is one disk number's node for good, so
 * the name and what is below it are of one directory, though the disk of that
 * number may go meanwhile. */
static int synth_classify_sys_disk(const struct comp *c, int n, int dev, struct vpath *vp)
{
    int key = dev ? sysfs_block_devno(c[0].s, c[0].len) : sysfs_block_find(c[0].s, c[0].len, -1);

    if (key < 0) {
        vp->kind = VNODE_ENOENT;
        return vp->kind;
    }
    if (dev && n == 1) {
        vp->sysent = sysfs_block_whole(key) == key ? SYSFS_BLOCK_DISK : SYSFS_BLOCK_PART;
        vp->syskey = key;
        vp->kind = VNODE_SYS_LINK;
        return vp->kind;
    }
    return synth_classify_block_dir(c + 1, n - 1, key, vp);
}

/** Classify the components `c` of `n` below /sys/block, a directory for
 * each disk, or below /sys/dev with `dev`, whose `block` has a link named
 * MAJOR:MINOR for each disk node, which leads to its directory. */
static int synth_classify_sys_block(const struct comp *c, int n, int dev, struct vpath *vp)
{
    vp->kind = VNODE_SYS_DIR;
    if (dev && n >= 1 && comp_eq(c[0], "char")) {
        vp->sysent = SYSFS_DEV_CHAR;
        vp->kind = n == 1 ? VNODE_SYS_DIR : VNODE_ENOENT;
        return vp->kind;
    }
    if (dev && (n == 0 || !comp_eq(c[0], "block"))) {
        vp->sysent = SYSFS_DEV;
        vp->kind = n == 0 ? VNODE_SYS_DIR : VNODE_ENOENT;
        return vp->kind;
    }
    c += dev;
    n -= dev;
    if (n == 0) {
        vp->sysent = dev ? SYSFS_DEV_BLOCK : SYSFS_BLOCK;
        return vp->kind;
    }
    return synth_classify_sys_disk(c, n, dev, vp);
}

/** Classify the components `c` of `n` in the directory of radio switch
 * `index`: its attributes, and `device`, the link to its radio, through
 * which the radio's directory is reached as /sys/class/ieee80211 has it. A
 * switch of no radio is its own device, since wpa_supplicant gives up on
 * /dev/rfkill when realpath fails on any Wi-Fi switch's `device`. */
static int synth_classify_rfkill(const struct comp *c, int n, int index, struct vpath *vp)
{
    int phy = rfkill_phy(index);

    if (n >= 1 && comp_eq(c[0], "device")) {
        if (phy >= 0)
            synth_classify_phy(c + 1, n - 1, phy, vp);
        else
            synth_classify_rfkill(c + 1, n - 1, index, vp);
        if (n == 1)
            vp->kind = VNODE_SYS_LINK;
        return vp->kind;
    }
    return synth_classify_sys_attr(c, n, SYSFS_RFKILL, index, vp);
}

/** The number N of a radio's name `phyN` in c, N of one to three digits
 * with no leading zero, or -1 for any other name. */
static int phy_number(struct comp c)
{
    int phy = 0, i;

    if (c.len < 4 || c.len > 6 || c.s[0] != 'p' || c.s[1] != 'h' || c.s[2] != 'y' ||
        (c.len > 4 && c.s[3] == '0')) {
        return -1;
    }
    for (i = 3; i < c.len; ++i) {
        if (c.s[i] < '0' || c.s[i] > '9') {
            return -1;
        }
        phy = phy * 10 + c.s[i] - '0';
    }
    return phy;
}

/** Classify the components `c` of `n` below /sys/class: the network
 * interfaces' class, the radios', the radio switches', the clock's and the
 * backlights'. */
static int synth_classify_sys_class(const struct comp *c, int n, struct vpath *vp)
{
    vp->kind = VNODE_SYS_DIR;
    if (n == 0) {
        vp->sysent = SYSFS_CLASS;
    } else if (comp_eq(c[0], "net") && n == 1) {
        vp->sysent = SYSFS_CLASS_NET;
    } else if (comp_eq(c[0], "net")) {
        return synth_classify_sys_net(c + 1, n - 1, vp);
    } else if (comp_eq(c[0], "ieee80211") && n == 1) {
        vp->sysent = SYSFS_CLASS_IEEE80211;
    } else if (comp_eq(c[0], "ieee80211") && phy_number(c[1]) >= 0) {
        return synth_classify_phy(c + 2, n - 2, phy_number(c[1]), vp);
    } else if (comp_eq(c[0], "rfkill") && n == 1) {
        vp->sysent = SYSFS_CLASS_RFKILL;
    } else if (comp_eq(c[0], "rfkill") && rfkill_lookup(c[1].s, c[1].len) >= 0) {
        return synth_classify_rfkill(c + 2, n - 2, rfkill_lookup(c[1].s, c[1].len), vp);
    } else if (comp_eq(c[0], "rtc")) {
        return synth_classify_sys_fixed(c + 1, n - 1, SYSFS_CLASS_RTC, vp);
    } else if (comp_eq(c[0], "dmi")) {
        return synth_classify_sys_fixed(c + 1, n - 1, SYSFS_CLASS_DMI, vp);
    } else if (comp_eq(c[0], "drm")) {
        return synth_classify_sys_attr(c + 1, n - 1, SYSFS_CLASS_DRM, 0, vp);
    } else if (comp_eq(c[0], "backlight") && n == 1) {
        vp->sysent = SYSFS_CLASS_BACKLIGHT;
    } else if (comp_eq(c[0], "backlight") && backlight_find(c[1].s, c[1].len) >= 0) {
        return synth_classify_sys_attr(c + 2, n - 2, SYSFS_BACKLIGHT,
                                       backlight_find(c[1].s, c[1].len), vp);
    } else {
        vp->kind = VNODE_ENOENT;
    }
    return vp->kind;
}

/** Classify the components `c` of `n` below /sys/kernel/mm: its
 * `transparent_hugepage` with its attributes, and that directory's
 * `khugepaged` with its own; any other name is VNODE_ENOENT. */
static int synth_classify_sys_mm(const struct comp *c, int n, struct vpath *vp)
{
    if (n >= 2 && comp_eq(c[0], "transparent_hugepage") && comp_eq(c[1], "khugepaged")) {
        return synth_classify_sys_attr(c + 2, n - 2, SYSFS_THP_KHUGEPAGED, 0, vp);
    }
    if (n >= 1 && comp_eq(c[0], "transparent_hugepage")) {
        return synth_classify_sys_attr(c + 1, n - 1, SYSFS_THP, 0, vp);
    }
    vp->sysent = SYSFS_KERNEL_MM;
    vp->kind = n == 0 ? VNODE_SYS_DIR : VNODE_ENOENT;
    return vp->kind;
}

/**
 * Classify the components `c` of `n`, at least one, below /sys among the
 * fixed directories numbered from SYSFS_KERNEL, which hold drivers'
 * entries: /sys/bus/platform and its `devices`, /sys/kernel with its
 * `debug`, `mm/transparent_hugepage` with its attributes and its
 * `khugepaged` with its own, and
 * /sys/devices/platform. The kind, with any
 * other name below them VNODE_ENOENT, or -1 for a path outside them.
 */
static int synth_classify_sys_later(const struct comp *c, int n, struct vpath *vp)
{
    vp->kind = VNODE_SYS_DIR;
    if (n >= 2 && comp_eq(c[0], "bus") && comp_eq(c[1], "platform")) {
        vp->sysent = n == 2 ? SYSFS_BUS_PLATFORM : SYSFS_PLATFORM_LINKS;
        if (n > 3 || (n == 3 && !comp_eq(c[2], "devices"))) {
            vp->kind = VNODE_ENOENT;
        }
    } else if (n >= 2 && comp_eq(c[0], "kernel") && comp_eq(c[1], "debug")) {
        vp->sysent = SYSFS_KERNEL_DEBUG;
        vp->kind = n == 2 ? VNODE_SYS_DIR : VNODE_ENOENT;
    } else if (n >= 2 && comp_eq(c[0], "kernel") && comp_eq(c[1], "mm")) {
        return synth_classify_sys_mm(c + 2, n - 2, vp);
    } else if (comp_eq(c[0], "kernel")) {
        return synth_classify_sys_attr(c + 1, n - 1, SYSFS_KERNEL, 0, vp);
    } else if (n >= 2 && comp_eq(c[0], "devices") && comp_eq(c[1], "platform")) {
        vp->sysent = SYSFS_PLATFORM;
        vp->kind = n == 2 ? VNODE_SYS_DIR : VNODE_ENOENT;
    } else {
        return -1;
    }
    return vp->kind;
}

/**
 * Classify the components `c` of `n` below /sys among the fixed nodes: the
 * fixed directories by their names, a device by its name below a bus's
 * `devices`, a PCI function below /sys/devices/pci0000:00 and a USB device
 * below its controller's function, and the rest through the classifiers of
 * /sys/block and /sys/dev, /sys/class, /sys/power and /sys/devices/system.
 * A name the fixed nodes do not have is VNODE_ENOENT, which
 * `synth_classify_sys_at` then looks for among the entries drivers added.
 */
static int synth_classify_sysfs_fixed(const struct comp *c, int n, struct vpath *vp)
{
    int at;

    vp->kind = VNODE_SYS_DIR;
    if (n == 0) {
        vp->sysent = SYSFS_ROOT;
        return vp->kind;
    }
    if (comp_eq(c[0], "bus") && n == 1) {
        vp->sysent = SYSFS_BUS;
    } else if (synth_classify_sys_later(c, n, vp) >= 0) {
        return vp->kind;
    } else if (comp_eq(c[0], "bus") && (comp_eq(c[1], "pci") || comp_eq(c[1], "usb"))) {
        at = comp_eq(c[1], "pci") ? SYSFS_BUS_PCI : SYSFS_BUS_USB;
        if (n == 2) {
            vp->sysent = at;
        } else if (!comp_eq(c[2], "devices")) {
            vp->kind = VNODE_ENOENT;
        } else if (n == 3) {
            vp->sysent = at + 2;
        } else {
            return synth_classify_sys_device(c + 3, n - 3, at + 2, vp);
        }
    } else if (comp_eq(c[0], "block") || comp_eq(c[0], "dev")) {
        return synth_classify_sys_block(c + 1, n - 1, comp_eq(c[0], "dev"), vp);
    } else if (comp_eq(c[0], "class")) {
        return synth_classify_sys_class(c + 1, n - 1, vp);
    } else if (comp_eq(c[0], "power")) {
        return synth_classify_sys_fixed(c + 1, n - 1, SYSFS_POWER, vp);
    } else if (comp_eq(c[0], "devices") && n == 1) {
        vp->sysent = SYSFS_DEVICES;
    } else if (comp_eq(c[0], "devices") && comp_eq(c[1], "system")) {
        return synth_classify_sys_fixed(c + 2, n - 2, SYSFS_SYSTEM, vp);
    } else if (comp_eq(c[0], "devices") && comp_eq(c[1], "pci0000:00")) {
        if (n == 2) {
            vp->sysent = SYSFS_PCI_ROOT;
        } else {
            return synth_classify_sys_device(c + 2, n - 2, SYSFS_PCI_ROOT, vp);
        }
    } else {
        vp->kind = VNODE_ENOENT;
    }
    return vp->kind;
}

static int synth_classify_sys_at(const struct comp *c, int n, struct vpath *vp, int hops);

/** Clear the /sys coordinates of `vp` before a registered entry fills them. */
static void synth_sys_clear(struct vpath *vp)
{
    vp->sysent = 0;
    vp->syskey = 0;
    vp->procfile = 0;
    vp->sysreg = 0;
}

static int synth_sys_reg_walk(int h, const struct comp *c, int n, struct vpath *vp, int hops);

/**
 * Classify the components `c` of `n` below the directory `target`, a
 * registered one or an anchor, which a link led to. Below an anchor a new
 * path is made, the fixed directory's and the components after it, and
 * classified whole, which costs one of the SYNTH_SYS_HOPS.
 */
static int synth_sys_reg_enter(int target, const struct comp *c, int n, struct vpath *vp, int hops)
{
    char path[192];
    struct comp parts[SYNTH_MAXC + 1];
    int node, key, pos, i, count;

    if (sysfs_node_kind(target) == SYSFS_NODE_DIR) {
        return synth_sys_reg_walk(target, c, n, vp, hops);
    }
    sysfs_node_anchor(target, &node, &key);
    if (node < 0) {
        vp->kind = VNODE_ENOENT;
        return vp->kind;
    }
    if (n == 0) {
        vp->sysent = node;
        vp->syskey = key;
        vp->kind = VNODE_SYS_DIR;
        return vp->kind;
    }
    if (hops >= SYNTH_SYS_HOPS) {
        vp->kind = VNODE_ENOENT;
        return vp->kind;
    }
    synth_sys_path(node, key, path, (int)sizeof(path));
    for (pos = 0; path[pos] != '\0'; pos++) {
    }
    for (i = 0; i < n; i++) {
        int k;

        if (pos + 1 + c[i].len >= (int)sizeof(path)) {
            vp->kind = VNODE_ENOENT;
            return vp->kind;
        }
        path[pos++] = '/';
        for (k = 0; k < c[i].len; k++) {
            path[pos++] = c[i].s[k];
        }
    }
    path[pos] = '\0';
    count = synth_split(path, parts, SYNTH_MAXC + 1);
    return synth_classify_sys_at(parts + 1, count - 1, vp, hops + 1);
}

/**
 * Classify the components `c` of `n` below the registered entry `h`, which
 * the path reached by name: an attribute is a file, with `h` its key, and a
 * path past it VNODE_ENOTDIR; a directory is a directory, and the path goes
 * on among its entries; a link is classified as what it leads to, and a
 * path that ends on it as VNODE_SYS_LINK with the link in `sysreg`. Each
 * link the path goes through is counted in `links`.
 */
static int synth_sys_reg_walk(int h, const struct comp *c, int n, struct vpath *vp, int hops)
{
    int kind, child;

    for (;;) {
        kind = sysfs_node_kind(h);
        synth_sys_clear(vp);
        if (kind == SYSFS_NODE_ATTR) {
            vp->sysent = SYSFS_REG;
            vp->syskey = h;
            vp->kind = n == 0 ? VNODE_SYS_FILE : VNODE_ENOTDIR;
            return vp->kind;
        }
        if (kind == SYSFS_NODE_LINK) {
            vp->links += n > 0;
            synth_sys_reg_enter(sysfs_node_target(h), c, n, vp, hops);
            if (n == 0 && vp->kind == VNODE_SYS_DIR) {
                vp->kind = VNODE_SYS_LINK;
                vp->sysreg = h;
            }
            return vp->kind;
        }
        if (kind != SYSFS_NODE_DIR) {
            vp->kind = VNODE_ENOENT;
            return vp->kind;
        }
        if (n == 0) {
            vp->sysent = SYSFS_REG;
            vp->syskey = h;
            vp->kind = VNODE_SYS_DIR;
            return vp->kind;
        }
        child = sysfs_node_child(h, c[0].s, c[0].len);
        if (child <= 0) {
            vp->kind = VNODE_ENOENT;
            return vp->kind;
        }
        h = child;
        c++;
        n--;
    }
}

/**
 * Classify the components `c` of `n` below /sys: among the fixed nodes
 * first, and for a name they do not have, among the entries drivers added
 * (sysfs.h) below the deepest fixed directory the path reaches. `hops`
 * counts the links already gone through to a fixed directory.
 */
static int synth_classify_sys_at(const struct comp *c, int n, struct vpath *vp, int hops)
{
    struct vpath prefix;
    int k, anchor, h;

    prefix.kind = VNODE_ENOENT; /* read only after the loop has set it */
    if (synth_classify_sysfs_fixed(c, n, vp) != VNODE_ENOENT) {
        return vp->kind;
    }
    for (k = n - 1; k >= 0; k--) {
        prefix = *vp;
        synth_sys_clear(&prefix);
        if (synth_classify_sysfs_fixed(c, k, &prefix) != VNODE_ENOENT) {
            break;
        }
    }
    vp->kind = VNODE_ENOENT;
    if (k < 0 || (prefix.kind != VNODE_SYS_DIR && prefix.kind != VNODE_SYS_LINK)) {
        return vp->kind;
    }
    anchor = sysfs_anchor_find(prefix.sysent, prefix.syskey);
    h = anchor > 0 ? sysfs_node_child(anchor, c[k].s, c[k].len) : 0;
    if (h <= 0) {
        return vp->kind;
    }
    return synth_sys_reg_walk(h, c + k + 1, n - k - 1, vp, hops);
}

/** Classify the components `c` of `n` below /sys, as `synth_classify_sys_at`
 * does. */
static int synth_classify_sysfs(const struct comp *c, int n, struct vpath *vp)
{
    return synth_classify_sys_at(c, n, vp, 0);
}

/** Classify the components `c` of `n` below /proc/net/stat: the directory
 * and its two files. */
static int synth_classify_net_stat(const struct comp *c, int n, struct vpath *vp)
{
    if (n == 0) {
        vp->kind = VNODE_PROC_NET_STAT_DIR;
    } else if (comp_eq(c[0], "rt_cache") || comp_eq(c[0], "arp_cache")) {
        vp->kind = n == 1 ? VNODE_PROC_NET_FILE : VNODE_ENOTDIR;
        vp->procfile = comp_eq(c[0], "rt_cache") ? SYNTH_PROC_NETSTAT_RT : SYNTH_PROC_NETSTAT_ARP;
    } else {
        vp->kind = VNODE_ENOENT;
    }
    return vp->kind;
}

/** Classify the components `c` of `n` below /proc/net: the directory, its
 * files, and its `stat` directory. */
static int synth_classify_net(const struct comp *c, int n, struct vpath *vp)
{
    static const struct {
        const char *name;
        int kind;
    } files[] = {{"dev", VNODE_PROC_NET_DEV},
                 {"route", VNODE_PROC_NET_ROUTE},
                 {"arp", VNODE_PROC_NET_ARP},
                 {"tcp", VNODE_PROC_NET_TCP}};
    int f = 0;
    unsigned i;

    if (n == 0) {
        vp->kind = VNODE_PROC_NET_DIR;
        return vp->kind;
    }
    if (comp_eq(c[0], "stat")) {
        return synth_classify_net_stat(c + 1, n - 1, vp);
    }
    while (synth_net_file(f) && !comp_eq(c[0], synth_net_name(synth_net_file(f)))) {
        f++;
    }
    vp->kind = VNODE_ENOENT;
    if (synth_net_file(f)) {
        vp->kind = VNODE_PROC_NET_FILE;
        vp->procfile = synth_net_file(f);
    }
    for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        if (comp_eq(c[0], files[i].name)) {
            vp->kind = files[i].kind;
        }
    }
    if (n > 1 && vp->kind != VNODE_ENOENT) {
        vp->kind = VNODE_ENOTDIR;
    }
    return vp->kind;
}

/** The number K of the component `c`, "cardK", as Linux's card%i names
 * it, or -1 for another name. */
static int synth_asound_card(struct comp c)
{
    int i, k = 0;

    if (c.len < 5 || c.len > 6 || c.s[0] != 'c' || c.s[1] != 'a' || c.s[2] != 'r' ||
        c.s[3] != 'd' || (c.len == 6 && c.s[4] == '0')) {
        return -1;
    }
    for (i = 4; i < c.len; i++) {
        if (c.s[i] < '0' || c.s[i] > '9') {
            return -1;
        }
        k = k * 10 + c.s[i] - '0';
    }
    return k;
}

/** Classify the components `c` of `n` below /proc/asound: the directory,
 * its cards, and each card's directory, pid K, with its files, pid the
 * file's number (audio/asound.h). */
static int synth_classify_asound(const struct comp *c, int n, struct vpath *vp)
{
    int card;

    vp->procfile = SYNTH_PROC_ASOUND;
    if (n == 0) {
        vp->kind = VNODE_PROC_ASOUND_DIR;
        vp->pid = -1;
        return vp->kind;
    }
    if (comp_eq(c[0], "cards")) {
        vp->kind = n == 1 ? VNODE_PROC_ASOUND : VNODE_ENOTDIR;
        vp->pid = ASOUND_CARDS;
        return vp->kind;
    }
    card = synth_asound_card(c[0]);
    if (card < 0 || card >= asound_card_count()) {
        vp->kind = VNODE_ENOENT;
    } else if (n == 1) {
        vp->kind = VNODE_PROC_ASOUND_DIR;
        vp->pid = card;
    } else {
        vp->pid = asound_lookup(card, c[1].s, c[1].len);
        vp->kind = vp->pid < 0 ? VNODE_ENOENT : n == 2 ? VNODE_PROC_ASOUND : VNODE_ENOTDIR;
    }
    return vp->kind;
}

/** Classify the components `c` of `n` below /proc/bus: the directory, its
 * input, and input's `devices` and `handlers` (evdev.h). */
static int synth_classify_bus(const struct comp *c, int n, struct vpath *vp)
{
    vp->procfile = SYNTH_PROC_BUS_INPUT;
    vp->pid = n == 0 ? -1 : 0;
    if (n == 0 || (n == 1 && comp_eq(c[0], "input"))) {
        vp->kind = VNODE_PROC_BUS_DIR;
    } else if (!comp_eq(c[0], "input")) {
        vp->kind = VNODE_ENOENT;
    } else {
        vp->pid = comp_eq(c[1], "devices")    ? EVDEV_PROC_DEVICES
                  : comp_eq(c[1], "handlers") ? EVDEV_PROC_HANDLERS
                                              : -1;
        vp->kind = vp->pid < 0 ? VNODE_ENOENT : n == 2 ? VNODE_PROC_BUS_INPUT : VNODE_ENOTDIR;
    }
    return vp->kind;
}

const char *synth_sysvipc_name(int origin)
{
    static const char *const names[] = {"shm", "sem", "msg"};

    origin -= SYNTH_PROC_SYSVIPC;
    return origin >= 0 && origin < 3 ? names[origin] : 0;
}

/** Classify the components `c` of `n` below /proc/sysvipc: the directory
 * and its three files. */
static int synth_classify_sysvipc(const struct comp *c, int n, struct vpath *vp)
{
    int f = SYNTH_PROC_SYSVIPC;

    while (n >= 1 && synth_sysvipc_name(f) && !comp_eq(c[0], synth_sysvipc_name(f))) {
        f++;
    }
    if (n == 0) {
        vp->kind = VNODE_PROC_SYSVIPC_DIR;
    } else if (synth_sysvipc_name(f)) {
        vp->kind = n == 1 ? VNODE_PROC_SYSVIPC : VNODE_ENOTDIR;
        vp->procfile = f;
    } else {
        vp->kind = VNODE_ENOENT;
    }
    return vp->kind;
}

/** Classify the components `c` of `n` from "dev": the directory, the terminals
 * of /dev/pts and its ptmx, the directories of /dev's table and their
 * devices, the descriptor links and the devices of /dev, whose presence
 * devfs decides. */
static int synth_classify_dev(const struct comp *c, int n, struct vpath *vp)
{
    int row;

    if (n == 1) {
        vp->kind = VNODE_DEV_DIR;
        return vp->kind;
    }
    if (comp_eq(c[1], "pts")) {
        if (n == 2) {
            vp->kind = VNODE_PTS_DIR;
        } else if (comp_eq(c[2], "ptmx")) {
            /* The multiplexer, as a devpts mount has it beside its
             * terminals: the device /dev/ptmx is. */
            vp->kind = n == 3 ? VNODE_DEV : VNODE_ENOTDIR;
            synth_copy_name(vp, c[2]);
        } else {
            vp->pts_index = comp_uint(c[2]);
            vp->kind = vp->pts_index < 0 ? VNODE_ENOENT : n == 3 ? VNODE_PTS : VNODE_ENOTDIR;
        }
        return vp->kind;
    }
    row = synth_dev_dir_child(-1, c[1].s, c[1].len);
    if (row >= 0) {
        return synth_classify_dev_dir(row, c + 2, n - 2, vp);
    }
    if (synth_classify_dev_fd(c, n, vp)) {
        return vp->kind;
    }
    vp->kind = n == 2 ? VNODE_DEV : VNODE_ENOTDIR;
    synth_copy_name(vp, c[1]);
    return vp->kind;
}

/** Classify /proc/irq and one vector's two affinity files. */
static int synth_classify_irq(const struct comp *c, int n, struct vpath *vp)
{
    vp->pid = n == 2 ? -1 : comp_uint(c[2]);
    vp->kind = VNODE_ENOENT;
    if (n == 2 || (vp->pid >= 0 && vp->pid < 256 && n == 3)) {
        vp->kind = VNODE_PROC_IRQ_DIR;
    } else if (vp->pid >= 0 && vp->pid < 256 && n >= 4 &&
               (comp_eq(c[3], "smp_affinity") || comp_eq(c[3], "effective_affinity"))) {
        vp->procfile = comp_eq(c[3], "effective_affinity");
        vp->kind = n == 4 ? VNODE_PROC_IRQ_FILE : VNODE_ENOTDIR;
    }
    return vp->kind;
}

/** Classify the components `c` of `n` below /proc/pressure: the directory
 * and its files of the resources (mm/psi.h). */
static int synth_classify_pressure(const struct comp *c, int n, struct vpath *vp)
{
    vp->kind = n == 0                    ? VNODE_PROC_PRESSURE_DIR
               : comp_eq(c[0], "io")     ? VNODE_PROC_PRESSURE_IO
               : comp_eq(c[0], "memory") ? VNODE_PROC_PRESSURE_MEM
               : comp_eq(c[0], "cpu")    ? VNODE_PROC_PRESSURE_CPU
                                         : VNODE_ENOENT;
    if (n > 1 && vp->kind != VNODE_ENOENT) {
        vp->kind = VNODE_ENOTDIR;
    }
    return vp->kind;
}

/* The directories of /proc whose classifiers take the components below
 * them. */
static const struct {
    const char *name;
    int (*classify)(const struct comp *c, int n, struct vpath *vp);
} synth_proc_dirs[] = {{"sys", synth_classify_sys},         {"net", synth_classify_net},
                       {"sysvipc", synth_classify_sysvipc}, {"pressure", synth_classify_pressure},
                       {"asound", synth_classify_asound},   {"bus", synth_classify_bus}};

/** Classify the components `c` of `n` from "proc": its fixed names first,
 * since `cmdline`, `self` and the rest are not numbers, then a process by
 * its pid; a pid of 0, the kernel's idle context, is no process's. Below
 * `thread-self` is the caller's thread, as below /proc/self/task/TID. */
static int synth_classify_proc(const struct comp *c, int n, struct vpath *vp)
{
    int pid;
    size_t i;

    if (n == 1) {
        vp->kind = VNODE_PROC_DIR;
        return vp->kind;
    }
    if (comp_eq(c[1], "cmdline")) {
        vp->kind = (n == 2) ? VNODE_PROC_CMDLINE : VNODE_ENOTDIR;
        return vp->kind;
    }
    if (comp_eq(c[1], "disk")) {
        vp->kind = (n == 2) ? VNODE_PROC_DISK : VNODE_ENOTDIR;
        return vp->kind;
    }
    vp->kind = synth_global_file(c[1]);
    if (vp->kind != VNODE_ENOENT) {
        if (n != 2)
            vp->kind = VNODE_ENOTDIR;
        return vp->kind;
    }
    for (i = 0; i < sizeof(synth_proc_dirs) / sizeof(synth_proc_dirs[0]); i++) {
        if (comp_eq(c[1], synth_proc_dirs[i].name)) {
            return synth_proc_dirs[i].classify(c + 2, n - 2, vp);
        }
    }
    if (comp_eq(c[1], "irq")) {
        return synth_classify_irq(c, n, vp);
    }
    if (comp_eq(c[1], "acpi")) {
        vp->kind = n == 2                   ? VNODE_PROC_ACPI_DIR
                   : !comp_eq(c[2], "call") ? VNODE_ENOENT
                   : n == 3                 ? VNODE_PROC_ACPI_CALL
                                            : VNODE_ENOTDIR;
        return vp->kind;
    }
    if (comp_eq(c[1], "fs")) {
        vp->kind = n == 2                       ? VNODE_PROC_FS_DIR
                   : !comp_eq(c[2], "lockwait") ? VNODE_ENOENT
                   : n == 3                     ? VNODE_PROC_FS_LOCKWAIT
                                                : VNODE_ENOTDIR;
        return vp->kind;
    }
    if (comp_eq(c[1], "thread-self")) {
        vp->pid = SYNTH_PID_SELF;
        vp->tid = SYNTH_PID_SELF;
        return synth_classify_pid(c + 1, n - 1, vp, 0);
    }
    if (comp_eq(c[1], "self")) {
        pid = SYNTH_PID_SELF;
    } else {
        pid = comp_uint(c[1]);
        if (pid <= 0) {
            vp->kind = VNODE_ENOENT;
            return vp->kind;
        }
    }
    vp->pid = pid;
    return synth_classify_pid(c + 1, n - 1, vp, 1);
}

int synth_proc_of_pids(const char *name)
{
    struct comp c;

    return name[0] != '/' && synth_split(name, &c, 1) == 1 &&
           (comp_uint(c) > 0 || comp_eq(c, "self") || comp_eq(c, "thread-self"));
}

int synth_classify(const char *path, struct vpath *vp)
{
    struct comp c[SYNTH_MAXC + 1];
    int n;

    vp->name[0] = '\0';
    k_memset(&vp->view, 0, sizeof(vp->view));
    vp->pid = 0;
    vp->tid = 0;
    vp->procfd = -1;
    vp->procfile = 0;
    vp->pts_index = -1;
    vp->devdir = -1;
    vp->sysent = 0;
    vp->syskey = 0;
    vp->sysreg = 0;
    vp->links = 0;

    n = synth_split(path, c, SYNTH_MAXC + 1);

    if (n == 0) {
        vp->kind = VNODE_KRFFS;
        return vp->kind;
    }

    if (comp_eq(c[0], "dev")) {
        return synth_classify_dev(c, n, vp);
    }
    if (comp_eq(c[0], "sys")) {
        return synth_classify_sysfs(c + 1, n - 1, vp);
    }
    if (comp_eq(c[0], "proc")) {
        return synth_classify_proc(c, n, vp);
    }
    vp->kind = VNODE_KRFFS;
    return vp->kind;
}
