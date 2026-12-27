/*
 * core.h: devices, their descriptors, and the state machine that brings one
 * from a connected port to a configured device handed to its class driver.
 *
 * Nothing here touches a register. What it knows is the standard: the requests
 * every device answers, the shape of a descriptor, and which interface of a
 * configuration this kernel has a driver for. What it does not know is how any
 * of that reaches the wire, which is the host controller's business.
 *
 * The calls run in a pass over the stack (`usb_pass`, usb.c), which the USB
 * thread makes with interrupts on, unless their comments say otherwise.
 */
#ifndef _USB_CORE_H_
#define _USB_CORE_H_

#include "../lib/kint.h"
#include "hcd.h"

/* How many devices this kernel holds at once. A device's record is a frame
 * taken when it appears and given back when it goes, so this bounds the table
 * of records and not the memory they take: a machine with two controllers and
 * hubs on both has room for more than the root ports hold. */
#define USB_MAX_DEVICES 16

/* The largest descriptor this kernel reads. A configuration descriptor with
 * one interface and one endpoint is 25 bytes; a device with several
 * interfaces and several endpoints runs to hundreds. A device's record is one
 * frame, and this is what is left of that frame for the descriptor, so a
 * configuration is read whole rather than truncated to a header. A device
 * whose configuration is longer than this is refused by name. */
#define USB_DESC_MAX 3072

/* The classes this kernel knows by number. */
#define USB_CLASS_HID      3
#define USB_SUBCLASS_BOOT  1
#define USB_PROTOCOL_KBD   1
#define USB_PROTOCOL_MOUSE 2

/* Mass storage, of which this kernel drives the one transport that every
 * flash drive has: the SCSI transparent command set over Bulk-Only. The
 * other protocol byte a stick may have, 0x62, is UAS, a different transport
 * this kernel does not drive: a stick that offers only UAS is recorded as a
 * device with no driver. */
#define USB_CLASS_STORAGE      8
#define USB_SUBCLASS_SCSI      6
#define USB_PROTOCOL_BULK_ONLY 0x50
#define USB_PROTOCOL_UAS       0x62

/* Which driver an interface belongs to. */
#define USB_KIND_NONE    0
#define USB_KIND_HID     1
#define USB_KIND_STORAGE 2
#define USB_KIND_HUB     3
/* A device whose interfaces only the class drivers of `usb_class_drivers`
 * take. */
#define USB_KIND_CLASS   4

/* The hub class, from the USB 2.0 specification's chapter 11: class 9, and
 * a protocol that says what translates for the devices below it. */
#define USB_CLASS_HUB           9
#define USB_PROTOCOL_HUB_FS     0 /* full speed, or high speed with no translator */
#define USB_PROTOCOL_HUB_ONE_TT 1
#define USB_PROTOCOL_HUB_MULTI  2
#define USB_PROTOCOL_HUB_SUPER  3

/* The HID interfaces of one configuration this kernel drives at most, which
 * is every one a configuration can have. Linux binds usbhid to each HID
 * interface of a device, and each needs an interrupt IN endpoint of its own:
 * a configuration has 15 IN endpoint numbers, and Linux drops an endpoint
 * that repeats another interface's, which leaves its interface without one
 * and usbhid refuses it. A keyboard with media keys has two, a receiver for
 * a wireless keyboard and mouse three, and a gaming keyboard four or five. */
#define USB_HID_INTERFACES 15

/** What a configuration descriptor says about an interface this kernel can
 *  drive, and about that interface's endpoints. */
struct usb_interface_info {
    int found;      /* whether such an interface was there at all */
    int kind;       /* one of the `USB_KIND_` values */
    int number;     /* the interface's number, for SET_PROTOCOL, a hub's
                     * SET_INTERFACE and a stick's class requests */
    int class_code; /* its class, subclass and protocol */
    int subclass;
    int protocol;
    int ep_number; /* the interrupt IN endpoint a HID device or hub reports
                    * on, or the bulk IN endpoint a stick answers on */
    int ep_max_packet;
    int ep_interval; /* the descriptor's bInterval, unconverted */
    /* A stick's bulk OUT endpoint; zero on an interface of another kind. */
    int ep_out_number;
    int ep_out_max_packet;
    int config_value; /* the configuration's bConfigurationValue */
    /* A HID interface's HID descriptor: bcdHID and the bytes of its report
     * descriptor, 0 when it has none. */
    int hid_version;
    int report_length;
};

/**
 * Find the interfaces this kernel can drive in the configuration descriptor
 * `buffer`, `length` bytes, and their endpoints, into `out`, which has room
 * for `max` of them, at least one.
 *
 * An interface on alternate setting zero is a candidate when it is a HID
 * interface (class 3, of any subclass and protocol), a hub (class 9,
 * protocol 0 to 3), or SCSI storage over Bulk-Only. A HID interface or a
 * hub needs an interrupt IN endpoint, and a stick a bulk IN and a bulk OUT
 * endpoint, the first of each; a HID interface's HID descriptor, before
 * or after its endpoints, gives bcdHID and its report descriptor's length.
 * A candidate whose endpoints do not all follow it before the next
 * interface is dropped and the walk goes on.
 *
 * The first complete candidate is `out[0]`. A hub or a stick is the only
 * one kept. After a HID interface the walk keeps each further complete HID
 * interface, as Linux binds usbhid to each, up to `max`, and passes over
 * the other classes; a HID interface that repeats the number or the
 * endpoint of one kept is passed over too, as Linux skips a duplicate.
 *
 * `out` is cleared first. Returns how many interfaces were kept, and
 * `out[0].found` says whether there was one. A configuration value of
 * zero, or a buffer shorter than the nine-byte header, finds nothing.
 *
 * The descriptors are walked by their own length fields, which is the only
 * way they can be walked, and the walk stops at the first one shorter than two
 * bytes or longer than what is left: a device that says a descriptor is zero
 * bytes long would otherwise be walked for ever, and one that says it is
 * longer than what arrived would be read past the end of the buffer.
 */
int usb_parse_config(const uint8_t *buffer, int length, struct usb_interface_info *out, int max);

/**
 * Bring the stack's devices along by one pass. Never waits.
 *
 * A pass drains each controller's completions to the stick driver, the hub
 * driver and the devices they name; takes down each device whose port has
 * gone empty; gives an entry to the device on each connected root or hub
 * port that has none and was not refused; moves every device one step; and
 * then steps the stick driver and the hub driver. Called from a pass only.
 *
 * `elapsed_ms` is how much time has passed since the last call, which is what
 * the deadlines here are counted against.
 */
void usb_core_step(uint32_t elapsed_ms);

struct xhci_ctrl;

/*
 * A port's operations. A port belongs to the root controller or to a hub,
 * and the enumeration state machine does not care which: a device record
 * has the operations its port answers to.
 *
 * `hc` is the controller the port's device is on, which a root port needs
 * and a hub's port ignores: a hub reaches its own ports through transfers to
 * itself, and its device record has its controller. `owner` is the hub's
 * device index for a hub port and unused for a root port; `port` is numbered
 * from zero in both cases, and the hub's operations add one when they talk to
 * the hub. `status` fills `out` and returns 0, or -1 when the port cannot be
 * read; `settled` is 1 once a connection has held long enough to reset;
 * `reset_begin` returns 0 when the reset began; `reset_done` returns 1 when
 * the reset finished, 0 while it runs and -1 when it failed. `connected` is
 * 1 when the port had a device at its last reading, with no register access:
 * the controller's scan for a root port (`xhci_port_connected`), the hub's
 * last status for a hub's. `connects` counts the connection changes the port
 * has had, by the same readings.
 */
struct usb_port_ops {
    int (*status)(struct xhci_ctrl *hc, int owner, int port, struct usb_port_status *out);
    int (*connected)(struct xhci_ctrl *hc, int owner, int port);
    uint32_t (*connects)(struct xhci_ctrl *hc, int owner, int port);
    int (*settled)(struct xhci_ctrl *hc, int owner, int port);
    int (*reset_begin)(struct xhci_ctrl *hc, int owner, int port);
    int (*reset_done)(struct xhci_ctrl *hc, int owner, int port);
};

/**
 * A hub reports what is on one of its ports: `connected` says whether a
 * device is there now. A connection change is a change of identity: what
 * was below the port is closed first, depth-first, whatever the status says
 * now, and only then is a device that is there given an entry, to be
 * debounced and enumerated. The port's refusal is forgotten. `hub` is the
 * hub's device index, `port` numbered from zero; nothing is done for a hub
 * that is not running.
 */
void usb_core_hub_port(int hub, int port, int connected);

/**
 * Tell the controller, for the hub driver, that the device at `index` is a
 * hub with `ports` ports, whether it has a translator per port (`multi_tt`),
 * and its think time, through its controller's command turn. Called on each
 * pass until it answers: returns 0 while the turn is another device's or the
 * command is in flight, 1 when it finished, -1 when it was refused or failed
 * or the device is not running.
 */
int usb_core_hub_tell(int index, int ports, int multi_tt, int think_time);

/**
 * The hub driver gives up the running hub at `index`: the core fails it with
 * `why` in the record, takes down what is below it, remembers its port as
 * refused and closes its slot.
 */
void usb_core_hub_failed(int index, const char *why);

/**
 * The location of the device at entry `index` in `out`. Returns 0, or -1 for
 * an index whose entry is free, which is how the hub driver learns that a
 * hub's entry has closed. In a pass.
 */
int usb_core_location(int index, struct usb_location *out);

/**
 * Start again from nothing: no devices, no ports being enumerated, every
 * record's frame given back. Called at bring-up, before the first pass.
 */
void usb_core_reset(void);

/**
 * Clear an endpoint for a class driver, halted or not, through the core's own
 * turn at the controller's one command: `usb_core_endpoint_quiesce`, whose
 * reset of a halted endpoint clears the controller's halt and its data toggle,
 * and, for one that was not halted, the toggle's own reset after it
 * (`xhci_endpoint_toggle_reset`), but for the control endpoint. The device's
 * own halt is the caller's, with CLEAR_FEATURE(ENDPOINT_HALT), which begins the
 * device's toggle again whether or not the endpoint was halted: with the two
 * apart, the device drops the next packet for one it has already had.
 *
 * 1 when the endpoint is usable again, 0 while the controller has not
 * answered, -1 when it refused or the device is not one the core has.
 */
int usb_core_clear_halt(struct xhci_ctrl *hc, int device, int endpoint);

/**
 * Stop an endpoint so that no block of its transfers can be fetched again:
 * Stop Endpoint on a running one or Reset Endpoint on a halted one, then
 * Set TR Dequeue at the driver's next block, each awaited and required to
 * succeed, on the controller's command turn, which is held across both. A
 * stopped endpoint, or one in the Error state, needs only the dequeue.
 * Nothing is submitted on the endpoint from the first call on.
 *
 * 0 while it is pending, 1 when both answered with success and the
 * endpoint's transfers are retired, -1 on a refusal, a failure or a
 * deadline, with nothing retired, or for a device the core does not have.
 * One step a call; never spins. The core uses it for a keyboard's or mouse's
 * halted report endpoint, and the stick driver for its endpoints.
 */
int usb_core_endpoint_quiesce(struct xhci_ctrl *hc, int device, int endpoint);

/**
 * Give up a running device whose class driver cannot reach it any more.
 *
 * The device is closed as if it had left, `why` in the record; its port still
 * shows a connection, so the next pass enumerates it again through a port
 * reset, which is what a replug by hand does. This is for a device that stops
 * answering while its port still reports a connection, such as a stick behind
 * a SuperSpeed hub whose link stays up. A class driver that wants to go on with
 * the same device asks for `usb_core_known` first. Nothing is done for a device
 * not running on `hc` at slot `device`.
 */
void usb_core_device_drop(struct xhci_ctrl *hc, int device, const char *why);

/**
 * Where a device is and what it says it is, by which its class driver knows it
 * again when its port was reset to recover it (`usb_core_again`).
 */
struct usb_known {
    struct xhci_ctrl *hc;
    int owner;         /* its hub's entry, or -1 on a root port */
    int port;          /* numbered from zero */
    uint32_t connects; /* the port's connection changes when it was configured */
    uint16_t vendor;
    uint16_t product;
    uint16_t release;
    char serial[128]; /* its serial number, or empty */
};

/** Fill `out` with what the running device at slot `device` of `hc` is: 0, or
 * -1 when none runs there. In a pass. */
int usb_core_known(struct xhci_ctrl *hc, int device, struct usb_known *out);

/** Whether the device at slot `device` of `hc`, which is being configured or
 * runs, is the one `was` describes: it is on the same port, whose connection
 * has not changed since, and says that it is the same, as Linux compares the
 * descriptors after a reset (`descriptors_changed`, drivers/usb/core/hub.c). In
 * a pass. */
int usb_core_again(const struct usb_known *was, struct xhci_ctrl *hc, int device);

/** Whether the device `was` describes, which was dropped, may still come back:
 * its port has a device that is being closed or enumerated, or waits for that.
 * In a pass. */
int usb_core_coming(const struct usb_known *was);

/** How many devices are configured and running; read at boot by `usb_init`. */
int usb_core_count(void);

/**
 * How many devices the stack has not finished with: those being enumerated,
 * recovered or closed, the hubs whose class driver has not ended its first
 * scan (`hub_starting`), and the sticks whose units are being brought up
 * (`msc_starting`). Zero once every device present at a port is running,
 * refused or waiting for a slot or an entry, which is the end of enumeration
 * that `/proc/usb` reports. A change a hub has not yet reported is not
 * counted.
 *
 * Called where no pass can run: by `usb_init` at boot, between its passes, and
 * under the passes' mutex for `/proc/usb` (`usb_busy`).
 */
int usb_core_busy(void);

/**
 * Whether a device has work that waits for the next pass and that no
 * interrupt will announce: one being enumerated, recovered or closed, or
 * waiting for a slot; and on a running one a class driver's request for
 * endpoint zero not yet given to the controller, functions to be attached, a
 * change of setting, an endpoint to be quiesced, or no memory yet for a HID
 * interface's reports; or a device that has appeared and waits for a frame for
 * its record. In a pass.
 */
int usb_core_waiting(void);

/** How often a step of a device being brought up found no memory, since the
 * boot. The stack is not at rest while this grows: nothing moves on the
 * controller then, and the device waits by the clock and goes on after it. */
uint32_t usb_core_memory_tries(void);

/*
 * Class drivers beyond the hub, HID and storage drivers, which the core
 * offers each function of a configured device that those three did not take.
 *
 * A function is what one driver drives: one interface, or the consecutive
 * interfaces an interface association names, as a camera's VideoControl
 * interface and its VideoStreaming interfaces are one function. The core
 * keeps every alternate setting of each interface, with its endpoints and
 * its class-specific descriptors raw, and opens the endpoints of alternate
 * setting zero before `attach`. `attach` comes once /sys shows the device
 * and its interfaces, as Linux probes a driver after the device is added,
 * so that the driver's own device can go below its interface's directory
 * (`usb_sysfs_interface`); a device /sys has not shown within a second is
 * attached without it.
 *
 * `attach`, `completion`, `gone` and `detach` run in a pass of the USB
 * thread, one at a time, and must not sleep but for a mutex whose holders do
 * not wait for the stack: a driver keeps what they share with its calls from
 * process context under a lock of its own, as Linux's drivers do. `match`,
 * which reads the function alone and holds no lock, returns 1 to claim it and 0
 * to pass it by; `attach` returns 0, or -errno, after which the driver is
 * called no more for that function, but for -ENOMEM, which has it called again
 * for as long as a device waits for memory, and which the core logs. The core
 * routes every completion on an endpoint the function opened to the driver's
 * `completion`; a control request of `usb_core_control_wait` ends in its
 * caller instead.
 *
 * Removal runs in this order, in the passes: the core marks the function
 * gone, so every later call on it returns -ENODEV and every sleeper in a
 * `_wait` call wakes with it; calls `gone`, in which the driver stops
 * submitting and wakes its own sleepers; stops each endpoint the function
 * opened, whose transfers come back through `completion` with
 * `USB_XFER_FAILED`, and endpoint zero while a request of the function is
 * on it; if a stop fails, disables the device's slot, which retires every
 * transfer the controller holds; and after the last retirement calls
 * `detach`, once. A slot that is never given back leaves the function
 * undetached and its storage held, since the controller may still write
 * into it. The function's record and the driver's transfer storage stay
 * valid until `detach`, and the driver uses the record no more after it;
 * what may sleep in the driver's cleanup runs later, in process context,
 * when the driver's last reference goes.
 *
 * The calls from process context may run beside a pass, which they and the
 * core keep apart by a lock of the core's own: once a call of a function's
 * has been refused with -ENODEV every later one is, and no transfer is taken
 * that the removal does not retire. The function's record must outlive the
 * call. A driver that makes a call that waits takes a hold of the record
 * first (`usb_core_function_get`), under the lock of its own under which
 * `detach` forgets the record, lets go of the lock, and gives the hold back
 * after the call; one that only submits may keep that lock for the call.
 */

/* The longest data stage of a control request a class driver sends: one
 * page, since the controller takes the stage as one physical piece. */
#define USB_CONTROL_MAX 4096

/** An alternate setting of an interface. */
struct usb_altsetting {
    int number;     /* bAlternateSetting */
    int class_code; /* bInterfaceClass, bInterfaceSubClass, bInterfaceProtocol */
    int subclass;
    int protocol;
    int endpoints;                 /* how many `endpoint` has */
    struct usb_endpoint *endpoint; /* in descriptor order */
    /* The descriptors after the interface descriptor, up to the next
     * interface or association descriptor, raw and in order: the
     * class-specific ones, and the endpoint descriptors and their
     * companions among them. */
    const uint8_t *extra;
    int extra_length;
};

/** An interface of a function, with every alternate setting it has. */
struct usb_function_interface {
    int number;   /* bInterfaceNumber */
    int current;  /* the setting in use, an index into `setting`: 0 at attach */
    int settings; /* how many `setting` has, at least one */
    struct usb_altsetting *setting;
};

struct usb_class_driver;

/** One function of a configured device, the core's record, which a class
 *  driver reads and does not change but for `priv`. */
struct usb_function {
    struct xhci_ctrl *hc;
    int device;                        /* the device handle */
    int index;                         /* the device's entry in the core's table */
    int speed;                         /* one of the `USB_SPEED_` values */
    uint16_t vendor, product, release; /* idVendor, idProduct, bcdDevice */
    int config;                        /* bConfigurationValue */
    /* The association's bFunctionClass, bFunctionSubClass and
     * bFunctionProtocol, or the single interface's class, subclass and
     * protocol. */
    int class_code;
    int subclass;
    int protocol;
    int interfaces; /* how many `interface` has: the association's count, or one */
    struct usb_function_interface *interface; /* in bInterfaceNumber order */
    const struct usb_class_driver *driver;    /* the driver attached, or NULL */
    void *priv;                               /* the driver's own, set in `attach` */
    int gone;                                 /* set at the first step of removal */
};

/** A class driver: its name, which is the `driver` of its interfaces in
 *  sysfs, and its calls, as the comment above describes them. */
struct usb_class_driver {
    const char *name;
    int (*match)(const struct usb_function *function);
    int (*attach)(struct usb_function *function);
    void (*completion)(struct usb_function *function, const struct usb_completion *done);
    void (*gone)(struct usb_function *function);
    void (*detach)(struct usb_function *function);
};

/** The class drivers, in the order the core offers them a function, ended
 * by NULL (`drivers.c`, which no host test compiles, so that one that
 * compiles the core gives its own). */
extern const struct usb_class_driver *const usb_class_drivers[];

/**
 * Hold the record of `function` for a call that waits, as Linux's
 * `usb_get_intf` holds an interface: the record stays until
 * `usb_core_function_put`, though the function may go. Returns 0, or
 * -ENODEV with no hold once the function is gone. The caller knows that
 * `detach` has not returned.
 */
int usb_core_function_get(struct usb_function *function);

/** Give back the hold `usb_core_function_get` took. */
void usb_core_function_put(struct usb_function *function);

/**
 * Send a control request on the function's device and sleep until it ends.
 *
 * Process context only, since it sleeps. `setup` is the eight bytes of the
 * setup packet, whose `wLength` is `length`, at most `USB_CONTROL_MAX`; an
 * IN request's data is copied to `buffer` and an OUT request's taken from
 * it, so `buffer` may be any kernel memory. The request is an object of its
 * own, holding its buffer and a reference to the function, which the core
 * holds while the controller has it and the caller while it sleeps; it is
 * freed when both have let it go, so a request retired after its caller
 * woke still has its buffer.
 *
 * Returns the bytes of the data stage moved, or -ENODEV when the function
 * is gone or goes while the request waits, -EPIPE when the device stalled
 * it, -ETIMEDOUT when it did not end in five seconds, -EINVAL for a length
 * past the limit, -ENOMEM, or -EIO for any other failure.
 */
int usb_core_control_wait(struct usb_function *function, const uint8_t *setup, uint8_t *buffer,
                          uint32_t length);

/**
 * Put interface `interface`, a bInterfaceNumber of the function, on its
 * alternate setting `alternate`, a bAlternateSetting, and sleep until done.
 *
 * Process context only. In Linux's order (`usb_set_interface`): new
 * submissions on the interface are refused and the old setting's transfers
 * cancelled or drained; the controller reserves the new setting's endpoints
 * and bandwidth with one Configure Endpoint that drops the old contexts and
 * adds the new (`xhci_endpoints_reconfigure`); SET_INTERFACE is sent only
 * once that succeeded. On the controller's refusal, or SET_INTERFACE's
 * failure, the old contexts are restored and the device is as it was, the
 * old setting able to stream again; a device whose old contexts cannot be
 * restored is given up (`usb_core_device_drop`) and the call returns
 * -ENODEV.
 *
 * On success `handles` receives the new setting's endpoint handles, one for
 * each of its endpoints in descriptor order, and the interface's `current`
 * names it. Returns 0, or -EINVAL for an interface or setting the function
 * does not have, -ENOSPC when the controller refused the bandwidth or its
 * resources, -EBUSY while another caller owns the function's setting job,
 * -ENODEV when the function is gone, or the errors of
 * `usb_core_control_wait` from SET_INTERFACE.
 */
int usb_core_set_interface_wait(struct usb_function *function, int interface, int alternate,
                                int *handles);

/**
 * Queue a bulk or interrupt transfer on endpoint handle `endpoint`, one of
 * the function's current settings', from a pass or from process context.
 * Its end comes to the driver's `completion`. Returns 0 when queued, or
 * -ENODEV when the function is gone, -EINVAL for an endpoint that is not
 * the function's or not open, or for a transfer with a setup stage, which
 * is `usb_core_control_wait`'s to send, -EBUSY when the endpoint has every
 * record in use or its interface is changing setting, -ENOMEM when there was
 * no memory for its record or for a page the controller reaches, or -EIO when
 * the controller would not take it.
 */
int usb_core_submit(struct usb_function *function, int endpoint,
                    const struct usb_transfer *transfer);

/**
 * Queue an isochronous transfer on endpoint handle `endpoint`, as
 * `usb_core_submit` queues another kind, through `xhci_iso_submit`. Its end
 * comes to the driver's `completion` with `iso` set. Returns as
 * `usb_core_submit` does.
 */
int usb_core_iso_submit(struct usb_function *function, int endpoint,
                        const struct usb_iso_transfer *transfer);

/*
 * The USB devices and interfaces in sysfs (`usb_sysfs.c`): every device's
 * directory in its controller's PCI function's, with `idVendor`, `idProduct`,
 * `bcdDevice`, `bDeviceClass`, `bDeviceSubClass`, `bDeviceProtocol`,
 * `bConfigurationValue`, `bNumInterfaces`, `busnum`, `devnum`, `speed`,
 * `manufacturer`, `product` and `serial`, the last three when the device
 * has them, and its `subsystem` link; and each interface's directory,
 * B-P:C.I, with `bInterfaceNumber`, `bAlternateSetting`,
 * `bInterfaceClass`, `bInterfaceSubClass`, `bInterfaceProtocol`,
 * `modalias`, its `subsystem` and `driver` links and its link in
 * /sys/bus/usb/devices; the add and remove uevents of each, and an
 * interface's bind uevent once a class driver is bound to it. A HID
 * interface that runs is published by the input devices' publisher
 * (`evdev_sysfs.c`), below which its event devices go, and every other
 * interface here.
 *
 * The core calls the first two from a pass, which must not sleep, as what makes
 * a part of /sys may; they count a change and wake the worker that publishes,
 * kinputd, which calls `usb_sysfs_sync`, one at a time under the lock of the
 * input devices' records. A sync compares each table entry's device
 * (`usb_core_sys_device`) with what it published, and withdraws, publishes and
 * binds what differs.
 */

/** Note that the device at table entry `index` has started running, or
 * that class drivers were bound to its interfaces. */
void usb_sysfs_device_add(int index);

/** Note that the device at table entry `index` has gone, before its entry
 * is freed. */
void usb_sysfs_device_remove(int index);

/** The changes the two calls above have counted, which the worker compares
 * with the count it last synced at. */
uint32_t usb_sysfs_changes(void);

/** Bring /sys to the devices running now, one call at a time: withdraw
 * each device that has gone, its interfaces' remove uevents before its
 * own, then publish each new one, its add uevent before its interfaces'.
 * The input devices' sync calls it between its withdrawals and its
 * publications, so that an event device goes before its USB device and
 * comes after it. */
void usb_sysfs_sync(void);

/** Whether /sys shows the device of table entry `index` and generation
 * `generation`, with its interfaces. Any context. */
int usb_sysfs_published(int index, uint32_t generation);

/** The sysfs handle of the directory of interface `ifnum` of the device at
 * table entry `index` of generation `generation`, the parent of a class
 * driver's device below it, as a camera's video device; -ENOENT while /sys does
 * not show that device, or when the interface is not there or is a HID
 * interface's that runs. The device may go right after, and what is then added
 * below the handle fails. Any context, from a class driver's `attach` among
 * them. */
int usb_sysfs_interface(int index, uint32_t generation, int ifnum);

/* A running device as /sys/bus/usb/devices names it: its bus, the number
 * of its controller from 1; its ports from the root port down, each from 1,
 * `depth` of them; the controller's slot, which is its device number; its
 * descriptor's vendor, product and release; and the configuration and an
 * interface this kernel drives, which name the interface's directory,
 * B-P:C.I. */
struct usb_sys_row {
    int bus;
    int depth;
    int ports[USB_TREE_TIERS + 1];
    int devnum;
    uint16_t vendor, product, release;
    int config;     /* bConfigurationValue */
    int ifnum;      /* bInterfaceNumber */
    int ifclass;    /* bInterfaceClass, 3 for a HID device */
    int ifsubclass; /* bInterfaceSubClass, 1 for one with a boot protocol */
    int ifprotocol; /* bInterfaceProtocol, 1 a boot keyboard and 2 a mouse */
};

/* The interfaces of a configuration that /sys shows at most. */
#define USB_SYS_INTERFACES 32

/** One interface of a running device as /sys shows it. */
struct usb_sys_interface {
    int number;    /* bInterfaceNumber */
    int alternate; /* bAlternateSetting of the setting in use */
    int class_code;
    int subclass;
    int protocol;
    /* The driver bound to it, a string that outlives the device: "usbhid",
     * "hub", "usb-storage" or a class driver's name; NULL for none. */
    const char *driver;
    int hid; /* a HID interface that runs, which `evdev_sysfs.c` publishes */
};

/** A running device as /sys shows it, a copy taken at one moment. */
struct usb_sys_device {
    struct usb_sys_row row; /* its place and identity, its first interface's */
    uint32_t generation;    /* new each time an entry starts running a device */
    int speed;              /* one of the `USB_SPEED_` values */
    int device_class;       /* bDeviceClass, bDeviceSubClass, bDeviceProtocol */
    int device_subclass;
    int device_protocol;
    char manufacturer[128]; /* its strings in UTF-8, "" for none */
    char product[128];
    char serial[128];
    int interfaces; /* how many `interface` has */
    struct usb_sys_interface interface[USB_SYS_INTERFACES];
};

/** The generation of the running device of table entry `index`, which
 * `usb_core_sys_device` gives; 0 for an entry that is not one. Any
 * context. */
uint32_t usb_core_generation(int index);

/** The key in /sys (`sysfs_usb_key`) of the running device of table entry
 * `index`; -1 for an entry that is not one, or whose place has no key. Takes no
 * lock, so that a path walk may ask in its read section. Any context. */
int usb_core_key(int index);

/** Fill `out` with the device of table entry `index`, every interface of
 * its configuration among them; 0, or -1 when the entry is not a running
 * device. In process context, outside a pass: the device's mutex is taken, so
 * a device a pass takes away is read whole or not at all. */
int usb_core_sys_device(int index, struct usb_sys_device *out);

/** Fill `row` for the device of table entry `index`, with the first
 * interface it drives, a HID device's first that was not given up; 0, or -1
 * when that entry is not a running device. Takes the device's mutex, as
 * `usb_core_sys_device` does. */
int usb_core_row(int index, struct usb_sys_row *row);

/** Fill `row` as `usb_core_row` does, with the interface whose
 * bInterfaceNumber is `ifnum` of those the device drives, or with the one
 * `usb_core_row` gives for a negative `ifnum`; 0, or -1 when the entry is
 * not a running device or does not drive that interface. Takes the device's
 * mutex too. */
int usb_core_interface(int index, int ifnum, struct usb_sys_row *row);

/**
 * Describe the running device at table entry `index` for `/proc/usb`, as one
 * line in `out`, `size` bytes with its terminator: `port PATH SPEED
 * VENDOR:PRODUCT class C protocol P`, with PATH the root port and then each
 * hub's port, from 1, joined by dots, and the identifiers in hex; the class
 * and protocol are its first interface's. A HID device's line ends with
 * `reports N`, the reports its interfaces have delivered to the class driver
 * since it was entered.
 *
 * Returns the number of bytes written, or zero when `index` names no running
 * device or `size` is less than 8. Takes the device's mutex, as
 * `usb_core_sys_device` does.
 */
int usb_core_describe(int index, char *out, int size);

#endif
