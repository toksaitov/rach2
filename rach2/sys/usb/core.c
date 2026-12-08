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
 * completions are drained from the timer's handler and the controller's
 * interrupt, where a wait would stop the clock. So no step of enumeration
 * waits for the one before it. Each call to `usb_core_step` moves every
 * device forward by one step, and a step that has not finished is looked at
 * again next time. An enumeration timeout starts cleanup. The device record
 * remains allocated until any outstanding slot-allocation command is resolved
 * and any returned slot is closed.
 *
 * One device is enumerated at a time on each controller, because a
 * controller has one command ring and this driver keeps one command in
 * flight on it. A second device on the same controller waits at its port.
 * The class drivers' commands take the same turn (`enumerating`).
 */

#include "core.h"

#include "../input.h"
#include "../klog.h"
#include "../lib/kstring.h"
#include "../lib/kirq.h"
#include "../lib/kerrno.h"
#include "../mm/kheap.h"
#include "../mm/paging.h"
#include "hid.h"
#include "hub.h"
#include "msc.h"
#include "../block/usbdisk.h"
#include "xhci.h"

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

/* Where a device is in its enumeration. */
#define ST_FREE       0
#define ST_SETTLING   1
#define ST_RESETTING  2
#define ST_SLOT       3
#define ST_ADDRESS    4
#define ST_DESC8      5
#define ST_PACKET     6
#define ST_DESC18     7
#define ST_CONFIG9    8
#define ST_CONFIGALL  9
#define ST_OPEN_EP    10
/* A stick has two endpoints and the controller takes one command each. */
#define ST_OPEN_EP2   18
#define ST_SET_CONFIG 11
#define ST_RUNNING    12
#define ST_CLOSING    14
#define ST_HALTED     16
/* A device whose slot the controller never gave back. The entry is not free
 * and never will be: the controller may still write into the rings and the
 * context that slot names, so nothing of this device is reused. */
#define ST_TOMBSTONE  17
/* Every slot the controller has is taken. The device keeps its entry and its
 * reset, and asks again every STEP_MS until one comes free. */
#define ST_SLOTWAIT   19
/* A port's reset has ended and the device is given RECOVERY_MS. */
#define ST_RECOVERY   20
/* An Address Device failed; the command ring is waited for before the port
 * is reset again. */
#define ST_READDRESS  21
/* A keyboard, mouse or other HID device is read before it runs: its strings,
 * and SET_IDLE and the report descriptor of each of its HID interfaces, one
 * control transfer each, `hid_step` and `hid_if` saying which
 * (ST_HIDSETUP); a request it refused leaves its control endpoint halted,
 * which is reset before the next (ST_EP0RESET). */
#define ST_HIDSETUP   22
#define ST_EP0RESET   23
/* The interrupt IN endpoint of a HID device's interface `hid_if` past its
 * first is to be opened; the controller takes one command each. */
#define ST_OPEN_HID   24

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
     * `long_report` of `long_cap` bytes from the heap; `report_at` is the
     * one the transfer outstanding fills. */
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
    /* Disable Slot has been asked for; on a running hub, the command of
     * `usb_core_hub_tell` is in flight. */
    int closing_asked;
    /* Said once, so a device waiting for a slot does not say so every pass. */
    int waiting_said;
    /* A command whose result must be consumed before the device closes. */
    int abandoned;
    uint32_t short_by; /* bytes the last control transfer came back short */
    /* A quiesce in progress on this device's endpoint `quiesce_dci`: 1 with
     * the stop or the reset out, 2 with the dequeue out. */
    int quiesce_stage;
    int quiesce_dci;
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
    /* The interface it is driven by, a HID device's first. */
    struct usb_interface_info interface;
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

/** The record of entry `i`, or a spare one that is always free. */
static struct usb_device_state *dev_at(int i)
{
    static struct usb_device_state none;

    return devices[i] ? devices[i] : &none;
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

/** Give back entry `i`'s frame, its interfaces' and its long buffers. */
static void dev_release(int i)
{
    if (devices[i]) {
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

static const struct usb_port_ops root_ops = {root_status, root_connected, root_settled,
                                             root_reset_begin, root_reset_done};

static const struct usb_port_ops hub_ops = {hub_port_status, hub_connected, hub_port_settled,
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

/**
 * A device's place as a path, `5` for root port 5 and `5.2` for port 2 of a
 * hub on it, in a buffer that the next call overwrites: it is for one record.
 */
static const char *path_of(const struct usb_device_state *d)
{
    static char text[USB_TREE_TIERS * 3 + 4];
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
    return text;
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
 * `step_closing` takes it.
 */
static void device_gone(int i)
{
    struct usb_device_state *d = dev_at(i);

    if (d->state == ST_FREE || d->state == ST_CLOSING || d->state == ST_TOMBSTONE) {
        return;
    }
    subtree_gone(i);
    if (d->state == ST_RUNNING || d->state == ST_HALTED) {
        klog(KLOG_INFO, "usb", "device: port %s: gone", path_of(d));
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

/** Every device under hub `hub`, depth-first: children before their hub. */
static void subtree_gone(int hub)
{
    int i;

    for (i = 0; i < USB_MAX_DEVICES; i++) {
        if (dev_at(i)->owner == hub && dev_at(i)->state != ST_FREE) {
            device_gone(i);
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
 * first time only.
 */
static void fail(struct usb_device_state *d, const char *why)
{
    klog(KLOG_WARN, "usb", "device: port %s: %s", path_of(d), why);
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
    if (d->port >= 0 && d->port < 32) {
        if (d->owner >= 0) {
            dev_at(d->owner)->refused |= (uint32_t)1u << d->port;
        } else {
            port_refused[bus_of(d)] |= (uint32_t)1u << d->port;
        }
    }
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
 * spent on devices that will never be driven.
 */
static void unsupported(struct usb_device_state *d)
{
    klog(KLOG_INFO, "usb", "device: port %s: %x:%x, class %d: no driver for it here", path_of(d),
         (int)d->vendor, (int)d->product, (int)d->interface.class_code);
    if (enumerating[bus_of(d)] == d->index) {
        enumerating[bus_of(d)] = -1;
    }
    hid_gone(d->index + 1);
    if (d->port >= 0 && d->port < 32) {
        if (d->owner >= 0) {
            dev_at(d->owner)->refused |= (uint32_t)1u << d->port;
        } else {
            port_refused[bus_of(d)] |= (uint32_t)1u << d->port;
        }
    }
    if (d->slot > 0) {
        d->state = ST_CLOSING;
        d->deadline = core_ms + STEP_MS;
        return;
    }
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
 */
static void step_closing(struct usb_device_state *d)
{
    struct usb_command_result result;
    int index = d->index;

    if (d->interface.kind == USB_KIND_HUB && subtree_closing(index)) {
        return;
    }
    if (enumerating[bus_of(d)] >= 0 && enumerating[bus_of(d)] != index) {
        return;
    }
    if (enumerating[bus_of(d)] != index && !d->abandoned && !xhci_command_free(d->hc)) {
        return;
    }
    enumerating[bus_of(d)] = index;

    if (d->abandoned) {
        int done = xhci_command_done(d->hc, &result);

        if (done == 0) {
            return; /* the controller gives up on it at its own deadline */
        }
        if (done == 1 && d->slot == 0 && result.device > 0) {
            d->slot = result.device;
        }
        d->abandoned = 0;
        d->deadline = core_ms + CLOSE_LIMIT_MS;
    }
    if (d->slot <= 0) {
        d->state = ST_FREE;
        enumerating[bus_of(d)] = -1;
        return;
    }
    if (d->closing_asked) {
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
        if (d->interface.kind == USB_KIND_STORAGE) {
            msc_slot_closed(d->hc, d->slot);
        }
        xhci_device_closed(d->hc, d->slot);
        d->slot = 0;
        enumerating[bus_of(d)] = -1;
        d->state = ST_FREE;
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
    if (xhci_device_address(d->hc, d->slot) != 0) {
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
    if (output_quiesce_step(d) <= 0) {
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
        f->long_cap = f->long_report ? length : 0;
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
 * One step of a running device: each HID interface's report handed on and
 * the next one asked for, and the output reports sent (`output_step`).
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
 * Put the HID device `d`, whose driver has taken one interface or more, to
 * work: end its bus's enumeration and record it.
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

/** Queue the next feature read or write of the interface being set up. */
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
        return -1;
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
 * Send the request of HID setup step `step` to `d`, or skip it: the
 * language of its strings, its manufacturer, product and serial strings,
 * and for its interface `hid_if`, SET_IDLE with a duration of 0, as
 * Linux's usbhid sends it, its report descriptor, and SET_PROTOCOL to the
 * boot protocol. Returns 1 when the request is out, 0 when the step has
 * nothing to send, -1 when it could not be queued.
 */
static int hid_request(struct usb_device_state *d, int step)
{
    const struct usb_interface_info *info = &d->hid->info[d->hid_if];

    switch (step) {
    case HS_LANGID:
        if (!d->i_manufacturer && !d->i_product && !d->i_serial) {
            return 0;
        }
        return control_in(d, REQ_GET_DESCRIPTOR, DESC_STRING << 8, 0, STRING_ASK) == 0 ? 1 : -1;
    case HS_MANUFACTURER:
    case HS_PRODUCT:
    case HS_SERIAL: {
        int index = step == HS_MANUFACTURER ? d->i_manufacturer
                    : step == HS_PRODUCT    ? d->i_product
                                            : d->i_serial;

        if (!index || !d->langid) {
            return 0;
        }
        return control_in(d, REQ_GET_DESCRIPTOR, DESC_STRING << 8 | index, d->langid, STRING_ASK) ==
                       0
                   ? 1
                   : -1;
    }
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

/** Publish the devices after their last feature reply. */
static void hid_finish_features(struct usb_device_state *d)
{
    struct usb_hid_if *f = &d->hid->at[d->hid_if];

    if (f->features) {
        f->features = 0;
        if (hid_setup_finish(d->index + 1, d->hid_if) != 0) {
            hid_bad_report(d);
        }
    }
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
 * interface or more; one with none is given up, as failed when an interface
 * refused a request and as a device with no driver here otherwise.
 */
static void hid_advance(struct usb_device_state *d, int step)
{
    struct usb_hid_if *f;
    struct hid_ids ids;
    int sent, k, live = 0;

    for (;;) {
        f = &d->hid->at[d->hid_if];
        for (step++; step < HS_DONE && !f->given_up; step++) {
            if (step == HS_PROTOCOL && !f->boot) {
                continue;
            }
            sent = hid_request(d, step);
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
            } else if (step == HS_FEATURE) {
                hid_finish_features(d);
            }
        }
        if (!f->given_up && f->boot) {
            hid_ids_of(d, d->hid_if, &ids);
            if (hid_attach_boot(d->index + 1, d->hid_if,
                                d->hid->info[d->hid_if].protocol == USB_PROTOCOL_KBD ? HID_KEYBOARD
                                                                                     : HID_MOUSE,
                                &ids) != 0) {
                hid_give_up(d, "no memory for its driver's state");
            }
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
    if (live == 0 && d->hid_why) {
        fail(d, d->hid_why);
        return;
    }
    if (live == 0) {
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
 * in the boot protocol; another interface it refuses is given up.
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
        if ((int)(STRING_ASK - d->short_by) >= 4 && d->buffer[1] == DESC_STRING) {
            d->langid = (uint16_t)(d->buffer[2] | (d->buffer[3] << 8));
        }
        break;
    case HS_MANUFACTURER:
        take_string(d, (int)(STRING_ASK - d->short_by), d->manufacturer);
        break;
    case HS_PRODUCT:
        take_string(d, (int)(STRING_ASK - d->short_by), d->product_name);
        break;
    case HS_SERIAL:
        take_string(d, (int)(STRING_ASK - d->short_by), d->serial);
        break;
    case HS_REPORT:
        hid_ids_of(d, d->hid_if, &ids);
        attached = hid_attach(d->index + 1, d->hid_if, &ids, d->buffer, got);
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

/** Reset the control endpoint of `d` after the request of HID setup step
 * `d->hid_step` was refused (ST_EP0RESET), then go on with the next step;
 * a device whose endpoint will not reset is given up. */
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
 * and fill it from the configuration in `d->buffer`: every HID interface the
 * walk keeps, `d->interface` the first, with its endpoint's index; the first
 * endpoint is the one opened first, `hid_if` 0. Returns 0 when no frame
 * could be had.
 */
static int hid_ifs_take(struct usb_device_state *d)
{
    int k;

    hid_ifs_release(d);
    d->hid = (struct usb_hid_ifs *)alloc_kernel_frame();
    if (!d->hid) {
        return 0;
    }
    k_memset(d->hid, 0, sizeof(*d->hid));
    d->hid->count = usb_parse_config(d->buffer, (int)(d->config_length - d->short_by), d->hid->info,
                                     USB_HID_INTERFACES);
    for (k = 0; k < d->hid->count; k++) {
        d->hid->at[k].ep_dci = d->hid->info[k].ep_number * 2 + 1;
    }
    d->hid_if = 0;
    return 1;
}

/**
 * The step of ST_OPEN_HID: ask the controller to open the interrupt IN
 * endpoint of `d`'s interface `hid_if`, and wait in ST_OPEN_EP for the
 * answer. A request the controller cannot take now is asked again at the
 * next step, until the deadline.
 */
static void open_hid_step(struct usb_device_state *d)
{
    const struct usb_interface_info *info = &d->hid->info[d->hid_if];
    struct usb_endpoint endpoint;

    k_memset(&endpoint, 0, sizeof(endpoint));
    endpoint.number = info->ep_number;
    endpoint.direction = USB_DIR_IN;
    endpoint.type = USB_EP_INTERRUPT;
    endpoint.max_packet = info->ep_max_packet;
    endpoint.interval = info->ep_interval;
    if (xhci_endpoint_open(d->hc, d->slot, &endpoint) != 0) {
        if (expired(d)) {
            fail(d, "the endpoint of an interface could not be opened");
        }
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
 * far as a buffer reached would drive a device by half its description; an
 * answer that came back short is parsed only as far as it goes. Each
 * endpoint is opened, and so has bandwidth, before the device is told to use
 * the configuration it belongs to, the order the controller requires; a
 * stick's second endpoint is a command, and so a state, of its own. Then a
 * stick goes to its class driver and a hub to the hub driver, a SuperSpeed
 * hub known by its speed since the specification puts its protocol 3 in the
 * device descriptor and leaves the interface's at zero; a HID device has
 * its strings and report descriptor read and goes to the HID driver
 * (ST_HIDSETUP), in the boot protocol only when its descriptor cannot be
 * had or is refused and it is a boot keyboard or mouse. A running
 * keyboard or mouse whose report endpoint halted (ST_HALTED) has the endpoint
 * quiesced and runs again, or fails when it will not.
 */
static void step_device(struct usb_device_state *d)
{
    struct usb_command_result result;
    int index = d->index;
    int answer;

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
        if (d->config_length < 9 || d->config_length > USB_DESC_MAX) {
            fail(d, "its configuration is longer than this kernel reads, or too short to be one");
            return;
        }
        if (control_in(d, REQ_GET_DESCRIPTOR, DESC_CONFIG << 8, 0, (int)d->config_length) != 0) {
            fail(d, "its configuration could not be read");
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
        usb_parse_config(d->buffer, (int)(d->config_length - d->short_by), &d->interface, 1);
        if (!d->interface.found) {
            unsupported(d);
            return;
        }
        if (d->interface.kind == USB_KIND_HID && !hid_ifs_take(d)) {
            fail(d, "no frame for its interfaces");
            return;
        }
        {
            struct usb_endpoint endpoint;

            k_memset(&endpoint, 0, sizeof(endpoint));
            endpoint.number = d->interface.ep_number;
            endpoint.direction = USB_DIR_IN;
            endpoint.type =
                (d->interface.kind == USB_KIND_STORAGE) ? USB_EP_BULK : USB_EP_INTERRUPT;
            endpoint.max_packet = d->interface.ep_max_packet;
            endpoint.interval = d->interface.ep_interval;
            d->ep_dci = d->interface.ep_number * 2 + 1;
            d->ep_out_dci = 0;
            if (xhci_endpoint_open(d->hc, d->slot, &endpoint) != 0) {
                if (!expired(d)) {
                    return;
                }
                fail(d, "its endpoint could not be opened");
                return;
            }
        }
        d->state = ST_OPEN_EP;
        arm(d);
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
            struct usb_endpoint endpoint;

            k_memset(&endpoint, 0, sizeof(endpoint));
            endpoint.number = d->interface.ep_out_number;
            endpoint.direction = USB_DIR_OUT;
            endpoint.type = USB_EP_BULK;
            endpoint.max_packet = d->interface.ep_out_max_packet;
            endpoint.interval = 0;
            d->ep_out_dci = d->interface.ep_out_number * 2;
            if (xhci_endpoint_open(d->hc, d->slot, &endpoint) != 0) {
                if (!expired(d)) {
                    return;
                }
                fail(d, "its second endpoint could not be opened");
                return;
            }
            d->state = ST_OPEN_EP2;
            arm(d);
            return;
        }
        if (d->interface.kind == USB_KIND_HID && d->hid_if + 1 < d->hid->count) {
            d->hid_if++;
            d->state = ST_OPEN_HID;
            arm(d);
            open_hid_step(d);
            return;
        }
        if (control_out(d, 0x00, REQ_SET_CONFIGURATION, d->interface.config_value, 0) != 0) {
            fail(d, "it could not be told its configuration");
            return;
        }
        d->state = ST_SET_CONFIG;
        d->deadline = core_ms + CONFIG_MS;
        return;

    case ST_OPEN_HID:
        open_hid_step(d);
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
        if (control_out(d, 0x00, REQ_SET_CONFIGURATION, d->interface.config_value, 0) != 0) {
            fail(d, "it could not be told its configuration");
            return;
        }
        d->state = ST_SET_CONFIG;
        d->deadline = core_ms + CONFIG_MS;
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
        if (d->interface.kind == USB_KIND_STORAGE) {
            if (msc_attach(d->hc, d->slot, d->interface.number, d->ep_dci, d->ep_out_dci) != 0) {
                fail(d, "this kernel drives no more sticks at once");
                return;
            }
            d->state = ST_RUNNING;
            enumerating[bus_of(d)] = -1;
            klog(KLOG_INFO, "usb",
                 "device: port %s: %x:%x, class %d protocol %d, endpoints %d and %d", path_of(d),
                 (int)d->vendor, (int)d->product, d->interface.class_code, d->interface.protocol,
                 d->interface.ep_number, d->interface.ep_out_number);
            return;
        }
        if (d->interface.kind == USB_KIND_HUB) {
            if (hub_attach(d->hc, d->index, d->slot, d->interface.number, d->interface.protocol,
                           d->ep_dci, d->where.depth, d->speed == USB_SPEED_SUPER) != 0) {
                fail(d, "this kernel drives no more hubs at once");
                return;
            }
            d->state = ST_RUNNING;
            d->refused = 0;
            d->unentered = 0;
            d->hub_multi = 0;
            enumerating[bus_of(d)] = -1;
            klog(KLOG_INFO, "usb",
                 "device: port %s: %x:%x, class %d protocol %d, endpoint %d, a hub", path_of(d),
                 (int)d->vendor, (int)d->product, d->interface.class_code, d->interface.protocol,
                 d->interface.ep_number);
            return;
        }
        hid_begin(d);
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

    default:
        return;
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
 * warning is made once; the port is tried again on every pass.
 */
static void device_arrive(struct xhci_ctrl *hc, int owner, int port)
{
    int i;

    for (i = 0; i < USB_MAX_DEVICES; i++) {
        if (dev_at(i)->state == ST_FREE) {
            if (!dev_take(i)) {
                klog(KLOG_WARN, "usb", "device: port %d: refused: no frame for its record",
                     port + 1);
                return;
            }
            dev_at(i)->state = ST_SETTLING;
            dev_at(i)->hc = hc;
            dev_at(i)->owner = owner;
            dev_at(i)->ops = owner < 0 ? &root_ops : &hub_ops;
            dev_at(i)->port = port;
            dev_at(i)->slot = 0;
            dev_at(i)->address_tries = 0;
            dev_at(i)->ep_dci = 0;
            dev_at(i)->closing_asked = 0;
            dev_at(i)->abandoned = 0;
            dev_at(i)->have_control = 0;
            hid_ifs_release(dev_at(i));
            dev_at(i)->refused = 0;
            dev_at(i)->unentered = 0;
            dev_at(i)->interface.found = 0;
            dev_at(i)->interface.kind = USB_KIND_NONE;
            dev_at(i)->deadline = core_ms + SETTLE_LIMIT_MS;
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
            device_gone(i);
            return;
        }
    }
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
            device_gone(i);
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
    fail(dev_at(index), why);
}

int usb_core_location(int index, struct usb_location *out)
{
    if (index < 0 || index >= USB_MAX_DEVICES || dev_at(index)->state == ST_FREE) {
        return -1;
    }
    *out = dev_at(index)->where;
    return 0;
}

/**
 * An entry that has come free gives its frame back here and not where it was
 * freed: the record is the frame, and a caller that released it itself would
 * go on reading what it had just given away.
 *
 * Each controller is drained once. A completion is offered to the stick
 * driver and then to the hub driver, each of which takes its own, and
 * otherwise goes to the device on that controller whose slot it names, since
 * slot numbers repeat across controllers. A device that drained the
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

    for (i = 0; i < USB_MAX_DEVICES; i++) {
        if (devices[i] && devices[i]->state == ST_FREE) {
            dev_release(i);
        }
    }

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
                if (completion.endpoint == 1) {
                    dev_at(i)->control = completion;
                    dev_at(i)->have_control = 1;
                } else if (dev_at(i)->hid) {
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
            device_gone(i);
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

    for (i = 0; i < USB_MAX_DEVICES; i++) {
        if (dev_at(i)->state == ST_RUNNING) {
            step_running(dev_at(i));
        } else if (dev_at(i)->state != ST_FREE && dev_at(i)->state != ST_TOMBSTONE) {
            step_device(dev_at(i));
        }
    }

    msc_step(elapsed_ms);
    hub_step(elapsed_ms);
    usbdisk_step();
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
    }
    core_ms = 0;
}

/**
 * The controller takes one command at a time and the core is what shares it
 * out, so a class driver that issued its own would take the answer to
 * somebody else's. This takes the same turn enumeration takes, and holds it
 * from the first command to the answer of the last.
 *
 * The first command depends on the endpoint's state as the controller last
 * reported it: a running one is stopped, a halted one reset, and a stopped
 * one or one in the Error state needs neither (xHCI 1.2, 4.6.9, 4.6.8,
 * 4.6.10). Nothing is submitted on the endpoint from the first call, the wait
 * for the turn included, so the dequeue pointer is set past every block the
 * driver queued. A device has one quiesce at a time: a call for another of
 * its endpoints waits until it ends.
 */
int usb_core_endpoint_quiesce(struct xhci_ctrl *hc, int device, int endpoint)
{
    int i;

    for (i = 0; i < USB_MAX_DEVICES; i++) {
        struct usb_device_state *d = dev_at(i);
        struct usb_command_result result;
        int answer;
        int rc;

        if (d->state == ST_FREE || d->hc != hc || d->slot != device) {
            continue;
        }
        if (d->quiesce_stage == 0) {
            int state;

            xhci_endpoint_quiescing(d->hc, device, endpoint, 1);
            if (enumerating[bus_of(d)] >= 0 && enumerating[bus_of(d)] != i) {
                return 0; /* another device has this controller's command ring */
            }
            if (!xhci_command_free(d->hc)) {
                return 0;
            }
            enumerating[bus_of(d)] = i;
            d->quiesce_dci = endpoint;
            state = xhci_endpoint_state(d->hc, device, endpoint);
            if (state == XHCI_EP_HALTED) {
                rc = xhci_endpoint_reset(d->hc, device, endpoint);
                d->quiesce_stage = 1;
            } else if (state == XHCI_EP_STOPPED || state == XHCI_EP_ERROR) {
                rc = xhci_endpoint_dequeue_here(d->hc, device, endpoint);
                d->quiesce_stage = 2;
            } else {
                rc = xhci_endpoint_stop(d->hc, device, endpoint);
                d->quiesce_stage = 1;
            }
            if (rc != 0) {
                d->quiesce_stage = 0;
                xhci_endpoint_quiescing(d->hc, device, endpoint, 0);
                enumerating[bus_of(d)] = -1;
                return -1;
            }
            d->deadline = core_ms + STEP_MS;
            return 0;
        }
        if (d->quiesce_dci != endpoint) {
            return 0; /* a quiesce of another endpoint of the device is in progress */
        }
        answer = command_result(d, &result);
        if (answer == 0) {
            return 0;
        }
        if (answer < 0 || result.status != USB_XFER_OK) {
            d->quiesce_stage = 0;
            xhci_endpoint_quiescing(d->hc, device, endpoint, 0);
            enumerating[bus_of(d)] = -1;
            return -1;
        }
        if (d->quiesce_stage == 1) {
            if (xhci_endpoint_dequeue_here(d->hc, device, endpoint) != 0) {
                d->quiesce_stage = 0;
                xhci_endpoint_quiescing(d->hc, device, endpoint, 0);
                enumerating[bus_of(d)] = -1;
                return -1;
            }
            d->quiesce_stage = 2;
            d->deadline = core_ms + STEP_MS;
            return 0;
        }
        xhci_endpoint_retire_all(d->hc, device, endpoint);
        xhci_endpoint_quiescing(d->hc, device, endpoint, 0);
        d->quiesce_stage = 0;
        enumerating[bus_of(d)] = -1;
        return 1;
    }
    return -1;
}

int usb_core_clear_halt(struct xhci_ctrl *hc, int device, int endpoint)
{
    return usb_core_endpoint_quiesce(hc, device, endpoint);
}

/** Send a control request for a class driver and sleep until it ends, as
 * `core.h` describes it. A stub until the class drivers' calls are written:
 * it sends nothing and returns -ENOSYS. */
int usb_core_control_wait(struct usb_function *function, const uint8_t *setup, uint8_t *buffer,
                          uint32_t length)
{
    (void)function;
    (void)setup;
    (void)buffer;
    (void)length;
    return -ENOSYS;
}

/** Change an interface's alternate setting for a class driver, as
 * `core.h` describes it. A stub: it changes nothing and returns -ENOSYS. */
int usb_core_set_interface_wait(struct usb_function *function, int interface, int alternate,
                                int *handles)
{
    (void)function;
    (void)interface;
    (void)alternate;
    (void)handles;
    return -ENOSYS;
}

/** Queue a bulk or interrupt transfer for a class driver, as `core.h`
 * describes it. A stub: it queues nothing and returns -ENOSYS. */
int usb_core_submit(struct usb_function *function, int endpoint,
                    const struct usb_transfer *transfer)
{
    (void)function;
    (void)endpoint;
    (void)transfer;
    return -ENOSYS;
}

/** Queue an isochronous transfer for a class driver, as `core.h`
 * describes it. A stub: it queues nothing and returns -ENOSYS. */
int usb_core_iso_submit(struct usb_function *function, int endpoint,
                        const struct usb_iso_transfer *transfer)
{
    (void)function;
    (void)endpoint;
    (void)transfer;
    return -ENOSYS;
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
    int busy = 0;
    uint32_t flags;

    flags = kirq_save();
    for (i = 0; i < USB_MAX_DEVICES; i++) {
        if (in_progress(dev_at(i))) {
            busy++;
        }
    }
    busy += hub_starting() + msc_starting();
    kirq_restore(flags);
    return busy;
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

int usb_core_interface(int index, int ifnum, struct usb_sys_row *row)
{
    const struct usb_device_state *d;
    const struct usb_interface_info *info;
    int chain[USB_TREE_TIERS + 1];
    int depth = 0;
    uint32_t flags;

    if (index < 0 || index >= USB_MAX_DEVICES) {
        return -1;
    }
    flags = kirq_save();
    d = dev_at(index);
    info = d->state == ST_RUNNING ? interface_of(d, ifnum) : 0;
    if (!info) {
        kirq_restore(flags);
        return -1;
    }
    row->bus = bus_of(d) + 1;
    row->devnum = d->slot;
    row->vendor = d->vendor;
    row->product = d->product;
    row->release = d->release;
    row->config = info->config_value;
    row->ifnum = info->number;
    row->ifclass = info->class_code;
    row->ifsubclass = info->subclass;
    row->ifprotocol = info->protocol;
    while (d != 0 && depth <= USB_TREE_TIERS) {
        chain[depth++] = d->port + 1;
        d = d->owner >= 0 ? dev_at(d->owner) : 0;
    }
    row->depth = depth;
    while (depth > 0) {
        row->ports[row->depth - depth] = chain[depth - 1];
        depth--;
    }
    kirq_restore(flags);
    return 0;
}

int usb_core_describe(int index, char *out, int size)
{
    struct usb_device_state *d;
    int at = 0;
    const char *speed = "unknown";
    uint32_t flags;

    if (index < 0 || index >= USB_MAX_DEVICES || out == 0 || size < 8) {
        return 0;
    }
    flags = kirq_save();
    d = dev_at(index);
    if (d->state != ST_RUNNING) {
        kirq_restore(flags);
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
    at = put_str(out, size, at, path_of(d));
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
    kirq_restore(flags);
    return at;
}
