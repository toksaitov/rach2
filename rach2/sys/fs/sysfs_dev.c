/*
 * sysfs_dev.c: kueventd, which keeps the devices sysfs_dev.h lists in /sys
 * in step with the kernel's tables and sends their uevents.
 */

#include "sysfs_dev.h"

#include "devfs.h"
#include "procfs.h"
#include "synthfs.h"
#include "sysfs.h"
#include "vfs.h"
#include "../arch/arch.h"
#include "../display/backlight.h"
#include "../io/inotify.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kirq.h"
#include "../lib/kstring.h"
#include "../mm/kheap.h"
#include "../network/driver/netdev.h"
#include "../network/net.h"
#include "../network/wireless/wiphy.h"
#include "../proc/mutex.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../proc/wait_queue.h"
#include "../rfkill.h"

/* The classes of character devices, in the order of `class_names`. */
#define CLASS_TTY   0
#define CLASS_MEM   1
#define CLASS_MISC  2
#define CLASS_SOUND 3
#define CLASSES     4

static const char *const class_names[CLASSES] = {"tty", "mem", "misc", "sound"};

/* The character devices published at once; one past them is left out and
 * logged once. */
#define CHR_MAX      64
/* Bytes of a device's path below /dev, with its NUL; a device with a
 * longer one is left out. */
#define CHR_NAME_MAX 32

/*
 * A character device published: its path below /dev, "" for a free record;
 * its numbers and class; the handles of its directory and of its links in
 * /sys/class/CLASS and /sys/dev/char; and whether the pass under way found
 * it. A record's place in `chrs` is the `arg` of its files' shows.
 */
struct chr_dev {
    char name[CHR_NAME_MAX];
    uint16_t major, minor;
    int cls;
    int dir, class_link, char_link;
    int found;
};

static struct chr_dev chrs[CHR_MAX];
static int chrs_full_logged;

/* The kinds of fixed device, whose directories synthfs.c classifies. */
#define FIXED_NET       0
#define FIXED_BLOCK     1
#define FIXED_RFKILL    2
#define FIXED_BACKLIGHT 3
#define FIXED_RTC       4

#define FIXED_ID_MAX   48
#define FIXED_PATH_MAX 96
#define FIXED_VARS_MAX 192
#define FIXED_MADE     4

/*
 * A fixed device published: its kind; its directory's node and key, as
 * synthfs.h numbers them; what makes it the same device, its name and a
 * disk's numbers; its directory's path and its uevent's variables as they
 * were last sent, which its "remove" carries once its own files are gone; a
 * disk's size, whose change is a "change"; and the handles of the entries
 * added below or for it, 0 for none.
 */
struct fixed_dev {
    int kind;
    int node, key;
    char id[FIXED_ID_MAX];
    char path[FIXED_PATH_MAX];
    char vars[FIXED_VARS_MAX];
    uint32_t vars_len;
    uint64_t sectors;
    int made[FIXED_MADE];
};

/* The fixed devices published, from the heap, in the order they were
 * published, so that a disk comes before its partitions; `fixed_cap`
 * records, `fixed_count` of them used. */
static struct fixed_dev *fixed;
static int fixed_count, fixed_cap;

/* kueventd's wait, and whether a kick came since its last pass began, an
 * atomic exchange on both sides. */
static wait_queue_t kick_wait;
static volatile unsigned int kicked;
static process_t *thread;

/* The passes kueventd has begun and the number of the last it ended, and the
 * wait for one (`sysfs_dev_sync`). */
static volatile unsigned int passes_begun, passes_ended;
static wait_queue_t pass_wait;

/* Held by the pass under way, over the records of the devices published, and
 * outside the uevents' mutex. */
static struct mutex sync_mutex = {0,
                                  -1,
                                  0,
                                  {0}
#ifdef RACH2_LOCKDEP
                                  ,
                                  LOCKDEP_MAP_STATIC("sysfs_sync")
#endif
};

/* What a show or a render writes: the bytes so far, which may pass `cap`,
 * so that the caller learns how many it needs. */
struct emit {
    char *buf;
    uint32_t cap, len;
};

/** Start `e` on `buf` of `cap` bytes. */
static void emit_init(struct emit *e, char *buf, uint32_t cap)
{
    e->buf = buf;
    e->cap = cap;
    e->len = 0;
}

/** Append the string `s` to `e`, as far as its room goes. */
static void emit_str(struct emit *e, const char *s)
{
    for (; *s; s++, e->len++) {
        if (e->len < e->cap) {
            e->buf[e->len] = *s;
        }
    }
}

/** Append the decimal `v` to `e`. */
static void emit_u32(struct emit *e, uint32_t v)
{
    char digits[11];
    int n = 0;

    do {
        digits[n++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v);
    while (n > 0) {
        char one[2];

        one[0] = digits[--n];
        one[1] = '\0';
        emit_str(e, one);
    }
}

/** Write "MAJOR:MINOR" into `out` of `cap` bytes, NUL-terminated. */
static void devno_text(char *out, uint32_t cap, uint32_t major, uint32_t minor)
{
    struct emit e;

    emit_init(&e, out, cap - 1);
    emit_u32(&e, major);
    emit_str(&e, ":");
    emit_u32(&e, minor);
    out[e.len < cap - 1 ? e.len : cap - 1] = '\0';
}

/** The directory `name` below `parent`, made when it is not there: its
 * handle, or -errno as `sysfs_add_dir`. */
static int dir_at(int parent, const char *name)
{
    int h;

    if (parent < 0) {
        return parent;
    }
    h = sysfs_node_child(parent, name, (int)k_strlen(name));
    return h > 0 ? h : sysfs_add_dir(parent, name);
}

/** The last name of the path `name`, "net/tun"'s "tun". */
static const char *leaf_of(const char *name)
{
    const char *leaf = name;

    for (; *name; name++) {
        if (*name == '/') {
            leaf = name + 1;
        }
    }
    return leaf;
}

/** Whether the NUL-ended strings `a` and `b` are the same text. */
static int same_text(const char *a, const char *b)
{
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/** The class Linux puts the character device `major`:`minor` in, CLASS_*,
 * or -1 for one whose driver publishes it or that has no class: the memory
 * devices, the terminals /dev/tty, /dev/console and /dev/ptmx, the misc
 * devices and the sound devices of OSS. */
static int class_of(uint32_t major, uint32_t minor)
{
    switch (major) {
    case 1:
        return CLASS_MEM;
    case 5:
        return minor <= 2 ? CLASS_TTY : -1;
    case 10:
        return CLASS_MISC;
    case 14:
        return CLASS_SOUND;
    default:
        return -1;
    }
}

/** `dev` of a character device: its numbers. */
static int32_t show_chr_dev(void *obj, int arg, char *buf, uint32_t cap)
{
    const struct chr_dev *c = &chrs[arg];
    struct emit e;

    (void)obj;
    emit_init(&e, buf, cap);
    emit_u32(&e, c->major);
    emit_str(&e, ":");
    emit_u32(&e, c->minor);
    emit_str(&e, "\n");
    return (int32_t)e.len;
}

/** `uevent` of a character device: its numbers and its path below /dev,
 * as Linux's dev_uevent gives them. */
static int32_t show_chr_uevent(void *obj, int arg, char *buf, uint32_t cap)
{
    const struct chr_dev *c = &chrs[arg];
    struct emit e;

    (void)obj;
    emit_init(&e, buf, cap);
    emit_str(&e, "MAJOR=");
    emit_u32(&e, c->major);
    emit_str(&e, "\nMINOR=");
    emit_u32(&e, c->minor);
    emit_str(&e, "\nDEVNAME=");
    emit_str(&e, c->name);
    emit_str(&e, "\n");
    return (int32_t)e.len;
}

/** Take away what `chr_publish` made for `c`, in the order opposite to its
 * making, and free the record. */
static void chr_unmake(struct chr_dev *c)
{
    sysfs_remove(c->char_link);
    sysfs_remove(c->class_link);
    sysfs_remove(c->dir);
    c->name[0] = '\0';
}

/**
 * Publish the character device `name` of class `cls` with its numbers: its
 * directory below /sys/devices/virtual/CLASS with `dev`, `uevent` and a
 * `subsystem` link; its links in /sys/class/CLASS and /sys/dev/char; and
 * its "add". Nothing for a device whose driver made its /sys/dev/char link,
 * as udmabuf makes its own, or with a name past CHR_NAME_MAX.
 */
static void chr_publish(const char *name, uint32_t major, uint32_t minor, int cls)
{
    static const struct sysfs_attr dev_attr = {"dev", 0444u, show_chr_dev, NULL};
    char devno[16];
    struct chr_dev *c = NULL;
    int devchar = sysfs_anchor(SYSFS_DEV_CHAR, 0), parent, cdir, i, ok;

    devno_text(devno, sizeof(devno), major, minor);
    if (devchar <= 0 || sysfs_node_child(devchar, devno, (int)k_strlen(devno)) > 0 ||
        k_strlen(name) >= CHR_NAME_MAX) {
        return;
    }
    for (i = 0; i < CHR_MAX && !c; i++) {
        if (chrs[i].name[0] == '\0') {
            c = &chrs[i];
        }
    }
    if (!c) {
        if (!chrs_full_logged) {
            klog(KLOG_WARN, "sysfs", "kueventd: %s: not published: %d devices are", name, CHR_MAX);
            chrs_full_logged = 1;
        }
        return;
    }
    i = (int)(c - chrs);
    k_memset(c, 0, sizeof(*c));
    k_strncpy(c->name, name, CHR_NAME_MAX - 1);
    c->major = (uint16_t)major;
    c->minor = (uint16_t)minor;
    c->cls = cls;
    parent = dir_at(dir_at(sysfs_anchor(SYSFS_DEVICES, 0), "virtual"), class_names[cls]);
    cdir = dir_at(sysfs_anchor(SYSFS_CLASS, 0), class_names[cls]);
    c->dir = parent > 0 ? sysfs_add_dir(parent, leaf_of(name)) : parent;
    ok = c->dir > 0 && cdir > 0 && sysfs_add_attr(c->dir, &dev_attr, NULL, i) > 0 &&
         sysfs_add_uevent(c->dir, show_chr_uevent, NULL, i) > 0 &&
         sysfs_add_link(c->dir, "subsystem", cdir) > 0;
    if (ok) {
        c->class_link = sysfs_add_link(cdir, leaf_of(name), c->dir);
        ok = c->class_link > 0;
    }
    if (ok) {
        c->char_link = sysfs_add_link(devchar, devno, c->dir);
        ok = c->char_link > 0;
    }
    if (!ok) {
        klog(KLOG_WARN, "sysfs", "kueventd: %s: not published: its entries could not be made",
             name);
        if (c->dir < 0) {
            c->dir = 0;
        }
        if (c->class_link < 0) {
            c->class_link = 0;
        }
        if (c->char_link < 0) {
            c->char_link = 0;
        }
        chr_unmake(c);
        return;
    }
    (void)sysfs_uevent(c->dir, "add", NULL);
}

/** Withdraw `c`: its "remove" while its files are there, then its entries,
 * and the owner udev gave its node. */
static void chr_withdraw(struct chr_dev *c)
{
    (void)sysfs_uevent(c->dir, "remove", NULL);
    devfs_owner_forget(c->name);
    chr_unmake(c);
}

/** The record of the device `name` with its numbers, or NULL. */
static struct chr_dev *chr_find(const char *name, uint32_t major, uint32_t minor)
{
    int i;

    for (i = 0; i < CHR_MAX; i++) {
        if (chrs[i].name[0] != '\0' && chrs[i].major == major && chrs[i].minor == minor &&
            same_text(chrs[i].name, name)) {
            return &chrs[i];
        }
    }
    return NULL;
}

/** Mark the record of a device devfs has, for `chr_sync`. */
static void chr_mark(const char *name, uint32_t major, uint32_t minor, void *arg)
{
    struct chr_dev *c = class_of(major, minor) >= 0 ? chr_find(name, major, minor) : NULL;

    (void)arg;
    if (c) {
        c->found = 1;
    }
}

/** Publish a device devfs has that has no record, for `chr_sync`. */
static void chr_add(const char *name, uint32_t major, uint32_t minor, void *arg)
{
    int cls = class_of(major, minor);

    (void)arg;
    if (cls >= 0 && !chr_find(name, major, minor)) {
        chr_publish(name, major, minor, cls);
    }
}

/** Withdraw each character device that has gone, then publish each that
 * has come. */
static void chr_sync(void)
{
    int i;

    for (i = 0; i < CHR_MAX; i++) {
        chrs[i].found = 0;
    }
    devfs_each_char(chr_mark, NULL);
    for (i = 0; i < CHR_MAX; i++) {
        if (chrs[i].name[0] != '\0' && !chrs[i].found) {
            chr_withdraw(&chrs[i]);
        }
    }
    devfs_each_char(chr_add, NULL);
}

/** The subsystem of a fixed device of `kind`. */
static const char *fixed_subsystem(int kind)
{
    static const char *const names[] = {"net", "block", "rfkill", "backlight", "rtc"};

    return names[kind];
}

/** The numbers of /dev/rtc0 into `*major` and `*minor`: 1, or 0 when it has
 * none. */
static int rtc_numbers(uint32_t *major, uint32_t *minor)
{
    return devfs_numbers("/dev/rtc0", major, minor);
}

/** Copy the name of the interface of index `index` and whether it is a
 * radio's, in one bracket: 1, or 0 when there is none. */
static int fixed_net(int index, char name[NETDEV_NAME_SIZE], int *wlan)
{
    uint32_t flags = net_enter();
    const struct netdev *nd = netdev_by_index(index);

    if (nd) {
        k_memcpy(name, nd->name, NETDEV_NAME_SIZE);
        *wlan = wlan_netdev_is(nd);
    }
    net_unlock(flags);
    return nd != NULL;
}

/** The indexes of the interfaces of every network namespace to `out`, in one
 * bracket: their number. */
static int fixed_nets(int out[NETDEV_SLOTS])
{
    uint32_t flags = net_enter();
    const struct netdev *nd;
    int n;

    for (n = 0; n < NETDEV_SLOTS && (nd = netdev_at(n)) != NULL; n++) {
        out[n] = nd->index;
    }
    net_unlock(flags);
    return n;
}

/**
 * Whether the fixed device `key` of `node` of `kind` is there now: 1 with
 * what makes it the same device in `id` of FIXED_ID_MAX bytes and a disk's
 * size in `*sectors`, or 0.
 */
static int fixed_now(int kind, int node, int key, char *id, uint64_t *sectors)
{
    struct devfs_disk_row row;
    char room[NETDEV_NAME_SIZE];
    const char *name;
    struct emit e;
    uint32_t major, minor;
    int wlan;

    emit_init(&e, id, FIXED_ID_MAX - 1);
    *sectors = 0;
    switch (kind) {
    case FIXED_NET:
        if (!fixed_net(key, room, &wlan)) {
            return 0;
        }
        emit_str(&e, room);
        break;
    case FIXED_BLOCK:
        if (devfs_disk_row(key, &row) != 1 || (row.whole == key) != (node == SYSFS_BLOCK_DISK)) {
            return 0;
        }
        emit_str(&e, row.name);
        emit_str(&e, " ");
        emit_u32(&e, row.major);
        emit_str(&e, ":");
        emit_u32(&e, row.minor);
        *sectors = row.sectors;
        break;
    case FIXED_RFKILL:
        if (!rfkill_present(key)) {
            return 0;
        }
        emit_str(&e, "rfkill");
        emit_u32(&e, (uint32_t)key);
        break;
    case FIXED_BACKLIGHT:
        name = backlight_name(key);
        if (!name) {
            return 0;
        }
        emit_str(&e, name);
        break;
    default:
        if (!rtc_numbers(&major, &minor)) {
            return 0;
        }
        emit_str(&e, "rtc0");
        break;
    }
    id[e.len < FIXED_ID_MAX - 1 ? e.len : FIXED_ID_MAX - 1] = '\0';
    return 1;
}

/**
 * Write the variables of the uevent of the clock or a backlight, as
 * Linux's dev_uevent gives them, into `buf` of `cap` bytes: their length,
 * which may pass `cap`. The clock has its numbers and name; a backlight has
 * no node and none.
 */
static uint32_t fixed_own_vars(int kind, char *buf, uint32_t cap)
{
    struct emit e;
    uint32_t major, minor;

    emit_init(&e, buf, cap);
    if (kind == FIXED_RTC && rtc_numbers(&major, &minor)) {
        emit_str(&e, "MAJOR=");
        emit_u32(&e, major);
        emit_str(&e, "\nMINOR=");
        emit_u32(&e, minor);
        emit_str(&e, "\nDEVNAME=rtc0\n");
    }
    return e.len;
}

/**
 * Write the variables of the uevent of `f` into its record, as its
 * directory's `uevent` file gives them: an interface's name and index,
 * after DEVTYPE=wlan for a radio's; a disk node's numbers, name and type and
 * a partition's number; a radio switch's (`rfkill_show`); and the clock's
 * and a backlight's (`fixed_own_vars`). An interface or a disk node that has
 * gone meanwhile keeps the variables it had, for its "remove".
 */
static void fixed_vars(struct fixed_dev *f)
{
    struct devfs_disk_row row;
    char name[NETDEV_NAME_SIZE];
    struct emit e;
    int32_t n;
    int wlan = 0;

    if (f->kind == FIXED_NET ? !fixed_net(f->key, name, &wlan)
                             : f->kind == FIXED_BLOCK && devfs_disk_row(f->key, &row) != 1) {
        return;
    }
    emit_init(&e, f->vars, FIXED_VARS_MAX);
    if (f->kind == FIXED_NET) {
        if (wlan) {
            emit_str(&e, "DEVTYPE=wlan\n");
        }
        emit_str(&e, "INTERFACE=");
        emit_str(&e, name);
        emit_str(&e, "\nIFINDEX=");
        emit_u32(&e, (uint32_t)f->key);
        emit_str(&e, "\n");
    } else if (f->kind == FIXED_BLOCK) {
        emit_str(&e, "MAJOR=");
        emit_u32(&e, row.major);
        emit_str(&e, "\nMINOR=");
        emit_u32(&e, row.minor);
        emit_str(&e, "\nDEVNAME=");
        emit_str(&e, row.name);
        emit_str(&e, row.partno ? "\nDEVTYPE=partition\nPARTN=" : "\nDEVTYPE=disk\n");
        if (row.partno) {
            emit_u32(&e, (uint32_t)row.partno);
            emit_str(&e, "\n");
        }
    } else if (f->kind == FIXED_RFKILL) {
        n = rfkill_show(f->key, RFKILL_ATTR_UEVENT, f->vars, (int)FIXED_VARS_MAX);
        e.len = n > 0 ? (uint32_t)n : 0;
    } else {
        e.len = fixed_own_vars(f->kind, f->vars, FIXED_VARS_MAX);
    }
    f->vars_len = e.len < FIXED_VARS_MAX ? e.len : 0;
}

/** Send the uevent `action` of `f`, with the lines of `env` or none, from
 * its record. */
static void fixed_send(const struct fixed_dev *f, const char *action, const char *env)
{
    (void)sysfs_uevent_path(f->path, fixed_subsystem(f->kind), action, env,
                            f->vars_len ? f->vars : NULL, f->vars_len);
}

/** `uevent` of the clock and of a backlight, which synthfs.c's directories
 * lack; `arg` is the kind. */
static int32_t show_fixed_uevent(void *obj, int arg, char *buf, uint32_t cap)
{
    (void)obj;
    return (int32_t)fixed_own_vars(arg, buf, cap);
}

/** `dev` of the clock: the numbers of /dev/rtc0. */
static int32_t show_rtc_dev(void *obj, int arg, char *buf, uint32_t cap)
{
    struct emit e;
    uint32_t major, minor;

    (void)obj;
    (void)arg;
    if (!rtc_numbers(&major, &minor)) {
        return -ENOENT;
    }
    emit_init(&e, buf, cap);
    emit_u32(&e, major);
    emit_str(&e, ":");
    emit_u32(&e, minor);
    emit_str(&e, "\n");
    return (int32_t)e.len;
}

/** The directory the `subsystem` link of a fixed device of `kind` leads to:
 * its class, /sys/class/block made here for the disks; or -errno. */
static int fixed_class(int kind)
{
    switch (kind) {
    case FIXED_NET:
        return sysfs_anchor(SYSFS_CLASS_NET, 0);
    case FIXED_BLOCK:
        return dir_at(sysfs_anchor(SYSFS_CLASS, 0), "block");
    case FIXED_RFKILL:
        return sysfs_anchor(SYSFS_CLASS_RFKILL, 0);
    case FIXED_BACKLIGHT:
        return sysfs_anchor(SYSFS_CLASS_BACKLIGHT, 0);
    default:
        return sysfs_anchor(SYSFS_CLASS_RTC, 0);
    }
}

/**
 * Add the entries of `f` below its directory's anchor: its `subsystem`
 * link; a disk node's link in /sys/class/block; the `uevent` of the clock
 * and a backlight; and the clock's `dev` and its link in /sys/dev/char. An
 * entry that cannot be made is left out, and logged.
 */
static void fixed_make(struct fixed_dev *f, int anchor)
{
    static const struct sysfs_attr rtc_dev = {"dev", 0444u, show_rtc_dev, NULL};
    int cls = fixed_class(f->kind), want = 0, n;
    char devno[16];
    uint32_t major, minor;

    f->made[want++] = cls > 0 ? sysfs_add_link(anchor, "subsystem", cls) : cls;
    if (f->kind == FIXED_BLOCK) {
        f->made[want++] = cls > 0 ? sysfs_add_link(cls, leaf_of(f->path), anchor) : cls;
    }
    if (f->kind == FIXED_RTC || f->kind == FIXED_BACKLIGHT) {
        f->made[want++] = sysfs_add_uevent(anchor, show_fixed_uevent, NULL, f->kind);
    }
    if (f->kind == FIXED_RTC && rtc_numbers(&major, &minor)) {
        devno_text(devno, sizeof(devno), major, minor);
        f->made[want++] = sysfs_add_attr(anchor, &rtc_dev, NULL, 0);
        f->made[want++] = sysfs_add_link(sysfs_anchor(SYSFS_DEV_CHAR, 0), devno, anchor);
    }
    for (n = 0; n < want; n++) {
        if (f->made[n] < 0) {
            klog(KLOG_WARN, "sysfs", "kueventd: %s: entry %d not made: %d", f->path, n,
                 (int)f->made[n]);
            f->made[n] = 0;
        }
    }
}

/** Take away the entries of `f`, and its anchor when nothing else is below
 * it. */
static void fixed_unmake(struct fixed_dev *f)
{
    int n;

    for (n = FIXED_MADE - 1; n >= 0; n--) {
        sysfs_remove(f->made[n]);
        f->made[n] = 0;
    }
    sysfs_anchor_release(f->node, f->key);
}

/** Make room for one more record in `fixed`: 0, or -ENOMEM
 * (`sysfs_memory`). */
static int fixed_grow(void)
{
    struct fixed_dev *more;
    int cap = fixed_cap ? fixed_cap * 2 : 32;

    if (fixed_count < fixed_cap) {
        return 0;
    }
    more = (struct fixed_dev *)sysfs_memory((size_t)cap * sizeof(*more));
    if (!more) {
        return -ENOMEM;
    }
    if (fixed_count) {
        k_memcpy(more, fixed, (size_t)fixed_count * sizeof(*more));
    }
    kfree(fixed);
    fixed = more;
    fixed_cap = cap;
    return 0;
}

/** Publish the fixed device `key` of `node` of `kind`, whose identity is
 * `id` and size `sectors`: its record, its entries and its "add". Nothing for
 * one that went, or changed its name, before its path and variables were
 * written: that woke kueventd, whose next pass sees what is there then. */
static void fixed_publish(int kind, int node, int key, const char *id, uint64_t sectors)
{
    struct fixed_dev *f;
    char now[FIXED_ID_MAX];
    uint64_t size;
    int anchor = sysfs_anchor(node, key);

    if (anchor <= 0 || fixed_grow() != 0) {
        klog(KLOG_WARN, "sysfs", "kueventd: %s: not published: no memory", id);
        return;
    }
    f = &fixed[fixed_count++];
    k_memset(f, 0, sizeof(*f));
    f->kind = kind;
    f->node = node;
    f->key = key;
    k_strncpy(f->id, id, FIXED_ID_MAX - 1);
    f->sectors = sectors;
    synth_sys_path(node, key, f->path, FIXED_PATH_MAX);
    fixed_vars(f);
    if (!fixed_now(kind, node, key, now, &size) || !same_text(now, id)) {
        fixed_count--;
        sysfs_anchor_release(node, key);
        return;
    }
    fixed_make(f, anchor);
    fixed_send(f, "add", NULL);
}

/** Withdraw the record at `i`: its "remove" from what it last sent, its
 * entries, the owner udev gave a disk node, and the record, keeping the
 * others in their order. A loop device keeps its node's owner, since
 * /dev/loopN stays when its file is detached, as on Linux. */
static void fixed_withdraw(int i)
{
    struct fixed_dev *f = &fixed[i];
    char name[FIXED_ID_MAX];
    int n;

    fixed_send(f, "remove", NULL);
    fixed_unmake(f);
    if (f->kind == FIXED_BLOCK && !(f->id[0] == 'l' && f->id[1] == 'o')) {
        for (n = 0; f->id[n] != '\0' && f->id[n] != ' '; n++) {
            name[n] = f->id[n];
        }
        name[n] = '\0';
        devfs_owner_forget(name);
    }
    fixed_count--;
    if (i < fixed_count) {
        k_memmove(&fixed[i], &fixed[i + 1], (size_t)(fixed_count - i) * sizeof(*f));
    }
}

/** An interface renamed: its record takes the new name and path, and its
 * "move" names the path it had, as Linux's kobject_rename sends it. */
static void fixed_move(struct fixed_dev *f, const char *id)
{
    char env[FIXED_PATH_MAX + 16];
    struct emit e;

    emit_init(&e, env, sizeof(env) - 1);
    emit_str(&e, "DEVPATH_OLD=");
    emit_str(&e, f->path + 4); /* less "/sys" */
    emit_str(&e, "\n");
    env[e.len < sizeof(env) - 1 ? e.len : sizeof(env) - 1] = '\0';
    k_strncpy(f->id, id, FIXED_ID_MAX - 1);
    synth_sys_path(f->node, f->key, f->path, FIXED_PATH_MAX);
    fixed_vars(f);
    fixed_send(f, "move", env);
}

/** Whether a record of the fixed device `key` of `node` is kept. */
static int fixed_known(int node, int key)
{
    int i;

    for (i = 0; i < fixed_count; i++) {
        if (fixed[i].node == node && fixed[i].key == key) {
            return 1;
        }
    }
    return 0;
}

/** Publish the fixed device `key` of `node` of `kind` when it is there
 * and has no record. */
static void fixed_offer(int kind, int node, int key)
{
    char id[FIXED_ID_MAX];
    uint64_t sectors;

    if (!fixed_known(node, key) && fixed_now(kind, node, key, id, &sectors)) {
        fixed_publish(kind, node, key, id, sectors);
    }
}

/**
 * Compare the fixed devices with their records: from the last record to
 * the first, withdraw each device that went or that another took the place
 * of, rename an interface given another name and send "change" for a disk
 * of another size; then publish each device that came, the clock, the
 * interfaces, the disk nodes in their order, the radio switches and the
 * backlights.
 */
static void fixed_sync(void)
{
    struct devfs_disk_row row;
    int nets[NETDEV_SLOTS];
    char id[FIXED_ID_MAX];
    uint64_t sectors;
    int i, n, rc;

    for (i = fixed_count - 1; i >= 0; i--) {
        struct fixed_dev *f = &fixed[i];

        if (!fixed_now(f->kind, f->node, f->key, id, &sectors)) {
            fixed_withdraw(i);
        } else if (!same_text(id, f->id) && f->kind == FIXED_NET) {
            fixed_move(f, id);
        } else if (!same_text(id, f->id)) {
            fixed_withdraw(i);
        } else if (sectors != f->sectors) {
            f->sectors = sectors;
            fixed_vars(f);
            fixed_send(f, "change", NULL);
        }
    }
    fixed_offer(FIXED_RTC, SYSFS_RTC0, 0);
    n = fixed_nets(nets);
    for (i = 0; i < n; i++) {
        fixed_offer(FIXED_NET, SYSFS_NET_IF, nets[i]);
    }
    for (i = 0; (rc = devfs_disk_row(i, &row)) >= 0; i++) {
        if (rc == 1) {
            fixed_offer(FIXED_BLOCK, row.whole == i ? SYSFS_BLOCK_DISK : SYSFS_BLOCK_PART, i);
        }
    }
    for (i = 0; (rc = rfkill_nth(i)) >= 0; i++) {
        fixed_offer(FIXED_RFKILL, SYSFS_RFKILL, rc);
    }
    for (i = 0; i < backlight_count(); i++) {
        fixed_offer(FIXED_BACKLIGHT, SYSFS_BACKLIGHT, i);
    }
}

/** Make a pass: compare the devices with their records and tell of the
 * changes. */
static void pass(void)
{
    mutex_lock(&sync_mutex);
    chr_sync();
    fixed_sync();
    mutex_unlock(&sync_mutex);
}

/** Whether the wait for a pass begun after the one numbered `*arg` is over. */
static int pass_over(void *arg)
{
    return (int)(passes_ended - *(const unsigned int *)arg) > 0 || signal_kill_pending();
}

void sysfs_dev_sync(void)
{
    unsigned int before;

    if (!thread) {
        pass();
        return;
    }
    before = arch_atomic_cmpxchg(&passes_begun, 0, 0); /* read after the caller's change */
    sysfs_dev_kick();
    (void)wq_wait_event_killable(&pass_wait, pass_over, &before, "sysfs_dev_sync");
}

void sysfs_dev_kick(void)
{
    (void)arch_atomic_xchg(&kicked, 1);
    if (thread) {
        wq_wake_all(&kick_wait);
    }
}

/** Whether kueventd's sleep is over. */
static int kick_due(void *arg)
{
    (void)arg;
    return kicked != 0;
}

/** kueventd: a pass, then a sleep until a kick. The kick is taken back before
 * each pass, so that one during it brings another. */
static void kueventd_main(void)
{
    unsigned int number = 0;

    arch_irq_enable();
    for (;;) {
        (void)arch_atomic_xchg(&kicked, 0);
        (void)arch_atomic_xchg(&passes_begun, ++number);
        pass();
        (void)arch_atomic_xchg(&passes_ended, number);
        wq_wake_all(&pass_wait);
        sched_service_point();
        (void)wq_wait_event_idle(&kick_wait, kick_due, NULL);
    }
}

void sysfs_dev_start(void)
{
    process_t *p;
    uintptr_t base;
    uint32_t flags;

    if (thread) {
        return;
    }
    pass();
    flags = kirq_save();
    base = kstack_alloc();
    p = base ? alloc_process() : NULL;
    if (!p) {
        if (base) {
            kstack_free(base + KERNEL_STACK_SIZE);
        }
        kirq_restore(flags);
        klog(KLOG_ERR, "sysfs", "kueventd: refused: no record or stack for it");
        return;
    }
    p->kernel_stack = base + KERNEL_STACK_SIZE;
    p->space_root = 0;
    p->page_dir = NULL;
    p->parent_pid = 0;
    proc_set_comm(p, "kueventd");
    setup_process_stack(p, kueventd_main);
    thread = p;
    sched_make_ready(p);
    kirq_restore(flags);
    klog(KLOG_DEBUG, "sysfs", "kueventd: pid %d", (int)p->pid);
}

/* A file of /sys whose value changed. */
struct told {
    int node, key, attr;
};

/** Tell the watches on one mount of sysfs of the file `arg`. */
static void told_on(struct vfs_mount *mnt, void *arg)
{
    const struct told *t = arg;

    if (inotify_mount_watched(mnt)) {
        inotify_child(mnt, sysfs_ino(t->node, t->key, 0), sysfs_attr(t->node, t->attr), IN_MODIFY,
                      0);
        inotify_file(mnt, sysfs_ino(t->node, t->key, 1 + t->attr), IN_MODIFY);
    }
}

void sysfs_notify(int node, int key, int attr)
{
    struct told t;

    if (inotify_watches != 0) {
        t.node = node;
        t.key = key;
        t.attr = attr;
        vfs_type_visit(&vfs_sysfs_type, told_on, &t);
    }
}
