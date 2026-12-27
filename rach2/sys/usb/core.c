/*
 * core.c: USB enumeration, from a connected port to a configured device
 * handed to its class driver, and the device table.
 *
 * The standard half of the stack. It implements the requests every device
 * answers, the shape of a descriptor, and the choice of an interface this
 * kernel has a driver for. It reaches the wire through the controller
 * driver's calls (`xhci.h`) and touches no register.
 *
 * Everything here is a state machine, and the reason is in `hcd.h`: the
 * completions of every device are drained by one thread, whose wait for one
 * device would stop the others. So no step of enumeration waits for the one
 * before it. Each call to `usb_core_step` moves every
 * device forward by one step, and a step that has not finished is looked at
 * again next time. An enumeration timeout starts cleanup. The device record
 * remains allocated until any outstanding slot-allocation command is resolved
 * and any returned slot is closed.
 *
 * One device is enumerated at a time on each controller, because a
 * controller has one command ring and this driver keeps one command in
 * flight on it. A second device on the same controller waits at its port.
 * The class drivers' commands take the same turn (`enumerating`).
 *
 * A step that finds no memory is made again at a later pass (`memory_again`),
 * where Linux's hub thread sleeps in its allocator: the passes complete the
 * requests of the USB disks, on which reclaim may wait for its own writes.
 */

#include "core.h"

#include "../fs/synthfs.h"
#include "../input.h"
#include "../klog.h"
#include "../lib/kstring.h"
#include "../lib/kerrno.h"
#include "../lib/spinlock.h"
#include "../mm/kheap.h"
#include "../mm/paging.h"
#include "../proc/mutex.h"
#include "hid.h"
#include "hub.h"
#include "msc.h"
#include "usb.h"
#include "xhci.h"
#ifndef RACH2_HOSTTEST
#include "../proc/wait_queue.h"
#else
/* The host test's: its sleep runs the model controller and the passes until
 * the condition holds. */
void class_wake(void);
void class_sleep(int (*done)(void *), void *arg);
#endif

/* The standard requests this kernel sends, and the descriptor types it asks
 * for. Everything else a device offers is left alone. */
#define REQ_GET_DESCRIPTOR    6
#define REQ_SET_CONFIGURATION 9
/* The class request that puts a human-interface device in boot protocol,
 * whose two report layouts are fixed and need no describing. */
#define REQ_SET_PROTOCOL      11
/* The class request that sends a report to a human-interface device; its
 * value is the report's type in the high byte, 2 for Output and 3 for
 * Feature, and its ID in the low. */
#define REQ_SET_REPORT        9
#define REQ_GET_REPORT        1
/* The class request that has a human-interface device report only on a
 * change, which Linux sends before it reads the report descriptor. */
#define REQ_SET_IDLE          10
#define TYPE_TO_INTERFACE     0x21
#define TYPE_GET_REPORT       0xa1
#define TYPE_FROM_INTERFACE   0x81
#define DESC_DEVICE           1
#define DESC_CONFIG           2
#define DESC_STRING           3
/* The HID class's descriptors: the HID descriptor in the configuration, and
 * the report descriptor, read from the interface. */
#define DESC_HID              0x21
#define DESC_REPORT           0x22
/* The bytes Linux asks a string descriptor for. */
#define STRING_ASK            255

/* Descriptor types as they appear inside a configuration. */
#define DESC_INTERFACE 4
#define DESC_ENDPOINT  5

/* The endpoint descriptor's attribute and address fields. */
#define EP_ATTR_TYPE_MASK 0x3
#define EP_ATTR_BULK      2
#define EP_ATTR_INTERRUPT 3
#define EP_ADDR_IN        0x80

/* How long any one step of enumeration may take, in milliseconds. A device
 * that has not answered by then is failed. */
#define STEP_MS   500u
/* The configuration request alone gets five seconds, what the Linux driver
 * allows it: a stick's controller may still be starting its flash when the
 * request arrives at boot, and a stick behind a hub can answer it later than
 * the half second every other step gets. */
#define CONFIG_MS 5000u

/* How long a connect is given to settle before the entry holding it is let go.
 * A contact that is still bouncing after this is a device being pushed in and
 * out, and the next scan will pick it up again. */
#define SETTLE_LIMIT_MS 5000u

/* How long the controller has to give a slot back. It is five seconds and
 * not one step, because the answer is a command like any other and a
 * controller that is busy is not a controller that has failed; past it the
 * entry is a tombstone. */
#define CLOSE_LIMIT_MS 5000u

/* The reset recovery a device is given after its port's reset ends, before
 * it is addressed: the USB specification's 10 ms (TRSTRCY) and the 40 more
 * that Linux adds, since a device that is sent Set Address sooner can leave
 * the controller's Address Device unanswered. */
#define RECOVERY_MS 50u

/* How many times a device is reset and addressed before its port is
 * refused: Linux's four tries of a port. */
#define ADDRESS_TRIES 4

/* A device being brought up waits for memory without an end. The time between
 * two tries of the step that found none, the time from the first after which
 * the log says that the device waits still, and the time between two tries from
 * then on, since the block it needs may be missing for long. */
#define MEMORY_TRY_MS  10u
#define MEMORY_MS      4000u
#define MEMORY_SLOW_MS 500u

/* Where a device is in its enumeration. */
#define ST_FREE         0
#define ST_SETTLING     1
#define ST_RESETTING    2
#define ST_SLOT         3
#define ST_ADDRESS      4
#define ST_DESC8        5
#define ST_PACKET       6
#define ST_DESC18       7
#define ST_CONFIG9      8
#define ST_CONFIGALL    9
#define ST_OPEN_EP      10
/* A stick has two endpoints and the controller takes one command each. */
#define ST_OPEN_EP2     18
#define ST_SET_CONFIG   11
#define ST_RUNNING      12
#define ST_CLOSING      14
#define ST_HALTED       16
/* A device whose slot the controller never gave back. The entry is not free
 * and never will be: the controller may still write into the rings and the
 * context that slot names, so nothing of this device is reused. */
#define ST_TOMBSTONE    17
/* Every slot the controller has is taken. The device keeps its entry and its
 * reset, and asks again every STEP_MS until one comes free. */
#define ST_SLOTWAIT     19
/* A port's reset has ended and the device is given RECOVERY_MS. */
#define ST_RECOVERY     20
/* An Address Device failed; the command ring is waited for before the port
 * is reset again. */
#define ST_READDRESS    21
/* A keyboard, mouse or other HID device is read before it runs: its strings,
 * and SET_IDLE and the report descriptor of each of its HID interfaces, one
 * control transfer each, `hid_step` and `hid_if` saying which
 * (ST_HIDSETUP); a request it refused leaves its control endpoint halted,
 * which is reset before the next (ST_EP0RESET). */
#define ST_HIDSETUP     22
#define ST_EP0RESET     23
/* The interrupt IN endpoint of a HID device's interface `hid_if` past its
 * first is to be opened; the controller takes one command each. */
#define ST_OPEN_HID     24
/* The endpoints of alternate setting zero of the functions the class
 * drivers matched are opened, the `fn_cursor`th next, one command each
 * (ST_OPEN_FN), and its answer awaited (ST_OPEN_FN_WAIT). */
#define ST_OPEN_FN      25
#define ST_OPEN_FN_WAIT 26
/* A device of another kind than HID has its strings read, `hid_step` the
 * one asked for, before its driver takes it. */
#define ST_STRINGS      27
/* The bulk or interrupt IN endpoint of a stick or a hub, or of a HID device's
 * first interface, is to be opened (ST_OPEN_IN), and then a stick's OUT
 * endpoint (ST_OPEN_OUT). */
#define ST_OPEN_IN      28
#define ST_OPEN_OUT     29
/* The hub driver found no memory for a hub whose strings are read, and is
 * handed it again. */
#define ST_ATTACH       30
/* A step of a HID device's setup, `hid_step`, found no memory, and is made
 * again. */
#define ST_HIDAGAIN     31

/* The steps of ST_HIDSETUP, in their order: the device's strings, then the
 * requests of each interface, from HS_IDLE to HS_PROTOCOL. */
#define HS_LANGID       1
#define HS_MANUFACTURER 2
#define HS_PRODUCT      3
#define HS_SERIAL       4
#define HS_IDLE         5
#define HS_REPORT       6
#define HS_FEATURE      7
#define HS_PROTOCOL     8
#define HS_DONE         9

/* The bytes of a device's manufacturer, product or serial string in UTF-8,
 * with its terminator, as Linux's HID name holds them. */
#define STRING_MAX 128

/* ---- the class drivers' records ---- */

/* How long a class driver's control request may take from the moment it is
 * given to the controller, Linux's USB_CTRL_GET_TIMEOUT. */
#define CONTROL_WAIT_MS 5000u

/* The bit of a transfer's generation that marks a class driver's request on
 * endpoint zero; the core's own requests there have generation 0. */
#define CLASS_GENERATION 0x80000000u

/* The descriptors of a configuration the class drivers' parse reads beside
 * interfaces and endpoints: an interface association, and a SuperSpeed
 * endpoint's companion. */
#define DESC_ASSOCIATION  11
#define DESC_SS_COMPANION 48

/* SET_INTERFACE, the standard request that selects an alternate setting. */
#define REQ_SET_INTERFACE 11

struct usb_cfg;

/*
 * A control request of a class driver on endpoint zero, an object of its
 * own so that it outlives whichever of its holders lets go first: the
 * process sleeping in `usb_core_control_wait`, the passes while the request
 * is queued or the controller has it, and a change of setting that sent it.
 * It holds a reference to its device's block of functions, and its data
 * stage is `length` bytes after the record, which the controller writes.
 */
struct class_request {
    struct class_request *next; /* the next in its device's queue */
    struct usb_cfg *cfg;
    int refs;
    int done;   /* the sleeper may wake, and take `result` under `class_lock` */
    int result; /* the data stage's bytes moved, or -errno */
    int direction;
    uint32_t length;
    uint32_t generation; /* CLASS_GENERATION and a sequence number */
    uint32_t deadline;   /* the `core_ms` by which it must end, once given out */
    uint8_t setup[8];
    uint8_t *data;
};

/*
 * An endpoint a function has open, and the transfers the controller has on
 * it, oldest first in a ring from `head`: each one's length, generation and,
 * for an isochronous one, its structure, so that a transfer the controller
 * retires without reporting can be reported as failed in its place.
 */
struct class_endpoint {
    int dci;     /* its handle; 0 for a free record */
    int iface;   /* the index of its interface in the function */
    int iso;     /* an isochronous endpoint */
    int stopped; /* quiesced, for removal or a change of setting */
    int out;     /* transfers the controller has */
    int head;
    uint32_t length[USB_ISO_IN_FLIGHT];
    uint32_t generation[USB_ISO_IN_FLIGHT];
    const struct usb_iso_transfer *transfer[USB_ISO_IN_FLIGHT];
};

/* The steps of a change of alternate setting (`usb_core_set_interface_wait`),
 * in their order: the old setting's endpoints quiesced and their transfers
 * reported, the endpoints exchanged by one Configure Endpoint and its
 * answer, SET_INTERFACE and its answer, and, when that failed, the old
 * endpoints put back and that command's answer. */
#define SJ_QUIESCE    1
#define SJ_EXCHANGE   2
#define SJ_EXCHANGING 3
#define SJ_SET        4
#define SJ_SETTING    5
#define SJ_RESTORE    6
#define SJ_RESTORING  7

/** A change of alternate setting in progress on a function. */
struct class_job {
    int step;    /* one of the SJ_ values, 0 when the passes have no work */
    int iface;   /* the interface's index in the function */
    int setting; /* the index of the setting asked for */
    int done;    /* `result` is final and still belongs to the caller */
    int result;
    int error;                     /* SET_INTERFACE's, while the old setting is put back */
    uint32_t deadline;             /* the step's, in `core_ms` */
    struct class_request *request; /* its SET_INTERFACE, with a reference */
};

/** A function of a device and the core's state of it. A class driver's
 * pointer is to `f`, the record's first member. */
struct class_fn {
    struct usb_function f;
    struct usb_cfg *cfg;
    int excluded; /* an interface of it is the HID, hub or storage driver's */
    int attached; /* `attach` returned 0 */
    int refused;  /* `attach` returned an error, and is called no more */
    int detached; /* `detach` was called */
    int eps;      /* how many `ep` has */
    struct class_endpoint *ep;
    struct class_job job;
};

/*
 * A configured device's configuration and functions, one block from the
 * heap: the configuration's bytes, which the alternate settings' `extra`
 * point into, every function with its interfaces, settings and endpoints,
 * the interfaces /sys shows, and the class drivers' requests on endpoint
 * zero. The device record holds it until its entry is freed; a request or
 * a sleeper may hold it longer, and a function not yet detached holds it
 * for ever, since the controller may still write into its driver's storage.
 */
struct usb_cfg {
    struct usb_cfg *next; /* on `cfg_dead`, once the record let it go */
    int refs;             /* the requests and the sleepers that hold it */
    int released;         /* the device record let it go */
    uint8_t *bytes;
    int length;
    int functions;
    struct class_fn *fn;
    int ifaces; /* the interfaces /sys shows, in bInterfaceNumber order */
    struct {
        int number, class_code, subclass, protocol;
    } iface[USB_SYS_INTERFACES];
    /* The class drivers' requests waiting for endpoint zero, the one the
     * controller has, and its completion; whether endpoint zero is to be
     * quiesced after a request that failed or timed out. */
    struct class_request *queue, *queue_tail, *out;
    int have_ep0;
    struct usb_completion ep0_done;
    int ep0_quiesce;
    uint32_t sequence;
    /* The removal: 0 before the endpoints' stops, 1 while they run, 2 once
     * they ended or one failed (`stop_failed`); `grace` is the `core_ms` by
     * which the controller must have reported the stopped endpoints'
     * isochronous transfers. */
    int stop_phase;
    int stop_failed;
    uint32_t grace;
    /* The functions matched wait to be attached until /sys shows the
     * device, or until `core_ms` passes `attach_by`. */
    int attach_pending;
    uint32_t attach_by;
};

/* The transfers a bulk or interrupt endpoint takes at once, the controller
 * driver's transfer records (`XHCI_TD_RECORDS`). */
#define CLASS_BULK_IN_FLIGHT 2

/* How long the class drivers wait for kinputd to publish a running device
 * in /sys, so that a driver's device can go below its interface's
 * directory, before they are attached without it. */
#define ATTACH_WAIT_MS 1000u

/*
 * One HID interface of a device, which runs on its own as Linux's usbhid runs
 * each: the device context index of its interrupt IN endpoint, its number
 * times two plus one; where its setup came to; and its report transfer. The
 * report buffers are given to the controller, which is why the interfaces
 * are a frame of the DMA pool, as the device's record is.
 */
struct usb_hid_if {
    int ep_dci;
    int live;      /* the HID driver took it, and it runs */
    int given_up;  /* it refused its setup, or input handles nothing in it */
    int boot;      /* it runs, or is to run, in the boot protocol */
    int features;  /* multitouch feature setup is under way */
    int reporting; /* a report transfer is outstanding on `ep_dci` */
    int have_report;
    struct usb_completion report_done;
    /* Its reports handed to `hid_report`, for /proc/usb. */
    uint32_t reports;
    /* The last report, in `report` or, for a report longer, in
     * `long_report` of `long_cap` bytes from the heap, -1 while none could be
     * had; `report_at` is the one the transfer outstanding fills. */
    uint8_t *report_at;
    uint8_t *long_report;
    int long_cap;
    uint8_t report[64];
};

/* A HID device's interfaces: how many the configuration has that are
 * driven, each one's descriptors as the walk found them, and each one's
 * state, in the same order. */
struct usb_hid_ifs {
    int count;
    struct usb_interface_info info[USB_HID_INTERFACES];
    struct usb_hid_if at[USB_HID_INTERFACES];
};

typedef char usb_hid_ifs_fit_a_frame[(sizeof(struct usb_hid_ifs) <= 4096) ? 1 : -1];

struct usb_device_state {
    int index; /* its entry in the table, which a frame's address does not give */
    int state; /* one of the `ST_` values */
    int port;  /* on the root controller or on the hub, numbered from zero */
    int speed; /* one of the `USB_SPEED_` values, from the port after its reset */
    int slot;  /* the controller's slot, its device handle; 0 before one */
    /* Where the device is: its port's operations, the controller, the hub's
     * entry it is under or -1 on a root port, and the location the
     * controller was given. Every call about the device goes to `hc` and to
     * no other controller. */
    const struct usb_port_ops *ops;
    struct xhci_ctrl *hc;
    int owner;
    struct usb_location where;
    /* For a hub: the ports whose device this kernel could not drive, one bit
     * each, kept as the root's are, and the ports whose device is waiting
     * for a table entry, recorded once and tried on every pass. */
    uint32_t refused;
    uint32_t unentered;
    /* For a hub: whether it was told to translate per port, which its
     * descendants' translator words repeat; the interface's protocol says
     * what the hub offers, and this says what was accepted. */
    int hub_multi;
    uint32_t deadline; /* the `core_ms` at which the step in progress fails */
    uint32_t ready_at; /* the `core_ms` at which a reset's recovery ends */
    int address_tries; /* the Address Device commands that failed */
    uint32_t connects; /* a stick's: its port's connection changes when it was configured */
    /* Disable Slot has been asked for; on a running hub, the command of
     * `usb_core_hub_tell` is in flight. */
    int closing_asked;
    /* Said once, so a device waiting for a slot does not say so every pass. */
    int waiting_said;
    /* A step found no memory (`memory_again`): whether it is to be made again,
     * and the `core_ms` of the next try; how often the log has said that the
     * device waits, twice at most; and the `core_ms` of the second time, from
     * which on the tries are MEMORY_SLOW_MS apart. */
    int memory_wait;
    uint32_t memory_at;
    int memory_said;
    uint32_t memory_by;
    /* A command whose result must be consumed before the device closes. */
    int abandoned;
    uint32_t short_by; /* bytes the last control transfer came back short */
    /* A quiesce in progress on this device's endpoint `quiesce_dci`: 1 with
     * the stop or the reset out, 2 with the dequeue out, 3 with the reset of
     * the data toggle out, which one begun by a reset, `quiesce_reset`, does
     * not need. */
    int quiesce_stage;
    int quiesce_dci;
    int quiesce_reset;
    /* The completion waiting for this device's control endpoint; a HID
     * interface's report completion waits in its `usb_hid_if`. They are put
     * there by the one drain in `usb_core_step`: a device that polled the
     * controller itself would take the completions of every other device
     * and drop them. */
    int have_control;
    struct usb_completion control;
    /* A HID device's output report, its LEDs or a Feature report, is out on
     * its control endpoint for interface `output_if`, and the `core_ms` by
     * which it must have completed; `output_next` is the interface offered
     * the next turn, so that each has one. `output_quiesce` is set when one
     * failed or timed out: the control endpoint is being quiesced, and no
     * output goes out, nor is its buffer touched, until that has ended. */
    int output_out;
    int output_if;
    int output_next;
    int output_quiesce;
    uint32_t output_deadline;
    /* A HID device: its interfaces, a frame of their own, NULL on another
     * kind; the interface whose endpoint is being opened, being set up, or,
     * in ST_HALTED, being recovered; the step of ST_HIDSETUP; why the last
     * interface given up was refused, NULL when input handled nothing in it;
     * the string indexes of its device descriptor, the language of its
     * strings, and the strings, in UTF-8. */
    struct usb_hid_ifs *hid;
    int hid_if;
    int hid_step;
    const char *hid_why;
    uint8_t i_manufacturer;
    uint8_t i_product;
    uint8_t i_serial;
    uint16_t langid;
    char manufacturer[STRING_MAX];
    char product_name[STRING_MAX];
    char serial[STRING_MAX];
    /* What the controller is given the addresses of: the setup packet, and
     * the descriptor being read, which a running HID device's output report
     * takes the place of. */
    uint8_t *long_output; /* an output report longer than `buffer`, of */
    int long_output_cap;  /* this many bytes from the heap */
    uint8_t setup[8];
    uint8_t buffer[USB_DESC_MAX];
    uint32_t config_length; /* wTotalLength, from the configuration header */
    uint16_t vendor;
    uint16_t product;
    uint16_t release; /* bcdDevice */
    int ep0_packet;   /* bMaxPacketSize0 */
    /* The device context indexes of the endpoint it reports or answers on,
     * the endpoint's number times two plus one for IN, a HID device's first
     * interface's, and of a stick's OUT endpoint, its number times two, zero
     * on another kind of device. */
    int ep_dci;
    int ep_out_dci;
    /* The interface it is driven by, a HID device's first, or the first
     * interface of the first function a class driver matched. */
    struct usb_interface_info interface;
    /* The device descriptor's bDeviceClass, bDeviceSubClass and
     * bDeviceProtocol. */
    uint8_t device_class;
    uint8_t device_subclass;
    uint8_t device_protocol;
    /* Its configuration and functions, from the heap, once it was read
     * whole; a configuration longer than `buffer` is read into
     * `config_long`, of `config_length` bytes, first. */
    struct usb_cfg *cfg;
    uint8_t *config_long;
    int fn_cursor; /* the function endpoint ST_OPEN_FN opens next */
};

/*
 * One record per device, each its own frame of the DMA pool
 * (`alloc_kernel_frame`). The record has the buffers the controller writes
 * into, and a controller is given the physical address to write to, so the
 * record is one frame, its bytes contiguous and below 4 GiB. A record is
 * taken when a device appears and given back when its entry closes, so only
 * the devices present take memory; USB_MAX_DEVICES bounds how many there
 * are.
 */
static struct usb_device_state *devices[USB_MAX_DEVICES];

/* The record is a frame, so it must fit one. */
typedef char usb_record_fits_a_frame[(sizeof(struct usb_device_state) <= 4096) ? 1 : -1];

/*
 * The mutex of each entry of the table, as Linux's of each device
 * (`usb_lock_device`, include/linux/usb.h). Only a pass changes the table,
 * one pass at a time, so a pass reads any entry without a lock. It changes
 * under the entry's mutex what others read of it: the record itself and
 * whether it runs, its descriptors and strings, its interfaces and functions
 * with their drivers. The rest of a record, and a hub's words about its
 * ports, are the passes' alone. A pass takes a device's mutex under its hub's
 * and no other's, as `usb_disconnect` does (drivers/usb/core/hub.c:2324).
 *
 * A reader outside a pass takes the one mutex (`device_read`) and holds it
 * for a copy, without a sleep, so that a pass never waits long. While a
 * device runs, the hubs above it have their records, and neither their ports
 * nor their owners change, so its reader may walk up to its root port.
 */
static struct mutex device_mutex[USB_MAX_DEVICES];

/* Whether `usb_core_reset` has made the mutexes; and how many of them the
 * pass under way holds, a device's and its hubs'. */
static volatile int devices_made;
static unsigned int device_nest;

/** The record of entry `i`, or a spare one that is always free. */
static struct usb_device_state *dev_at(int i)
{
    static struct usb_device_state none;

    return devices[i] ? devices[i] : &none;
}

/** Take the mutex of entry `i` in a pass, which holds no other or that of
 * the hub the device is on. */
static void device_lock(int i)
{
    mutex_lock_nested(&device_mutex[i], device_nest);
    device_nest++;
}

/** Give back the mutex of entry `i`, the last `device_lock` took. */
static void device_unlock(int i)
{
    device_nest--;
    mutex_unlock(&device_mutex[i]);
}

/** Take the mutex of entry `index` outside a pass, to read its record, which
 * is returned, or a spare one that is free; NULL, with no mutex held, for an
 * index past the table or before the stack is up. */
static const struct usb_device_state *device_read(int index)
{
    if (index < 0 || index >= USB_MAX_DEVICES || !devices_made) {
        return 0;
    }
    mutex_lock(&device_mutex[index]);
    return dev_at(index);
}

/** Give back the mutex `device_read` took. */
static void device_read_end(int index)
{
    mutex_unlock(&device_mutex[index]);
}

/**
 * Take a frame for entry `i`'s record, cleared, or return NULL when the pool
 * has none; an entry that has a frame keeps it.
 *
 * The frame is of the DMA pool, since the controller writes a device's
 * descriptors and its reports straight into this record and is given the
 * physical address to write to.
 */
static struct usb_device_state *dev_take(int i)
{
    void *frame;

    if (devices[i]) {
        return devices[i];
    }
    frame = alloc_kernel_frame();
    if (!frame) {
        return 0;
    }
    devices[i] = (struct usb_device_state *)frame;
    k_memset(devices[i], 0, sizeof(*devices[i]));
    devices[i]->index = i;
    return devices[i];
}

/** Give back the frame of `d`'s HID interfaces and their long reports'
 * buffers, if it has them. */
static void hid_ifs_release(struct usb_device_state *d)
{
    int k;

    if (!d->hid) {
        return;
    }
    for (k = 0; k < USB_HID_INTERFACES; k++) {
        kfree(d->hid->at[k].long_report);
    }
    free_kernel_frame(d->hid);
    d->hid = 0;
}

static void cfg_release(struct usb_cfg *cfg);

/** Give back entry `i`'s frame, its interfaces' and its long buffers, and
 * let go of its configuration's block. Its mutex is held. */
static void dev_release(int i)
{
    if (devices[i]) {
        cfg_release(devices[i]->cfg);
        kfree(devices[i]->config_long);
        hid_ifs_release(devices[i]);
        kfree(devices[i]->long_output);
        free_kernel_frame(devices[i]);
        devices[i] = 0;
    }
}

/** A root port's status, from its controller; `owner` is not used. */
static int root_status(struct xhci_ctrl *hc, int owner, int port, struct usb_port_status *out)
{
    (void)owner;
    return xhci_port_status(hc, port, out);
}

/** Whether a root port had a device at the controller's last scan; `owner`
 * is not used. */
static int root_connected(struct xhci_ctrl *hc, int owner, int port)
{
    (void)owner;
    return xhci_port_connected(hc, port);
}

/** Whether a hub's port had a device at the hub's last status. */
static int hub_connected(struct xhci_ctrl *hc, int owner, int port)
{
    struct usb_port_status status;

    return hub_port_status(hc, owner, port, &status) == 0 && status.connected;
}

/** A root port's connection changes; `owner` is not used. */
static uint32_t root_connects(struct xhci_ctrl *hc, int owner, int port)
{
    (void)owner;
    return xhci_port_connects(hc, port);
}

/** Whether a root port's connection has settled; `owner` is not used. */
static int root_settled(struct xhci_ctrl *hc, int owner, int port)
{
    (void)owner;
    return xhci_port_settled(hc, port);
}

/** Begin a root port's reset; `owner` is not used. */
static int root_reset_begin(struct xhci_ctrl *hc, int owner, int port)
{
    (void)owner;
    return xhci_port_reset_begin(hc, port);
}

/** Whether a root port's reset has finished; `owner` is not used. */
static int root_reset_done(struct xhci_ctrl *hc, int owner, int port)
{
    (void)owner;
    return xhci_port_reset_done(hc, port);
}

static const struct usb_port_ops root_ops = {root_status,  root_connected,   root_connects,
                                             root_settled, root_reset_begin, root_reset_done};

static const struct usb_port_ops hub_ops = {hub_port_status,      hub_connected,
                                            hub_port_connects,    hub_port_settled,
                                            hub_port_reset_begin, hub_port_reset_done};

/* The entry that has each controller's command turn, or -1: the device
 * being enumerated or closed, or a running one whose own command is in
 * flight. A controller takes one command at a time, so one entry of each
 * controller has the turn; two controllers enumerate beside each other. */
static int enumerating[XHCI_MAX_CONTROLLERS];

/** The number of the controller `d` is on, the index of its turn in
 * `enumerating`; 0 for a controller the table does not have. */
static int bus_of(const struct usb_device_state *d)
{
    int n = xhci_number(d->hc);

    return n >= 0 ? n : 0;
}

/*
 * The root ports whose device this kernel could not drive, one bit each, for
 * each controller.
 *
 * A refusal has to be remembered or the device is enumerated again the moment
 * the port is looked at, which on a machine with a device of that kind is
 * every tick until the slots run out. It is not remembered in the device
 * table: a laptop has several such devices soldered to it, and entries spent
 * on them are entries a person's keyboard cannot have. So the port is
 * remembered here, in a word, and the table stays for devices this kernel
 * drives.
 *
 * A bit is cleared when its port says the device has gone, which is where
 * unplugging one arrives, so a device that was refused once is tried again
 * when it is plugged in again.
 */
static uint32_t port_refused[XHCI_MAX_CONTROLLERS];
static uint32_t port_unentered[XHCI_MAX_CONTROLLERS]; /* ports waiting for a table entry */

/* This module's own clock, in milliseconds, advanced by `usb_core_step`. */
static uint32_t core_ms;

/**
 * Take what the HID descriptor at `desc`, `size` bytes, says into `out`:
 * bcdHID and the length of the report descriptor, the last one it lists,
 * as Linux's `usbhid_parse` reads them. A descriptor shorter than nine
 * bytes says nothing.
 */
static void parse_hid_descriptor(const uint8_t *desc, int size, struct usb_interface_info *out)
{
    int count, n;

    if (size < 9) {
        return;
    }
    out->hid_version = desc[2] | (desc[3] << 8);
    count = desc[5];
    if (count > (size - 6) / 3) {
        count = (size - 6) / 3;
    }
    for (n = 0; n < count; n++) {
        if (desc[6 + 3 * n] == DESC_REPORT) {
            out->report_length = desc[7 + 3 * n] | (desc[8 + 3 * n] << 8);
        }
    }
}

/**
 * Take what the endpoint descriptor at `desc`, seven bytes or more, says into
 * the candidate `at`: the first interrupt IN endpoint of a HID interface or a
 * hub, which completes it, or the first bulk IN and bulk OUT endpoints of a
 * stick, which complete it together. Endpoint zero is the control endpoint
 * and never one of these.
 */
static void parse_endpoint(const uint8_t *desc, struct usb_interface_info *at)
{
    int address = desc[2];
    int attributes = desc[3] & EP_ATTR_TYPE_MASK;
    int max_packet = desc[4] | (desc[5] << 8);

    if ((address & 0xF) == 0) {
        return;
    }
    if (at->kind != USB_KIND_STORAGE) {
        if ((address & EP_ADDR_IN) && attributes == EP_ATTR_INTERRUPT && at->ep_number == 0) {
            at->ep_number = address & 0xF;
            at->ep_max_packet = max_packet;
            at->ep_interval = desc[6];
            at->found = 1;
        }
        return;
    }
    if (attributes != EP_ATTR_BULK) {
        return;
    }
    if ((address & EP_ADDR_IN) && at->ep_number == 0) {
        at->ep_number = address & 0xF;
        at->ep_max_packet = max_packet;
    } else if (!(address & EP_ADDR_IN) && at->ep_out_number == 0) {
        at->ep_out_number = address & 0xF;
        at->ep_out_max_packet = max_packet;
    }
    if (at->ep_number != 0 && at->ep_out_number != 0) {
        at->found = 1;
    }
}

/** Whether the HID interface `out[kept]` repeats the number or the endpoint
 * of one of the `kept` before it. */
static int repeats(const struct usb_interface_info *out, int kept)
{
    int k;

    for (k = 0; k < kept; k++) {
        if (out[k].number == out[kept].number || out[k].ep_number == out[kept].ep_number) {
            return 1;
        }
    }
    return 0;
}

int usb_parse_config(const uint8_t *buffer, int length, struct usb_interface_info *out, int max)
{
    struct usb_interface_info *at = out; /* the candidate, `out[kept]` */
    int kept = 0;
    int offset = 0;
    int in_hid_interface = 0;
    int in_storage_interface = 0;
    int in_hub_interface = 0;

    if (max < 1) {
        return 0;
    }
    k_memset(out, 0, (size_t)max * sizeof(*out));
    if (buffer == 0 || length < 9) {
        return 0;
    }
    out->config_value = buffer[5];
    if (out->config_value == 0) {
        return 0;
    }

    while (offset + 2 <= length) {
        int size = buffer[offset];
        int type = buffer[offset + 1];

        if (size < 2 || offset + size > length) {
            break;
        }

        if (type == DESC_INTERFACE) {
            if (at->found && !repeats(out, kept)) {
                kept++;
                if (out->kind != USB_KIND_HID || kept == max) {
                    break; /* nothing more of this configuration is kept */
                }
                at = &out[kept];
            }
            k_memset(at, 0, sizeof(*at));
            at->config_value = buffer[5];
            in_hid_interface = 0;
            in_storage_interface = 0;
            in_hub_interface = 0;
            if (size >= 9 && buffer[offset + 3] == 0) {
                in_hid_interface = buffer[offset + 5] == USB_CLASS_HID;
                in_storage_interface = (kept == 0 && buffer[offset + 5] == USB_CLASS_STORAGE &&
                                        buffer[offset + 6] == USB_SUBCLASS_SCSI &&
                                        buffer[offset + 7] == USB_PROTOCOL_BULK_ONLY);
                in_hub_interface = (kept == 0 && buffer[offset + 5] == USB_CLASS_HUB &&
                                    buffer[offset + 7] <= USB_PROTOCOL_HUB_SUPER);
                if (in_hid_interface || in_storage_interface || in_hub_interface) {
                    at->kind = in_hid_interface   ? USB_KIND_HID
                               : in_hub_interface ? USB_KIND_HUB
                                                  : USB_KIND_STORAGE;
                    at->number = buffer[offset + 2];
                    at->class_code = buffer[offset + 5];
                    at->subclass = buffer[offset + 6];
                    at->protocol = buffer[offset + 7];
                }
            }
        } else if (type == DESC_HID && in_hid_interface) {
            parse_hid_descriptor(&buffer[offset], size, at);
        } else if (type == DESC_ENDPOINT && size >= 7 &&
                   (in_hid_interface || in_hub_interface || in_storage_interface)) {
            parse_endpoint(&buffer[offset], at);
        }

        offset += size;
    }
    if (kept < max && at == &out[kept] && at->found) {
        if (repeats(out, kept)) {
            k_memset(at, 0, sizeof(*at));
        } else {
            kept++;
        }
    }
    return kept;
}

/** Fill the eight bytes of a setup packet, its 16-bit fields little-endian. */
static void setup_fill(uint8_t *setup, int type, int request, int value, int index, int length)
{
    setup[0] = (uint8_t)type;
    setup[1] = (uint8_t)request;
    setup[2] = (uint8_t)(value & 0xFF);
    setup[3] = (uint8_t)((value >> 8) & 0xFF);
    setup[4] = (uint8_t)(index & 0xFF);
    setup[5] = (uint8_t)((index >> 8) & 0xFF);
    setup[6] = (uint8_t)(length & 0xFF);
    setup[7] = (uint8_t)((length >> 8) & 0xFF);
}

/**
 * Queue on `d`'s control endpoint the request whose setup packet `d->setup`
 * holds, with a data stage of `length` bytes at `data` in `direction`, or
 * none when `length` is 0. `data` is in `d`'s record, so the controller can
 * be given its address. Returns 0 when it was queued.
 */
static int control(struct usb_device_state *d, int direction, uint8_t *data, int length)
{
    struct usb_transfer transfer;

    transfer.setup = d->setup;
    transfer.buffer = length != 0 ? data : 0;
    transfer.length = (uint32_t)length;
    transfer.direction = direction;
    transfer.generation = 0;
    return xhci_submit(d->hc, d->slot, 1, &transfer);
}

/** Queue a standard IN request on `d`'s control endpoint, `length` bytes into
 * `d->buffer`; 0 when it was queued. */
static int control_in(struct usb_device_state *d, int request, int value, int index, int length)
{
    setup_fill(d->setup, 0x80, request, value, index, length);
    return control(d, USB_DIR_IN, d->buffer, length);
}

/** Queue a request with no data stage on `d`'s control endpoint; 0 when it
 * was queued. */
static int control_out(struct usb_device_state *d, int type, int request, int value, int index)
{
    setup_fill(d->setup, type, request, value, index, 0);
    return control(d, USB_DIR_OUT, 0, 0);
}

/** Give `d`'s next step STEP_MS from now. */
static void arm(struct usb_device_state *d)
{
    d->deadline = core_ms + STEP_MS;
}

/** Whether `d`'s deadline has passed, by a difference that survives the
 * clock's wrap. */
static int expired(const struct usb_device_state *d)
{
    return (int32_t)(core_ms - d->deadline) >= 0;
}

static void subtree_gone(int hub);
static void fn_gone_all(struct usb_device_state *d);
static const char *path_of(const struct usb_device_state *d);

/* The steps that found no memory, since the boot (`usb_core_memory_tries`). */
static uint32_t memory_tries;

/**
 * Have the step of `d` that has just found no memory made again MEMORY_TRY_MS
 * later (`memory_due`), and so on until there is some, every MEMORY_SLOW_MS
 * once `d` has waited for MEMORY_MS. The step has changed nothing or can be
 * made twice.
 *
 * Nothing sleeps and nothing is held between the tries, since a USB disk may
 * need it for a write that reclaim waits for: not the passes' mutex, nor the
 * command ring, which `memory_due` takes again. A running device waits for its
 * class drivers alone and has the ring only for a quiesce, which keeps it.
 */
static void memory_again(struct usb_device_state *d)
{
    int slow;

    memory_tries++;
    if (!d->memory_said) {
        d->memory_said = 1;
        d->memory_by = core_ms + MEMORY_MS;
        klog(KLOG_INFO, "usb", "device: port %s: waiting for memory", path_of(d));
    }
    slow = (int32_t)(core_ms - d->memory_by) >= 0;
    if (slow && d->memory_said == 1) {
        d->memory_said = 2;
        klog(KLOG_WARN, "usb", "device: port %s: still waiting for memory", path_of(d));
    }
    d->memory_wait = 1;
    d->memory_at = core_ms + (slow ? MEMORY_SLOW_MS : MEMORY_TRY_MS);
    if (d->state != ST_RUNNING && enumerating[bus_of(d)] == d->index) {
        enumerating[bus_of(d)] = -1;
    }
}

/** Whether a device other than `d` on its controller has been reset and waits
 * for memory before it is addressed, the command ring lent (`memory_again`). No
 * other may be reset meanwhile, since both would answer at address zero. */
static int address_zero_taken(const struct usb_device_state *d)
{
    int i;

    for (i = 0; i < USB_MAX_DEVICES; i++) {
        const struct usb_device_state *other = dev_at(i);

        if (other != d && other->state == ST_RECOVERY && other->memory_wait && other->hc == d->hc) {
            return 1;
        }
    }
    return 0;
}

/** Whether a step of `d`, which is being enumerated, may be made: not while
 * `d` waits for memory (`memory_again`), nor after that before the command ring
 * is its own again. A step after a wait has its whole time. */
static int memory_due(struct usb_device_state *d)
{
    if (!d->memory_wait) {
        return 1;
    }
    if ((int32_t)(core_ms - d->memory_at) < 0) {
        return 0;
    }
    if (enumerating[bus_of(d)] != d->index) {
        if (enumerating[bus_of(d)] >= 0 || !xhci_command_free(d->hc)) {
            return 0;
        }
        enumerating[bus_of(d)] = d->index;
    }
    d->memory_wait = 0;
    arm(d);
    return 1;
}

/** `memory_again` for a step that began by taking the answer of a control
 * transfer, which it takes again. */
static void answer_again(struct usb_device_state *d)
{
    memory_again(d);
    d->have_control = 1; /* `control` still has it */
}

/* The bytes of a device's path (`path_text`), its terminator among them. */
#define DEVICE_PATH_MAX (USB_TREE_TIERS * 3 + 4)

/** Write the place of `d` as a path into `text`, of DEVICE_PATH_MAX bytes: `5`
 * for root port 5 and `5.2` for port 2 of a hub on it. In a pass, or with the
 * mutex of `d`, which runs, held. */
static void path_text(const struct usb_device_state *d, char *text)
{
    int chain[USB_TREE_TIERS + 1];
    int depth = 0;
    int at = 0;
    int k;

    while (d != 0 && depth <= USB_TREE_TIERS) {
        chain[depth++] = d->port + 1;
        d = d->owner >= 0 ? dev_at(d->owner) : 0;
    }
    for (k = depth - 1; k >= 0; k--) {
        int n = chain[k];

        if (n >= 10) {
            text[at++] = (char)('0' + n / 10);
        }
        text[at++] = (char)('0' + n % 10);
        if (k > 0) {
            text[at++] = '.';
        }
    }
    text[at] = '\0';
}

/** The path of `d` for a pass's log record, in a buffer that the next call
 * overwrites. */
static const char *path_of(const struct usb_device_state *d)
{
    static char text[DEVICE_PATH_MAX];

    path_text(d, text);
    return text;
}

/* The generation of the device each entry runs, 0 for one that runs none,
 * which `usb_core_generation` reads without a lock; and the last given. The
 * count passes over 0 when it wraps. */
static volatile uint32_t running[USB_MAX_DEVICES];
static uint32_t sys_generation;

/* One more than the key in /sys of the device each entry runs, which stays
 * while it runs (`row_place`), and 0 for an entry that runs none.
 * `usb_core_key` reads it without a lock. */
static volatile int run_key[USB_MAX_DEVICES];

/** Fill the place of `d` in `row`: its bus and its ports from the root port
 * down. In a pass, or with the mutex of `d`, which runs, held. */
static void row_place(const struct usb_device_state *d, struct usb_sys_row *row)
{
    int chain[USB_TREE_TIERS + 1];
    int depth = 0;

    row->bus = bus_of(d) + 1;
    while (d != 0 && depth <= USB_TREE_TIERS) {
        chain[depth++] = d->port + 1;
        d = d->owner >= 0 ? dev_at(d->owner) : 0;
    }
    row->depth = depth;
    while (depth > 0) {
        row->ports[row->depth - depth] = chain[depth - 1];
        depth--;
    }
}

/** `d` has started running: give it its generation and have /sys show it. */
static void run_publish(struct usb_device_state *d)
{
    struct usb_sys_row row;

    row_place(d, &row);
    run_key[d->index] = sysfs_usb_key(&row) + 1;
    sys_generation = sys_generation == 0xffffffffu ? 1 : sys_generation + 1;
    running[d->index] = sys_generation;
    usb_sysfs_device_add(d->index);
}

/** `d` runs no more: take its generation back and have /sys withdraw it. */
static void run_withdraw(struct usb_device_state *d)
{
    run_key[d->index] = 0;
    running[d->index] = 0;
    usb_sysfs_device_remove(d->index);
}

/**
 * Take the device at entry `i` down, and everything below it first: a
 * running device's class driver is told, as is a keyboard's or mouse's whose
 * report endpoint halted (ST_HALTED); the HID driver is told in every state,
 * since a device of several HID interfaces has those set up before a later
 * one's setup ended; and the entry closes if the controller gave it a slot
 * and is freed otherwise. Nothing for an entry that is free, closing or a
 * tombstone.
 *
 * A device taken down during its port reset gives up its turn at once: the
 * reset is the hub's or the controller's port and not a command, so no
 * answer is owed, and a wait for one would hold every later device's
 * enumeration. One taken down with the command turn keeps it until the
 * command that may be in flight has answered or been given up on;
 * `step_closing` takes it. The entry's mutex is held.
 */
static void device_gone(int i)
{
    struct usb_device_state *d = dev_at(i);

    if (d->state == ST_FREE || d->state == ST_CLOSING || d->state == ST_TOMBSTONE) {
        return;
    }
    subtree_gone(i);
    fn_gone_all(d);
    if (d->state == ST_RUNNING || d->state == ST_HALTED) {
        klog(KLOG_INFO, "usb", "device: port %s: gone", path_of(d));
        run_withdraw(d);
        if (d->interface.kind == USB_KIND_STORAGE) {
            msc_detach(d->hc, d->slot);
        } else if (d->interface.kind == USB_KIND_HUB) {
            hub_detach(i);
        }
    }
    /* The HID driver may hold interfaces taken before a later one's setup. */
    hid_gone(d->index + 1);
    d->have_control = 0;
    d->closing_asked = 0;
    if (enumerating[bus_of(d)] == i && d->state == ST_RESETTING) {
        enumerating[bus_of(d)] = -1;
    } else if (enumerating[bus_of(d)] == i) {
        d->abandoned = 1;
        d->state = ST_CLOSING;
        d->deadline = core_ms + CLOSE_LIMIT_MS;
        return;
    }
    d->state = d->slot > 0 ? ST_CLOSING : ST_FREE;
    d->deadline = core_ms + STEP_MS;
}

/** Take the device at entry `i` down (`device_gone`) under its mutex. */
static void device_remove(int i)
{
    device_lock(i);
    device_gone(i);
    device_unlock(i);
}

/** Every device under hub `hub`, whose mutex is held, depth-first: children
 * before their hub. */
static void subtree_gone(int hub)
{
    int i;

    for (i = 0; i < USB_MAX_DEVICES; i++) {
        if (dev_at(i)->owner == hub && dev_at(i)->state != ST_FREE) {
            device_remove(i);
        }
    }
}

/**
 * Where a device is, from where its hub is, in `out`: 0, or -1 when the
 * location cannot be written.
 *
 * A root port's device has depth zero and an empty route. A device on port
 * P of a hub has the hub's route with P, numbered from one, in the nibble of
 * its tier, and a depth one more; a sixth tier is refused. A low or
 * full-speed device below a high-speed hub has the nearest high-speed hub
 * above it as its translator, with the port on that hub that the path to it
 * goes through, which is the specification's rule for a full-speed hub
 * between them as well.
 *
 * A port above 15 does not fit its nibble and is written as 15. The
 * specification allows that only where the translator's port number says
 * which port it is, which is a full- or low-speed device directly below its
 * high-speed translator; anywhere else the route string is all the
 * controller has, and such a port is refused.
 */
static int location_of(const struct usb_device_state *d, struct usb_location *out)
{
    out->tt_device = 0;
    out->tt_port = 0;
    out->tt_multi = 0;
    if (d->owner < 0) {
        out->root_port = d->port;
        out->depth = 0;
        out->route = 0;
        return 0;
    }
    {
        const struct usb_device_state *hub = dev_at(d->owner);
        int tier = hub->where.depth;
        uint32_t nibble = (uint32_t)(d->port + 1);

        if (d->port + 1 > USB_HUB_PORT_MAX || tier >= USB_TREE_TIERS) {
            return -1;
        }
        out->root_port = hub->where.root_port;
        out->depth = tier + 1;
        if (d->speed == USB_SPEED_LOW || d->speed == USB_SPEED_FULL) {
            const struct usb_device_state *at = d;

            while (at->owner >= 0) {
                const struct usb_device_state *above = dev_at(at->owner);

                if (above->speed == USB_SPEED_HIGH) {
                    out->tt_device = above->slot;
                    out->tt_port = at->port + 1;
                    out->tt_multi = above->hub_multi;
                    break;
                }
                at = above;
            }
        }
        if (nibble > 15u) {
            if (out->tt_device == 0 || out->tt_device != hub->slot ||
                (uint32_t)out->tt_port != nibble) {
                return -1;
            }
            nibble = 15u;
        }
        out->route = hub->where.route | (nibble << (4 * tier));
    }
    return 0;
}

/** Whether anything below hub `hub` is still on its way out. */
static int subtree_closing(int hub)
{
    int i;

    for (i = 0; i < USB_MAX_DEVICES; i++) {
        if (dev_at(i)->owner == hub && dev_at(i)->state != ST_FREE &&
            dev_at(i)->state != ST_TOMBSTONE) {
            return 1;
        }
    }
    return 0;
}

/** Remember port `port` as refused, a root port of `hc` for `owner` -1 and else
 * one of the hub at entry `owner`, until what is plugged in there leaves. */
static void port_refuse(struct xhci_ctrl *hc, int owner, int port)
{
    if (port < 0 || port >= 32) {
        return;
    }
    if (owner >= 0) {
        dev_at(owner)->refused |= (uint32_t)1u << port;
    } else {
        port_refused[xhci_number(hc)] |= (uint32_t)1u << port;
    }
}

/**
 * Fail a device with `why` in the record and close its slot, retaining any
 * outstanding command; its class driver is told, and a hub's devices are
 * taken down.
 *
 * Cleanup consumes the command's result before releasing its turn or the
 * device record, so a late Enable Slot result can be closed. The port, not
 * the entry, is remembered as refused, a hub's port on the hub's own record,
 * so devices this kernel cannot drive do not spend the table that a device a
 * person plugs in needs. A failure once the controller's interrupts are on
 * calls `xhci_state_record`, which records the controller's registers the
 * first time only. The device's mutex is held.
 */
static void fail(struct usb_device_state *d, const char *why)
{
    klog(KLOG_WARN, "usb", "device: port %s: %s", path_of(d), why);
    if (d->state == ST_RUNNING || d->state == ST_HALTED) {
        run_withdraw(d);
    }
    fn_gone_all(d);
    if (xhci_interrupts_on(d->hc)) {
        xhci_state_record(d->hc);
    }
    if (enumerating[bus_of(d)] == d->index) {
        d->abandoned = !xhci_command_free(d->hc);
        if (!d->abandoned) {
            enumerating[bus_of(d)] = -1;
        }
    }
    if (d->interface.kind == USB_KIND_STORAGE) {
        msc_detach(d->hc, d->slot);
    }
    if (d->interface.kind == USB_KIND_HUB) {
        hub_detach(d->index);
        subtree_gone(d->index);
    }
    hid_gone(d->index + 1);
    port_refuse(d->hc, d->owner, d->port);
    if (d->slot > 0 || d->abandoned) {
        d->state = ST_CLOSING;
        d->deadline = core_ms + STEP_MS;
        return;
    }
    d->state = ST_FREE;
}

/**
 * A device this kernel has no driver for: an ordinary note, and the same
 * teardown a failure gets.
 *
 * A laptop has a camera, a card reader and a fingerprint sensor on its
 * internal hub, and none of them is a fault; reporting each as one, at
 * warning level with a dump of the controller's registers, would make a
 * normal boot look broken. The port is still remembered so the table is not
 * spent on devices that will never be driven. The device's mutex is held.
 */
static void unsupported(struct usb_device_state *d)
{
    klog(KLOG_INFO, "usb", "device: port %s: %x:%x, class %d: no driver for it here", path_of(d),
         (int)d->vendor, (int)d->product, (int)d->interface.class_code);
    if (enumerating[bus_of(d)] == d->index) {
        enumerating[bus_of(d)] = -1;
    }
    hid_gone(d->index + 1);
    port_refuse(d->hc, d->owner, d->port);
    if (d->slot > 0) {
        d->state = ST_CLOSING;
        d->deadline = core_ms + STEP_MS;
        return;
    }
    d->state = ST_FREE;
}

/* ---- a configuration's functions ---- */

/* The blocks whose device record let them go while a request, a sleeper or
 * a function not yet detached still held them; `usb_core_step` frees each
 * once nothing does. */
static struct usb_cfg *cfg_dead;

/** `n` rounded up to a multiple of eight, for the arrays of a block. */
static uint32_t round8(uint32_t n)
{
    return (n + 7u) & ~7u;
}

/** Whether the descriptor at `buffer[offset]`, `size` bytes, is an
 * interface descriptor whole enough to read. */
static int is_interface(const uint8_t *buffer, int offset, int size)
{
    return size >= 9 && buffer[offset + 1] == DESC_INTERFACE;
}

/** The offset of the descriptor after the interface descriptor at
 * `offset` that ends its setting: the next interface or association
 * descriptor, or `length`. */
static int setting_end(const uint8_t *buffer, int length, int offset)
{
    offset += buffer[offset];
    while (offset + 2 <= length) {
        int size = buffer[offset];

        if (size < 2 || offset + size > length) {
            return offset;
        }
        if (buffer[offset + 1] == DESC_INTERFACE || buffer[offset + 1] == DESC_ASSOCIATION) {
            return offset;
        }
        offset += size;
    }
    return offset;
}

/** How many endpoint descriptors, other than endpoint zero's, the setting
 * from `from` to `to` has. */
static int setting_endpoints(const uint8_t *buffer, int from, int to)
{
    int count = 0;

    while (from + 2 <= to) {
        int size = buffer[from];

        if (size < 2) {
            break;
        }
        if (buffer[from + 1] == DESC_ENDPOINT && size >= 7 && (buffer[from + 2] & 0xF) != 0) {
            count++;
        }
        from += size;
    }
    return count;
}

/**
 * Fill `ep` from the endpoint descriptor at `desc` and the SuperSpeed
 * companion at `companion`, or NULL, for a device at `speed`: the periodic
 * endpoint's bursts, as `struct usb_endpoint` says. The packet size is the
 * low eleven bits of wMaxPacketSize; at high speed bits 12:11 are the
 * further transactions in a microframe.
 */
static void endpoint_from(const uint8_t *desc, const uint8_t *companion, int speed,
                          struct usb_endpoint *ep)
{
    int packet = desc[4] | (desc[5] << 8);

    k_memset(ep, 0, sizeof(*ep));
    ep->number = desc[2] & 0xF;
    ep->direction = (desc[2] & EP_ADDR_IN) ? USB_DIR_IN : USB_DIR_OUT;
    ep->type = desc[3] & EP_ATTR_TYPE_MASK;
    ep->max_packet = packet & 0x7FF;
    ep->interval = desc[6];
    if (ep->type != USB_EP_ISOCHRONOUS && ep->type != USB_EP_INTERRUPT) {
        if (companion && speed == USB_SPEED_SUPER) {
            ep->max_burst = companion[2];
        }
        return;
    }
    if (companion && speed == USB_SPEED_SUPER) {
        ep->max_burst = companion[2];
        ep->mult = ep->type == USB_EP_ISOCHRONOUS ? (companion[3] & 0x3) : 0;
        ep->max_esit_payload = companion[4] | (companion[5] << 8);
        return;
    }
    if (speed == USB_SPEED_HIGH) {
        ep->mult = (packet >> 11) & 0x3;
    }
    ep->max_esit_payload = ep->max_packet * (ep->mult + 1);
}

/** Fill the endpoints of the setting from `from` to `to` into `out`, in
 * descriptor order, each with the companion that follows it. */
static void setting_fill(const uint8_t *buffer, int from, int to, int speed,
                         struct usb_endpoint *out)
{
    int n = 0;

    while (from + 2 <= to) {
        int size = buffer[from];

        if (size < 2) {
            break;
        }
        if (buffer[from + 1] == DESC_ENDPOINT && size >= 7 && (buffer[from + 2] & 0xF) != 0) {
            const uint8_t *companion = 0;
            int next = from + size;

            if (next + 6 <= to && buffer[next] >= 6 && buffer[next + 1] == DESC_SS_COMPANION) {
                companion = &buffer[next];
            }
            endpoint_from(&buffer[from], companion, speed, &out[n++]);
        }
        from += size;
    }
}

/** The bit of interface number `n` in a map of 256. */
static int map_has(const uint32_t *map, int n)
{
    return (map[n >> 5] >> (n & 31)) & 1;
}

/** Set the bit of interface number `n` in a map of 256. */
static void map_set(uint32_t *map, int n)
{
    map[n >> 5] |= (uint32_t)1u << (n & 31);
}

/**
 * The interface association that names interface `number` in the
 * configuration `buffer`, `length` bytes: the offset of the first one whose
 * range holds it, as Linux's `find_iad` takes it, or -1.
 */
static int association_of(const uint8_t *buffer, int length, int number)
{
    int offset = 0;

    while (offset + 2 <= length) {
        int size = buffer[offset];

        if (size < 2 || offset + size > length) {
            break;
        }
        if (buffer[offset + 1] == DESC_ASSOCIATION && size >= 8 && buffer[offset + 3] != 0 &&
            number >= buffer[offset + 2] && number < buffer[offset + 2] + buffer[offset + 3]) {
            return offset;
        }
        offset += size;
    }
    return -1;
}

/* The place of the next record of each kind in a block `cfg_build` fills,
 * and the maps of 256 interface numbers it works from. */
struct cfg_fill {
    struct usb_function_interface *ifs;
    struct usb_altsetting *sets;
    struct usb_endpoint *eps;
    struct class_endpoint *ceps;
    int at_if, at_set, at_ep, at_cep;
    int speed;
    uint32_t seen[8];      /* the interfaces the configuration has */
    uint32_t placed[8];    /* those already put in a function */
    const uint32_t *taken; /* those the hub, HID and storage drivers took */
};

/** Count the alternate settings, endpoints and interface numbers of the
 * configuration `config`, `length` bytes, marking each number in `seen`. */
static void cfg_count(const uint8_t *config, int length, uint32_t *seen, int *settings,
                      int *endpoints, int *numbers)
{
    int offset;

    for (offset = 0; offset + 2 <= length;) {
        int dsize = config[offset];

        if (dsize < 2 || offset + dsize > length) {
            break;
        }
        if (is_interface(config, offset, dsize)) {
            (*settings)++;
            *endpoints +=
                setting_endpoints(config, offset + dsize, setting_end(config, length, offset));
            if (!map_has(seen, config[offset + 2])) {
                map_set(seen, config[offset + 2]);
                (*numbers)++;
            }
        }
        offset += dsize;
    }
}

/** Fill `fi` with every alternate setting of interface `member` of `cfg`'s
 * configuration, setting zero first, each with its endpoints. */
static void cfg_interface(struct usb_cfg *cfg, struct cfg_fill *at,
                          struct usb_function_interface *fi, int member)
{
    const uint8_t *config = cfg->bytes;
    int length = cfg->length;
    int offset;

    fi->number = member;
    fi->setting = &at->sets[at->at_set];
    for (offset = 0; offset + 2 <= length;) {
        int dsize = config[offset];
        struct usb_altsetting *as;
        int end;

        if (dsize < 2 || offset + dsize > length) {
            break;
        }
        if (!is_interface(config, offset, dsize) || config[offset + 2] != member) {
            offset += dsize;
            continue;
        }
        as = &at->sets[at->at_set++];
        end = setting_end(config, length, offset);
        as->number = config[offset + 3];
        as->class_code = config[offset + 5];
        as->subclass = config[offset + 6];
        as->protocol = config[offset + 7];
        as->extra = &config[offset + dsize];
        as->extra_length = end - (offset + dsize);
        as->endpoints = setting_endpoints(config, offset + dsize, end);
        as->endpoint = &at->eps[at->at_ep];
        setting_fill(config, offset + dsize, end, at->speed, as->endpoint);
        at->at_ep += as->endpoints;
        if (as->number == 0 && fi->settings > 0) {
            struct usb_altsetting swap = fi->setting[0];

            fi->setting[0] = *as;
            *as = swap;
        }
        fi->settings++;
        offset += dsize;
    }
}

/** The most endpoints the function `fs` can have open at once: each of its
 * interfaces' most in any one setting, summed. */
static int fn_most_endpoints(const struct class_fn *fs)
{
    int member, k, total = 0;

    for (member = 0; member < fs->f.interfaces; member++) {
        int most = 0;

        for (k = 0; k < fs->f.interface[member].settings; k++) {
            if (fs->f.interface[member].setting[k].endpoints > most) {
                most = fs->f.interface[member].setting[k].endpoints;
            }
        }
        total += most;
    }
    return total;
}

/** Fill `fs` with the function of `cfg` that interface `number` begins: the
 * interfaces of the association that names it, or it alone. */
static void cfg_function(struct usb_cfg *cfg, struct cfg_fill *at, struct class_fn *fs, int number)
{
    const uint8_t *config = cfg->bytes;
    int iad = association_of(config, cfg->length, number);
    int first = iad >= 0 ? config[iad + 2] : number;
    int count = iad >= 0 ? config[iad + 3] : 1;
    int member;

    fs->cfg = cfg;
    fs->f.interface = &at->ifs[at->at_if];
    for (member = first; member < first + count && member < 256; member++) {
        if (!map_has(at->seen, member) || map_has(at->placed, member)) {
            continue;
        }
        map_set(at->placed, member);
        if (map_has(at->taken, member)) {
            fs->excluded = 1;
        }
        cfg_interface(cfg, at, &at->ifs[at->at_if++], member);
        fs->f.interfaces++;
    }
    fs->eps = fn_most_endpoints(fs);
    fs->ep = &at->ceps[at->at_cep];
    at->at_cep += fs->eps;
    if (iad >= 0) {
        fs->f.class_code = config[iad + 4];
        fs->f.subclass = config[iad + 5];
        fs->f.protocol = config[iad + 6];
    } else {
        fs->f.class_code = fs->f.interface[0].setting[0].class_code;
        fs->f.subclass = fs->f.interface[0].setting[0].subclass;
        fs->f.protocol = fs->f.interface[0].setting[0].protocol;
    }
}

/**
 * Make the block of the configuration `config`, `length` bytes, which a
 * device at `speed` sent: a copy of the bytes and every function in it,
 * each with every alternate setting of its interfaces, alternate setting
 * zero first, and their endpoints. A function is the interfaces an
 * interface association names, or an interface no association names. One
 * with an interface in `taken`, a map of 256 interface numbers the hub, HID
 * and storage drivers took, is marked `excluded`. NULL when no memory could
 * be had.
 *
 * The descriptors are walked by their own lengths, as `usb_parse_config`
 * walks them, and the walk ends at one shorter than two bytes or past the
 * end.
 */
static struct usb_cfg *cfg_build(const uint8_t *config, int length, int speed,
                                 const uint32_t *taken)
{
    struct cfg_fill at;
    int settings = 0, endpoints = 0, numbers = 0;
    int number, k;
    uint32_t o_fn, o_if, o_set, o_ep, o_cep, o_bytes;
    struct usb_cfg *cfg;

    k_memset(&at, 0, sizeof(at));
    at.speed = speed;
    at.taken = taken;
    cfg_count(config, length, at.seen, &settings, &endpoints, &numbers);
    /* At most one function per interface; the records of an endpoint a
     * function keeps open, at most one per endpoint descriptor. */
    o_fn = round8(sizeof(struct usb_cfg));
    o_if = o_fn + round8((uint32_t)numbers * sizeof(struct class_fn));
    o_set = o_if + round8((uint32_t)numbers * sizeof(struct usb_function_interface));
    o_ep = o_set + round8((uint32_t)settings * sizeof(struct usb_altsetting));
    o_cep = o_ep + round8((uint32_t)endpoints * sizeof(struct usb_endpoint));
    o_bytes = o_cep + round8((uint32_t)endpoints * sizeof(struct class_endpoint));
    cfg = (struct usb_cfg *)kzalloc(o_bytes + (uint32_t)length);
    if (!cfg) {
        return 0;
    }
    cfg->fn = (struct class_fn *)(void *)((uint8_t *)cfg + o_fn);
    at.ifs = (struct usb_function_interface *)(void *)((uint8_t *)cfg + o_if);
    at.sets = (struct usb_altsetting *)(void *)((uint8_t *)cfg + o_set);
    at.eps = (struct usb_endpoint *)(void *)((uint8_t *)cfg + o_ep);
    at.ceps = (struct class_endpoint *)(void *)((uint8_t *)cfg + o_cep);
    cfg->bytes = (uint8_t *)cfg + o_bytes;
    cfg->length = length;
    k_memcpy(cfg->bytes, config, (size_t)length);

    for (number = 0; number < 256; number++) {
        if (map_has(at.seen, number) && !map_has(at.placed, number)) {
            cfg_function(cfg, &at, &cfg->fn[cfg->functions++], number);
        }
    }
    for (k = 0; k < at.at_if && cfg->ifaces < USB_SYS_INTERFACES; k++) {
        cfg->iface[cfg->ifaces].number = at.ifs[k].number;
        cfg->iface[cfg->ifaces].class_code = at.ifs[k].setting[0].class_code;
        cfg->iface[cfg->ifaces].subclass = at.ifs[k].setting[0].subclass;
        cfg->iface[cfg->ifaces].protocol = at.ifs[k].setting[0].protocol;
        cfg->ifaces++;
    }
    return cfg;
}

/* ---- the class drivers ---- */

/*
 * What a call from process context and a pass both change: a function's
 * `gone` and `detached`, the transfers its endpoints have out, the beginning
 * and the end of its change of setting, and the device's requests for
 * endpoint zero, with each count of who holds what. Taken with interrupts off,
 * as Linux's `hcd_urb_list_lock` (drivers/usb/core/hcd.c:99), with a
 * device's mutex or without one; only a controller's lock is taken inside it,
 * and a driver is called with it let go.
 */
static struct spinlock class_lock = SPINLOCK_INIT_NAMED("usb_class");

#ifndef RACH2_HOSTTEST
/* The processes asleep in a `_wait` call, each until its own request or
 * change has ended, which a pass wakes them all for. */
static wait_queue_t class_queue;

/** Wake every process asleep in a `_wait` call to look at its condition. */
static void class_wake(void)
{
    wq_wake_all(&class_queue);
}

/** Have the USB thread take up what the caller has asked of it, and sleep,
 * in process context, until `done(arg)` holds. */
static void class_sleep(int (*done)(void *), void *arg)
{
    usb_kick();
    (void)wq_wait_event_nointr(&class_queue, done, arg);
}
#endif

/** Whether the block `cfg` can be freed: its record let it go, nothing
 * holds it, and every function attached has been detached. */
static int cfg_freeable(const struct usb_cfg *cfg)
{
    uint32_t flags = spin_lock_irqsave(&class_lock);
    int k, held = cfg->refs > 0;

    spin_unlock_irqrestore(&class_lock, flags);
    if (!cfg->released || held) {
        return 0;
    }
    for (k = 0; k < cfg->functions; k++) {
        if (cfg->fn[k].attached && !cfg->fn[k].detached) {
            return 0;
        }
    }
    return 1;
}

/** The device record lets go of its block: free it now, or keep it on
 * `cfg_dead` until what holds it lets go. A NULL `cfg` is nothing. */
static void cfg_release(struct usb_cfg *cfg)
{
    if (!cfg) {
        return;
    }
    cfg->released = 1;
    if (cfg_freeable(cfg)) {
        kfree(cfg);
        return;
    }
    cfg->next = cfg_dead;
    cfg_dead = cfg;
}

/** Free each block on `cfg_dead` that nothing holds any more. */
static void cfg_reap(void)
{
    struct usb_cfg **at = &cfg_dead;

    while (*at) {
        struct usb_cfg *cfg = *at;

        if (cfg_freeable(cfg)) {
            *at = cfg->next;
            kfree(cfg);
        } else {
            at = &cfg->next;
        }
    }
}

/** Whether `fs` can take a call now: attached, not gone and not detached.
 * `class_lock` is held. */
static int fn_live(const struct class_fn *fs)
{
    return fs->attached && !fs->detached && !fs->f.gone;
}

/** Hold the block of `fs` for a call from process context: 0, or -ENODEV
 * when `fs` takes no more calls. */
static int cfg_hold(struct class_fn *fs)
{
    uint32_t flags = spin_lock_irqsave(&class_lock);
    int live = fn_live(fs);

    if (live) {
        fs->cfg->refs++;
    }
    spin_unlock_irqrestore(&class_lock, flags);
    return live ? 0 : -ENODEV;
}

/** Let go of the hold on `cfg` that `cfg_hold` took; a later pass may free
 * it. */
static void cfg_put(struct usb_cfg *cfg)
{
    uint32_t flags = spin_lock_irqsave(&class_lock);

    cfg->refs--;
    spin_unlock_irqrestore(&class_lock, flags);
}

int usb_core_function_get(struct usb_function *function)
{
    return cfg_hold((struct class_fn *)function);
}

void usb_core_function_put(struct usb_function *function)
{
    cfg_put(((struct class_fn *)function)->cfg);
}

/** Let go of one reference to the request `r`, freeing it with the last,
 * which lets go of its block's. */
static void request_put(struct class_request *r)
{
    uint32_t flags = spin_lock_irqsave(&class_lock);
    int last = --r->refs == 0;

    if (last) {
        r->cfg->refs--;
    }
    spin_unlock_irqrestore(&class_lock, flags);
    if (last) {
        kfree(r);
    }
}

/** End the request `r` with `result` and wake its sleeper; a request ended
 * already keeps its result. */
static void request_end(struct class_request *r, int result)
{
    uint32_t flags = spin_lock_irqsave(&class_lock);
    int ended = r->done;

    if (!ended) {
        r->result = result;
        r->done = 1;
    }
    spin_unlock_irqrestore(&class_lock, flags);
    if (!ended) {
        class_wake();
    }
}

/** A request for SET_INTERFACE or a class driver: `setup`, and a data
 * stage of `length` bytes after the record, with one reference, taken from
 * the heap; NULL when none could be had. The caller holds `cfg`, or is a
 * pass. */
static struct class_request *request_new(struct usb_cfg *cfg, const uint8_t *setup, uint32_t length)
{
    struct class_request *r =
        (struct class_request *)kzalloc(round8(sizeof(*r)) + (length ? length : 1u));
    uint32_t flags;

    if (!r) {
        return 0;
    }
    r->data = (uint8_t *)r + round8(sizeof(*r));
    r->cfg = cfg;
    r->refs = 1;
    r->length = length;
    r->direction = (setup[0] & 0x80) ? USB_DIR_IN : USB_DIR_OUT;
    k_memcpy(r->setup, setup, 8);
    flags = spin_lock_irqsave(&class_lock);
    cfg->refs++;
    spin_unlock_irqrestore(&class_lock, flags);
    return r;
}

/** Queue the request `r` for endpoint zero of the device of `fs`, a reference
 * taken for the passes. Returns 0, or -ENODEV when `fs` takes no more
 * calls. */
static int request_queue(struct class_fn *fs, struct class_request *r)
{
    struct usb_cfg *cfg = fs->cfg;
    uint32_t flags = spin_lock_irqsave(&class_lock);
    int live = fn_live(fs);

    if (live) {
        r->refs++;
        r->next = 0;
        if (cfg->queue_tail) {
            cfg->queue_tail->next = r;
        } else {
            cfg->queue = r;
        }
        cfg->queue_tail = r;
    }
    spin_unlock_irqrestore(&class_lock, flags);
    return live ? 0 : -ENODEV;
}

/** Take the oldest request off the queue of `cfg`, with the passes'
 * reference, or NULL. In a pass, which alone takes one off. */
static struct class_request *request_take(struct usb_cfg *cfg)
{
    uint32_t flags = spin_lock_irqsave(&class_lock);
    struct class_request *r = cfg->queue;

    if (r) {
        cfg->queue = r->next;
        if (!cfg->queue) {
            cfg->queue_tail = 0;
        }
    }
    spin_unlock_irqrestore(&class_lock, flags);
    return r;
}

/** The function of `d` and its endpoint record whose handle is `dci`, in
 * `*out`; NULL when no function attached has it open. */
static struct class_fn *fn_of_endpoint(struct usb_device_state *d, int dci,
                                       struct class_endpoint **out)
{
    int k, e;

    if (!d->cfg || dci <= 1) {
        return 0;
    }
    for (k = 0; k < d->cfg->functions; k++) {
        struct class_fn *fs = &d->cfg->fn[k];

        if (!fs->attached) {
            continue;
        }
        for (e = 0; e < fs->eps; e++) {
            if (fs->ep[e].dci == dci) {
                *out = &fs->ep[e];
                return fs;
            }
        }
    }
    return 0;
}

/** Give the driver of `fs`, until it is detached, the completion `c`. */
static void fn_deliver(struct class_fn *fs, const struct usb_completion *c)
{
    if (fs->attached && !fs->detached && fs->f.driver->completion) {
        fs->f.driver->completion(&fs->f, c);
    }
}

/**
 * Report as failed, in the order they were given, the transfers the
 * controller had on the endpoint `ep` of `fs` and retired without a report,
 * as a stop's or a disabled slot's retirement leaves them. An isochronous
 * transfer's packets are each marked failed with no bytes.
 */
static void fn_retire(struct usb_device_state *d, struct class_fn *fs, struct class_endpoint *ep)
{
    for (;;) {
        struct usb_completion c;
        uint32_t flags;
        int at;

        k_memset(&c, 0, sizeof(c));
        flags = spin_lock_irqsave(&class_lock);
        if (ep->out == 0) {
            spin_unlock_irqrestore(&class_lock, flags);
            return;
        }
        at = ep->head;
        c.hc = d->hc;
        c.device = d->slot;
        c.endpoint = ep->dci;
        c.status = USB_XFER_FAILED;
        c.length = ep->length[at];
        c.residual = ep->length[at];
        c.generation = ep->generation[at];
        c.iso = ep->transfer[at];
        ep->head = (ep->head + 1) % USB_ISO_IN_FLIGHT;
        ep->out--;
        spin_unlock_irqrestore(&class_lock, flags);
        if (c.iso) {
            int p;

            for (p = 0; p < c.iso->count; p++) {
                c.iso->packets[p].actual = 0;
                c.iso->packets[p].status = USB_XFER_FAILED;
            }
        }
        fn_deliver(fs, &c);
    }
}

/** Whether the isochronous transfer `iso` is among those `ep` has out.
 * `class_lock` is held. */
static int ep_holds(const struct class_endpoint *ep, const struct usb_iso_transfer *iso)
{
    int k;

    for (k = 0; k < ep->out; k++) {
        if (ep->transfer[(ep->head + k) % USB_ISO_IN_FLIGHT] == iso) {
            return 1;
        }
    }
    return 0;
}

/**
 * Route the completion `c` of `d` to the function that has its endpoint
 * open: the oldest transfer of the endpoint's is the one that ended, since
 * an endpoint's transfers end in their order. An isochronous report of a
 * transfer not out, which the core reported failed itself once a stop's
 * grace ran out, is dropped. Returns 0 when no function has the endpoint,
 * and the completion is someone else's.
 */
static int fn_completion(struct usb_device_state *d, const struct usb_completion *c)
{
    struct class_endpoint *ep;
    struct class_fn *fs = fn_of_endpoint(d, c->endpoint, &ep);
    uint32_t flags;
    int known;

    if (!fs) {
        return 0;
    }
    flags = spin_lock_irqsave(&class_lock);
    known = !ep->iso || ep_holds(ep, c->iso);
    if (known && ep->out > 0) {
        ep->head = (ep->head + 1) % USB_ISO_IN_FLIGHT;
        ep->out--;
    }
    spin_unlock_irqrestore(&class_lock, flags);
    if (known) {
        fn_deliver(fs, c);
    }
    return 1;
}

/** Fill the identity of `d` into its functions' records, for their
 * drivers: its controller, slot, entry, speed, IDs and configuration. */
static void fn_identify(struct usb_device_state *d)
{
    int k;

    for (k = 0; d->cfg && k < d->cfg->functions; k++) {
        struct usb_function *f = &d->cfg->fn[k].f;

        f->hc = d->hc;
        f->device = d->slot;
        f->index = d->index;
        f->speed = d->speed;
        f->vendor = d->vendor;
        f->product = d->product;
        f->release = d->release;
        f->config = d->cfg->length >= 9 ? d->cfg->bytes[5] : 0;
    }
}

/**
 * Offer each function of `d` the HID, hub and storage drivers did not take
 * to the class drivers, in the order of `usb_class_drivers`, and keep the
 * first that matches. Returns how many matched.
 */
static int fn_match(struct usb_device_state *d)
{
    int k, n, matched = 0;

    fn_identify(d);
    for (k = 0; d->cfg && k < d->cfg->functions; k++) {
        struct class_fn *fs = &d->cfg->fn[k];

        if (fs->excluded) {
            continue;
        }
        for (n = 0; usb_class_drivers[n]; n++) {
            if (usb_class_drivers[n]->match && usb_class_drivers[n]->match(&fs->f)) {
                fs->f.driver = usb_class_drivers[n];
                matched++;
                break;
            }
        }
    }
    return matched;
}

/**
 * The `n`th endpoint of alternate setting zero, counting across the
 * functions of `d` a driver matched, with its function and its interface's
 * index there; 0 past the last. Enumeration opens them in this order.
 */
static int fn_nth_endpoint(struct usb_device_state *d, int n, struct class_fn **fs_out,
                           int *iface_out, const struct usb_endpoint **ep_out)
{
    int k, i;

    for (k = 0; d->cfg && k < d->cfg->functions; k++) {
        struct class_fn *fs = &d->cfg->fn[k];

        if (!fs->f.driver) {
            continue;
        }
        for (i = 0; i < fs->f.interfaces; i++) {
            const struct usb_altsetting *as = &fs->f.interface[i].setting[0];

            if (n < as->endpoints) {
                *fs_out = fs;
                *iface_out = i;
                *ep_out = &as->endpoint[n];
                return 1;
            }
            n -= as->endpoints;
        }
    }
    return 0;
}

/** Record the endpoint `ep` of interface `iface` of `fs` as open, in a free
 * record. `class_lock` is held, or `fs` is not yet attached. */
static void fn_endpoint_open(struct class_fn *fs, int iface, const struct usb_endpoint *ep)
{
    int e;

    for (e = 0; e < fs->eps; e++) {
        if (fs->ep[e].dci == 0) {
            k_memset(&fs->ep[e], 0, sizeof(fs->ep[e]));
            fs->ep[e].dci = USB_ENDPOINT_HANDLE(ep->number, ep->direction);
            fs->ep[e].iface = iface;
            fs->ep[e].iso = ep->type == USB_EP_ISOCHRONOUS;
            return;
        }
    }
}

/**
 * Attach each function of `d` a driver matched and has not been offered, its
 * alternate setting zero in use and its endpoints open. Returns how many
 * drivers have theirs, and sets `*waits` when one found no memory and is to be
 * offered its function again (`memory_again`); a driver that refused is called
 * no more for that function.
 */
static int fn_attach_all(struct usb_device_state *d, int *waits)
{
    int k, rc, attached = 0;

    *waits = 0;
    for (k = 0; d->cfg && k < d->cfg->functions; k++) {
        struct class_fn *fs = &d->cfg->fn[k];

        if (!fs->f.driver || fs->attached || fs->refused) {
            attached += fs->attached;
            continue;
        }
        fs->f.gone = 0;
        fs->attached = 1; /* so that `attach` may submit */
        rc = fs->f.driver->attach(&fs->f);
        if (rc == 0) {
            attached++;
            klog(KLOG_INFO, "usb", "device: port %s: interface %d: %s", path_of(d),
                 fs->f.interface[0].number, fs->f.driver->name);
            continue;
        }
        fs->attached = 0;
        if (rc == -ENOMEM) {
            memory_again(d);
            *waits = 1;
            continue;
        }
        fs->refused = 1;
        klog(KLOG_INFO, "usb", "device: port %s: interface %d: %s refused it", path_of(d),
             fs->f.interface[0].number, fs->f.driver->name);
    }
    return attached;
}

/** End the change of setting on `fs` with `result` and wake its caller,
 * which still owns the job slot. */
static void job_end(struct class_fn *fs, int result)
{
    uint32_t flags;

    if (fs->job.request) {
        request_put(fs->job.request);
        fs->job.request = 0;
    }
    flags = spin_lock_irqsave(&class_lock);
    fs->job.step = 0;
    fs->job.result = result;
    fs->job.done = 1;
    spin_unlock_irqrestore(&class_lock, flags);
    class_wake();
}

/** Whether `fs` has a change of setting for the passes to take on, which
 * they then change alone until `job_end`. */
static int job_waits(struct class_fn *fs)
{
    uint32_t flags = spin_lock_irqsave(&class_lock);
    int step = fs->job.step;

    spin_unlock_irqrestore(&class_lock, flags);
    return step != 0;
}

/**
 * The first step of a removal, in a pass: mark each function of `d` a
 * driver took gone, so every later call returns -ENODEV, end the requests
 * of the class drivers with -ENODEV and every change of setting with it,
 * waking their sleepers, and then call each driver's `gone`. A request the
 * controller has stays the passes' until its endpoint is stopped.
 */
static void fn_gone_all(struct usb_device_state *d)
{
    struct usb_cfg *cfg = d->cfg;
    struct class_request *r;
    uint32_t flags;
    int k, any = 0;

    if (!cfg) {
        return;
    }
    flags = spin_lock_irqsave(&class_lock);
    for (k = 0; k < cfg->functions; k++) {
        if (cfg->fn[k].attached && !cfg->fn[k].f.gone) {
            cfg->fn[k].f.gone = 1;
            any = 1;
        }
    }
    spin_unlock_irqrestore(&class_lock, flags);
    if (!any) {
        return;
    }
    for (k = 0; k < cfg->functions; k++) {
        if (cfg->fn[k].attached && job_waits(&cfg->fn[k])) {
            job_end(&cfg->fn[k], -ENODEV);
        }
    }
    while ((r = request_take(cfg)) != 0) {
        request_end(r, -ENODEV);
        request_put(r);
    }
    if (cfg->out) {
        request_end(cfg->out, -ENODEV);
    }
    class_wake();
    for (k = 0; k < cfg->functions; k++) {
        struct class_fn *fs = &cfg->fn[k];

        if (fs->attached && fs->f.driver->gone) {
            fs->f.driver->gone(&fs->f);
        }
    }
}

/** Call the `detach` of each function of `d` attached and not yet
 * detached, once. */
static void fn_detach_all(struct usb_device_state *d)
{
    int k;

    for (k = 0; d->cfg && k < d->cfg->functions; k++) {
        struct class_fn *fs = &d->cfg->fn[k];

        if (fs->attached && !fs->detached) {
            uint32_t flags = spin_lock_irqsave(&class_lock);

            fs->detached = 1;
            spin_unlock_irqrestore(&class_lock, flags);
            if (fs->f.driver->detach) {
                fs->f.driver->detach(&fs->f);
            }
        }
    }
}

/** How many transfers the functions of `d` attached, which take no more,
 * still have out. */
static int fn_out(const struct usb_device_state *d)
{
    int k, e, out = 0;

    for (k = 0; d->cfg && k < d->cfg->functions; k++) {
        const struct class_fn *fs = &d->cfg->fn[k];

        for (e = 0; fs->attached && e < fs->eps; e++) {
            if (fs->ep[e].dci) {
                out += fs->ep[e].out;
            }
        }
    }
    return out;
}

/**
 * Retire everything the functions of `d` had out, once its slot is given
 * back and the controller reaches none of it: each transfer reported as
 * failed, the request on endpoint zero let go; then detach each driver.
 */
static void fn_slot_closed(struct usb_device_state *d)
{
    int k, e;

    if (!d->cfg) {
        return;
    }
    for (k = 0; k < d->cfg->functions; k++) {
        struct class_fn *fs = &d->cfg->fn[k];

        for (e = 0; fs->attached && e < fs->eps; e++) {
            if (fs->ep[e].dci) {
                fn_retire(d, fs, &fs->ep[e]);
            }
        }
    }
    if (d->cfg->out) {
        request_end(d->cfg->out, -ENODEV);
        request_put(d->cfg->out);
        d->cfg->out = 0;
    }
    fn_detach_all(d);
}

/** Whether the removal of `d` has endpoints of its functions to stop. */
static int fn_stopping(const struct usb_device_state *d)
{
    int k;

    if (!d->cfg || d->cfg->stop_phase == 2) {
        return 0;
    }
    for (k = 0; k < d->cfg->functions; k++) {
        if (d->cfg->fn[k].attached) {
            return 1;
        }
    }
    return 0;
}

/**
 * One step of a removal's stops, in ST_CLOSING: quiesce each endpoint the
 * functions of `d` have open, and endpoint zero while a request of theirs
 * is on it, one at a time through `usb_core_endpoint_quiesce`. A stopped
 * endpoint's bulk and interrupt transfers are reported as failed at once;
 * its isochronous ones the controller reports, for STEP_MS, after which
 * they wait for the slot's Disable Slot. Once every stop has ended, the
 * drivers are detached when nothing is out.
 *
 * Returns 0 while a stop runs or the reports are awaited, and 1 when the
 * stops are over, every one done or one failed (`stop_failed`), and the
 * slot is to be disabled, which retires what is left.
 */
static int fn_stop_step(struct usb_device_state *d)
{
    struct usb_cfg *cfg = d->cfg;
    int k, e, answer;

    if (cfg->stop_phase == 0) {
        cfg->stop_phase = 1;
        cfg->grace = core_ms;
    }
    for (k = 0; k < cfg->functions; k++) {
        struct class_fn *fs = &cfg->fn[k];

        for (e = 0; fs->attached && e < fs->eps; e++) {
            struct class_endpoint *ep = &fs->ep[e];

            if (!ep->dci || ep->stopped) {
                continue;
            }
            answer = usb_core_endpoint_quiesce(d->hc, d->slot, ep->dci);
            if (answer == 0) {
                return 0;
            }
            if (answer < 0) {
                cfg->stop_failed = 1;
                cfg->stop_phase = 2;
                return 1;
            }
            ep->stopped = 1;
            if (!ep->iso) {
                fn_retire(d, fs, ep);
            } else if (ep->out > 0) {
                cfg->grace = core_ms + STEP_MS;
            }
        }
    }
    if (cfg->out) {
        answer = usb_core_endpoint_quiesce(d->hc, d->slot, 1);
        if (answer == 0) {
            return 0;
        }
        if (answer < 0) {
            cfg->stop_failed = 1;
            cfg->stop_phase = 2;
            return 1;
        }
        request_end(cfg->out, -ENODEV);
        request_put(cfg->out);
        cfg->out = 0;
        cfg->ep0_quiesce = 0;
    }
    if (fn_out(d) > 0 && (int32_t)(core_ms - cfg->grace) < 0) {
        return 0;
    }
    cfg->stop_phase = 2;
    if (fn_out(d) == 0) {
        fn_detach_all(d);
    }
    return 1;
}

/** Whether a class driver matched a function of `d`. */
static int fn_matched(const struct usb_device_state *d)
{
    int k;

    for (k = 0; d->cfg && k < d->cfg->functions; k++) {
        if (d->cfg->fn[k].f.driver) {
            return 1;
        }
    }
    return 0;
}

/** How many functions of `d` have their driver. */
static int fn_attached(const struct usb_device_state *d)
{
    int k, attached = 0;

    for (k = 0; d->cfg && k < d->cfg->functions; k++) {
        attached += d->cfg->fn[k].attached;
    }
    return attached;
}

/** Have the functions of `d` the class drivers matched attached once /sys
 * shows `d`, as Linux probes a driver after the device is added, or after
 * ATTACH_WAIT_MS (`class_step`). */
static void fn_attach_later(struct usb_device_state *d)
{
    if (fn_matched(d)) {
        d->cfg->attach_pending = 1;
        d->cfg->attach_by = core_ms + ATTACH_WAIT_MS;
    }
}

/** Give up the running device `d` from the class drivers' side, `why` in
 * the record: it is closed as `usb_core_device_drop` closes one. */
static void class_drop(struct usb_device_state *d, const char *why)
{
    if (d->state == ST_RUNNING || d->state == ST_HALTED) {
        klog(KLOG_WARN, "usb", "device: port %s: %s; its port is enumerated again", path_of(d),
             why);
        device_gone(d->index);
    }
}

/**
 * Move the class drivers' requests on endpoint zero of the running device
 * `d` along by one step: take the answer to the one the controller has,
 * or end it at its deadline, quiesce the endpoint after one that failed or
 * timed out, and give the controller the next. Endpoint zero is shared with
 * the HID driver's output reports, so a request goes out only while none of
 * those is out or being recovered from, and one of those only while no
 * request is (`output_step`). `d` may have been closed on return.
 */
static void ep0_step(struct usb_device_state *d)
{
    struct usb_cfg *cfg = d->cfg;
    struct class_request *r;
    struct usb_transfer t;
    int answer;

    if (cfg->ep0_quiesce) {
        answer = usb_core_endpoint_quiesce(d->hc, d->slot, 1);
        if (answer == 0) {
            return;
        }
        cfg->ep0_quiesce = 0;
        cfg->have_ep0 = 0;
        if (cfg->out) {
            request_end(cfg->out, -EIO);
            request_put(cfg->out);
            cfg->out = 0;
        }
        if (answer < 0) {
            class_drop(d, "its control endpoint would not reset after a failed request");
            return;
        }
    }
    if (cfg->out) {
        r = cfg->out;
        if (cfg->have_ep0) {
            const struct usb_completion *c = &cfg->ep0_done;

            cfg->have_ep0 = 0;
            if (c->status == USB_XFER_OK || c->status == USB_XFER_SHORT) {
                request_end(r, (int)(c->length - c->residual));
            } else {
                request_end(r, c->status == USB_XFER_STALLED ? -EPIPE : -EIO);
                cfg->ep0_quiesce = 1;
            }
            request_put(r);
            cfg->out = 0;
        } else if ((int32_t)(core_ms - r->deadline) >= 0) {
            /* The controller keeps the transfer until the quiesce. */
            request_end(r, -ETIMEDOUT);
            cfg->ep0_quiesce = 1;
        }
        return;
    }
    if (!cfg->queue || d->output_out || d->output_quiesce ||
        (d->quiesce_stage != 0 && d->quiesce_dci == 1)) {
        return;
    }
    r = cfg->queue;
    t.setup = r->setup;
    t.buffer = r->length ? r->data : 0;
    t.length = r->length;
    t.direction = r->direction;
    t.generation = CLASS_GENERATION | (++cfg->sequence & ~CLASS_GENERATION);
    if (xhci_submit(d->hc, d->slot, 1, &t) != 0) {
        return; /* the endpoint is busy; the next step tries again */
    }
    cfg->out = request_take(cfg);
    r->generation = t.generation;
    r->deadline = core_ms + CONTROL_WAIT_MS;
}

/** Whether a class driver's request has endpoint zero of `d`, or one is
 * waiting for it, so that the HID driver's output reports wait. */
static int ep0_busy(const struct usb_device_state *d)
{
    return d->cfg && (d->cfg->out || d->cfg->queue || d->cfg->ep0_quiesce);
}

/** Take the completion `c` on endpoint zero of `d`, marked as a class
 * driver's request's, for the request the controller has. */
static void ep0_completion(struct usb_device_state *d, const struct usb_completion *c)
{
    if (d->cfg && d->cfg->out && d->cfg->out->generation == c->generation) {
        d->cfg->ep0_done = *c;
        d->cfg->have_ep0 = 1;
    }
}

/** The endpoint records of interface `iface` of `fs` in use, their handles
 * into `dcis`; returns how many. */
static int job_old(const struct class_fn *fs, int iface, int *dcis)
{
    int e, n = 0;

    for (e = 0; e < fs->eps; e++) {
        if (fs->ep[e].dci && fs->ep[e].iface == iface) {
            dcis[n++] = fs->ep[e].dci;
        }
    }
    return n;
}

/** Take the turn at `d`'s controller's one command for a change of setting:
 * 1 when `d` has it, 0 while another device, a quiesce of `d`'s own or
 * another command has it. A change holds the turn only from its exchange's
 * issue to its answer, so a turn held under `d`'s entry is not the
 * change's. */
static int job_turn(struct usb_device_state *d)
{
    if (enumerating[bus_of(d)] >= 0 || d->quiesce_stage != 0 || !xhci_command_free(d->hc)) {
        return 0;
    }
    enumerating[bus_of(d)] = d->index;
    return 1;
}

/**
 * Exchange the endpoints of interface `iface` of `fs` for those of its
 * setting `to`, by one Configure Endpoint (`xhci_endpoints_reconfigure`);
 * returns 0 when the command was issued, with the device's command turn
 * held.
 */
static int job_exchange(struct usb_device_state *d, struct class_fn *fs, int iface, int to)
{
    int drop[32];
    int drops = job_old(fs, iface, drop);
    const struct usb_altsetting *as = &fs->f.interface[iface].setting[to];

    return xhci_endpoints_reconfigure(d->hc, d->slot, drop, drops, as->endpoint, as->endpoints);
}

/** The exchange of `job_exchange` succeeded: the records of interface
 * `iface` of `fs` now name its setting `to`'s endpoints, each with nothing
 * out. */
static void job_records(struct class_fn *fs, int iface, int to)
{
    const struct usb_altsetting *as = &fs->f.interface[iface].setting[to];
    uint32_t flags = spin_lock_irqsave(&class_lock);
    int e;

    for (e = 0; e < fs->eps; e++) {
        if (fs->ep[e].iface == iface) {
            fs->ep[e].dci = 0;
        }
    }
    for (e = 0; e < as->endpoints; e++) {
        fn_endpoint_open(fs, iface, &as->endpoint[e]);
    }
    spin_unlock_irqrestore(&class_lock, flags);
}

/** The endpoints of interface `iface` of `fs` carry transfers again after
 * their quiesce, the exchange having been refused. */
static void job_unstop(struct class_fn *fs, int iface)
{
    int e;

    for (e = 0; e < fs->eps; e++) {
        if (fs->ep[e].dci && fs->ep[e].iface == iface) {
            fs->ep[e].stopped = 0;
        }
    }
}

/**
 * The step SJ_QUIESCE of the change of setting on `fs`: quiesce the old
 * setting's endpoints one at a time, report their bulk and interrupt
 * transfers failed at once, and give the controller STEP_MS to report the
 * isochronous ones before they are reported failed. Returns 1 when the
 * endpoints are quiet, 0 while not, and -1 when `d` was given up.
 */
static int job_quiesce(struct usb_device_state *d, struct class_fn *fs)
{
    struct class_job *job = &fs->job;
    int e, done;

    for (e = 0; e < fs->eps; e++) {
        struct class_endpoint *ep = &fs->ep[e];

        if (!ep->dci || ep->iface != job->iface || ep->stopped) {
            continue;
        }
        done = usb_core_endpoint_quiesce(d->hc, d->slot, ep->dci);
        if (done == 0) {
            return 0;
        }
        if (done < 0) {
            job_end(fs, -ENODEV);
            class_drop(d, "an endpoint would not stop for a change of setting");
            return -1;
        }
        ep->stopped = 1;
        if (!ep->iso) {
            fn_retire(d, fs, ep);
        } else if (ep->out > 0) {
            job->deadline = core_ms + STEP_MS;
        }
    }
    for (e = 0; e < fs->eps; e++) {
        struct class_endpoint *ep = &fs->ep[e];

        if (ep->dci && ep->iface == job->iface && ep->out > 0) {
            if ((int32_t)(core_ms - job->deadline) < 0) {
                return 0; /* the controller is still to report them */
            }
            fn_retire(d, fs, ep);
        }
    }
    return 1;
}

/**
 * The steps SJ_EXCHANGE and SJ_RESTORE of the change of setting on `fs`:
 * issue the Configure Endpoint that exchanges the interface's endpoints for
 * the new setting's, or puts the old setting's back. An interface with no
 * endpoints before or after needs no command. A refused exchange ends the
 * change with the old endpoints carrying transfers again; a refused
 * restore gives `d` up.
 */
static void job_issue(struct usb_device_state *d, struct class_fn *fs)
{
    struct class_job *job = &fs->job;
    struct usb_function_interface *fi = &fs->f.interface[job->iface];
    int restore = job->step == SJ_RESTORE;
    int to = restore ? fi->current : job->setting;
    int drop[32];

    if (job_old(fs, job->iface, drop) == 0 && fi->setting[to].endpoints == 0) {
        if (restore) {
            job_end(fs, job->error);
        } else {
            job->step = SJ_SET;
        }
        return;
    }
    if (!job_turn(d)) {
        return;
    }
    if (job_exchange(d, fs, job->iface, to) != 0) {
        enumerating[bus_of(d)] = -1;
        if (restore) {
            job_end(fs, -ENODEV);
            class_drop(d, "its old setting could not be put back");
            return;
        }
        job_unstop(fs, job->iface);
        job_end(fs, -EIO);
        return;
    }
    job->step = restore ? SJ_RESTORING : SJ_EXCHANGING;
    job->deadline = core_ms + XHCI_COMMAND_MS + STEP_MS;
}

/**
 * The steps SJ_EXCHANGING and SJ_RESTORING of the change of setting on
 * `fs`: take the controller's answer to the Configure Endpoint. The
 * exchange done, the records name the new endpoints and SET_INTERFACE
 * follows; refused, the change ends with -ENOSPC when the controller had no
 * bandwidth or resources and -EIO otherwise. The restore done, the change
 * ends with the error that called for it; refused, `d` is given up.
 */
static void job_answer(struct usb_device_state *d, struct class_fn *fs)
{
    struct class_job *job = &fs->job;
    struct usb_command_result result;
    int done;

    result.code = 0;
    done = xhci_command_done(d->hc, &result);
    if (done == 0 && (int32_t)(core_ms - job->deadline) < 0) {
        return;
    }
    enumerating[bus_of(d)] = -1;
    if (job->step == SJ_RESTORING) {
        if (done != 1) {
            job_end(fs, -ENODEV);
            class_drop(d, "its old setting could not be put back");
            return;
        }
        job_records(fs, job->iface, fs->f.interface[job->iface].current);
        job_end(fs, job->error);
        return;
    }
    if (done != 1) {
        job_unstop(fs, job->iface);
        job_end(fs, result.code == USB_NO_BANDWIDTH || result.code == USB_NO_RESOURCES ? -ENOSPC
                                                                                       : -EIO);
        return;
    }
    job_records(fs, job->iface, job->setting);
    job->step = SJ_SET;
}

/**
 * The steps SJ_SET and SJ_SETTING of the change of setting on `fs`: queue
 * SET_INTERFACE on endpoint zero and take its answer. Done, the setting is
 * the interface's current one; refused, or with no memory for the request,
 * the old setting is put back (SJ_RESTORE).
 */
static void job_set(struct class_fn *fs)
{
    struct class_job *job = &fs->job;
    struct usb_function_interface *fi = &fs->f.interface[job->iface];
    uint8_t setup[8];

    if (job->step == SJ_SET) {
        setup_fill(setup, 0x01, REQ_SET_INTERFACE, fi->setting[job->setting].number, fi->number, 0);
        job->request = request_new(fs->cfg, setup, 0);
        if (!job->request) {
            job->error = -ENOMEM;
            job->step = SJ_RESTORE;
            return;
        }
        (void)request_queue(fs, job->request); /* a function gone has no step */
        job->step = SJ_SETTING;
        return;
    }
    if (!job->request->done) {
        return;
    }
    if (job->request->result >= 0) {
        fi->current = job->setting;
        job_end(fs, 0);
        return;
    }
    job->error = job->request->result;
    request_put(job->request);
    job->request = 0;
    job->step = SJ_RESTORE;
}

/**
 * One step of the change of setting on `fs` of the running device `d`, in
 * Linux's order (`usb_set_interface`): the old setting's endpoints quiesced
 * and their transfers reported failed (SJ_QUIESCE); the old endpoints
 * exchanged for the new by one Configure Endpoint (SJ_EXCHANGE), whose
 * refusal ends the change with the old ones as they were; SET_INTERFACE
 * (SJ_SET); and when the device refuses it, the old endpoints put back by
 * a second exchange (SJ_RESTORE). A device whose endpoints cannot be
 * quiesced or put back is given up. `d` may have been closed on return.
 */
static void job_step(struct usb_device_state *d, struct class_fn *fs)
{
    switch (fs->job.step) {
    case SJ_QUIESCE:
        if (job_quiesce(d, fs) == 1) {
            fs->job.step = SJ_EXCHANGE;
            job_issue(d, fs);
        }
        return;
    case SJ_EXCHANGE:
    case SJ_RESTORE:
        job_issue(d, fs);
        return;
    case SJ_EXCHANGING:
    case SJ_RESTORING:
        job_answer(d, fs);
        return;
    case SJ_SET:
    case SJ_SETTING:
        job_set(fs);
        return;
    default:
        return;
    }
}

/**
 * Attach the functions of the running device `d` the class drivers matched,
 * once /sys shows it or ATTACH_WAIT_MS has passed, and have /sys show the
 * drivers bound. A driver that found no memory is asked again, and the attach
 * goes on until then; the functions attached work meanwhile. A device of
 * USB_KIND_CLASS whose drivers all refused is a device with no driver here.
 * Returns 0 while no function is attached and the attach waits, or when `d` was
 * let go, 1 otherwise.
 */
static int class_attach(struct usb_device_state *d)
{
    struct usb_cfg *cfg = d->cfg;
    int attached, waits;

    if (!usb_sysfs_published(d->index, running[d->index]) &&
        (int32_t)(core_ms - cfg->attach_by) < 0) {
        return 0;
    }
    if (d->memory_wait && (int32_t)(core_ms - d->memory_at) < 0) {
        return fn_attached(d) > 0;
    }
    d->memory_wait = 0;
    attached = fn_attach_all(d, &waits);
    if (waits) {
        return attached > 0;
    }
    cfg->attach_pending = 0;
    if (attached > 0) {
        usb_sysfs_device_add(d->index); /* the drivers' links and bind uevents */
        return 1;
    }
    if (d->interface.kind == USB_KIND_CLASS) {
        run_withdraw(d);
        unsupported(d);
        return 0;
    }
    return 1;
}

/** One step of the class drivers' work on the running device `d`: the
 * attach of its functions, its requests on endpoint zero and its
 * functions' changes of setting. `d` may have been closed on return. */
static void class_step(struct usb_device_state *d)
{
    int k;

    if (!d->cfg || (d->cfg->attach_pending && !class_attach(d))) {
        return;
    }
    ep0_step(d);
    for (k = 0; k < d->cfg->functions && d->state == ST_RUNNING; k++) {
        struct class_fn *fs = &d->cfg->fn[k];

        if (fs->attached && !fs->f.gone && job_waits(fs)) {
            job_step(d, fs);
        }
    }
}

/** Whether the request in `arg` has ended, for its sleeper. */
static int request_done(void *arg)
{
    return ((const struct class_request *)arg)->done;
}

/** Whether the change of setting of the function in `arg` has ended, for
 * its sleeper. */
static int job_done(void *arg)
{
    return ((const struct class_fn *)arg)->job.done;
}

int usb_core_control_wait(struct usb_function *function, const uint8_t *setup, uint8_t *buffer,
                          uint32_t length)
{
    struct class_fn *fs = (struct class_fn *)function;
    struct class_request *r;
    struct usb_cfg *cfg;
    uint32_t flags;
    int result = -ENOMEM;

    if (!function || !setup || (length && !buffer) || length > USB_CONTROL_MAX ||
        (uint32_t)(setup[6] | (setup[7] << 8)) != length) {
        return -EINVAL;
    }
    if (cfg_hold(fs) != 0) {
        return -ENODEV;
    }
    cfg = fs->cfg;
    r = request_new(cfg, setup, length);
    if (r) {
        if (r->direction == USB_DIR_OUT && length) {
            k_memcpy(r->data, buffer, length);
        }
        result = request_queue(fs, r);
        if (result == 0) {
            class_sleep(request_done, r);
            flags = spin_lock_irqsave(&class_lock);
            result = r->result;
            spin_unlock_irqrestore(&class_lock, flags);
        }
        if (result > 0 && r->direction == USB_DIR_IN) {
            k_memcpy(buffer, r->data, (size_t)result);
        }
        request_put(r);
    }
    cfg_put(cfg);
    return result;
}

int usb_core_set_interface_wait(struct usb_function *function, int interface, int alternate,
                                int *handles)
{
    struct class_fn *fs = (struct class_fn *)function;
    struct usb_function_interface *fi = 0;
    struct usb_cfg *cfg;
    uint32_t flags;
    int i, s = -1, result;

    if (!function) {
        return -EINVAL;
    }
    for (i = 0; i < function->interfaces; i++) {
        if (function->interface[i].number == interface) {
            fi = &function->interface[i];
            break;
        }
    }
    for (s = 0; fi && s < fi->settings; s++) {
        if (fi->setting[s].number == alternate) {
            break;
        }
    }
    if (!fi || s >= fi->settings) {
        return -EINVAL;
    }
    flags = spin_lock_irqsave(&class_lock);
    if (!fn_live(fs)) {
        spin_unlock_irqrestore(&class_lock, flags);
        return -ENODEV;
    }
    if (fs->job.step != 0 || fs->job.done) {
        spin_unlock_irqrestore(&class_lock, flags);
        return -EBUSY;
    }
    cfg = fs->cfg;
    cfg->refs++;
    k_memset(&fs->job, 0, sizeof(fs->job));
    fs->job.iface = i;
    fs->job.setting = s;
    fs->job.step = SJ_QUIESCE;
    spin_unlock_irqrestore(&class_lock, flags);
    class_sleep(job_done, fs);
    flags = spin_lock_irqsave(&class_lock);
    result = fs->job.result;
    if (result == 0 && handles) {
        for (i = 0; i < fi->setting[s].endpoints; i++) {
            handles[i] = USB_ENDPOINT_HANDLE(fi->setting[s].endpoint[i].number,
                                             fi->setting[s].endpoint[i].direction);
        }
    }
    fs->job.done = 0;
    cfg->refs--;
    spin_unlock_irqrestore(&class_lock, flags);
    return result;
}

/**
 * Find the endpoint of handle `endpoint` that `fs` has open and may queue a
 * transfer on now, an isochronous one when `iso` is set. Returns 0 with the
 * endpoint in `*out`, or -ENODEV, -EINVAL or -EBUSY as `usb_core_submit`
 * says. `class_lock` is held.
 */
static int fn_submit_endpoint(struct class_fn *fs, int endpoint, int iso,
                              struct class_endpoint **out)
{
    struct class_endpoint *ep = 0;
    int e;

    if (!fn_live(fs)) {
        return -ENODEV;
    }
    for (e = 0; e < fs->eps; e++) {
        if (fs->ep[e].dci && fs->ep[e].dci == endpoint) {
            ep = &fs->ep[e];
        }
    }
    if (!ep || ep->iso != (iso != 0)) {
        return -EINVAL;
    }
    if ((fs->job.step != 0 && fs->job.iface == ep->iface) ||
        ep->out >= (ep->iso ? USB_ISO_IN_FLIGHT : CLASS_BULK_IN_FLIGHT)) {
        return -EBUSY;
    }
    *out = ep;
    return 0;
}

/** Record among `ep`'s transfers out the one the controller has just taken,
 * of `length` bytes and of `generation`; `iso` is the isochronous transfer,
 * or NULL for one of another kind. `class_lock` has been held since
 * `fn_submit_endpoint`, so that its completion finds it. */
static void fn_submitted(struct class_endpoint *ep, uint32_t length, uint32_t generation,
                         const struct usb_iso_transfer *iso)
{
    int at = (ep->head + ep->out) % USB_ISO_IN_FLIGHT;

    ep->stopped = 0;
    ep->length[at] = length;
    ep->generation[at] = generation;
    ep->transfer[at] = iso;
    ep->out++;
}

/** What a submission that the controller answered with `rc` returns: 0,
 * -ENOMEM for want of memory, which its caller may ask for again, or -EIO. */
static int submit_error(int rc)
{
    return rc == 0 || rc == -ENOMEM ? rc : -EIO;
}

int usb_core_submit(struct usb_function *function, int endpoint,
                    const struct usb_transfer *transfer)
{
    struct class_fn *fs = (struct class_fn *)function;
    struct class_endpoint *ep = 0;
    uint32_t flags;
    int rc;

    if (!function || !transfer || transfer->setup) {
        return -EINVAL;
    }
    flags = spin_lock_irqsave(&class_lock);
    rc = fn_submit_endpoint(fs, endpoint, 0, &ep);
    if (rc == 0) {
        rc = submit_error(xhci_submit(function->hc, function->device, endpoint, transfer));
    }
    if (rc == 0) {
        fn_submitted(ep, transfer->length, transfer->generation, 0);
    }
    spin_unlock_irqrestore(&class_lock, flags);
    return rc;
}

int usb_core_iso_submit(struct usb_function *function, int endpoint,
                        const struct usb_iso_transfer *transfer)
{
    struct class_fn *fs = (struct class_fn *)function;
    struct class_endpoint *ep = 0;
    uint32_t flags;
    int rc;

    if (!function || !transfer) {
        return -EINVAL;
    }
    flags = spin_lock_irqsave(&class_lock);
    rc = fn_submit_endpoint(fs, endpoint, 1, &ep);
    if (rc == 0) {
        rc = submit_error(xhci_iso_submit(function->hc, function->device, endpoint, transfer));
    }
    if (rc == 0) {
        fn_submitted(ep, transfer->length, transfer->generation, transfer);
    }
    spin_unlock_irqrestore(&class_lock, flags);
    return rc;
}

/**
 * Take the answer to the command a closing `d` left in flight, with the
 * command turn held: the slot an Enable Slot gave, and the end of a
 * quiesce the command was part of. Returns 1 to go on closing, or 0 with
 * the turn let go while the controller has not answered or the functions'
 * endpoints are still to be stopped.
 */
static int closing_abandoned(struct usb_device_state *d)
{
    struct usb_command_result result;
    int done = xhci_command_done(d->hc, &result);

    if (done == 0) {
        return 0; /* the controller gives up on it at its own deadline */
    }
    if (done == 1 && d->slot == 0 && result.device > 0) {
        d->slot = result.device;
    }
    d->abandoned = 0;
    d->deadline = core_ms + CLOSE_LIMIT_MS;
    /* The command was a quiesce's, which ends with it. */
    if (d->quiesce_stage != 0) {
        xhci_endpoint_quiescing(d->hc, d->slot, d->quiesce_dci, 0);
        d->quiesce_stage = 0;
    }
    if (d->slot > 0 && fn_stopping(d)) {
        enumerating[bus_of(d)] = -1;
        return 0;
    }
    return 1;
}

/**
 * Take the answer to `d`'s Disable Slot: given back, the slot's drivers
 * are told and the entry is free; refused or unanswered by the deadline,
 * the entry is a tombstone.
 */
static void closing_answer(struct usb_device_state *d)
{
    struct usb_command_result result;
    int done = xhci_command_done(d->hc, &result);

    if (done == 0 && !expired(d)) {
        return;
    }
    if (done != 1 || result.status != USB_XFER_OK) {
        klog(KLOG_WARN, "usb", "slot: %d was not given back; the entry is lost", d->slot);
        enumerating[bus_of(d)] = -1;
        d->state = ST_TOMBSTONE;
        return;
    }
    klog(KLOG_DEBUG, "usb", "slot: %d: given back", d->slot);
    fn_slot_closed(d);
    if (d->interface.kind == USB_KIND_STORAGE) {
        msc_slot_closed(d->hc, d->slot);
    }
    xhci_device_closed(d->hc, d->slot);
    d->slot = 0;
    enumerating[bus_of(d)] = -1;
    d->state = ST_FREE;
}

/**
 * Take a device down: ask for its slot back, and let the entry go when the
 * controller has given it.
 *
 * A device that has been unplugged is gone from the bus and not from the
 * controller: its slot, its context and its rings are still the controller's
 * until it is told. Freeing the entry first is how a slot ends up doing work
 * for two devices at once.
 *
 * Closing takes the same turn enumeration does. There is one command in
 * flight and one answer to it, and whichever device asks first takes that
 * answer: a device waiting for its slot would otherwise be handed the answer
 * to another device's Disable Slot, and would take the slot being given back
 * as the slot it had just been given. A hub waits for everything below it,
 * and the Disable Slot waits for the command ring however long it is busy.
 *
 * A Disable Slot that fails or is never answered, or one that cannot be asked
 * because the command ring never came back from an abort, leaves the entry a
 * tombstone: the slot, its rings and the pages its transfers name may still
 * be written by the controller, so nothing of it is reused and this kernel is
 * one device poorer until the machine restarts. Once a stick's slot is given
 * back its driver is told, since the controller reaches nothing of it any
 * more and its request in flight can be completed.
 *
 * A device whose functions a class driver took first has their endpoints
 * stopped (`fn_stop_step`), after a command it left in flight has
 * answered; once the slot is given back, what the stops left out is
 * reported failed and the drivers are detached (`fn_slot_closed`). A
 * tombstone's drivers are never detached, so their storage stays.
 */
static void step_closing(struct usb_device_state *d)
{
    int index = d->index;

    if (d->interface.kind == USB_KIND_HUB && subtree_closing(index)) {
        return;
    }
    if (!d->abandoned && d->slot > 0 && !d->closing_asked && fn_stopping(d)) {
        if (enumerating[bus_of(d)] == index) {
            enumerating[bus_of(d)] = -1; /* the quiesces take the turn themselves */
        }
        if (!fn_stop_step(d)) {
            return;
        }
        d->deadline = core_ms + STEP_MS;
    }
    if (enumerating[bus_of(d)] >= 0 && enumerating[bus_of(d)] != index) {
        return;
    }
    if (enumerating[bus_of(d)] != index && !d->abandoned && !xhci_command_free(d->hc)) {
        return;
    }
    enumerating[bus_of(d)] = index;
    if (d->abandoned && !closing_abandoned(d)) {
        return;
    }
    if (d->slot <= 0) {
        d->state = ST_FREE;
        enumerating[bus_of(d)] = -1;
        return;
    }
    if (d->closing_asked) {
        closing_answer(d);
        return;
    }
    if (xhci_device_close(d->hc, d->slot) == 0) {
        d->closing_asked = 1;
        d->deadline = core_ms + CLOSE_LIMIT_MS;
    } else if (expired(d)) {
        klog(KLOG_WARN, "usb", "slot: %d could not be asked back; the entry is lost", d->slot);
        enumerating[bus_of(d)] = -1;
        d->state = ST_TOMBSTONE;
    }
}

/**
 * The transfer this device is waiting for: 1 when it finished well, 0 when it
 * has not finished, -1 when it failed.
 *
 * A short answer is legal for a device and counts as finished, but a reader
 * that parsed the buffer as if it were whole would misread it, so how much is
 * missing is kept in `short_by` and each step decides.
 */
static int transfer_result(struct usb_device_state *d)
{
    struct usb_completion completion;

    if (d->have_control) {
        completion = d->control;
        d->have_control = 0;
        if (completion.status == USB_XFER_OK) {
            d->short_by = 0;
            return 1;
        }
        if (completion.status == USB_XFER_SHORT) {
            d->short_by = completion.residual;
            return 1;
        }
        return -1;
    }
    return expired(d) ? -1 : 0;
}

/**
 * Why the control transfer `transfer_result` just failed, for a record.
 *
 * The completion is still in `d->control` after the result was taken; a
 * device whose deadline passed has none.
 */
static const char *transfer_why(const struct usb_device_state *d)
{
    if (expired(d)) {
        return "no answer within the step's time";
    }
    if (d->control.status == USB_XFER_STALLED) {
        return "it stalled the request";
    }
    return "the transfer failed";
}

/** The command `d` is waiting for, its result in `out`: 1 when it succeeded,
 * 0 while it is pending within the deadline, -1 when it failed or the
 * deadline passed. */
static int command_result(struct usb_device_state *d, struct usb_command_result *out)
{
    int done = xhci_command_done(d->hc, out);

    if (done == 1) {
        return 1;
    }
    if (done < 0) {
        return -1;
    }
    return expired(d) ? -1 : 0;
}

/**
 * Ask the controller to address `d`'s slot, and wait in ST_ADDRESS for the
 * answer.
 *
 * The step's deadline is the controller's command deadline and a step more,
 * so that a command left unanswered is aborted, and its slot left usable for
 * another try, before the device gives up on it.
 */
static void address_begin(struct usb_device_state *d)
{
    int rc = xhci_device_address(d->hc, d->slot);

    if (rc == -ENOMEM) {
        d->ready_at = core_ms;
        d->state = ST_RECOVERY; /* which comes back here, `d` having a slot */
        memory_again(d);
        return;
    }
    if (rc != 0) {
        fail(d, "the device could not be addressed");
        return;
    }
    d->state = ST_ADDRESS;
    d->deadline = core_ms + XHCI_COMMAND_MS + STEP_MS;
}

/**
 * The step of ST_RECOVERY: once `d`'s reset recovery has ended, address it
 * again on the slot a failed try was given, or ask for its first slot.
 */
static void recovery_step(struct usb_device_state *d)
{
    if ((int32_t)(core_ms - d->ready_at) < 0) {
        return;
    }
    if (d->slot > 0) {
        address_begin(d);
        return;
    }
    if (location_of(d, &d->where) != 0) {
        fail(d, "it is deeper in the tree than a route string can say");
        return;
    }
    if (xhci_device_open(d->hc, &d->where, d->speed) != 0) {
        if (expired(d)) {
            fail(d, "no slot could be asked for");
        }
        return;
    }
    d->state = ST_SLOT;
    arm(d);
}

/**
 * The step of ST_READDRESS: once the command ring is free of the failed
 * Address Device and its abort, reset `d`'s port again for another try.
 */
static void readdress_step(struct usb_device_state *d)
{
    if (!xhci_command_free(d->hc)) {
        if (expired(d)) {
            fail(d, "the controller would not address the device");
        }
        return;
    }
    if (d->ops->reset_begin(d->hc, d->owner, d->port) != 0) {
        fail(d, "the port would not begin a reset");
        return;
    }
    d->state = ST_RESETTING;
    arm(d);
}

/** Give a HID control transfer a buffer of at least `need` bytes. */
static uint8_t *hid_control_buffer(struct usb_device_state *d, int need)
{
    if (need <= (int)sizeof(d->buffer)) {
        return d->buffer;
    }
    if (need > d->long_output_cap) {
        kfree(d->long_output);
        d->long_output = (uint8_t *)kzalloc((size_t)need);
        d->long_output_cap = d->long_output ? need : 0;
    }
    return d->long_output;
}

/**
 * Offer interface `k` of the running HID device `d` a turn to send the output
 * report its driver has for it (`hid_output_report`), a Feature report or its
 * LEDs, as SET_REPORT to the interface on the control endpoint. Returns 1
 * when a report went out, 0 when the interface has none to send, and -1 when
 * one could not go out now, for want of memory or because the endpoint
 * refused the transfer: the driver offers again at the next step what was not
 * taken.
 */
static int output_offer(struct usb_device_state *d, int k)
{
    int length, value, need;
    uint8_t *out;

    need = hid_output_size(d->index + 1, k);
    out = hid_control_buffer(d, need);
    if (!out) {
        return -1;
    }
    length =
        hid_output_report(d->index + 1, k, out,
                          need > (int)sizeof(d->buffer) ? need : (int)sizeof(d->buffer), &value);
    if (length < 0) {
        return 0;
    }
    setup_fill(d->setup, TYPE_TO_INTERFACE, REQ_SET_REPORT, value, d->hid->info[k].number, length);
    if (control(d, USB_DIR_OUT, out, length) != 0) {
        return -1;
    }
    d->output_out = 1;
    d->output_if = k;
    d->output_deadline = core_ms + STEP_MS;
    return 1;
}

/**
 * Quiesce the control endpoint of the HID device `d` after an output report
 * failed or timed out (`output_quiesce`), on the core's command turn: a
 * stall or a transaction error leaves the endpoint halted, and a report
 * never answered leaves its transfer on the ring, reading a buffer the next
 * report would reuse or free. Returns 1 once the endpoint is usable again,
 * its transfers retired and any completion that came meanwhile dropped; 0
 * while the quiesce runs; -1 when it would not, and `d` has failed.
 */
static int output_quiesce_step(struct usb_device_state *d)
{
    int answer;

    if (!d->output_quiesce) {
        return 1;
    }
    answer = usb_core_endpoint_quiesce(d->hc, d->slot, 1);
    if (answer == 0) {
        return 0;
    }
    d->output_quiesce = 0;
    d->have_control = 0;
    if (answer < 0) {
        fail(d, "its control endpoint would not reset after a failed output report");
        return -1;
    }
    return 1;
}

/**
 * Send the running HID device `d` the output reports its driver has for its
 * interfaces, one report at a time on its control endpoint, the next only
 * after the last has completed, so a keyboard connected later or a change
 * made meanwhile is caught up at the next step. The interfaces take turns,
 * from `output_next`, so that one with a report always ready does not hold
 * the others back. The completion is the control endpoint's, which nothing
 * else uses on a running device. A report that fails or has not completed in
 * STEP_MS is told to the driver as failed, and the control endpoint, which
 * every interface's reports share, is quiesced before another goes out
 * (`output_quiesce_step`); a keyboard without LEDs may refuse the request
 * for good. `d` may have failed on return.
 */
static void output_step(struct usb_device_state *d)
{
    int n, k, sent;

    if (d->have_control) {
        d->have_control = 0;
        if (d->output_out) {
            d->output_out = 0;
            if (d->control.status != USB_XFER_OK) {
                d->output_quiesce = 1;
            }
            hid_output_sent(d->index + 1, d->output_if, d->control.status == USB_XFER_OK);
        }
    }
    if (d->output_out) {
        if ((int32_t)(core_ms - d->output_deadline) >= 0) {
            d->output_out = 0;
            d->output_quiesce = 1;
            hid_output_sent(d->index + 1, d->output_if, 0);
        }
        return;
    }
    if (output_quiesce_step(d) <= 0 || ep0_busy(d)) {
        return;
    }
    for (n = 0; n < d->hid->count; n++) {
        k = (d->output_next + n) % d->hid->count;
        if (!d->hid->at[k].live) {
            continue;
        }
        sent = output_offer(d, k);
        if (sent > 0) {
            d->output_next = (k + 1) % d->hid->count;
        }
        if (sent != 0) {
            return;
        }
    }
}

/**
 * Ask interface `k` of the running HID device `d`, which has no report
 * transfer outstanding, for its next report: as many bytes as its longest
 * input report, as Linux asks, and at least its endpoint's packet, so that a
 * report longer than a packet comes whole in several. A transfer that cannot
 * be had or queued now is asked for at the next step.
 */
static void report_ask(struct usb_device_state *d, int k)
{
    struct usb_hid_if *f = &d->hid->at[k];
    struct usb_transfer transfer;
    int length = hid_report_size(d->index + 1, k);

    if (length < d->hid->info[k].ep_max_packet) {
        length = d->hid->info[k].ep_max_packet;
    }
    if (length > (int)sizeof(f->report) && length > f->long_cap) {
        kfree(f->long_report);
        f->long_report = (uint8_t *)kzalloc((size_t)length);
        f->long_cap = f->long_report ? length : -1;
        if (!f->long_report) {
            return; /* no memory for its reports yet */
        }
    }
    f->report_at = length > (int)sizeof(f->report) ? f->long_report : f->report;
    transfer.setup = 0;
    transfer.buffer = f->report_at;
    transfer.length = (uint32_t)length;
    transfer.direction = USB_DIR_IN;
    transfer.generation = 0;
    if (xhci_submit(d->hc, d->slot, f->ep_dci, &transfer) == 0) {
        f->reporting = 1;
    }
}

/**
 * One step of a running device: the class drivers' requests and changes of
 * setting (`class_step`), each HID interface's report handed on and the
 * next one asked for, and the output reports sent (`output_step`).
 *
 * Each interface that runs has one transfer outstanding at a time: it is
 * queued, and when the controller says it finished the report is handed to
 * the class driver for that interface and another is queued. An interface
 * that says nothing leaves its transfer outstanding for as long as nobody
 * touches it, which is what an interrupt endpoint is for.
 *
 * A stick answers only when asked, so it has no transfer kept outstanding
 * here; its own driver steps it, and the hub driver reads a hub's change
 * endpoint. A stall halts an interface's endpoint and any other failure
 * leaves it halted or in the Error state; nothing queued on it moves until
 * it has been quiesced on the core's turn, which ST_HALTED waits for, with
 * `hid_if` the interface.
 */
static void step_running(struct usb_device_state *d)
{
    int k;

    class_step(d);
    if (d->state != ST_RUNNING) {
        return;
    }
    if (d->interface.kind == USB_KIND_HUB || d->interface.kind == USB_KIND_STORAGE || !d->hid) {
        return;
    }
    for (k = 0; k < d->hid->count; k++) {
        struct usb_hid_if *f = &d->hid->at[k];
        struct usb_completion completion = f->report_done;

        if (!f->live || !f->have_report) {
            continue;
        }
        f->have_report = 0;
        f->reporting = 0;
        if (completion.status != USB_XFER_OK && completion.status != USB_XFER_SHORT) {
            d->state = ST_HALTED;
            d->hid_if = k;
            arm(d);
            return;
        }
        f->reports++;
        hid_report(d->index + 1, k, f->report_at, (int)(completion.length - completion.residual));
    }

    output_step(d);
    if (d->state != ST_RUNNING) {
        return;
    }

    for (k = 0; k < d->hid->count; k++) {
        if (d->hid->at[k].live && !d->hid->at[k].reporting) {
            report_ask(d, k);
        }
    }
}

/**
 * Put the HID device `d`, whose driver has taken one interface or more or
 * of which a class driver matched a function, to work: end its bus's
 * enumeration, record it, attach its functions and have /sys show it.
 */
static void start_running(struct usb_device_state *d)
{
    int k, live = 0, boot = 0;

    for (k = 0; k < d->hid->count; k++) {
        live += d->hid->at[k].live;
        boot += d->hid->at[k].live && d->hid->at[k].boot;
    }
    d->state = ST_RUNNING;
    d->output_out = 0;
    d->output_next = 0;
    d->output_quiesce = 0;
    enumerating[bus_of(d)] = -1;
    klog(KLOG_INFO, "usb",
         "device: port %s: %x:%x, class %d protocol %d, endpoint %d, HID interfaces %d of %d%s",
         path_of(d), (int)d->vendor, (int)d->product, d->interface.class_code,
         d->interface.protocol, d->interface.ep_number, live, d->hid->count,
         boot ? ", boot protocol" : "");
    run_publish(d);
    fn_attach_later(d);
}

/** Whether the HID interface `info` has a boot protocol, a keyboard's or a
 * mouse's, which Linux's usbkbd and usbmouse would take. */
static int boot_capable(const struct usb_interface_info *info)
{
    return info->subclass == USB_SUBCLASS_BOOT &&
           (info->protocol == USB_PROTOCOL_KBD || info->protocol == USB_PROTOCOL_MOUSE);
}

/**
 * Write the string descriptor in `d->buffer`, `length` bytes of UTF-16LE,
 * into `out` of STRING_MAX bytes as UTF-8, as Linux's `usb_string` gives
 * one, cut before a character that would not fit. A descriptor shorter than
 * its header, or not a string's, gives an empty string.
 */
static void take_string(const struct usb_device_state *d, int length, char *out)
{
    int size = d->buffer[0] < length ? d->buffer[0] : length;
    int at = 0;
    int i;

    out[0] = 0;
    if (size < 2 || d->buffer[1] != DESC_STRING) {
        return;
    }
    for (i = 2; i + 1 < size; i += 2) {
        uint32_t c = (uint32_t)d->buffer[i] | ((uint32_t)d->buffer[i + 1] << 8);
        int need;

        if (c >= 0xD800 && c < 0xDC00 && i + 3 < size) {
            uint32_t low = (uint32_t)d->buffer[i + 2] | ((uint32_t)d->buffer[i + 3] << 8);

            if (low >= 0xDC00 && low < 0xE000) {
                c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
                i += 2;
            }
        }
        if (c >= 0xD800 && c < 0xE000) {
            continue; /* a lone surrogate, which UTF-8 cannot carry */
        }
        need = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
        if (at + need >= STRING_MAX) {
            break;
        }
        if (need == 1) {
            out[at++] = (char)c;
        } else if (need == 2) {
            out[at++] = (char)(0xC0 | (c >> 6));
            out[at++] = (char)(0x80 | (c & 0x3F));
        } else if (need == 3) {
            out[at++] = (char)(0xE0 | (c >> 12));
            out[at++] = (char)(0x80 | ((c >> 6) & 0x3F));
            out[at++] = (char)(0x80 | (c & 0x3F));
        } else {
            out[at++] = (char)(0xF0 | (c >> 18));
            out[at++] = (char)(0x80 | ((c >> 12) & 0x3F));
            out[at++] = (char)(0x80 | ((c >> 6) & 0x3F));
            out[at++] = (char)(0x80 | (c & 0x3F));
        }
    }
    out[at] = 0;
}

/** The identity `d`'s driver is given for its interface `k`, its strings kept
 * by their pointers. */
static void hid_ids_of(const struct usb_device_state *d, int k, struct hid_ids *ids)
{
    ids->vendor = d->vendor;
    ids->product = d->product;
    ids->version = (uint16_t)d->hid->info[k].hid_version;
    ids->manufacturer = d->manufacturer;
    ids->product_name = d->product_name;
    ids->serial = d->serial;
    ids->interface = d->hid->info[k].number;
}

/** Queue the next feature read or write of the interface being set up: 1 when
 * it is out, 0 with none left, -1 when it could not be queued, or -ENOMEM. */
static int hid_feature_request(struct usb_device_state *d, int number)
{
    int need, size, len, value, write;
    uint8_t *data;

    if (!d->hid->at[d->hid_if].features) {
        return 0;
    }
    need = hid_output_size(d->index + 1, d->hid_if);
    data = hid_control_buffer(d, need);
    if (!data) {
        return -ENOMEM;
    }
    size = need > (int)sizeof(d->buffer) ? need : (int)sizeof(d->buffer);
    len = hid_setup_request(d->index + 1, d->hid_if, data, size, &value, &write);
    if (!len) {
        return 0;
    }
    setup_fill(d->setup, write ? TYPE_TO_INTERFACE : TYPE_GET_REPORT,
               write ? REQ_SET_REPORT : REQ_GET_REPORT, value, number, len);
    return control(d, write ? USB_DIR_OUT : USB_DIR_IN, data, len) == 0 ? 1 : -1;
}

/** Take the reply to the last feature request or give its refusal. */
static void hid_feature_reply(struct usb_device_state *d, int answer)
{
    int length = d->setup[6] | d->setup[7] << 8;
    int need = hid_output_size(d->index + 1, d->hid_if);
    uint8_t *data = need > (int)sizeof(d->buffer) ? d->long_output : d->buffer;

    hid_setup_answer(d->index + 1, d->hid_if, data, answer < 0 ? -1 : length - (int)d->short_by);
}

/**
 * Send the request of string step `step`, HS_LANGID to HS_SERIAL, to `d`,
 * or skip it: the language of its strings, then its manufacturer, product
 * and serial strings in it, those its device descriptor names. Returns 1
 * when the request is out, 0 when the step has nothing to send, -1 when it
 * could not be queued.
 */
static int string_request(struct usb_device_state *d, int step)
{
    int index = step == HS_MANUFACTURER ? d->i_manufacturer
                : step == HS_PRODUCT    ? d->i_product
                                        : d->i_serial;

    if (step == HS_LANGID) {
        if (!d->i_manufacturer && !d->i_product && !d->i_serial) {
            return 0;
        }
        return control_in(d, REQ_GET_DESCRIPTOR, DESC_STRING << 8, 0, STRING_ASK) == 0 ? 1 : -1;
    }
    if (!index || !d->langid) {
        return 0;
    }
    return control_in(d, REQ_GET_DESCRIPTOR, DESC_STRING << 8 | index, d->langid, STRING_ASK) == 0
               ? 1
               : -1;
}

/** Take the answer to string step `step` from `d->buffer`: the language,
 * or a string in UTF-8 into its place in the record. */
static void string_take(struct usb_device_state *d, int step)
{
    int got = (int)(STRING_ASK - d->short_by);

    if (step == HS_LANGID) {
        if (got >= 4 && d->buffer[1] == DESC_STRING) {
            d->langid = (uint16_t)(d->buffer[2] | (d->buffer[3] << 8));
        }
    } else if (step == HS_MANUFACTURER) {
        take_string(d, got, d->manufacturer);
    } else if (step == HS_PRODUCT) {
        take_string(d, got, d->product_name);
    } else if (step == HS_SERIAL) {
        take_string(d, got, d->serial);
    }
}

/**
 * Send the request of HID setup step `step` to `d`, or skip it: the
 * language of its strings, its manufacturer, product and serial strings,
 * and for its interface `hid_if`, SET_IDLE with a duration of 0, as
 * Linux's usbhid sends it, its report descriptor, and SET_PROTOCOL to the
 * boot protocol. Returns 1 when the request is out, 0 when the step has
 * nothing to send, -1 when it could not be queued, or -ENOMEM.
 */
static int hid_request(struct usb_device_state *d, int step)
{
    const struct usb_interface_info *info = &d->hid->info[d->hid_if];

    switch (step) {
    case HS_LANGID:
    case HS_MANUFACTURER:
    case HS_PRODUCT:
    case HS_SERIAL:
        return string_request(d, step);
    case HS_IDLE:
        return control_out(d, TYPE_TO_INTERFACE, REQ_SET_IDLE, 0, info->number) == 0 ? 1 : -1;
    case HS_REPORT:
        if (info->report_length <= 0) {
            return 0;
        }
        if (info->report_length > USB_DESC_MAX) {
            klog(KLOG_WARN, "usb",
                 "device: port %s: interface %d: its report descriptor of %d bytes is longer "
                 "than this kernel reads",
                 path_of(d), info->number, info->report_length);
            return 0;
        }
        setup_fill(d->setup, TYPE_FROM_INTERFACE, REQ_GET_DESCRIPTOR, DESC_REPORT << 8,
                   info->number, info->report_length);
        return control(d, USB_DIR_IN, d->buffer, info->report_length) == 0 ? 1 : -1;
    case HS_FEATURE:
        return hid_feature_request(d, info->number);
    case HS_PROTOCOL:
        if (!d->hid->at[d->hid_if].boot) {
            return 0;
        }
        return control_out(d, TYPE_TO_INTERFACE, REQ_SET_PROTOCOL, 0, info->number) == 0 ? 1 : -1;
    default:
        return 0;
    }
}

/**
 * Give up the interface `hid_if` of `d` alone, and drive the others: `why`
 * the request it refused, or NULL when input handles nothing in it. The why
 * is kept for the device's own failure, should no interface be left.
 */
static void hid_give_up(struct usb_device_state *d, const char *why)
{
    d->hid->at[d->hid_if].given_up = 1;
    if (why) {
        d->hid_why = why;
    }
    klog(KLOG_INFO, "usb", "device: port %s: interface %d: not driven: %s", path_of(d),
         d->hid->info[d->hid_if].number, why ? why : "no input device in it");
}

/** Leave the report protocol when it supplies no usable input device. */
static void hid_bad_report(struct usb_device_state *d)
{
    if (boot_capable(&d->hid->info[d->hid_if])) {
        d->hid->at[d->hid_if].boot = 1;
    } else {
        hid_give_up(d, 0);
    }
}

/** Have step `step` of the HID setup of `d`, which found no memory, made again
 * (`memory_again`), in ST_HIDAGAIN. */
static void hid_again(struct usb_device_state *d, int step)
{
    d->hid_step = step;
    d->state = ST_HIDAGAIN;
    memory_again(d);
}

/** Publish the devices after their last feature reply. Returns 1 when there was
 * no memory for them, and the interface's setup begins again at its report
 * descriptor, since the driver kept nothing; 0 otherwise. */
static int hid_finish_features(struct usb_device_state *d)
{
    struct usb_hid_if *f = &d->hid->at[d->hid_if];
    int rc;

    if (!f->features) {
        return 0;
    }
    f->features = 0;
    rc = hid_setup_finish(d->index + 1, d->hid_if);
    if (rc == -ENOMEM) {
        hid_again(d, HS_REPORT);
        return 1;
    }
    if (rc != 0) {
        hid_bad_report(d);
    }
    return 0;
}

/** Have the driver take interface `hid_if` of `d` in the boot protocol, or give
 * the interface up. Returns 1 when there was no memory for the driver's state
 * and it is to be asked again (`hid_again`), 0 otherwise. */
static int hid_boot_take(struct usb_device_state *d)
{
    int keyboard = d->hid->info[d->hid_if].protocol == USB_PROTOCOL_KBD;
    struct hid_ids ids;
    int rc;

    hid_ids_of(d, d->hid_if, &ids);
    rc = hid_attach_boot(d->index + 1, d->hid_if, keyboard ? HID_KEYBOARD : HID_MOUSE, &ids);
    if (rc == -ENOMEM) {
        hid_again(d, HS_DONE);
        return 1;
    }
    if (rc != 0) {
        hid_give_up(d, "its driver refused it");
    }
    return 0;
}

/**
 * Move `d` to the first HID setup step after `step` that sends a request,
 * for its interface `hid_if` and then each interface after it, or past the
 * last.
 *
 * At the end of an interface's steps the driver takes it in the protocol it
 * has come to: the report protocol, or the boot protocol when its report
 * descriptor could not be had or was refused and it has one. An interface
 * with neither, or given up on the way, is left, and the next begins at
 * HS_IDLE. Past the last interface the device runs if its driver took one
 * interface or more, or a class driver matched a function of it; one with
 * neither is given up, as failed when an interface refused a request and as
 * a device with no driver here otherwise. A step that finds no memory is made
 * again in ST_HIDAGAIN.
 */
static void hid_advance(struct usb_device_state *d, int step)
{
    struct usb_hid_if *f;
    int sent, k, live = 0;

    for (;;) {
        f = &d->hid->at[d->hid_if];
        for (step++; step < HS_DONE && !f->given_up; step++) {
            if (step == HS_PROTOCOL && !f->boot) {
                continue;
            }
            sent = hid_request(d, step);
            if (sent == -ENOMEM) {
                hid_again(d, step);
                return;
            }
            if (sent < 0) {
                fail(d, "a request to it could not be queued");
                return;
            }
            if (sent > 0) {
                d->hid_step = step;
                d->state = ST_HIDSETUP;
                arm(d);
                return;
            }
            if (step == HS_REPORT) {
                hid_bad_report(d);
            } else if (step == HS_FEATURE && hid_finish_features(d)) {
                return;
            }
        }
        if (!f->given_up && f->boot && hid_boot_take(d)) {
            return;
        }
        f->live = !f->given_up;
        if (d->hid_if + 1 >= d->hid->count) {
            break;
        }
        d->hid_if++;
        step = HS_IDLE - 1;
    }
    for (k = 0; k < d->hid->count; k++) {
        live += d->hid->at[k].live;
    }
    if (live == 0 && !fn_matched(d) && d->hid_why) {
        fail(d, d->hid_why);
        return;
    }
    if (live == 0 && !fn_matched(d)) {
        unsupported(d);
        return;
    }
    start_running(d);
}

/**
 * The answer to HID setup step `d->hid_step` of interface `hid_if`, which
 * `transfer_result` gave as `answer`, taken in; then the next step. A
 * string, SET_IDLE or the report descriptor that the device refused is done
 * without, its control endpoint reset first (ST_EP0RESET); an interface that
 * refuses the boot protocol, or its report descriptor without having a boot
 * protocol, is given up. The report descriptor goes to the driver
 * (`hid_attach`), and a keyboard or mouse whose descriptor it refuses runs
 * in the boot protocol; another interface it refuses is given up. A driver that
 * finds no memory is given the descriptor again (`answer_again`).
 */
static void hid_answer(struct usb_device_state *d, int answer)
{
    const struct usb_interface_info *info = &d->hid->info[d->hid_if];
    struct usb_hid_if *f = &d->hid->at[d->hid_if];
    int got = (int)(info->report_length - (int)d->short_by);
    struct hid_ids ids;
    int attached;

    if (d->hid_step == HS_FEATURE) {
        hid_feature_reply(d, answer);
    }
    if (answer < 0) {
        if (d->hid_step == HS_PROTOCOL) {
            hid_give_up(d, "it refused the boot protocol");
        } else if (d->hid_step == HS_REPORT) {
            klog(KLOG_WARN, "usb",
                 "device: port %s: interface %d: it did not give its report descriptor: %s",
                 path_of(d), info->number, transfer_why(d));
            if (boot_capable(info)) {
                f->boot = 1;
            } else {
                hid_give_up(d, "it gave no report descriptor");
            }
        }
        d->state = ST_EP0RESET;
        arm(d);
        return;
    }
    switch (d->hid_step) {
    case HS_LANGID:
    case HS_MANUFACTURER:
    case HS_PRODUCT:
    case HS_SERIAL:
        string_take(d, d->hid_step);
        break;
    case HS_REPORT:
        hid_ids_of(d, d->hid_if, &ids);
        attached = hid_attach(d->index + 1, d->hid_if, &ids, d->buffer, got);
        if (attached == -ENOMEM) {
            answer_again(d);
            return;
        }
        if (attached < 0) {
            hid_bad_report(d);
        }
        f->features = attached > 0;
        break;
    default:
        break;
    }
    hid_advance(d, d->hid_step - (d->hid_step == HS_FEATURE));
}

/** Start the HID setup of `d`, configured: its strings and each interface's
 * report descriptor are asked for afresh, from its first interface. */
static void hid_begin(struct usb_device_state *d)
{
    int k;

    for (k = 0; k < d->hid->count; k++) {
        d->hid->at[k].boot = 0;
        d->hid->at[k].live = 0;
        d->hid->at[k].given_up = 0;
        d->hid->at[k].features = 0;
    }
    d->hid_if = 0;
    d->hid_why = 0;
    d->langid = 0;
    d->manufacturer[0] = 0;
    d->product_name[0] = 0;
    d->serial[0] = 0;
    hid_advance(d, 0);
}

static void strings_advance(struct usb_device_state *d, int step);

/** Reset the control endpoint of `d` after the request of HID setup step,
 * or string step, `d->hid_step` was refused (ST_EP0RESET), then go on with
 * the next step; a device whose endpoint will not reset is given up. */
static void ep0reset_step(struct usb_device_state *d)
{
    int answer = usb_core_endpoint_quiesce(d->hc, d->slot, 1);

    if (answer == 0) {
        return;
    }
    /* The quiesce gave up the command ring, which enumeration holds. */
    enumerating[bus_of(d)] = d->index;
    if (answer < 0) {
        fail(d, "its control endpoint would not reset after a refused request");
        return;
    }
    if (!d->hid) {
        strings_advance(d, d->hid_step);
        return;
    }
    hid_advance(d, d->hid_step - (d->hid_step == HS_FEATURE));
}

/**
 * The step of ST_HALTED: quiesce the halted report endpoint of `d`'s
 * interface `hid_if`, and run again once it is usable, or fail the device
 * when it will not be. A quiesce of the control endpoint that a failed
 * output report began ends first, since a device has one quiesce at a time.
 */
static void halted_step(struct usb_device_state *d)
{
    int answer;

    if (output_quiesce_step(d) <= 0) {
        return;
    }
    answer = usb_core_endpoint_quiesce(d->hc, d->slot, d->hid->at[d->hid_if].ep_dci);
    if (answer == 0) {
        return;
    }
    if (answer < 0) {
        fail(d, "its halted endpoint would not reset");
        return;
    }
    d->state = ST_RUNNING;
    d->hid->at[d->hid_if].reporting = 0;
}

/**
 * Take the frame of the HID device `d`'s interfaces, or clear the one it has,
 * and fill it from the configuration `config`, `length` bytes: every HID
 * interface the walk keeps, `d->interface` the first, with its endpoint's
 * index; the first endpoint is the one opened first, `hid_if` 0. Returns 0
 * when no frame could be had.
 */
static int hid_ifs_take(struct usb_device_state *d, const uint8_t *config, int length)
{
    int k;

    hid_ifs_release(d);
    d->hid = (struct usb_hid_ifs *)alloc_kernel_frame();
    if (!d->hid) {
        return 0;
    }
    k_memset(d->hid, 0, sizeof(*d->hid));
    d->hid->count = usb_parse_config(config, length, d->hid->info, USB_HID_INTERFACES);
    for (k = 0; k < d->hid->count; k++) {
        d->hid->at[k].ep_dci = d->hid->info[k].ep_number * 2 + 1;
    }
    d->hid_if = 0;
    return 1;
}

/** The controller's driver answered `rc`, an error, for an endpoint of `d` to
 * be opened: leave `d` in its state, to ask again once there is memory
 * (`memory_again`) or, for a request the controller cannot take now, at the
 * next step until the deadline; else fail it with `why`. */
static void open_refused(struct usb_device_state *d, int rc, const char *why)
{
    if (rc == -ENOMEM) {
        memory_again(d);
    } else if (expired(d)) {
        fail(d, why);
    }
}

/**
 * The step of ST_OPEN_IN: ask the controller to open the IN endpoint of a
 * stick or a hub, or of the first interface of a HID device, and wait in
 * ST_OPEN_EP for the answer (`open_refused`).
 */
static void open_in_step(struct usb_device_state *d)
{
    struct usb_endpoint endpoint;
    int rc;

    k_memset(&endpoint, 0, sizeof(endpoint));
    endpoint.number = d->interface.ep_number;
    endpoint.direction = USB_DIR_IN;
    endpoint.type = d->interface.kind == USB_KIND_STORAGE ? USB_EP_BULK : USB_EP_INTERRUPT;
    endpoint.max_packet = d->interface.ep_max_packet;
    endpoint.interval = d->interface.ep_interval;
    d->ep_dci = d->interface.ep_number * 2 + 1;
    d->ep_out_dci = 0;
    rc = xhci_endpoint_open(d->hc, d->slot, &endpoint);
    if (rc != 0) {
        open_refused(d, rc, "its endpoint could not be opened");
        return;
    }
    d->state = ST_OPEN_EP;
    arm(d);
}

/** The step of ST_OPEN_OUT: ask the controller to open a stick's OUT endpoint,
 * and wait in ST_OPEN_EP2 for the answer (`open_refused`). */
static void open_out_step(struct usb_device_state *d)
{
    struct usb_endpoint endpoint;
    int rc;

    k_memset(&endpoint, 0, sizeof(endpoint));
    endpoint.number = d->interface.ep_out_number;
    endpoint.direction = USB_DIR_OUT;
    endpoint.type = USB_EP_BULK;
    endpoint.max_packet = d->interface.ep_out_max_packet;
    endpoint.interval = 0;
    d->ep_out_dci = d->interface.ep_out_number * 2;
    rc = xhci_endpoint_open(d->hc, d->slot, &endpoint);
    if (rc != 0) {
        open_refused(d, rc, "its second endpoint could not be opened");
        return;
    }
    d->state = ST_OPEN_EP2;
    arm(d);
}

/**
 * The step of ST_OPEN_HID: ask the controller to open the interrupt IN
 * endpoint of `d`'s interface `hid_if`, and wait in ST_OPEN_EP for the
 * answer (`open_refused`).
 */
static void open_hid_step(struct usb_device_state *d)
{
    const struct usb_interface_info *info = &d->hid->info[d->hid_if];
    struct usb_endpoint endpoint;
    int rc;

    k_memset(&endpoint, 0, sizeof(endpoint));
    endpoint.number = info->ep_number;
    endpoint.direction = USB_DIR_IN;
    endpoint.type = USB_EP_INTERRUPT;
    endpoint.max_packet = info->ep_max_packet;
    endpoint.interval = info->ep_interval;
    rc = xhci_endpoint_open(d->hc, d->slot, &endpoint);
    if (rc != 0) {
        open_refused(d, rc, "the endpoint of an interface could not be opened");
        return;
    }
    d->state = ST_OPEN_EP;
    arm(d);
}

/** Give the report `completion` to the interface of `hid` whose endpoint it
 * came from; a completion of no interface's endpoint is dropped. */
static void report_route(struct usb_hid_ifs *hid, const struct usb_completion *completion)
{
    int k;

    for (k = 0; k < hid->count; k++) {
        if (hid->at[k].ep_dci == completion->endpoint) {
            hid->at[k].report_done = *completion;
            hid->at[k].have_report = 1;
            return;
        }
    }
}

/**
 * Take the configuration `d` has read whole, in `config_long` or `buffer`:
 * the interfaces the hub, HID and storage drivers drive
 * (`usb_parse_config`), a HID device's into its frame of interfaces, and
 * the block of its functions (`cfg_build`), of which those drivers' are
 * excluded, a hub's or a stick's every one since it is the one interface
 * driven, and the rest offered to the class drivers. A device that only
 * class drivers take is of kind USB_KIND_CLASS, its `interface` the first
 * interface of the first function matched. Returns 1, or 0 with `d` failed
 * or let go as a device with no driver here, or when there was no memory and
 * the configuration is taken again (`answer_again`).
 */
static int configuration_take(struct usb_device_state *d)
{
    const uint8_t *config = d->config_long ? d->config_long : d->buffer;
    int length = (int)(d->config_length - d->short_by);
    uint32_t taken[8];
    int k;

    usb_parse_config(config, length, &d->interface, 1);
    k_memset(taken, 0, sizeof(taken));
    if (d->interface.found && d->interface.kind != USB_KIND_HID) {
        k_memset(taken, 0xFF, sizeof(taken));
    }
    if (d->interface.kind == USB_KIND_HID) {
        if (!hid_ifs_take(d, config, length)) {
            answer_again(d);
            return 0;
        }
        for (k = 0; k < d->hid->count; k++) {
            map_set(taken, d->hid->info[k].number);
        }
    }
    cfg_release(d->cfg);
    d->cfg = cfg_build(config, length, d->speed, taken);
    if (!d->cfg) {
        answer_again(d);
        return 0;
    }
    kfree(d->config_long);
    d->config_long = 0;
    if (fn_match(d) == 0 && !d->interface.found) {
        unsupported(d);
        return 0;
    }
    if (!d->interface.found) {
        for (k = 0; k < d->cfg->functions; k++) {
            const struct class_fn *fs = &d->cfg->fn[k];

            if (fs->f.driver) {
                d->interface.found = 1;
                d->interface.kind = USB_KIND_CLASS;
                d->interface.number = fs->f.interface[0].number;
                d->interface.class_code = fs->f.interface[0].setting[0].class_code;
                d->interface.subclass = fs->f.interface[0].setting[0].subclass;
                d->interface.protocol = fs->f.interface[0].setting[0].protocol;
                d->interface.config_value = fs->f.config;
                break;
            }
        }
    }
    return 1;
}

/**
 * The step of ST_OPEN_FN: ask the controller to open the next endpoint of
 * alternate setting zero of a function a class driver matched, and wait in
 * ST_OPEN_FN_WAIT for the answer; with none left, tell the device its
 * configuration (ST_SET_CONFIG). An endpoint not taken now is asked for again
 * (`open_refused`).
 */
static void open_fn_step(struct usb_device_state *d)
{
    struct class_fn *fs;
    const struct usb_endpoint *ep;
    int iface, rc;

    if (!fn_nth_endpoint(d, d->fn_cursor, &fs, &iface, &ep)) {
        if (control_out(d, 0x00, REQ_SET_CONFIGURATION, d->interface.config_value, 0) != 0) {
            fail(d, "it could not be told its configuration");
            return;
        }
        d->state = ST_SET_CONFIG;
        d->deadline = core_ms + CONFIG_MS;
        return;
    }
    rc = xhci_endpoint_open(d->hc, d->slot, ep);
    if (rc != 0) {
        open_refused(d, rc, "an endpoint of a function could not be opened");
        return;
    }
    d->state = ST_OPEN_FN_WAIT;
    arm(d);
}

/**
 * Ask `d` for its whole configuration, `config_length` bytes: into the
 * record's buffer, or into a heap buffer of its own (`config_long`) when it
 * is longer than USB_DESC_MAX, as a camera's is. Returns 1, or 0 with `d`
 * failed or, when there was no memory, to ask again (`answer_again`).
 */
static int config_ask(struct usb_device_state *d)
{
    int answer;

    kfree(d->config_long);
    d->config_long = 0;
    if (d->config_length > USB_DESC_MAX) {
        d->config_long = (uint8_t *)kzalloc(d->config_length);
        setup_fill(d->setup, 0x80, REQ_GET_DESCRIPTOR, DESC_CONFIG << 8, 0, (int)d->config_length);
        answer = d->config_long ? control(d, USB_DIR_IN, d->config_long, (int)d->config_length)
                                : -ENOMEM;
        if (answer == -ENOMEM) {
            answer_again(d);
            return 0;
        }
    } else {
        answer = control_in(d, REQ_GET_DESCRIPTOR, DESC_CONFIG << 8, 0, (int)d->config_length);
    }
    if (answer != 0) {
        fail(d, "its configuration could not be read");
        return 0;
    }
    return 1;
}

/** The controller opened the endpoint `fn_cursor` names: record it open in
 * its function and ask for the next (ST_OPEN_FN). */
static void open_fn_next(struct usb_device_state *d)
{
    struct class_fn *fs;
    const struct usb_endpoint *ep;
    int iface;

    if (fn_nth_endpoint(d, d->fn_cursor, &fs, &iface, &ep)) {
        fn_endpoint_open(fs, iface, ep);
    }
    d->fn_cursor++;
    d->state = ST_OPEN_FN;
    arm(d);
    open_fn_step(d);
}

/** Open the endpoints of the functions the class drivers matched and then
 * tell `d` its configuration, each endpoint opened, and so given its
 * bandwidth, before the device uses the configuration. */
static void configure_begin(struct usb_device_state *d)
{
    d->fn_cursor = 0;
    d->state = ST_OPEN_FN;
    arm(d);
    open_fn_step(d);
}

/**
 * Hand the configured device `d`, its strings read, to its driver: a stick
 * to the storage driver, a hub to the hub driver, and a device of
 * USB_KIND_CLASS to the class drivers that matched its functions, once it
 * runs and /sys shows it (`class_attach`). A hub whose driver finds no memory
 * is handed to it again, in ST_ATTACH.
 */
static void configured(struct usb_device_state *d)
{
    int rc;

    if (d->interface.kind == USB_KIND_STORAGE) {
        d->connects = d->ops->connects(d->hc, d->owner, d->port);
        if (msc_attach(d->hc, d->slot, d->interface.number, d->ep_dci, d->ep_out_dci) != 0) {
            fail(d, "this kernel drives no more sticks at once");
            return;
        }
        d->state = ST_RUNNING;
        enumerating[bus_of(d)] = -1;
        klog(KLOG_INFO, "usb", "device: port %s: %x:%x, class %d protocol %d, endpoints %d and %d",
             path_of(d), (int)d->vendor, (int)d->product, d->interface.class_code,
             d->interface.protocol, d->interface.ep_number, d->interface.ep_out_number);
        run_publish(d);
        return;
    }
    if (d->interface.kind == USB_KIND_HUB) {
        rc = hub_attach(d->hc, d->index, d->slot, d->interface.number, d->interface.protocol,
                        d->ep_dci, d->where.depth, d->speed == USB_SPEED_SUPER);
        if (rc == -ENOMEM) {
            d->state = ST_ATTACH;
            memory_again(d);
            return;
        }
        if (rc != 0) {
            fail(d, "this kernel drives no more hubs at once");
            return;
        }
        d->state = ST_RUNNING;
        d->refused = 0;
        d->unentered = 0;
        d->hub_multi = 0;
        enumerating[bus_of(d)] = -1;
        klog(KLOG_INFO, "usb", "device: port %s: %x:%x, class %d protocol %d, endpoint %d, a hub",
             path_of(d), (int)d->vendor, (int)d->product, d->interface.class_code,
             d->interface.protocol, d->interface.ep_number);
        run_publish(d);
        return;
    }
    d->state = ST_RUNNING;
    enumerating[bus_of(d)] = -1;
    klog(KLOG_INFO, "usb", "device: port %s: %x:%x, class %d, a device of class drivers",
         path_of(d), (int)d->vendor, (int)d->product, d->interface.class_code);
    run_publish(d);
    fn_attach_later(d);
}

/**
 * Move `d`, a device of another kind than HID, to the first string step
 * after `step` that sends a request (ST_STRINGS), or past the serial to its
 * driver (`configured`). Linux reads these strings of every device; /sys
 * shows them.
 */
static void strings_advance(struct usb_device_state *d, int step)
{
    int sent;

    for (step++; step <= HS_SERIAL; step++) {
        sent = string_request(d, step);
        if (sent < 0) {
            fail(d, "a request to it could not be queued");
            return;
        }
        if (sent > 0) {
            d->hid_step = step;
            d->state = ST_STRINGS;
            arm(d);
            return;
        }
    }
    configured(d);
}

/** Read the strings of `d`, configured and not a HID device, afresh. */
static void strings_begin(struct usb_device_state *d)
{
    d->langid = 0;
    d->manufacturer[0] = 0;
    d->product_name[0] = 0;
    d->serial[0] = 0;
    strings_advance(d, 0);
}

/**
 * One step of one device that is not running: one arm per state, each
 * reading the answer to the request the state before sent and sending the
 * next.
 *
 * A connect that does not settle within SETTLE_LIMIT_MS, a port that keeps
 * bouncing or a device pulled out again, frees the entry. A slot, an address,
 * a packet size or an endpoint that cannot be asked for because another
 * device's command is in flight is a turn to wait and not a refusal, until
 * the deadline armed at the step before. When every slot is taken, which
 * `xhci_command_done` reports as a failure with the controller's own code,
 * the device keeps its entry and its reset and asks again every STEP_MS: a
 * slot comes free when another device closes.
 *
 * A port whose reset has ended gives its device RECOVERY_MS before the
 * device is sent anything (ST_RECOVERY). An Address Device that fails or is
 * aborted unanswered is tried again after another reset of the port, on the
 * slot already given, up to ADDRESS_TRIES times in all, as Linux's
 * `hub_port_init` does; only then is the port refused.
 *
 * A low- or full-speed device whose control endpoint takes other than the 8
 * bytes it was opened with, as byte 7 of its descriptor says, has the
 * controller's context corrected before its whole descriptor is read.
 *
 * The configuration is read whole or not at all, since one walked only as
 * far as a buffer reached would drive a device by half its description; one
 * longer than USB_DESC_MAX is read into a heap buffer of its own, and an
 * answer that came back short is parsed only as far as it goes. Each
 * endpoint is opened, and so has bandwidth, before the device is told to use
 * the configuration it belongs to, the order the controller requires; a
 * stick's second endpoint is a command, and so a state, of its own, and the
 * endpoints of alternate setting zero of each function a class driver
 * matched are opened one by one (ST_OPEN_FN). Then a device that is not
 * HID has its strings read (ST_STRINGS), and a stick goes to its class
 * driver, a hub to the hub driver, a SuperSpeed hub known by its speed
 * since the specification puts its protocol 3 in the device descriptor and
 * leaves the interface's at zero, and the rest to the class drivers; a HID
 * device has its strings and report descriptor read and goes to the HID
 * driver (ST_HIDSETUP), in the boot protocol only when its descriptor
 * cannot be had or is refused and it is a boot keyboard or mouse. A running
 * keyboard or mouse whose report endpoint halted (ST_HALTED) has the endpoint
 * quiesced and runs again, or fails when it will not.
 *
 * A step that found no memory has left the device in a state that makes it
 * again, and the device rests until then (`memory_due`).
 */
static void step_device(struct usb_device_state *d)
{
    struct usb_command_result result;
    int index = d->index;
    int answer;

    if (d->state != ST_CLOSING && d->state != ST_HALTED && !memory_due(d)) {
        return;
    }
    switch (d->state) {
    case ST_CLOSING:
        step_closing(d);
        return;

    case ST_HALTED:
        halted_step(d);
        return;

    case ST_SETTLING:
        if (!d->ops->settled(d->hc, d->owner, d->port)) {
            if (expired(d)) {
                d->state = ST_FREE;
            }
            return;
        }
        if (enumerating[bus_of(d)] >= 0 && enumerating[bus_of(d)] != index) {
            return; /* another device has the command ring */
        }
        if (!xhci_command_free(d->hc)) {
            return; /* a command another device left is still on it */
        }
        if (address_zero_taken(d)) {
            return;
        }
        enumerating[bus_of(d)] = index;
        if (d->ops->reset_begin(d->hc, d->owner, d->port) != 0) {
            fail(d, "the port would not begin a reset");
            return;
        }
        d->state = ST_RESETTING;
        arm(d);
        return;

    case ST_RESETTING:
        answer = d->ops->reset_done(d->hc, d->owner, d->port);
        if (answer == 0) {
            return;
        }
        if (answer < 0) {
            fail(d, "the port never came out of reset");
            return;
        }
        {
            struct usb_port_status status;

            if (d->ops->status(d->hc, d->owner, d->port, &status) != 0 || !status.connected) {
                fail(d, "the device left during its reset");
                return;
            }
            d->speed = status.speed;
        }
        d->ready_at = core_ms + RECOVERY_MS;
        d->deadline = d->ready_at + STEP_MS;
        d->state = ST_RECOVERY;
        return;

    case ST_RECOVERY:
        recovery_step(d);
        return;

    case ST_READDRESS:
        readdress_step(d);
        return;

    case ST_SLOTWAIT:
        if (!expired(d)) {
            return;
        }
        if (enumerating[bus_of(d)] >= 0 && enumerating[bus_of(d)] != index) {
            d->deadline = core_ms + STEP_MS;
            return;
        }
        enumerating[bus_of(d)] = index;
        if (xhci_device_open(d->hc, &d->where, d->speed) != 0) {
            d->deadline = core_ms + STEP_MS;
            return;
        }
        d->state = ST_SLOT;
        arm(d);
        return;

    case ST_SLOT:
        result.code = 0;
        answer = command_result(d, &result);
        if (answer == 0) {
            return;
        }
        if (answer < 0 && result.code == USB_NO_SLOTS) {
            if (!d->waiting_said) {
                klog(KLOG_INFO, "usb", "device: port %s: waiting for a slot", path_of(d));
                d->waiting_said = 1;
            }
            enumerating[bus_of(d)] = -1;
            d->state = ST_SLOTWAIT;
            d->deadline = core_ms + STEP_MS;
            return;
        }
        if (answer < 0 || result.device <= 0) {
            fail(d, "the controller gave out no slot");
            return;
        }
        d->slot = result.device;
        address_begin(d);
        return;

    case ST_ADDRESS:
        answer = command_result(d, &result);
        if (answer == 0) {
            return;
        }
        if (answer < 0) {
            if (++d->address_tries < ADDRESS_TRIES) {
                klog(KLOG_INFO, "usb", "device: port %s: not addressed; reset again, try %d of %d",
                     path_of(d), d->address_tries + 1, ADDRESS_TRIES);
                d->state = ST_READDRESS;
                d->deadline = core_ms + CLOSE_LIMIT_MS;
                return;
            }
            fail(d, "the controller would not address the device");
            return;
        }
        if (control_in(d, REQ_GET_DESCRIPTOR, DESC_DEVICE << 8, 0, 8) != 0) {
            fail(d, "its first descriptor could not be asked for");
            return;
        }
        d->state = ST_DESC8;
        arm(d);
        return;

    case ST_DESC8:
        answer = transfer_result(d);
        if (answer == 0) {
            return;
        }
        if (answer < 0) {
            fail(d, "it did not answer for its descriptor");
            return;
        }
        if (d->short_by != 0) {
            fail(d, "its first descriptor came back short");
            return;
        }
        /* Byte 7 of the device descriptor is bMaxPacketSize0. */
        d->ep0_packet = d->buffer[7];
        if (d->ep0_packet != 8 && d->speed != USB_SPEED_HIGH && d->speed != USB_SPEED_SUPER) {
            if (xhci_device_packet_size(d->hc, d->slot, d->ep0_packet) != 0) {
                if (!expired(d)) {
                    return;
                }
                fail(d, "its control endpoint could not be corrected");
                return;
            }
            d->state = ST_PACKET;
            arm(d);
            return;
        }
        if (control_in(d, REQ_GET_DESCRIPTOR, DESC_DEVICE << 8, 0, 18) != 0) {
            fail(d, "its descriptor could not be asked for");
            return;
        }
        d->state = ST_DESC18;
        arm(d);
        return;

    case ST_PACKET:
        answer = command_result(d, &result);
        if (answer == 0) {
            return;
        }
        if (answer < 0) {
            fail(d, "the controller would not take the corrected packet size");
            return;
        }
        if (control_in(d, REQ_GET_DESCRIPTOR, DESC_DEVICE << 8, 0, 18) != 0) {
            fail(d, "its descriptor could not be asked for");
            return;
        }
        d->state = ST_DESC18;
        arm(d);
        return;

    case ST_DESC18:
        answer = transfer_result(d);
        if (answer == 0) {
            return;
        }
        if (answer < 0) {
            fail(d, "it did not answer for its descriptor");
            return;
        }
        if (d->short_by != 0) {
            fail(d, "its descriptor came back short");
            return;
        }
        d->vendor = (uint16_t)(d->buffer[8] | (d->buffer[9] << 8));
        d->product = (uint16_t)(d->buffer[10] | (d->buffer[11] << 8));
        d->release = (uint16_t)(d->buffer[12] | (d->buffer[13] << 8));
        d->i_manufacturer = d->buffer[14];
        d->i_product = d->buffer[15];
        d->i_serial = d->buffer[16];
        d->device_class = d->buffer[4];
        d->device_subclass = d->buffer[5];
        d->device_protocol = d->buffer[6];
        if (control_in(d, REQ_GET_DESCRIPTOR, DESC_CONFIG << 8, 0, 9) != 0) {
            fail(d, "its configuration could not be asked for");
            return;
        }
        d->state = ST_CONFIG9;
        arm(d);
        return;

    case ST_CONFIG9:
        answer = transfer_result(d);
        if (answer == 0) {
            return;
        }
        if (answer < 0) {
            fail(d, "it did not answer for its configuration");
            return;
        }
        if (d->short_by != 0) {
            fail(d, "its configuration header came back short");
            return;
        }
        d->config_length = (uint32_t)(d->buffer[2] | (d->buffer[3] << 8));
        if (d->config_length < 9) {
            fail(d, "its configuration is too short to be one");
            return;
        }
        if (!config_ask(d)) {
            return;
        }
        d->state = ST_CONFIGALL;
        arm(d);
        return;

    case ST_CONFIGALL:
        answer = transfer_result(d);
        if (answer == 0) {
            return;
        }
        if (answer < 0) {
            fail(d, "it did not answer for its configuration");
            return;
        }
        if (!configuration_take(d)) {
            return;
        }
        if (d->interface.kind == USB_KIND_CLASS) {
            configure_begin(d);
            return;
        }
        d->state = ST_OPEN_IN;
        arm(d);
        open_in_step(d);
        return;

    case ST_OPEN_IN:
        open_in_step(d);
        return;

    case ST_OPEN_EP:
        answer = command_result(d, &result);
        if (answer == 0) {
            return;
        }
        if (answer < 0) {
            fail(d, "the controller would not configure its endpoint");
            return;
        }
        if (d->interface.kind == USB_KIND_STORAGE) {
            d->state = ST_OPEN_OUT;
            arm(d);
            open_out_step(d);
            return;
        }
        if (d->interface.kind == USB_KIND_HID && d->hid_if + 1 < d->hid->count) {
            d->hid_if++;
            d->state = ST_OPEN_HID;
            arm(d);
            open_hid_step(d);
            return;
        }
        configure_begin(d);
        return;

    case ST_OPEN_HID:
        open_hid_step(d);
        return;

    case ST_OPEN_OUT:
        open_out_step(d);
        return;

    case ST_OPEN_EP2:
        answer = command_result(d, &result);
        if (answer == 0) {
            return;
        }
        if (answer < 0) {
            fail(d, "the controller would not configure its second endpoint");
            return;
        }
        configure_begin(d);
        return;

    case ST_OPEN_FN:
        open_fn_step(d);
        return;

    case ST_OPEN_FN_WAIT:
        answer = command_result(d, &result);
        if (answer == 0) {
            return;
        }
        if (answer < 0) {
            fail(d, "the controller would not configure an endpoint of a function");
            return;
        }
        open_fn_next(d);
        return;

    case ST_SET_CONFIG:
        answer = transfer_result(d);
        if (answer == 0) {
            return;
        }
        if (answer < 0) {
            klog(KLOG_WARN, "usb", "device: port %s: configuration: %s", path_of(d),
                 transfer_why(d));
            fail(d, "it refused its configuration");
            return;
        }
        if (d->interface.kind == USB_KIND_HID) {
            hid_begin(d);
            return;
        }
        strings_begin(d);
        return;

    case ST_STRINGS:
        answer = transfer_result(d);
        if (answer == 0) {
            return;
        }
        if (answer < 0) {
            d->state = ST_EP0RESET;
            arm(d);
            return;
        }
        string_take(d, d->hid_step);
        strings_advance(d, d->hid_step);
        return;

    case ST_HIDSETUP:
        answer = transfer_result(d);
        if (answer == 0) {
            return;
        }
        hid_answer(d, answer);
        return;

    case ST_EP0RESET:
        ep0reset_step(d);
        return;

    case ST_HIDAGAIN:
        hid_advance(d, d->hid_step - 1);
        return;

    case ST_ATTACH:
        configured(d);
        return;

    default:
        return;
    }
}

/* Whether a device that has appeared waits for a frame for its record, and
 * whether the pass under way found it still there. */
static int arrive_waits;
static int arrive_asked;

/** No frame could be had for the record of the device on port `port`: the next
 * passes try the port again, each of them, until there is one. */
static void arrive_again(int port)
{
    memory_tries++;
    arrive_asked = 1;
    if (!arrive_waits) {
        arrive_waits = 1;
        klog(KLOG_INFO, "usb", "device: port %d: waiting for memory", port + 1);
    }
}

/**
 * Give a device that has appeared on a port its entry, if one is free, to
 * settle within SETTLE_LIMIT_MS. `owner` is the hub's entry, or -1 for a root
 * port.
 *
 * `hc` is the controller the port is on: a root port's own, or the one the
 * hub that owns the port is on, so a device is always recorded against the
 * controller that will drive it. When the table is full the port is marked
 * as waiting for an entry, a hub's port on the hub's own record, and the
 * warning is made once; the port is tried again on every pass. A port whose
 * device finds no frame for its record is tried again too (`arrive_again`).
 */
static void device_arrive(struct xhci_ctrl *hc, int owner, int port)
{
    int i;

    for (i = 0; i < USB_MAX_DEVICES; i++) {
        if (dev_at(i)->state == ST_FREE) {
            device_lock(i);
            if (!dev_take(i)) {
                device_unlock(i);
                arrive_again(port);
                return;
            }
            arrive_waits = 0;
            dev_at(i)->state = ST_SETTLING;
            dev_at(i)->hc = hc;
            dev_at(i)->owner = owner;
            dev_at(i)->ops = owner < 0 ? &root_ops : &hub_ops;
            dev_at(i)->port = port;
            dev_at(i)->slot = 0;
            dev_at(i)->address_tries = 0;
            dev_at(i)->memory_wait = 0;
            dev_at(i)->memory_said = 0;
            dev_at(i)->ep_dci = 0;
            dev_at(i)->closing_asked = 0;
            dev_at(i)->abandoned = 0;
            dev_at(i)->have_control = 0;
            hid_ifs_release(dev_at(i));
            cfg_release(dev_at(i)->cfg);
            dev_at(i)->cfg = 0;
            kfree(dev_at(i)->config_long);
            dev_at(i)->config_long = 0;
            dev_at(i)->refused = 0;
            dev_at(i)->unentered = 0;
            dev_at(i)->interface.found = 0;
            dev_at(i)->interface.kind = USB_KIND_NONE;
            dev_at(i)->deadline = core_ms + SETTLE_LIMIT_MS;
            device_unlock(i);
            if (owner >= 0) {
                dev_at(owner)->unentered &= ~((uint32_t)1u << port);
            } else {
                port_unentered[xhci_number(hc)] &= ~((uint32_t)1u << port);
            }
            return;
        }
    }
    if (owner >= 0) {
        if (!(dev_at(owner)->unentered & ((uint32_t)1u << port))) {
            dev_at(owner)->unentered |= (uint32_t)1u << port;
            klog(KLOG_WARN, "usb", "device: port %s.%d: refused: the device table is full",
                 path_of(dev_at(owner)), port + 1);
        }
    } else if (!(port_unentered[xhci_number(hc)] & ((uint32_t)1u << port))) {
        port_unentered[xhci_number(hc)] |= (uint32_t)1u << port;
        klog(KLOG_WARN, "usb", "device: port %d: refused: the device table is full", port + 1);
    }
}

void usb_core_device_drop(struct xhci_ctrl *hc, int device, const char *why)
{
    int i;

    for (i = 0; i < USB_MAX_DEVICES; i++) {
        if (dev_at(i)->state == ST_RUNNING && dev_at(i)->hc == hc && dev_at(i)->slot == device) {
            klog(KLOG_WARN, "usb", "device: port %s: %s; its port is enumerated again",
                 path_of(dev_at(i)), why);
            device_remove(i);
            return;
        }
    }
}

/** The entry of slot `device` of `hc`, or NULL. */
static const struct usb_device_state *by_slot(const struct xhci_ctrl *hc, int device)
{
    int i;

    for (i = 0; i < USB_MAX_DEVICES; i++) {
        const struct usb_device_state *d = dev_at(i);

        if (d->state != ST_FREE && d->state != ST_TOMBSTONE && d->hc == hc && d->slot == device) {
            return d;
        }
    }
    return 0;
}

int usb_core_known(struct xhci_ctrl *hc, int device, struct usb_known *out)
{
    const struct usb_device_state *d = by_slot(hc, device);

    if (d == 0 || d->state != ST_RUNNING) {
        return -1;
    }
    out->hc = hc;
    out->owner = d->owner;
    out->port = d->port;
    out->connects = d->connects;
    out->vendor = d->vendor;
    out->product = d->product;
    out->release = d->release;
    k_memcpy(out->serial, d->serial, sizeof(out->serial));
    return 0;
}

int usb_core_again(const struct usb_known *was, struct xhci_ctrl *hc, int device)
{
    const struct usb_device_state *d = by_slot(hc, device);
    unsigned i;

    if (d == 0 || hc != was->hc || d->owner != was->owner || d->port != was->port ||
        d->ops->connects(hc, d->owner, d->port) != was->connects || d->vendor != was->vendor ||
        d->product != was->product || d->release != was->release) {
        return 0;
    }
    for (i = 0; i < sizeof(was->serial) && d->serial[i] == was->serial[i]; i++) {
        if (d->serial[i] == '\0') {
            return 1;
        }
    }
    return 0;
}

int usb_core_coming(const struct usb_known *was)
{
    uint32_t bit = (uint32_t)1u << (was->port & 31);
    int i;

    if (was->owner >= 0) {
        const struct usb_device_state *hub = dev_at(was->owner);

        if (hub->state != ST_RUNNING || hub->interface.kind != USB_KIND_HUB ||
            (hub->refused & bit) || !hub_connected(was->hc, was->owner, was->port)) {
            return 0;
        }
    } else if ((port_refused[xhci_number(was->hc)] & bit) ||
               !xhci_port_connected(was->hc, was->port)) {
        return 0;
    }
    for (i = 0; i < USB_MAX_DEVICES; i++) {
        const struct usb_device_state *d = dev_at(i);

        if (d->hc == was->hc && d->owner == was->owner && d->port == was->port &&
            (d->state == ST_RUNNING || d->state == ST_HALTED || d->state == ST_TOMBSTONE)) {
            return 0;
        }
    }
    return 1;
}

void usb_core_hub_port(int hub, int port, int connected)
{
    int i;

    if (hub < 0 || hub >= USB_MAX_DEVICES || dev_at(hub)->state != ST_RUNNING || port < 0 ||
        port >= 32) {
        return;
    }
    for (i = 0; i < USB_MAX_DEVICES; i++) {
        if (dev_at(i)->owner == hub && dev_at(i)->port == port && dev_at(i)->state != ST_FREE) {
            device_remove(i);
        }
    }
    dev_at(hub)->refused &= ~((uint32_t)1u << port);
    if (connected) {
        device_arrive(dev_at(hub)->hc, hub, port);
    }
}

int usb_core_hub_tell(int index, int ports, int multi_tt, int think_time)
{
    struct usb_device_state *d;
    struct usb_command_result result;
    int answer;

    if (index < 0 || index >= USB_MAX_DEVICES || dev_at(index)->state != ST_RUNNING) {
        return -1;
    }
    d = dev_at(index);
    if (enumerating[bus_of(d)] >= 0 && enumerating[bus_of(d)] != index) {
        return 0; /* another device has the command ring */
    }
    if (enumerating[bus_of(d)] != index && !xhci_command_free(d->hc)) {
        return 0; /* a command another device left is still on it */
    }
    enumerating[bus_of(d)] = index;
    if (!d->closing_asked) {
        d->hub_multi = multi_tt;
        if (xhci_device_hub(d->hc, d->slot, ports, multi_tt, think_time) != 0) {
            enumerating[bus_of(d)] = -1;
            return -1;
        }
        d->closing_asked = 1; /* the one command flag a running device has */
        d->deadline = core_ms + STEP_MS;
        return 0;
    }
    answer = command_result(d, &result);
    if (answer == 0) {
        return 0;
    }
    d->closing_asked = 0;
    enumerating[bus_of(d)] = -1;
    return answer < 0 ? -1 : 1;
}

void usb_core_hub_failed(int index, const char *why)
{
    if (index < 0 || index >= USB_MAX_DEVICES || dev_at(index)->state != ST_RUNNING) {
        return;
    }
    device_lock(index);
    fail(dev_at(index), why);
    device_unlock(index);
}

int usb_core_location(int index, struct usb_location *out)
{
    if (index < 0 || index >= USB_MAX_DEVICES || dev_at(index)->state == ST_FREE) {
        return -1;
    }
    *out = dev_at(index)->where;
    return 0;
}

/** Give back the frame of each entry that has come free, at the beginning of a
 * pass and not where it was freed: the record is the frame, and a caller that
 * released it itself would go on reading what it had just given away. */
static void entries_release(void)
{
    int i;

    for (i = 0; i < USB_MAX_DEVICES; i++) {
        if (devices[i] && devices[i]->state == ST_FREE) {
            device_lock(i);
            dev_release(i);
            device_unlock(i);
        }
    }
    cfg_reap();
}

/** Move every device by one step, each under its own mutex, so that a reader
 * of one waits for that one's step alone and never for the whole pass. */
static void devices_step(void)
{
    int i;

    for (i = 0; i < USB_MAX_DEVICES; i++) {
        if (dev_at(i)->state == ST_FREE || dev_at(i)->state == ST_TOMBSTONE) {
            continue;
        }
        device_lock(i);
        if (dev_at(i)->state == ST_RUNNING) {
            step_running(dev_at(i));
        } else {
            step_device(dev_at(i));
        }
        device_unlock(i);
    }
}

/**
 * Each controller is drained once. A completion is offered to the stick
 * driver and then to the hub driver, each of which takes its own, and
 * otherwise goes to the device on that controller whose slot it names, since
 * slot numbers repeat across controllers: on endpoint zero to a class
 * driver's request when its generation says so and to the core's own
 * otherwise, and on another endpoint to the function that has it open or to
 * the HID interface whose endpoint it is. A device that drained the
 * controller itself would take the others' completions and throw them away,
 * and a device enumerated beside a running one would never be answered.
 *
 * A device whose port says it has gone is taken down, its slot asked back
 * before the entry is reused. A connected port with no device, on a root
 * port or on a running hub, gets an entry unless it was refused, and an empty
 * port forgets its refusal, so the next thing plugged in there is tried like
 * any other. A hub's ports are looked at on every pass because the hub driver
 * reports a connection only once, and a device that found the table full
 * then would otherwise stay unknown after an entry came free. The class
 * drivers step last, so a command's next stage goes out in the same pass as
 * the answer to the one before it.
 */
void usb_core_step(uint32_t elapsed_ms)
{
    int port;
    int i;
    int n;

    core_ms += elapsed_ms;
    arrive_asked = 0;
    entries_release();

    for (n = 0; n < xhci_controllers(); n++) {
        struct xhci_ctrl *hc = xhci_controller(n);
        struct usb_completion completion;

        while (xhci_poll(hc, &completion)) {
            if (msc_completion(&completion)) {
                continue;
            }
            if (hub_completion(&completion)) {
                continue;
            }
            for (i = 0; i < USB_MAX_DEVICES; i++) {
                if (dev_at(i)->state == ST_FREE || dev_at(i)->hc != completion.hc ||
                    dev_at(i)->slot != completion.device) {
                    continue;
                }
                if (completion.endpoint == 1 && (completion.generation & CLASS_GENERATION)) {
                    ep0_completion(dev_at(i), &completion);
                } else if (completion.endpoint == 1) {
                    dev_at(i)->control = completion;
                    dev_at(i)->have_control = 1;
                } else if (!fn_completion(dev_at(i), &completion) && dev_at(i)->hid) {
                    report_route(dev_at(i)->hid, &completion);
                }
                break;
            }
        }
    }

    for (i = 0; i < USB_MAX_DEVICES; i++) {
        if (dev_at(i)->state == ST_FREE || dev_at(i)->state == ST_CLOSING ||
            dev_at(i)->state == ST_TOMBSTONE) {
            continue;
        }
        if (!dev_at(i)->ops->connected(dev_at(i)->hc, dev_at(i)->owner, dev_at(i)->port)) {
            device_remove(i);
        }
    }

    for (n = 0; n < xhci_controllers(); n++) {
        struct xhci_ctrl *hc = xhci_controller(n);
        int ports = xhci_ports(hc);

        for (port = 0; port < ports && port < 32; port++) {
            int known = 0;

            if (!xhci_port_connected(hc, port)) {
                port_refused[n] &= ~((uint32_t)1u << port);
                port_unentered[n] &= ~((uint32_t)1u << port);
                continue;
            }
            if (port_refused[n] & ((uint32_t)1u << port)) {
                continue;
            }
            for (i = 0; i < USB_MAX_DEVICES; i++) {
                if (dev_at(i)->state != ST_FREE && dev_at(i)->hc == hc && dev_at(i)->owner < 0 &&
                    dev_at(i)->port == port) {
                    known = 1;
                }
            }
            if (known) {
                continue;
            }
            device_arrive(hc, -1, port);
        }
    }

    for (i = 0; i < USB_MAX_DEVICES; i++) {
        struct usb_device_state *hub = dev_at(i);

        if (hub->state != ST_RUNNING || hub->interface.kind != USB_KIND_HUB) {
            continue;
        }
        for (port = 0; port < USB_HUB_PORT_MAX; port++) {
            struct usb_port_status status;
            int j;
            int known = 0;

            if (hub_port_status(hub->hc, i, port, &status) != 0 || !status.connected) {
                hub->refused &= ~((uint32_t)1u << port);
                hub->unentered &= ~((uint32_t)1u << port);
                continue;
            }
            if (hub->refused & ((uint32_t)1u << port)) {
                continue;
            }
            for (j = 0; j < USB_MAX_DEVICES; j++) {
                if (dev_at(j)->state != ST_FREE && dev_at(j)->owner == i &&
                    dev_at(j)->port == port) {
                    known = 1;
                }
            }
            if (!known) {
                device_arrive(hub->hc, i, port);
            }
        }
    }

    arrive_waits &= arrive_asked; /* it may have been pulled out again */

    devices_step();
    msc_step(elapsed_ms);
    hub_step(elapsed_ms);
}

void usb_core_reset(void)
{
    int k;
    int i;

    for (k = 0; k < XHCI_MAX_CONTROLLERS; k++) {
        port_refused[k] = 0;
        port_unentered[k] = 0;
        enumerating[k] = -1;
    }

    for (i = 0; i < USB_MAX_DEVICES; i++) {
        dev_release(i);
        running[i] = 0;
        run_key[i] = 0;
        mutex_init(&device_mutex[i], "usb_device");
    }
    device_nest = 0;
    arrive_waits = 0;
    devices_made = 1;
    core_ms = 0;
}

/** End the quiesce of `d`'s endpoint `quiesce_dci`, and give its command turn
 * back. */
static void quiesce_end(struct usb_device_state *d)
{
    xhci_endpoint_quiescing(d->hc, d->slot, d->quiesce_dci, 0);
    d->quiesce_stage = 0;
    enumerating[bus_of(d)] = -1;
}

/**
 * Issue the first command of a quiesce of `d`'s endpoint `endpoint`, whose turn
 * `d` has, by the endpoint's state as the controller last reported it: a
 * running one is stopped, a halted one reset, and a stopped one or one in the
 * Error state needs neither (xHCI 1.2, 4.6.9, 4.6.8, 4.6.10). Returns 0 when it
 * was issued.
 */
static int quiesce_begin(struct usb_device_state *d, int endpoint)
{
    int state = xhci_endpoint_state(d->hc, d->slot, endpoint);

    d->quiesce_dci = endpoint;
    d->quiesce_reset = state == XHCI_EP_HALTED;
    d->quiesce_stage = 1;
    if (state == XHCI_EP_HALTED) {
        return xhci_endpoint_reset(d->hc, d->slot, endpoint);
    }
    if (state == XHCI_EP_STOPPED || state == XHCI_EP_ERROR) {
        d->quiesce_stage = 2;
        return xhci_endpoint_dequeue_here(d->hc, d->slot, endpoint);
    }
    return xhci_endpoint_stop(d->hc, d->slot, endpoint);
}

/**
 * The controller takes one command at a time and the core is what shares it
 * out, so a class driver that issued its own would take the answer to
 * somebody else's. This takes the same turn enumeration takes, and holds it
 * from the first command to the answer of the last.
 *
 * Nothing is submitted on the endpoint from the first call, the wait for the
 * turn included, so the dequeue pointer is set past every block the driver
 * queued. The transfers are retired once it is, and before the toggle's reset,
 * which `clear` asks for and a halted endpoint's own reset has done already. A
 * device has one quiesce at a time: a call for another of its endpoints waits
 * until it ends.
 */
static int endpoint_quiesce(struct xhci_ctrl *hc, int device, int endpoint, int clear)
{
    int i;

    for (i = 0; i < USB_MAX_DEVICES; i++) {
        struct usb_device_state *d = dev_at(i);
        struct usb_command_result result;
        int answer;
        int rc = 0;

        if (d->state == ST_FREE || d->hc != hc || d->slot != device) {
            continue;
        }
        if (d->quiesce_stage == 0) {
            xhci_endpoint_quiescing(d->hc, device, endpoint, 1);
            if (enumerating[bus_of(d)] >= 0 && enumerating[bus_of(d)] != i) {
                return 0; /* another device has this controller's command ring */
            }
            if (!xhci_command_free(d->hc)) {
                return 0;
            }
            enumerating[bus_of(d)] = i;
            rc = quiesce_begin(d, endpoint);
        } else {
            if (d->quiesce_dci != endpoint) {
                return 0; /* another endpoint of the device is being quiesced */
            }
            answer = command_result(d, &result);
            if (answer == 0) {
                return 0;
            }
            if (answer < 0 || result.status != USB_XFER_OK) {
                quiesce_end(d);
                return -1;
            }
            if (d->quiesce_stage == 2) {
                xhci_endpoint_retire_all(d->hc, device, endpoint);
            }
            if (d->quiesce_stage == 3 ||
                (d->quiesce_stage == 2 && (!clear || d->quiesce_reset || endpoint == 1))) {
                quiesce_end(d);
                return 1;
            }
            d->quiesce_stage++;
            rc = d->quiesce_stage == 2 ? xhci_endpoint_dequeue_here(d->hc, device, endpoint)
                                       : xhci_endpoint_toggle_reset(d->hc, device, endpoint);
        }
        if (rc != 0) {
            quiesce_end(d);
            return -1;
        }
        d->deadline = core_ms + STEP_MS;
        return 0;
    }
    return -1;
}

int usb_core_endpoint_quiesce(struct xhci_ctrl *hc, int device, int endpoint)
{
    return endpoint_quiesce(hc, device, endpoint, 0);
}

int usb_core_clear_halt(struct xhci_ctrl *hc, int device, int endpoint)
{
    return endpoint_quiesce(hc, device, endpoint, 1);
}

/** Whether the device `d` is being enumerated, recovered or closed: in any
 * state but free, running, a tombstone or waiting for a slot. */
static int in_progress(const struct usb_device_state *d)
{
    return d->state != ST_FREE && d->state != ST_RUNNING && d->state != ST_TOMBSTONE &&
           d->state != ST_SLOTWAIT;
}

int usb_core_busy(void)
{
    int i;
    int busy = hub_starting() + msc_starting();

    for (i = 0; i < USB_MAX_DEVICES; i++) {
        if (in_progress(dev_at(i))) {
            busy++;
        }
    }
    return busy;
}

uint32_t usb_core_memory_tries(void)
{
    return memory_tries;
}

int usb_core_waiting(void)
{
    int i, k;

    if (arrive_waits) {
        return 1;
    }
    for (i = 0; i < USB_MAX_DEVICES; i++) {
        const struct usb_device_state *d = dev_at(i);
        const struct usb_cfg *cfg = d->cfg;

        if (d->state == ST_FREE || d->state == ST_TOMBSTONE) {
            continue;
        }
        if (d->state != ST_RUNNING || d->quiesce_stage != 0 || d->output_quiesce) {
            return 1;
        }
        for (k = 0; d->hid && k < d->hid->count; k++) {
            if (d->hid->at[k].live && d->hid->at[k].long_cap < 0) {
                return 1; /* no memory for its reports yet (`report_ask`) */
            }
        }
        if (!cfg) {
            continue;
        }
        if (cfg->queue || cfg->ep0_quiesce || cfg->attach_pending) {
            return 1;
        }
        for (k = 0; k < cfg->functions; k++) {
            if (cfg->fn[k].job.step != 0) {
                return 1;
            }
        }
    }
    return 0;
}

int usb_core_count(void)
{
    int i;
    int count = 0;

    for (i = 0; i < USB_MAX_DEVICES; i++) {
        if (dev_at(i)->state == ST_RUNNING) {
            count++;
        }
    }
    return count;
}

/** Append `s` to `out` at `at`, leaving room for a terminator in `size`;
 * returns the new end. */
static int put_str(char *out, int size, int at, const char *s)
{
    while (*s != '\0' && at < size - 1) {
        out[at] = *s++;
        at++;
    }
    return at;
}

/** Append `value` in base 10 or 16, as `put_str` appends a string. */
static int put_num(char *out, int size, int at, uint32_t value, int base)
{
    char tmp[12];
    int n = 0;

    if (value == 0) {
        tmp[n] = '0';
        n++;
    }
    while (value != 0 && n < (int)sizeof(tmp)) {
        uint32_t digit = value % (uint32_t)base;

        tmp[n] = (char)(digit < 10 ? '0' + digit : 'a' + (digit - 10));
        n++;
        value /= (uint32_t)base;
    }
    while (n > 0 && at < size - 1) {
        n--;
        out[at] = tmp[n];
        at++;
    }
    return at;
}

int usb_core_row(int index, struct usb_sys_row *row)
{
    return usb_core_interface(index, -1, row);
}

/** The interface of the running device `d` whose number is `ifnum`, of
 * those it drives, or its first for an `ifnum` of -1; NULL for none. */
static const struct usb_interface_info *interface_of(const struct usb_device_state *d, int ifnum)
{
    int k;

    if (!d->hid) {
        return ifnum < 0 || d->interface.number == ifnum ? &d->interface : 0;
    }
    for (k = 0; k < d->hid->count; k++) {
        if (d->hid->at[k].live && (ifnum < 0 || d->hid->info[k].number == ifnum)) {
            return &d->hid->info[k];
        }
    }
    return 0;
}

/** Fill `row` for the device `d`, which runs and whose mutex is held, and its
 * interface `info`. */
static void row_fill(const struct usb_device_state *d, const struct usb_interface_info *info,
                     struct usb_sys_row *row)
{
    row_place(d, row);
    row->devnum = d->slot;
    row->vendor = d->vendor;
    row->product = d->product;
    row->release = d->release;
    row->config = info->config_value;
    row->ifnum = info->number;
    row->ifclass = info->class_code;
    row->ifsubclass = info->subclass;
    row->ifprotocol = info->protocol;
}

int usb_core_interface(int index, int ifnum, struct usb_sys_row *row)
{
    const struct usb_device_state *d = device_read(index);
    const struct usb_interface_info *info;

    if (!d) {
        return -1;
    }
    info = d->state == ST_RUNNING ? interface_of(d, ifnum) : 0;
    if (info) {
        row_fill(d, info, row);
    }
    device_read_end(index);
    return info ? 0 : -1;
}

/** The driver bound to interface `number` of `d`, as /sys names it, or
 * NULL; `*hid` is set for a HID interface that runs. */
static const char *interface_driver(const struct usb_device_state *d, int number, int *hid)
{
    int k, i;

    *hid = 0;
    if (d->hid) {
        for (k = 0; k < d->hid->count; k++) {
            if (d->hid->info[k].number == number && d->hid->at[k].live) {
                *hid = 1;
                return "usbhid";
            }
        }
    }
    if (d->interface.kind == USB_KIND_HUB && d->interface.number == number) {
        return "hub";
    }
    if (d->interface.kind == USB_KIND_STORAGE && d->interface.number == number) {
        return "usb-storage";
    }
    for (k = 0; d->cfg && k < d->cfg->functions; k++) {
        const struct class_fn *fs = &d->cfg->fn[k];

        for (i = 0; fs->attached && !fs->f.gone && i < fs->f.interfaces; i++) {
            if (fs->f.interface[i].number == number) {
                return fs->f.driver->name;
            }
        }
    }
    return 0;
}

/** The bAlternateSetting interface `number` of `d` is on: its function's
 * setting in use, or 0 for an interface no function has. */
static int interface_alternate(const struct usb_device_state *d, int number)
{
    int k, i;

    for (k = 0; d->cfg && k < d->cfg->functions; k++) {
        const struct class_fn *fs = &d->cfg->fn[k];

        for (i = 0; i < fs->f.interfaces; i++) {
            const struct usb_function_interface *fi = &fs->f.interface[i];

            if (fi->number == number) {
                return fi->setting[fi->current].number;
            }
        }
    }
    return 0;
}

uint32_t usb_core_generation(int index)
{
    return index < 0 || index >= USB_MAX_DEVICES ? 0 : running[index];
}

int usb_core_key(int index)
{
    return index < 0 || index >= USB_MAX_DEVICES ? -1 : run_key[index] - 1;
}

int usb_core_sys_device(int index, struct usb_sys_device *out)
{
    const struct usb_device_state *d = device_read(index);
    const struct usb_interface_info *info;
    int k;

    if (!d) {
        return -1;
    }
    if (running[index] == 0) {
        device_read_end(index);
        return -1;
    }
    k_memset(out, 0, sizeof(*out));
    info = interface_of(d, -1);
    row_fill(d, info ? info : &d->interface, &out->row);
    out->generation = running[index];
    out->speed = d->speed;
    out->device_class = d->device_class;
    out->device_subclass = d->device_subclass;
    out->device_protocol = d->device_protocol;
    k_memcpy(out->manufacturer, d->manufacturer, sizeof(out->manufacturer));
    k_memcpy(out->product, d->product_name, sizeof(out->product));
    k_memcpy(out->serial, d->serial, sizeof(out->serial));
    for (k = 0; d->cfg && k < d->cfg->ifaces; k++) {
        struct usb_sys_interface *at = &out->interface[out->interfaces++];

        at->number = d->cfg->iface[k].number;
        at->class_code = d->cfg->iface[k].class_code;
        at->subclass = d->cfg->iface[k].subclass;
        at->protocol = d->cfg->iface[k].protocol;
        at->alternate = interface_alternate(d, at->number);
        at->driver = interface_driver(d, at->number, &at->hid);
    }
    device_read_end(index);
    return 0;
}

int usb_core_describe(int index, char *out, int size)
{
    const struct usb_device_state *d;
    char path[DEVICE_PATH_MAX];
    int at = 0;
    const char *speed = "unknown";

    if (out == 0 || size < 8 || (d = device_read(index)) == 0) {
        return 0;
    }
    if (d->state != ST_RUNNING) {
        device_read_end(index);
        return 0;
    }
    switch (d->speed) {
    case USB_SPEED_LOW:
        speed = "low";
        break;
    case USB_SPEED_FULL:
        speed = "full";
        break;
    case USB_SPEED_HIGH:
        speed = "high";
        break;
    case USB_SPEED_SUPER:
        speed = "super";
        break;
    default:
        break;
    }

    at = put_str(out, size, at, "port ");
    path_text(d, path);
    at = put_str(out, size, at, path);
    at = put_str(out, size, at, " ");
    at = put_str(out, size, at, speed);
    at = put_str(out, size, at, " ");
    at = put_num(out, size, at, d->vendor, 16);
    at = put_str(out, size, at, ":");
    at = put_num(out, size, at, d->product, 16);
    at = put_str(out, size, at, " class ");
    at = put_num(out, size, at, (uint32_t)d->interface.class_code, 10);
    at = put_str(out, size, at, " protocol ");
    at = put_num(out, size, at, (uint32_t)d->interface.protocol, 10);
    if (d->interface.kind == USB_KIND_HID && d->hid) {
        uint32_t reports = 0;
        int k;

        for (k = 0; k < d->hid->count; k++) {
            reports += d->hid->at[k].reports;
        }
        at = put_str(out, size, at, " reports ");
        at = put_num(out, size, at, reports, 10);
    }
    at = put_str(out, size, at, "\n");
    out[at] = '\0';
    device_read_end(index);
    return at;
}
