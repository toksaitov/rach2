/*
 * usb_sysfs.c: every running USB device and its interfaces in sysfs, with
 * their attributes, links and uevents, as `core.h` describes them.
 */

#include "core.h"
#include "hcd.h"
#include "../evdev.h"
#include "../fs/synthfs.h"
#include "../fs/sysfs.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/spinlock.h"
#include "../mm/kheap.h"
#include "../proc/wait_queue.h"

/* The most bytes of a device's uevent variables, which the remove sends
 * after the device's own `uevent` file is gone. */
#define VARS_MAX 96

/* The device attributes, in the order they are added; the argument of
 * each `show` is its place here. */
enum {
    DEV_ID_VENDOR,
    DEV_ID_PRODUCT,
    DEV_BCD_DEVICE,
    DEV_CLASS,
    DEV_SUBCLASS,
    DEV_PROTOCOL,
    DEV_CONFIG_VALUE,
    DEV_NUM_INTERFACES,
    DEV_BUSNUM,
    DEV_DEVNUM,
    DEV_SPEED,
    DEV_MANUFACTURER,
    DEV_PRODUCT,
    DEV_SERIAL,
    DEV_ATTRS
};

/* The interface attributes; the argument of each `show` is the
 * interface's place in the device's `interface` times IF_ATTRS plus its
 * place here. */
enum {
    IF_NUMBER,
    IF_ALTERNATE,
    IF_CLASS,
    IF_SUBCLASS,
    IF_PROTOCOL,
    IF_MODALIAS,
    IF_UEVENT,
    IF_ATTRS
};

/* An interface published here: its name, B-P:C.I, its directory, its link
 * in /sys/bus/usb/devices and its driver's link back to it, each 0 for
 * none. */
struct iface_entry {
    char name[SYSFS_NAME_MAX];
    int dir, bus_link, back_link;
};

/*
 * A device published: the table entry's device as it was published, which
 * the files show; the anchor of its directory and the handles below it, 0
 * for an entry not made; its path and its uevent variables, for the
 * remove.
 */
struct usb_entry {
    struct usb_sys_device dev;
    int index;
    int anchor;
    int attr[DEV_ATTRS];
    int subsystem;
    struct iface_entry iface[USB_SYS_INTERFACES];
    char path[96];
    char name[SYSFS_NAME_MAX]; /* B-P[.P...] */
    char vars[VARS_MAX];
    uint32_t vars_len;
};

static struct usb_entry *entries[USB_MAX_DEVICES];

/* The generation of the device each entry shows, its interfaces made; 0
 * for none. The passes read it (`usb_sysfs_published`). */
static volatile uint32_t published[USB_MAX_DEVICES];

/* Held while a sync takes an entry out of `entries`, before it frees it, and
 * while another reads one (`usb_sysfs_interface`). */
static struct spinlock entries_lock = SPINLOCK_INIT_NAMED("usb_sysfs");

/* The count of the passes' notes, which kinputd compares. Only a pass changes
 * it, and there is one at a time. */
static volatile uint32_t change_count;

/* Text built for a `show`, as far as the buffer's room goes. */
struct emit {
    char *buf;
    uint32_t cap, len;
};

/** Start `e` on `buf`, `cap` bytes. */
static void emit_init(struct emit *e, char *buf, uint32_t cap)
{
    e->buf = buf;
    e->cap = cap;
    e->len = 0;
}

/** Append the string `s` to `e`; its length counts past the room. */
static void emit_str(struct emit *e, const char *s)
{
    for (; *s; s++, e->len++) {
        if (e->len < e->cap) {
            e->buf[e->len] = *s;
        }
    }
}

/** Append `v` to `e` in base `base`, in at least `width` digits. */
static void emit_num(struct emit *e, uint32_t v, uint32_t base, int width)
{
    char digits[12];
    int n = 0;

    do {
        digits[n++] = "0123456789abcdef"[v % base];
        v /= base;
    } while (v && n < 11);
    while (n < width && n < 11) {
        digits[n++] = '0';
    }
    digits[n] = '\0';
    while (n > 0) {
        char one[2];

        one[0] = digits[--n];
        one[1] = '\0';
        emit_str(e, one);
    }
}

/** Append the modalias of interface `f` of `dev`, as Linux's usb_if_uevent
 * writes it. */
static void emit_alias(struct emit *e, const struct usb_sys_device *dev,
                       const struct usb_sys_interface *f)
{
    static const char *const tags[10] = {"usb:v", "p",  "d",   "dc", "dsc",
                                         "dp",    "ic", "isc", "ip", "in"};
    static const char hexu[] = "0123456789ABCDEF";
    uint32_t fields[10];
    char digits[5];
    int k, width, d;

    fields[0] = dev->row.vendor;
    fields[1] = dev->row.product;
    fields[2] = dev->row.release;
    fields[3] = (uint32_t)dev->device_class;
    fields[4] = (uint32_t)dev->device_subclass;
    fields[5] = (uint32_t)dev->device_protocol;
    fields[6] = (uint32_t)f->class_code;
    fields[7] = (uint32_t)f->subclass;
    fields[8] = (uint32_t)f->protocol;
    fields[9] = (uint32_t)f->number;
    for (k = 0; k < 10; k++) {
        width = k < 3 ? 4 : 2;
        for (d = 0; d < width; d++) {
            digits[d] = hexu[(fields[k] >> (4 * (width - 1 - d))) & 15u];
        }
        digits[width] = '\0';
        emit_str(e, tags[k]);
        emit_str(e, digits);
    }
}

/** Append the speed of `dev` in Mbit/s, as Linux's `speed` reads. */
static void emit_speed(struct emit *e, int speed)
{
    emit_str(e, speed == USB_SPEED_LOW     ? "1.5"
                : speed == USB_SPEED_FULL  ? "12"
                : speed == USB_SPEED_HIGH  ? "480"
                : speed == USB_SPEED_SUPER ? "5000"
                                           : "unknown");
}

/** A device attribute of the entry `obj`, `arg` one of DEV_*, as Linux's
 * USB core writes it. */
static int32_t show_device(void *obj, int arg, char *buf, uint32_t cap)
{
    const struct usb_sys_device *dev = &((const struct usb_entry *)obj)->dev;
    struct emit e;

    emit_init(&e, buf, cap);
    switch (arg) {
    case DEV_ID_VENDOR:
        emit_num(&e, dev->row.vendor, 16, 4);
        break;
    case DEV_ID_PRODUCT:
        emit_num(&e, dev->row.product, 16, 4);
        break;
    case DEV_BCD_DEVICE:
        emit_num(&e, dev->row.release, 16, 4);
        break;
    case DEV_CLASS:
        emit_num(&e, (uint32_t)dev->device_class, 16, 2);
        break;
    case DEV_SUBCLASS:
        emit_num(&e, (uint32_t)dev->device_subclass, 16, 2);
        break;
    case DEV_PROTOCOL:
        emit_num(&e, (uint32_t)dev->device_protocol, 16, 2);
        break;
    case DEV_CONFIG_VALUE:
        emit_num(&e, (uint32_t)dev->row.config, 10, 1);
        break;
    case DEV_NUM_INTERFACES:
        emit_str(&e, dev->interfaces < 10 ? " " : "");
        emit_num(&e, (uint32_t)dev->interfaces, 10, 1);
        break;
    case DEV_BUSNUM:
        emit_num(&e, (uint32_t)dev->row.bus, 10, 1);
        break;
    case DEV_DEVNUM:
        emit_num(&e, (uint32_t)dev->row.devnum, 10, 1);
        break;
    case DEV_SPEED:
        emit_speed(&e, dev->speed);
        break;
    default:
        emit_str(&e, arg == DEV_MANUFACTURER ? dev->manufacturer
                     : arg == DEV_PRODUCT    ? dev->product
                                             : dev->serial);
        break;
    }
    emit_str(&e, "\n");
    return (int32_t)e.len;
}

/** The alternate setting interface `k` of the entry `u`'s device is on
 * now, or the one it was published with when the device has gone; -ENOMEM. */
static int alternate_now(const struct usb_entry *u, int k)
{
    struct usb_sys_device *now = (struct usb_sys_device *)kmalloc(sizeof(*now));
    int alternate = u->dev.interface[k].alternate, i;

    if (!now) {
        return -ENOMEM;
    }
    if (usb_core_sys_device(u->index, now) == 0 && now->generation == u->dev.generation) {
        for (i = 0; i < now->interfaces; i++) {
            if (now->interface[i].number == u->dev.interface[k].number) {
                alternate = now->interface[i].alternate;
            }
        }
    }
    kfree(now);
    return alternate;
}

/** An interface attribute of the entry `obj`, as Linux's USB core writes
 * it; `arg` as the IF_* enumeration says. */
static int32_t show_iface(void *obj, int arg, char *buf, uint32_t cap)
{
    const struct usb_entry *u = (const struct usb_entry *)obj;
    int k = arg / IF_ATTRS;
    const struct usb_sys_interface *f = &u->dev.interface[k];
    struct emit e;

    emit_init(&e, buf, cap);
    switch (arg % IF_ATTRS) {
    case IF_NUMBER:
        emit_num(&e, (uint32_t)f->number, 16, 2);
        break;
    case IF_ALTERNATE: {
        int alternate = alternate_now(u, k);

        if (alternate < 0) {
            return alternate;
        }
        emit_str(&e, alternate < 10 ? " " : "");
        emit_num(&e, (uint32_t)alternate, 10, 1);
        break;
    }
    case IF_CLASS:
        emit_num(&e, (uint32_t)f->class_code, 16, 2);
        break;
    case IF_SUBCLASS:
        emit_num(&e, (uint32_t)f->subclass, 16, 2);
        break;
    case IF_PROTOCOL:
        emit_num(&e, (uint32_t)f->protocol, 16, 2);
        break;
    case IF_MODALIAS:
        emit_alias(&e, &u->dev, f);
        break;
    default:
        emit_str(&e, "DEVTYPE=usb_interface\n");
        if (f->driver) {
            emit_str(&e, "DRIVER=");
            emit_str(&e, f->driver);
            emit_str(&e, "\n");
        }
        emit_str(&e, "PRODUCT=");
        emit_num(&e, u->dev.row.vendor, 16, 1);
        emit_str(&e, "/");
        emit_num(&e, u->dev.row.product, 16, 1);
        emit_str(&e, "/");
        emit_num(&e, u->dev.row.release, 16, 1);
        emit_str(&e, "\nTYPE=");
        emit_num(&e, (uint32_t)u->dev.device_class, 10, 1);
        emit_str(&e, "/");
        emit_num(&e, (uint32_t)u->dev.device_subclass, 10, 1);
        emit_str(&e, "/");
        emit_num(&e, (uint32_t)u->dev.device_protocol, 10, 1);
        emit_str(&e, "\nINTERFACE=");
        emit_num(&e, (uint32_t)f->class_code, 10, 1);
        emit_str(&e, "/");
        emit_num(&e, (uint32_t)f->subclass, 10, 1);
        emit_str(&e, "/");
        emit_num(&e, (uint32_t)f->protocol, 10, 1);
        emit_str(&e, "\nMODALIAS=");
        emit_alias(&e, &u->dev, f);
        break;
    }
    emit_str(&e, "\n");
    return (int32_t)e.len;
}

/** The directory `name` below `parent`, the one there or a new one; its
 * handle, or -errno. */
static int dir_at(int parent, const char *name)
{
    int h;

    if (parent < 0) {
        return parent;
    }
    h = sysfs_node_child(parent, name, (int)k_strlen(name));
    if (h > 0 && sysfs_node_kind(h) == SYSFS_NODE_DIR) {
        return h;
    }
    return sysfs_add_dir(parent, name);
}

/** /sys/bus/usb/drivers/`name`, made on its first use; its handle, or
 * -errno. */
static int driver_dir(const char *name)
{
    return dir_at(dir_at(sysfs_anchor(SYSFS_BUS_USB, 0), "drivers"), name);
}

/** Write the device's uevent variables of `u`, as procfs.c's `uevent` file
 * of a USB device has them, into its `vars`. */
static void vars_fill(struct usb_entry *u)
{
    struct emit e;

    emit_init(&e, u->vars, sizeof(u->vars));
    emit_str(&e, "PRODUCT=");
    emit_num(&e, u->dev.row.vendor, 16, 1);
    emit_str(&e, "/");
    emit_num(&e, u->dev.row.product, 16, 1);
    emit_str(&e, "/");
    emit_num(&e, u->dev.row.release, 16, 1);
    emit_str(&e, "\nBUSNUM=");
    emit_num(&e, (uint32_t)u->dev.row.bus, 10, 3);
    emit_str(&e, "\nDEVNUM=");
    emit_num(&e, (uint32_t)u->dev.row.devnum, 10, 3);
    emit_str(&e, "\nDEVTYPE=usb_device\n");
    u->vars_len = e.len < sizeof(u->vars) ? e.len : sizeof(u->vars);
}

/** Withdraw interface `k` of `u`: its unbind uevent when a driver was
 * bound, then its remove, as Linux's device_del sends them, then its
 * entries. */
static void iface_withdraw(struct usb_entry *u, int k)
{
    struct iface_entry *f = &u->iface[k];

    if (f->dir > 0 && u->dev.interface[k].driver) {
        sysfs_uevent(f->dir, "unbind", NULL);
    }
    if (f->dir > 0) {
        sysfs_uevent(f->dir, "remove", NULL);
    }
    sysfs_remove(f->back_link);
    sysfs_remove(f->bus_link);
    sysfs_remove(f->dir);
    k_memset(f, 0, sizeof(*f));
}

/**
 * Show interface `k` of `u` bound to its driver: a `driver` link to the
 * driver's directory, and the driver's link back to the interface. 0, or
 * -errno with neither made.
 */
static int iface_bind(struct usb_entry *u, int k)
{
    struct iface_entry *f = &u->iface[k];
    int drv = driver_dir(u->dev.interface[k].driver);
    int rc = sysfs_add_link(f->dir, "driver", drv);

    if (rc < 0) {
        return rc;
    }
    rc = sysfs_add_link(drv, f->name, f->dir);
    if (rc < 0) {
        sysfs_remove(sysfs_node_child(f->dir, "driver", 6));
        return rc;
    }
    f->back_link = rc;
    return 0;
}

/**
 * Publish interface `k` of `u`, B-P:C.I below the device's directory, with
 * its attributes, uevent and links: `subsystem`, its link in
 * /sys/bus/usb/devices, and `driver` and the driver's link back when one
 * is bound; then its add uevent. A HID interface that runs is
 * `evdev_sysfs.c`'s.
 */
static void iface_publish(struct usb_entry *u, int k)
{
    static const char *const names[IF_UEVENT] = {"bInterfaceNumber",   "bAlternateSetting",
                                                 "bInterfaceClass",    "bInterfaceSubClass",
                                                 "bInterfaceProtocol", "modalias"};
    const struct usb_sys_interface *in = &u->dev.interface[k];
    struct iface_entry *f = &u->iface[k];
    struct sysfs_attr attr;
    struct emit e;
    int a, h, rc = 0;

    if (in->hid) {
        return;
    }
    emit_init(&e, f->name, sizeof(f->name) - 1);
    emit_str(&e, u->name);
    emit_str(&e, ":");
    emit_num(&e, (uint32_t)u->dev.row.config & 0xFFu, 10, 1);
    emit_str(&e, ".");
    emit_num(&e, (uint32_t)in->number & 0xFFu, 10, 1);
    f->name[e.len < sizeof(f->name) - 1 ? e.len : sizeof(f->name) - 1] = '\0';
    h = sysfs_add_dir(u->anchor, f->name);
    if (h <= 0) {
        klog(KLOG_WARN, "usb", "sysfs: %s: refused: error %d", f->name, h);
        return;
    }
    f->dir = h;
    for (a = 0; a < IF_UEVENT && rc >= 0; a++) {
        attr.name = names[a];
        attr.mode = 0444u;
        attr.show = show_iface;
        attr.store = 0;
        rc = sysfs_add_attr(h, &attr, u, k * IF_ATTRS + a);
    }
    if (rc >= 0) {
        rc = sysfs_add_uevent(h, show_iface, u, k * IF_ATTRS + IF_UEVENT);
    }
    if (rc >= 0) {
        rc = sysfs_add_link(h, "subsystem", sysfs_anchor(SYSFS_BUS_USB, 0));
    }
    if (rc >= 0 && in->driver) {
        rc = iface_bind(u, k);
    }
    if (rc < 0) {
        klog(KLOG_WARN, "usb", "sysfs: %s: refused: error %d", f->name, (int)rc);
        sysfs_remove(f->dir);
        k_memset(f, 0, sizeof(*f));
        return;
    }
    h = sysfs_add_link(sysfs_anchor(SYSFS_USB_LINKS, 0), f->name, f->dir);
    f->bus_link = h > 0 ? h : 0;
    sysfs_uevent(f->dir, "add", NULL);
}

/**
 * Show the drivers the class drivers' attach bound to the interfaces of
 * `u` since it was published, as `now` reads the device: each interface's
 * links, then its bind uevent, which carries DRIVER, as Linux's
 * driver_bound sends it.
 */
static void device_rebind(struct usb_entry *u, const struct usb_sys_device *now)
{
    int k;

    for (k = 0; k < u->dev.interfaces && k < now->interfaces; k++) {
        struct usb_sys_interface *in = &u->dev.interface[k];

        if (in->driver || !now->interface[k].driver || u->iface[k].dir <= 0 ||
            now->interface[k].number != in->number) {
            continue;
        }
        in->driver = now->interface[k].driver;
        if (iface_bind(u, k) == 0) {
            sysfs_uevent(u->iface[k].dir, "bind", NULL);
        } else {
            in->driver = 0;
        }
    }
}

/** Withdraw the device of `entries[index]`: its interfaces' removes and
 * entries first, then its own remove and entries, as Linux's
 * usb_disconnect takes the interfaces away before the device. */
static void device_withdraw(int index)
{
    struct usb_entry *u = entries[index];
    uint32_t flags = spin_lock_irqsave(&entries_lock);
    int k;

    published[index] = 0;
    entries[index] = 0;
    spin_unlock_irqrestore(&entries_lock, flags);
    for (k = 0; k < u->dev.interfaces; k++) {
        iface_withdraw(u, k);
    }
    (void)sysfs_uevent_path(u->path, "usb", "remove", NULL, u->vars, u->vars_len);
    for (k = 0; k < DEV_ATTRS; k++) {
        sysfs_remove(u->attr[k]);
    }
    sysfs_remove(u->subsystem);
    kfree(u);
}

/** Add the device attributes of `u` below its directory; a string the
 * device has none of is left out, as Linux leaves it. */
static void device_attrs(struct usb_entry *u)
{
    static const char *const names[DEV_ATTRS] = {"idVendor",
                                                 "idProduct",
                                                 "bcdDevice",
                                                 "bDeviceClass",
                                                 "bDeviceSubClass",
                                                 "bDeviceProtocol",
                                                 "bConfigurationValue",
                                                 "bNumInterfaces",
                                                 "busnum",
                                                 "devnum",
                                                 "speed",
                                                 "manufacturer",
                                                 "product",
                                                 "serial"};
    struct sysfs_attr attr;
    int k, h;

    for (k = 0; k < DEV_ATTRS; k++) {
        if ((k == DEV_MANUFACTURER && !u->dev.manufacturer[0]) ||
            (k == DEV_PRODUCT && !u->dev.product[0]) || (k == DEV_SERIAL && !u->dev.serial[0])) {
            continue;
        }
        attr.name = names[k];
        attr.mode = 0444u;
        attr.show = show_device;
        attr.store = 0;
        h = sysfs_add_attr(u->anchor, &attr, u, k);
        u->attr[k] = h > 0 ? h : 0;
    }
    h = sysfs_add_link(u->anchor, "subsystem", sysfs_anchor(SYSFS_BUS_USB, 0));
    u->subsystem = h > 0 ? h : 0;
}

/** Publish the device `dev` of table entry `index`: its attributes and
 * add uevent, then each of its interfaces this file publishes. */
static void device_publish(int index, const struct usb_sys_device *dev)
{
    struct usb_entry *u;
    int key = sysfs_usb_key(&dev->row), k;

    if (key < 0) {
        return;
    }
    u = (struct usb_entry *)sysfs_memory(sizeof(*u));
    if (!u) {
        klog(KLOG_WARN, "usb", "sysfs: device %d: refused: no memory", index);
        return;
    }
    u->dev = *dev;
    u->index = index;
    u->anchor = sysfs_anchor(SYSFS_USB_DEVICE, key);
    if (u->anchor <= 0) {
        kfree(u);
        return;
    }
    synth_sys_path(SYSFS_USB_DEVICE, key, u->path, (int)sizeof(u->path));
    synth_sys_device_name(SYSFS_USB_DEVICE, key, u->name, (int)sizeof(u->name));
    vars_fill(u);
    entries[index] = u;
    device_attrs(u);
    (void)sysfs_uevent_path(u->path, "usb", "add", NULL, u->vars, u->vars_len);
    for (k = 0; k < u->dev.interfaces; k++) {
        iface_publish(u, k);
    }
    published[index] = u->dev.generation;
}

void usb_sysfs_device_add(int index)
{
    (void)index;
    change_count++;
    wq_wake_all(evdev_change_queue());
}

void usb_sysfs_device_remove(int index)
{
    (void)index;
    change_count++;
    wq_wake_all(evdev_change_queue());
}

uint32_t usb_sysfs_changes(void)
{
    return change_count;
}

void usb_sysfs_sync(void)
{
    struct usb_sys_device *dev = (struct usb_sys_device *)sysfs_memory(sizeof(*dev));
    int i, running;

    if (!dev) {
        return;
    }
    for (i = 0; i < USB_MAX_DEVICES; i++) {
        running = usb_core_sys_device(i, dev) == 0;
        if (entries[i] && (!running || dev->generation != entries[i]->dev.generation)) {
            device_withdraw(i);
        } else if (entries[i]) {
            device_rebind(entries[i], dev);
        }
    }
    for (i = 0; i < USB_MAX_DEVICES; i++) {
        if (!entries[i] && usb_core_sys_device(i, dev) == 0) {
            device_publish(i, dev);
        }
    }
    kfree(dev);
}

int usb_sysfs_published(int index, uint32_t generation)
{
    return index >= 0 && index < USB_MAX_DEVICES && generation != 0 &&
           published[index] == generation;
}

int usb_sysfs_interface(int index, uint32_t generation, int ifnum)
{
    uint32_t flags = spin_lock_irqsave(&entries_lock);
    const struct usb_entry *u;
    int k, dir = 0;

    if (usb_sysfs_published(index, generation)) {
        u = entries[index];
        for (k = 0; k < u->dev.interfaces && !dir; k++) {
            if (u->dev.interface[k].number == ifnum) {
                dir = u->iface[k].dir;
            }
        }
    }
    spin_unlock_irqrestore(&entries_lock, flags);
    return dir > 0 ? dir : -ENOENT;
}
