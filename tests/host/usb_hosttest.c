/*
 * usb_hosttest.c: the USB core, usb/core.c, with no controller: its walk of a
 * configuration's descriptors, the quiesce of an endpoint, the slot given
 * back, a keyboard's LED report and the control endpoint's recovery after
 * one fails, and a device of several HID interfaces, up to fifteen,
 * enumerated from its configuration to its running or its unplugging; and a
 * camera's function given to a class driver, with its alternate settings,
 * its transfers and its removal.
 *
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/mutex_none.c
 *
 * What a device says about itself arrives as a string of descriptors, each
 * giving its own length, and the walk has nothing but those lengths to go
 * by. QEMU's emulated keyboard and mouse send correct ones, as does every
 * working device; a malformed descriptor is what a broken device, or a
 * hostile one, sends.
 *
 * So the walk is compiled natively and given descriptors no device would send,
 * in buffers allocated to the exact length, under AddressSanitizer. A read
 * past the end is then a failure rather than a byte of whatever follows.
 */

extern int printf(const char *fmt, ...);
extern void *malloc(unsigned long size);
extern void free(void *p);

#include "../../rach2/sys/usb/core.h"
#include "../../rach2/sys/usb/hid.h"
#include "../../rach2/sys/usb/hub.h"

/* ---- the functions outside core.c that it calls ---- */

#include "../../rach2/sys/usb/xhci.h"

/** Discard the message: no row checks the log. */
void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    (void)subsystem;
    (void)format;
}

#include "../../rach2/sys/lib/kdef.h"

/** Fill `n` bytes at `ptr` with `c`, as the kernel's `k_memset`, which this
 * test does not build. */
void *k_memset(void *ptr, int c, size_t n)
{
    unsigned char *p = (unsigned char *)ptr;

    while (n-- > 0) {
        *p++ = (unsigned char)c;
    }
    return ptr;
}

/** Copy `n` bytes from `src` to `dst`, as the kernel's `k_memcpy`. */
void *k_memcpy(void *dst, const void *src, size_t n)
{
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;

    while (n-- > 0) {
        *d++ = *s++;
    }
    return dst;
}

/* The frames the core takes its device records from. On the host they are
 * pages of this program's memory, and none is given to a controller. */
#define FRAME_COUNT 64
static uint8_t frames[FRAME_COUNT][4096] __attribute__((aligned(4096)));
static uint8_t frame_taken[FRAME_COUNT];

/** Take a free frame, or return 0 when all are taken. */
void *alloc_kernel_frame(void)
{
    unsigned i;

    for (i = 0; i < FRAME_COUNT; i++) {
        if (!frame_taken[i]) {
            frame_taken[i] = 1;
            return &frames[i][0];
        }
    }
    return 0;
}

/** Give back a frame `alloc_kernel_frame` took. */
void free_kernel_frame(void *frame)
{
    unsigned i;

    for (i = 0; i < FRAME_COUNT; i++) {
        if (frame == &frames[i][0]) {
            frame_taken[i] = 0;
            return;
        }
    }
}

/* The one controller. The stubs stand for the driver, so its record is a
 * token that is never dereferenced. */
static struct xhci_ctrl *the_ctrl = (struct xhci_ctrl *)1;

/** Return 1: there is one controller. */
int xhci_controllers(void)
{
    return 1;
}

/** Return the one controller for `n` 0, else 0. */
struct xhci_ctrl *xhci_controller(int n)
{
    return n == 0 ? the_ctrl : 0;
}

/** Return 0 for the one controller, else -1. */
int xhci_number(const struct xhci_ctrl *hc)
{
    return hc == the_ctrl ? 0 : -1;
}

/* How many root ports the port scan looks at: none but in the rows of a device
 * that appears. */
static int port_count;

/** Return `port_count`. */
int xhci_ports(struct xhci_ctrl *hc)
{
    return port_count;
}

/* Whether a high-speed device is connected and enabled on every root port,
 * for the rows that step a running device. */
static int port_present;

/** Report a connected, enabled high-speed device when `port_present` is
 * set; return -1 otherwise. */
int xhci_port_status(struct xhci_ctrl *hc, int port, struct usb_port_status *out)
{
    (void)port;
    if (!port_present) {
        return -1;
    }
    out->connected = 1;
    out->enabled = 1;
    out->speed = USB_SPEED_HIGH;
    return 0;
}

/** Return `port_present`, as `xhci_port_status` reports the port. */
int xhci_port_connected(struct xhci_ctrl *hc, int port)
{
    (void)hc;
    (void)port;
    return port_present;
}

/* The connection changes of every root port. */
static uint32_t port_connects;

/** Return `port_connects`. */
uint32_t xhci_port_connects(struct xhci_ctrl *hc, int port)
{
    (void)hc;
    (void)port;
    return port_connects;
}

/* Whether the root ports have settled and can be reset. */
static int port_settled;

/** Return `port_settled`. */
int xhci_port_settled(struct xhci_ctrl *hc, int port)
{
    (void)port;
    return port_settled;
}

/** Begin a reset when `port_settled` is set, else return -1. */
int xhci_port_reset_begin(struct xhci_ctrl *hc, int port)
{
    (void)port;
    return port_settled ? 0 : -1;
}

/** Return -1, as `xhci_port_reset_begin` does. */
int xhci_port_reset_done(struct xhci_ctrl *hc, int port)
{
    (void)port;
    return -1;
}

/** Return 0: the slot is marked a hub. */
int xhci_device_hub(struct xhci_ctrl *hc, int device, int ports, int multi_tt, int think_time)
{
    (void)device;
    (void)ports;
    (void)multi_tt;
    (void)think_time;
    return 0;
}

/** Return -1: the rows open no slot through the driver. */
int xhci_device_open(struct xhci_ctrl *hc, const struct usb_location *where, int speed)
{
    (void)where;
    (void)speed;
    return -1;
}

/* What the address of a device answers, -1 when no row sets it, and how often
 * it was asked for. */
static int address_answer = -1;
static int address_asked;

/** Return `address_answer`. */
int xhci_device_address(struct xhci_ctrl *hc, int device)
{
    (void)device;
    address_asked++;
    return address_answer;
}

/** Return -1: no packet size is changed. */
int xhci_device_packet_size(struct xhci_ctrl *hc, int device, int max_packet)
{
    (void)device;
    (void)max_packet;
    return -1;
}

/*
 * The controller's command ring, as the core sees it: one command in flight
 * at a time, issued by the calls below and answered when the row says so.
 * What was issued is recorded in order, for the rows that check which
 * command came first and that the turn was held across them.
 */
#define CMD_STOP     1
#define CMD_RESET    2
#define CMD_DEQUEUE  3
#define CMD_DISABLE  4
#define CMD_ENABLE   5
#define CMD_OPEN     6
#define CMD_RECONFIG 7
#define CMD_TOGGLE   8
static struct {
    int pending;   /* a command issued and not yet answered */
    int answer;    /* 1 to answer it with `status`, 0 to leave it */
    int status;    /* the answer's status */
    int code;      /* the answer's completion code */
    int last_what; /* the last command issued, CMD_* */

    /* The slot the answer gives back, the slot of the last Disable Slot, and
     * the slot `xhci_device_closed` was told of; 0 for none. */
    int result_device;
    int disabled_device;
    int closed_device;
    int refuse_issue; /* every issue answers -1 */

    /* The first 8 commands issued, in order, and the endpoint each named;
     * `count` is every command issued, which may be more. */
    int issued[8];
    int endpoint[8];
    int count;
    int ep_state; /* the endpoint's state, as the driver would report it */

    /* The calls that set and that cleared a quiescing flag. */
    int quiescing_on, quiescing_off;
    int quiescing_endpoint; /* the endpoint the last flag call named */
    int quiescing[32];      /* the flag per endpoint */

    /* The calls of `xhci_endpoint_retire_all`. */
    int retired_all;
    int submits; /* transfers the core tried to submit */

    /* The transfers submitted on the control endpoint, and the last of
     * them: its setup packet, its data stage's length and direction, and
     * the first byte of its data. */
    int control_submits;
    uint8_t setup[8];
    uint32_t length;
    int direction;
    int data;
    /* The last transfer on another endpoint: its length and buffer; and
     * the endpoints, by DCI, a transfer was submitted on, a bit each. */
    uint32_t in_length;
    const uint8_t *in_buffer;
    uint32_t in_endpoints;

    /* Whether `xhci_endpoint_open` issues its command, and the endpoints
     * it opened, by DCI, a bit each. */
    int open_ok;
    uint32_t opened;
    /* The error it returns instead, 0 for none, and how often it was asked. */
    int open_error;
    int open_asked;

    /* The first 32 control requests, each its bRequest, its descriptor
     * type for GET_DESCRIPTOR, and the low byte of its wIndex, packed as
     * `request(...)` packs them, and the last, packed the same way;
     * `requests` counts them all. */
    int request[32];
    int last_request;
    int requests;
} ring;

/*
 * The class drivers' side of the model, on for the camera's rows: the
 * transfers the controller holds on endpoints other than zero, oldest
 * first; the completions `xhci_poll` gives; how class requests on
 * endpoint zero and commands are answered; and a log of what happened, a
 * letter each, in order.
 */
#define CM_OUT  32
#define CM_DONE 64
static struct {
    int active;
    struct {
        int dci;
        uint32_t generation, length;
        const struct usb_iso_transfer *iso;
    } out[CM_OUT];
    int outs;
    struct usb_completion done[CM_DONE];
    int head, tail;

    int control_hold;         /* leave class requests on endpoint zero unanswered */
    int refuse_set_interface; /* stall SET_INTERFACE */
    int class_requests;       /* class requests submitted on endpoint zero */
    uint8_t class_setup[8];   /* the last one's setup */

    int fail_stop;       /* answer Stop Endpoint with a failure */
    int disable;         /* Disable Slot: 0 succeeds, 1 fails, 2 is never answered */
    int reconfig_refuse; /* the next reconfigurations refused */
    int reconfig_code;   /* with this code */
    int reconfigs;       /* reconfigurations issued */
    int drops, adds;     /* the last one's endpoints */
    int drop[32];
    struct usb_endpoint add[8];

    char log[512];
    int logged;
} cm;

/** Append `c` to the class model's log. */
static void cm_log(char c)
{
    if (cm.active && cm.logged < (int)sizeof(cm.log) - 1) {
        cm.log[cm.logged++] = c;
        cm.log[cm.logged] = '\0';
    }
}

/** Give `xhci_poll` the completion `c`. */
static void cm_queue(const struct usb_completion *c)
{
    if (cm.tail - cm.head < CM_DONE) {
        cm.done[cm.tail++ % CM_DONE] = *c;
    }
}

/** Pack a control request as `ring.request` keeps it. */
static int request(int brequest, int desc_type, int windex)
{
    return brequest << 16 | desc_type << 8 | windex;
}

/*
 * Issue a command on `endpoint`, with the preconditions the driver keeps: a
 * stop is issued only on a running endpoint, a reset only on a halted one, the
 * toggle's reset only on a stopped one, and a dequeue only on one that is
 * stopped or in the Error state (xHCI 1.2, 4.6.9, 4.6.8, 4.6.10); the
 * endpoint's state moves on with the command's
 * success.
 */
static int ring_issue(int what, int endpoint)
{
    if (ring.refuse_issue || ring.pending) {
        return -1;
    }
    if ((what == CMD_STOP && ring.ep_state != XHCI_EP_RUNNING) ||
        (what == CMD_RESET && ring.ep_state != XHCI_EP_HALTED) ||
        (what == CMD_TOGGLE && ring.ep_state != XHCI_EP_STOPPED) ||
        (what == CMD_DEQUEUE && ring.ep_state != XHCI_EP_STOPPED &&
         ring.ep_state != XHCI_EP_ERROR)) {
        return -1;
    }
    if (ring.count < 8) {
        ring.issued[ring.count] = what;
        ring.endpoint[ring.count] = endpoint;
    }
    ring.count++;
    ring.pending = 1;
    ring.last_what = what;
    cm_log("?sRqxeoCt"[what]);
    return 0;
}

/** Empty the record, with no command pending and the endpoint running. */
static void ring_reset(void)
{
    int i;

    for (i = 0; i < 8; i++) {
        ring.issued[i] = 0;
    }
    ring.pending = 0;
    ring.answer = 0;
    ring.status = USB_XFER_OK;
    ring.code = 0;
    ring.last_what = 0;
    ring.result_device = 0;
    ring.disabled_device = 0;
    ring.closed_device = 0;
    ring.refuse_issue = 0;
    ring.count = 0;
    ring.ep_state = XHCI_EP_RUNNING;
    ring.quiescing_on = 0;
    ring.quiescing_off = 0;
    ring.quiescing_endpoint = 0;
    for (i = 0; i < 32; i++) {
        ring.quiescing[i] = 0;
    }
    ring.retired_all = 0;
    ring.submits = 0;
    ring.control_submits = 0;
    for (i = 0; i < 8; i++) {
        ring.setup[i] = 0;
    }
    ring.length = 0;
    ring.direction = -1;
    ring.data = -1;
    ring.in_endpoints = 0;
    ring.open_ok = 0;
    ring.opened = 0;
    ring.open_error = 0;
    ring.open_asked = 0;
    ring.requests = 0;
}

/** Issue Disable Slot for `device`, recorded as `CMD_DISABLE`. */
int xhci_device_close(struct xhci_ctrl *hc, int device)
{
    ring.disabled_device = device;
    return ring_issue(CMD_DISABLE, 0);
}

/** Record that the core gave back the driver's record of `device`. */
void xhci_device_closed(struct xhci_ctrl *hc, int device)
{
    (void)hc;
    ring.closed_device = device;
    cm.outs = 0; /* the slot's transfers are gone with it, unreported */
}

/** Return 0: the ring is never busy with a command of the driver's own. */
int xhci_command_busy(struct xhci_ctrl *hc)
{
    return 0;
}

/** Issue Configure Endpoint for `endpoint`, recorded as `CMD_OPEN` with its
 * DCI, when `ring.open_ok` is set; return -1 otherwise. */
int xhci_endpoint_open(struct xhci_ctrl *hc, int device, const struct usb_endpoint *endpoint)
{
    int dci = endpoint->number * 2 + (endpoint->direction == USB_DIR_IN ? 1 : 0);

    (void)device;
    ring.open_asked++;
    if (ring.open_error) {
        return ring.open_error;
    }
    if (!ring.open_ok || ring_issue(CMD_OPEN, dci) != 0) {
        return -1;
    }
    ring.opened |= 1u << dci;
    return 0;
}

/**
 * Answer the pending command once a row has set `ring.answer`: return 1 for
 * success, which leaves the endpoint stopped after a stop, reset or dequeue,
 * -1 for a failure, and 0 while there is no answer.
 */
int xhci_command_done(struct xhci_ctrl *hc, struct usb_command_result *out)
{
    if (!ring.pending || !ring.answer) {
        return 0;
    }
    ring.pending = 0;
    ring.answer = 0;
    out->status = ring.status;
    out->code = ring.code;
    out->device = ring.result_device;
    if (ring.status == USB_XFER_OK && ring.count > 0 && (ring.count <= 8 || cm.active)) {
        int what = ring.count <= 8 ? ring.issued[ring.count - 1] : ring.last_what;

        if (what == CMD_STOP || what == CMD_RESET || what == CMD_DEQUEUE) {
            ring.ep_state = XHCI_EP_STOPPED;
        }
        if (what == CMD_TOGGLE) {
            ring.ep_state = XHCI_EP_RUNNING;
        }
    }
    return ring.status == USB_XFER_OK ? 1 : -1;
}

/** Count a transfer, and record one on the control endpoint, or return -1
 * on an endpoint marked quiescing, as the driver does. */
int xhci_submit(struct xhci_ctrl *hc, int device, int endpoint, const struct usb_transfer *transfer)
{
    int i;

    (void)device;
    if (ring.quiescing[endpoint & 31]) {
        return -1; /* what the driver does while the core quiesces the endpoint */
    }
    ring.submits++;
    if (transfer->setup == 0) {
        ring.in_length = transfer->length;
        ring.in_buffer = transfer->buffer;
        ring.in_endpoints |= 1u << (endpoint & 31);
    }
    if (cm.active && transfer->setup == 0 && cm.outs < CM_OUT) {
        cm.out[cm.outs].dci = endpoint;
        cm.out[cm.outs].generation = transfer->generation;
        cm.out[cm.outs].length = transfer->length;
        cm.out[cm.outs].iso = 0;
        cm.outs++;
    }
    if (cm.active && endpoint == 1 && transfer->setup != 0 &&
        (transfer->generation & 0x80000000u)) {
        struct usb_completion c;

        cm.class_requests++;
        for (i = 0; i < 8; i++) {
            cm.class_setup[i] = transfer->setup[i];
        }
        cm_log(transfer->setup[1] == 11 ? 'I' : 'c');
        if (!cm.control_hold) {
            k_memset(&c, 0, sizeof(c));
            c.hc = hc;
            c.device = device;
            c.endpoint = 1;
            c.length = transfer->length;
            c.generation = transfer->generation;
            c.status = transfer->setup[1] == 11 && cm.refuse_set_interface ? USB_XFER_STALLED
                                                                           : USB_XFER_OK;
            for (i = 0; i < (int)transfer->length && transfer->direction == USB_DIR_IN; i++) {
                transfer->buffer[i] = (uint8_t)(0xA0 + i);
            }
            cm_queue(&c);
        }
    }
    if (endpoint == 1 && transfer->setup != 0) {
        ring.last_request =
            request(transfer->setup[1], transfer->setup[1] == 6 ? transfer->setup[3] : 0,
                    transfer->setup[4]);
        if (ring.requests < 32) {
            ring.request[ring.requests] = ring.last_request;
        }
        ring.requests++;
        ring.control_submits++;
        for (i = 0; i < 8; i++) {
            ring.setup[i] = transfer->setup[i];
        }
        ring.length = transfer->length;
        ring.direction = transfer->direction;
        ring.data = transfer->length != 0 ? transfer->buffer[0] : -1;
    }
    return 0;
}

/** Accept the stick: the mass-storage driver is not under test here. */
int msc_attach(struct xhci_ctrl *hc, int device, int interface, int ep_in, int ep_out)
{
    (void)device;
    (void)interface;
    (void)ep_in;
    (void)ep_out;
    return 0;
}

/** Do nothing, as `msc_attach` does. */
void msc_detach(struct xhci_ctrl *hc, int device)
{
    (void)hc;
    (void)device;
}

/** Return 1 when no command is pending. */
int xhci_command_free(struct xhci_ctrl *hc)
{
    return !ring.pending;
}

/** Return 0, so a failure records no controller state. */
int xhci_interrupts_on(struct xhci_ctrl *hc)
{
    return 0; /* the model's controller sends no interrupts of its own */
}

/** Do nothing: there are no registers to record. */
void xhci_state_record(struct xhci_ctrl *hc)
{}

/** Return -1: the hub driver is not under test here. */
int hub_attach(struct xhci_ctrl *hc, int index, int device, int interface, int protocol, int ep_dci,
               int depth, int super)
{
    (void)index;
    (void)device;
    (void)interface;
    (void)protocol;
    (void)depth;
    (void)super;
    (void)ep_dci;
    return -1;
}

/** Do nothing, as `hub_attach` does. */
void hub_detach(int index)
{
    (void)index;
}

/** Do nothing: there is no hub. */
void hub_step(uint32_t elapsed_ms)
{
    (void)elapsed_ms;
}

/** Return 0: no completion is a hub's. */
int hub_completion(const struct usb_completion *completion)
{
    (void)completion;
    return 0;
}

/** Return 0: there is no hub to be starting. */
int hub_starting(void)
{
    return 0;
}

/** Report nothing connected and return -1: there is no hub port. */
int hub_port_status(struct xhci_ctrl *hc, int owner, int port, struct usb_port_status *out)
{
    (void)owner;
    (void)port;
    out->connected = 0;
    return -1;
}

/** Return 0, as `hub_port_status` finds no port. */
uint32_t hub_port_connects(struct xhci_ctrl *hc, int owner, int port)
{
    (void)hc;
    (void)owner;
    (void)port;
    return 0;
}

/** Return 0, as `hub_port_status` finds no port. */
int hub_port_settled(struct xhci_ctrl *hc, int owner, int port)
{
    (void)owner;
    (void)port;
    return 0;
}

/** Return -1: there is no hub port to reset. */
int hub_port_reset_begin(struct xhci_ctrl *hc, int owner, int port)
{
    (void)owner;
    (void)port;
    return -1;
}

/** Return -1, as `hub_port_reset_begin` does. */
int hub_port_reset_done(struct xhci_ctrl *hc, int owner, int port)
{
    (void)owner;
    (void)port;
    return -1;
}

/** Do nothing: the mass-storage driver is not under test here. */
void msc_step(uint32_t elapsed_ms)
{
    (void)elapsed_ms;
}

/** Return 0: no completion is a stick's. */
int msc_completion(const struct usb_completion *completion)
{
    (void)completion;
    return 0;
}

/** Return 0: there is no stick to be starting. */
int msc_starting(void)
{
    return 0;
}

/** Take the oldest completion the class model queued; 0 when none. */
int xhci_poll(struct xhci_ctrl *hc, struct usb_completion *out)
{
    (void)hc;
    if (cm.head == cm.tail) {
        return 0;
    }
    *out = cm.done[cm.head++ % CM_DONE];
    return 1;
}

/** Queue an isochronous transfer on an open endpoint, held until a row
 * completes it or a stop retires it; -1 on one being quiesced. */
int xhci_iso_submit(struct xhci_ctrl *hc, int device, int endpoint,
                    const struct usb_iso_transfer *t)
{
    (void)hc;
    (void)device;
    if (ring.quiescing[endpoint & 31] || cm.outs >= CM_OUT || t->count < 1) {
        return -1;
    }
    cm.out[cm.outs].dci = endpoint;
    cm.out[cm.outs].generation = t->generation;
    cm.out[cm.outs].length = t->length;
    cm.out[cm.outs].iso = t;
    cm.outs++;
    return 0;
}

/** Issue Configure Endpoint to exchange `drop` for `add`, recorded as
 * `CMD_RECONFIG` with the endpoints in `cm`. */
int xhci_endpoints_reconfigure(struct xhci_ctrl *hc, int device, const int *drop, int drops,
                               const struct usb_endpoint *add, int adds)
{
    int i;

    (void)hc;
    (void)device;
    if (ring_issue(CMD_RECONFIG, 0) != 0) {
        return -1;
    }
    cm.reconfigs++;
    cm.drops = drops;
    cm.adds = adds;
    for (i = 0; i < drops && i < 32; i++) {
        cm.drop[i] = drop[i];
    }
    for (i = 0; i < adds && i < 8; i++) {
        cm.add[i] = add[i];
    }
    return 0;
}

/* The core's notes to the sysfs publisher. */
static int sysfs_added, sysfs_removed;

/** The key of a device in /sys, here its root port. */
int sysfs_usb_key(const struct usb_sys_row *r)
{
    return r->ports[0];
}

/** Count the note. */
void usb_sysfs_device_add(int index)
{
    (void)index;
    sysfs_added++;
}

/** Count the note. */
void usb_sysfs_device_remove(int index)
{
    (void)index;
    sysfs_removed++;
}

/** Report every device published, so that a driver attaches at once. */
int usb_sysfs_published(int index, uint32_t generation)
{
    (void)index;
    (void)generation;
    return 1;
}

/** Issue Reset Endpoint, recorded as `CMD_RESET`. */
int xhci_endpoint_reset(struct xhci_ctrl *hc, int device, int endpoint)
{
    (void)device;
    return ring_issue(CMD_RESET, endpoint);
}

/** Issue Stop Endpoint, recorded as `CMD_STOP`. */
int xhci_endpoint_stop(struct xhci_ctrl *hc, int device, int endpoint)
{
    (void)device;
    return ring_issue(CMD_STOP, endpoint);
}
/** Issue Set TR Dequeue Pointer, recorded as `CMD_DEQUEUE`. */
int xhci_endpoint_dequeue_here(struct xhci_ctrl *hc, int device, int endpoint)
{
    (void)device;
    return ring_issue(CMD_DEQUEUE, endpoint);
}
/** Issue the reset of the data toggle, recorded as `CMD_TOGGLE`. */
int xhci_endpoint_toggle_reset(struct xhci_ctrl *hc, int device, int endpoint)
{
    (void)device;
    return ring_issue(CMD_TOGGLE, endpoint);
}
/** Return the endpoint's state as the row set it in `ring.ep_state`. */
int xhci_endpoint_state(struct xhci_ctrl *hc, int device, int endpoint)
{
    (void)device;
    (void)endpoint;
    return ring.ep_state;
}
/** Set or clear the quiescing flag of `endpoint`, and count the calls. */
void xhci_endpoint_quiescing(struct xhci_ctrl *hc, int device, int endpoint, int on)
{
    (void)device;
    ring.quiescing_endpoint = endpoint;
    ring.quiescing[endpoint & 31] = on ? 1 : 0;
    if (on) {
        ring.quiescing_on++;
    } else {
        ring.quiescing_off++;
    }
}
/** Count a retirement of every transfer queued on the endpoint. */
void xhci_endpoint_retire_all(struct xhci_ctrl *hc, int device, int endpoint)
{
    int i, kept = 0;

    (void)device;
    ring.retired_all++;
    for (i = 0; i < cm.outs; i++) {
        if (cm.out[i].dci != endpoint) {
            cm.out[kept++] = cm.out[i];
        } else if (cm.out[i].iso) {
            struct usb_completion c;
            int p;

            /* The controller reports a stopped endpoint's isochronous
             * transfers, each failed; the others it drops. */
            k_memset(&c, 0, sizeof(c));
            c.hc = hc;
            c.device = 1;
            c.endpoint = endpoint;
            c.status = USB_XFER_FAILED;
            c.length = cm.out[i].length;
            c.residual = cm.out[i].length;
            c.generation = cm.out[i].generation;
            c.iso = cm.out[i].iso;
            for (p = 0; p < c.iso->count; p++) {
                c.iso->packets[p].actual = 0;
                c.iso->packets[p].status = USB_XFER_FAILED;
            }
            cm_queue(&c);
        }
    }
    cm.outs = kept;
}
/* The calls of `msc_slot_closed`, which tells the stick driver that a slot
 * was given back. */
static int slots_closed;
/** Count the call. */
void msc_slot_closed(struct xhci_ctrl *hc, int device)
{
    (void)device;
    slots_closed++;
}

/* The interfaces the HID driver took, by their place on the device, a bit
 * each, in the report protocol and in the boot protocol, the
 * bInterfaceNumber each was given, and the kind the last boot one was. */
static uint32_t attached, attached_boot;
static int attached_number[USB_HID_INTERFACES];
static int attached_kind;

/** Take any interface: the HID driver has its own test, hid_hosttest.c. */
int hid_attach(int device, int iface, const struct hid_ids *ids, const uint8_t *rdesc, int length)
{
    (void)device;
    (void)rdesc;
    (void)length;
    attached |= 1u << iface;
    attached_number[iface] = ids->interface;
    return 0;
}

/* Optional multitouch setup row: GET followed by SET, and the last reply. */
static int feature_requests = -1;
static int feature_bytes, feature_first, feature_registered;

/** Offer two feature requests, when the multitouch row enables them. */
int hid_setup_request(int device, int iface, uint8_t *data, int size, int *value, int *write)
{
    (void)device;
    (void)iface;
    if (feature_requests < 0 || feature_requests > 1 || size < 4) {
        return 0;
    }
    *value = 0x305;
    *write = feature_requests++ != 0;
    if (*write) {
        k_memset(data, 0, 4);
        data[0] = 5;
    }
    return 4;
}

/** Record the feature reply, as it arrived on the control endpoint. */
void hid_setup_answer(int device, int iface, const uint8_t *data, int length)
{
    (void)device;
    (void)iface;
    feature_bytes = length;
    feature_first = length > 0 ? data[0] : -1;
}

/** Count the publication after feature setup. */
int hid_setup_finish(int device, int iface)
{
    (void)device;
    (void)iface;
    feature_registered++;
    return 0;
}

/** Take any interface in the boot protocol. */
int hid_attach_boot(int device, int iface, int kind, const struct hid_ids *ids)
{
    (void)device;
    attached_kind = kind;
    attached_boot |= 1u << iface;
    attached_number[iface] = ids->interface;
    return 0;
}

/* The longest report the rows have the HID driver give, 0 for the
 * endpoint's packet, and the last report the core handed on, with the
 * interface it was handed on for. */
static int report_size_model;
static const uint8_t *report_seen;
static int report_seen_len = -1;
static int report_seen_iface = -1;

/** Return `report_size_model`. */
int hid_report_size(int device, int iface)
{
    (void)device;
    (void)iface;
    return report_size_model;
}

/** Keep the report handed on. */
void hid_report(int device, int iface, const uint8_t *report, int length)
{
    (void)device;
    report_seen = report;
    report_seen_len = length;
    report_seen_iface = iface;
}

/** Zeroed memory from the host's heap, as the kernel's kzalloc gives. */
void *kzalloc(size_t size)
{
    unsigned char *p = (unsigned char *)malloc((unsigned long)(size ? size : 1));
    size_t i;

    for (i = 0; p && i < size; i++) {
        p[i] = 0;
    }
    return p;
}

/** Give back what `kzalloc` gave. */
void kfree(void *p)
{
    free(p);
}

/* The calls of `hid_gone`, and the device the last one named. */
static int gone_count, gone_device;

/** Count the call. */
void hid_gone(int device)
{
    gone_device = device;
    gone_count++;
}

/* The LED byte the rows have the HID driver offer, -1 for none, and the
 * interface it is offered for, -1 for every one; the times it was asked;
 * the byte it offered last; and the last report the core said it sent: its
 * device, interface and outcome, and how many it said it sent. */
static int led_wanted = -1;
static int led_iface = -1;
static int led_asked;
static int led_offered = -1;
static int led_sent_device, led_sent_iface, led_sent_report, led_sent_ok, led_sent_count;
static int led_length = 1; /* the report's bytes, each `led_wanted` */

/** The output report's bytes, `led_length`. */
int hid_output_size(int device, int iface)
{
    (void)device;
    (void)iface;
    return led_length;
}

/** Offer `led_wanted` as an LED report of `led_length` bytes, wValue
 * 0x0200, to interface `led_iface`, or to any when it is -1. */
int hid_output_report(int device, int iface, uint8_t *out, int size, int *value)
{
    int i;

    (void)device;
    led_asked++;
    if (led_wanted < 0 || size < led_length || (led_iface >= 0 && iface != led_iface)) {
        return -1;
    }
    for (i = 0; i < led_length; i++) {
        out[i] = (uint8_t)led_wanted;
    }
    *value = 0x0200;
    led_offered = led_wanted;
    return led_length;
}

/** Record what the core sent. */
void hid_output_sent(int device, int iface, int ok)
{
    led_sent_device = device;
    led_sent_iface = iface;
    led_sent_report = led_offered;
    led_sent_ok = ok;
    led_sent_count++;
}

/** Do nothing: no row checks the announcement of a mouse. */
void input_mouse_found(void)
{}

/** Return 0: the core masks interrupts, and the host has none. */
uint32_t kirq_save(void)
{
    return 0;
}

/** Do nothing, as `kirq_save` does. */
void kirq_restore(uint32_t flags)
{
    (void)flags;
}

#include "../../rach2/sys/usb/core.c"

/* ---- the rows ---- */

static int fails;

#define CHECK(what, cond)                 \
    do {                                  \
        if (!(cond)) {                    \
            printf("  FAIL: %s\n", what); \
            fails++;                      \
        }                                 \
    } while (0)

/*
 * A configuration exactly as a boot keyboard sends it: the configuration
 * itself, one interface of class 3 subclass 1 protocol 1, the HID descriptor
 * the class adds, and one interrupt IN endpoint.
 */
static const unsigned char keyboard_config[] = {
    9, 2,  34,   0, 1, 1, 0,  0xA0, 50, /* configuration, value 1 */
    9, 4,  0,    0, 1, 3, 1,  1,    0,  /* interface: HID, boot, keyboard */
    9, 33, 0x11, 1, 0, 1, 34, 63,   0,  /* HID 1.11, a report descriptor of 63 */
    7, 5,  0x81, 3, 8, 0, 10            /* endpoint 1, in, interrupt, 8 bytes */
};

/** Walk a copy of `length` bytes of `bytes` in a buffer of exactly that
 * size, so AddressSanitizer catches a read past the end. */
static void walk(const unsigned char *bytes, int length, struct usb_interface_info *out)
{
    unsigned char *copy = (unsigned char *)malloc((unsigned long)(length > 0 ? length : 1));
    int i;

    for (i = 0; i < length; i++) {
        copy[i] = bytes[i];
    }
    usb_parse_config(copy, length, out, 1);
    free(copy);
}

/* ---- the quiesce, and the slot given back ---- */

/** Return 1 when the ring's record is exactly the `n` commands of `want` and
 * every endpoint command named endpoint 3. */
static int issued_is(const int *want, int n)
{
    int i;

    if (ring.count != n) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        if (ring.issued[i] != want[i]) {
            return 0;
        }
        if (ring.issued[i] != CMD_DISABLE && ring.endpoint[i] != 3) {
            return 0;
        }
    }
    return 1;
}

/**
 * Put a stick in entry `i` without enumerating it: in `state`, on `slot`, on
 * root port `i`, with endpoint DCIs 3 (IN) and 4 (OUT) and a deadline one
 * step away. Return the entry.
 */
static struct usb_device_state *stick_at(int i, int state, int slot)
{
    struct usb_device_state *d = dev_take(i);

    k_memset(d, 0, sizeof(*d));
    d->index = i;
    d->state = state;
    d->slot = slot;
    d->hc = the_ctrl;
    d->owner = -1;
    d->port = i;
    d->ops = &root_ops;
    d->interface.kind = USB_KIND_STORAGE;
    d->ep_dci = 3;
    d->ep_out_dci = 4;
    d->deadline = core_ms + STEP_MS;
    return d;
}

/**
 * Put a running boot keyboard in entry `i`, on `slot`, with its interface
 * number 2 and its reports on DCI 3; with `protocol` USB_PROTOCOL_MOUSE, a
 * mouse. Return the entry.
 */
static struct usb_device_state *hid_at(int i, int slot, int protocol)
{
    struct usb_device_state *d = stick_at(i, ST_RUNNING, slot);

    d->interface.kind = USB_KIND_HID;
    d->interface.protocol = protocol;
    d->interface.number = 2;
    d->interface.ep_max_packet = 8;
    d->ep_out_dci = 0;
    d->hid = (struct usb_hid_ifs *)alloc_kernel_frame();
    k_memset(d->hid, 0, sizeof(*d->hid));
    d->hid->count = 1;
    d->hid->info[0] = d->interface;
    d->hid->at[0].ep_dci = 3;
    d->hid->at[0].live = 1;
    return d;
}

/**
 * Check `usb_core_clear_halt` on `endpoint` of a stick, which is in the state
 * `state`: it issues the `n` commands of `want`, one a call, each once the last
 * was answered, and is done with the last answer, with the transfers retired
 * once and the turn given back.
 */
static void clear_row(const char *what, int state, int endpoint, const int *want, int n)
{
    int i, ok;

    usb_core_reset();
    ring_reset();
    (void)stick_at(0, ST_RUNNING, 1);
    ring.ep_state = state;
    ok = usb_core_clear_halt(the_ctrl, 1, endpoint) == 0 && ring.quiescing_on == 1;
    for (i = 0; i < n; i++) {
        ok = ok && ring.count == i + 1 && ring.issued[i] == want[i] &&
             ring.endpoint[i] == endpoint && enumerating[0] == 0 && ring.quiescing_off == 0;
        ok = ok && usb_core_clear_halt(the_ctrl, 1, endpoint) == 0 && ring.count == i + 1;
        ring.answer = 1;
        ok = ok && usb_core_clear_halt(the_ctrl, 1, endpoint) == (i + 1 == n);
    }
    CHECK(what, ok && ring.count == n && ring.retired_all == 1 && ring.quiescing_off == 1 &&
                    enumerating[0] == -1);
}

/**
 * Check the clear of an endpoint whose device begins its data toggle again. The
 * reset of a halted endpoint begins the controller's too, and any other has it
 * begun by a command of its own, but for the control endpoint, which has none.
 * One that is refused or fails gives the turn back.
 */
static void clear_rows(void)
{
    static const int running[] = {CMD_STOP, CMD_DEQUEUE, CMD_TOGGLE};
    static const int halted[] = {CMD_RESET, CMD_DEQUEUE};
    int way;

    clear_row("the clear of a running endpoint begins its toggle again", XHCI_EP_RUNNING, 4,
              running, 3);
    clear_row("and so does that of a stopped one", XHCI_EP_STOPPED, 4, &running[1], 2);
    clear_row("and of one in the Error state", XHCI_EP_ERROR, 3, &running[1], 2);
    clear_row("a halted one's reset has done it", XHCI_EP_HALTED, 3, halted, 2);
    clear_row("and the control endpoint has none", XHCI_EP_RUNNING, 1, running, 2);
    clear_row("halted or not", XHCI_EP_HALTED, 1, halted, 2);

    for (way = 0; way < 3; way++) {
        usb_core_reset();
        ring_reset();
        (void)stick_at(0, ST_RUNNING, 1);
        ring.ep_state = XHCI_EP_STOPPED;
        CHECK("the dequeue goes out", usb_core_clear_halt(the_ctrl, 1, 3) == 0);
        ring.answer = 1;
        ring.refuse_issue = way == 0;
        CHECK("the toggle's reset goes out, or is refused",
              usb_core_clear_halt(the_ctrl, 1, 3) == (way == 0 ? -1 : 0));
        if (way == 1) {
            ring.answer = 1;
            ring.status = USB_XFER_FAILED;
        } else {
            core_ms += STEP_MS;
        }
        CHECK("and fails the clear when it fails or is never answered",
              way == 0 || usb_core_clear_halt(the_ctrl, 1, 3) == -1);
        CHECK("with the turn given back",
              enumerating[0] == -1 && ring.quiescing_off == 1 && dev_at(0)->quiesce_stage == 0);
    }
}

/**
 * Check `usb_core_endpoint_quiesce` on endpoint 3 of a stick in every state
 * of the endpoint and with every failure of a command, then the Disable Slot
 * of a closing stick. The quiesce takes the command turn that enumeration
 * takes, `enumerating[0]`, and holds it from the first command to the answer
 * of the last. A failed report transfer leaves the endpoint halted or in the
 * Error state, and the device is quiesced before it reports again, as after
 * a stall. The stick driver hears that its slot was given back only after a
 * Disable Slot succeeds: not before, not on a refused disable, and not on a
 * tombstone.
 */
static void quiesce_rows(void)
{
    struct usb_device_state *d;

    /* A running endpoint: Stop Endpoint, then Set TR Dequeue Pointer. */
    usb_core_reset();
    ring_reset();
    d = stick_at(0, ST_RUNNING, 1);
    {
        int want[2] = {CMD_STOP, CMD_DEQUEUE};

        CHECK("a quiesce issues a stop and answers pending",
              usb_core_endpoint_quiesce(the_ctrl, 1, 3) == 0 && issued_is(want, 1));
        CHECK("and holds the turn", enumerating[0] == 0);
        CHECK("and marks the endpoint quiescing, by number",
              ring.quiescing_on == 1 && ring.quiescing_endpoint == 3);
        {
            struct usb_transfer transfer;

            transfer.setup = 0;
            transfer.buffer = d->buffer;
            transfer.length = 8;
            transfer.direction = USB_DIR_IN;
            CHECK("so a submission on it is refused meanwhile",
                  xhci_submit(the_ctrl, 1, 3, &transfer) != 0 && ring.submits == 0);
            CHECK("and one on another endpoint is not",
                  xhci_submit(the_ctrl, 1, 4, &transfer) == 0 && ring.submits == 1);
        }
        CHECK("asked again, it waits for the stop's answer",
              usb_core_endpoint_quiesce(the_ctrl, 1, 3) == 0 && issued_is(want, 1));
        ring.answer = 1;
        ring.status = USB_XFER_OK;
        CHECK("the stop's success issues the dequeue and answers pending",
              usb_core_endpoint_quiesce(the_ctrl, 1, 3) == 0 && issued_is(want, 2));
        CHECK("with the turn still held", enumerating[0] == 0 && ring.retired_all == 0);
        ring.answer = 1;
        CHECK("the dequeue's success answers one", usb_core_endpoint_quiesce(the_ctrl, 1, 3) == 1);
        CHECK("retires the endpoint's transfers once", ring.retired_all == 1);
        CHECK("and clears the mark", ring.quiescing_off == 1);
        CHECK("and gives the turn back", enumerating[0] == -1 && d->quiesce_stage == 0);
    }

    /* Another device has the turn: nothing is issued until it is given back. */
    usb_core_reset();
    ring_reset();
    d = stick_at(0, ST_RUNNING, 1);
    enumerating[0] = 3;
    CHECK("with another device enumerating, a quiesce issues nothing and answers pending",
          usb_core_endpoint_quiesce(the_ctrl, 1, 3) == 0 && ring.count == 0);
    CHECK("and marks the endpoint quiescing while it waits", ring.quiescing_on == 1);
    enumerating[0] = -1;
    CHECK("and issues the stop once the turn is free",
          usb_core_endpoint_quiesce(the_ctrl, 1, 3) == 0 && ring.count == 1 && enumerating[0] == 0);

    /* A dequeue the driver will not issue, and one never answered. */
    usb_core_reset();
    ring_reset();
    d = stick_at(0, ST_RUNNING, 1);
    CHECK("the stop goes out", usb_core_endpoint_quiesce(the_ctrl, 1, 3) == 0);
    ring.answer = 1;
    ring.refuse_issue = 1;
    CHECK("a dequeue the driver refuses to issue answers -1",
          usb_core_endpoint_quiesce(the_ctrl, 1, 3) == -1);
    CHECK("with nothing retired and the turn given back",
          ring.retired_all == 0 && enumerating[0] == -1 && ring.quiescing_off == 1 &&
              ring.count == 1);
    usb_core_reset();
    ring_reset();
    d = stick_at(0, ST_RUNNING, 1);
    CHECK("the stop goes out", usb_core_endpoint_quiesce(the_ctrl, 1, 3) == 0);
    ring.answer = 1;
    CHECK("and the dequeue", usb_core_endpoint_quiesce(the_ctrl, 1, 3) == 0 && ring.count == 2);
    core_ms += STEP_MS;
    CHECK("a dequeue never answered answers -1 at the deadline",
          usb_core_endpoint_quiesce(the_ctrl, 1, 3) == -1);
    CHECK("with nothing retired and the turn given back",
          ring.retired_all == 0 && enumerating[0] == -1 && ring.quiescing_off == 1);

    /* An endpoint in the Error state needs only the dequeue. */
    usb_core_reset();
    ring_reset();
    d = stick_at(0, ST_RUNNING, 1);
    ring.ep_state = XHCI_EP_ERROR;
    {
        int want[1] = {CMD_DEQUEUE};

        CHECK("an endpoint in the Error state is only moved on",
              usb_core_endpoint_quiesce(the_ctrl, 1, 3) == 0 && issued_is(want, 1));
        ring.answer = 1;
        CHECK("and is the caller's",
              usb_core_endpoint_quiesce(the_ctrl, 1, 3) == 1 && ring.retired_all == 1);
    }

    /* A stop that fails: -1, nothing retired, the turn given back. */
    usb_core_reset();
    ring_reset();
    d = stick_at(0, ST_RUNNING, 1);
    CHECK("the stop goes out", usb_core_endpoint_quiesce(the_ctrl, 1, 3) == 0);
    ring.answer = 1;
    ring.status = USB_XFER_FAILED;
    CHECK("a stop answered with a failure answers -1",
          usb_core_endpoint_quiesce(the_ctrl, 1, 3) == -1);
    CHECK("with nothing retired and the turn given back",
          ring.retired_all == 0 && enumerating[0] == -1 && ring.quiescing_off == 1 &&
              ring.count == 1);

    /* A dequeue that fails, the same. */
    usb_core_reset();
    ring_reset();
    d = stick_at(0, ST_RUNNING, 1);
    CHECK("the stop goes out", usb_core_endpoint_quiesce(the_ctrl, 1, 3) == 0);
    ring.answer = 1;
    CHECK("and the dequeue", usb_core_endpoint_quiesce(the_ctrl, 1, 3) == 0 && ring.count == 2);
    ring.answer = 1;
    ring.status = USB_XFER_FAILED;
    CHECK("a dequeue answered with a failure answers -1",
          usb_core_endpoint_quiesce(the_ctrl, 1, 3) == -1);
    CHECK("with nothing retired and the turn given back",
          ring.retired_all == 0 && enumerating[0] == -1 && ring.quiescing_off == 1);

    /* A stop never answered: -1 at the deadline, nothing retired. */
    usb_core_reset();
    ring_reset();
    d = stick_at(0, ST_RUNNING, 1);
    CHECK("the stop goes out", usb_core_endpoint_quiesce(the_ctrl, 1, 3) == 0);
    core_ms += STEP_MS - 1;
    CHECK("and is waited for", usb_core_endpoint_quiesce(the_ctrl, 1, 3) == 0);
    core_ms += 1;
    CHECK("until the deadline, which answers -1", usb_core_endpoint_quiesce(the_ctrl, 1, 3) == -1);
    CHECK("with nothing retired and the turn given back",
          ring.retired_all == 0 && enumerating[0] == -1 && ring.quiescing_off == 1);

    /* A stop the controller driver refuses to issue: -1 at once. */
    usb_core_reset();
    ring_reset();
    d = stick_at(0, ST_RUNNING, 1);
    ring.refuse_issue = 1;
    CHECK("a stop refused by the driver answers -1",
          usb_core_endpoint_quiesce(the_ctrl, 1, 3) == -1);
    CHECK("with the turn given back", enumerating[0] == -1 && ring.quiescing_off == 1);

    /* A halted endpoint is reset first; a stopped one is only moved on. */
    usb_core_reset();
    ring_reset();
    d = stick_at(0, ST_RUNNING, 1);
    ring.ep_state = XHCI_EP_HALTED;
    {
        int want[2] = {CMD_RESET, CMD_DEQUEUE};

        CHECK("a halted endpoint is reset first",
              usb_core_endpoint_quiesce(the_ctrl, 1, 3) == 0 && issued_is(want, 1));
        ring.answer = 1;
        CHECK("then moved on",
              usb_core_endpoint_quiesce(the_ctrl, 1, 3) == 0 && issued_is(want, 2));
        ring.answer = 1;
        CHECK("and is the caller's",
              usb_core_endpoint_quiesce(the_ctrl, 1, 3) == 1 && ring.retired_all == 1);
    }
    usb_core_reset();
    ring_reset();
    d = stick_at(0, ST_RUNNING, 1);
    ring.ep_state = XHCI_EP_STOPPED;
    {
        int want[1] = {CMD_DEQUEUE};

        CHECK("a stopped endpoint is only moved on",
              usb_core_endpoint_quiesce(the_ctrl, 1, 3) == 0 && issued_is(want, 1));
        ring.answer = 1;
        CHECK("and is the caller's",
              usb_core_endpoint_quiesce(the_ctrl, 1, 3) == 1 && ring.retired_all == 1);
    }

    /* A report transfer that fails, with a USB error and with a stall. */
    {
        int which;

        for (which = 0; which < 2; which++) {
            int want[1];

            usb_core_reset();
            ring_reset();
            port_present = 1;
            d = hid_at(0, 1, USB_PROTOCOL_KBD);
            d->hid->at[0].reporting = 1;
            d->hid->at[0].have_report = 1;
            d->hid->at[0].report_done.status = which == 0 ? USB_XFER_FAILED : USB_XFER_STALLED;
            d->hid->at[0].report_done.length = 8;
            d->hid->at[0].report_done.residual = 8;
            ring.ep_state = which == 0 ? XHCI_EP_ERROR : XHCI_EP_HALTED;
            want[0] = which == 0 ? CMD_DEQUEUE : CMD_RESET;
            usb_core_step(1);
            CHECK("a report transfer that failed halts the device's reporting",
                  d->state == ST_HALTED);
            usb_core_step(1);
            CHECK("and the quiesce runs with the command the endpoint's state asks for",
                  issued_is(want, 1) && ring.submits == 0);
            ring.answer = 1;
            usb_core_step(1);
            if (which != 0) {
                ring.answer = 1;
                usb_core_step(1);
            }
            usb_core_step(1);
            CHECK("after which the device reports again",
                  d->state == ST_RUNNING && ring.retired_all == 1 && ring.submits == 1);
            port_present = 0;
        }
    }

    /* The slot given back, by a Disable Slot that succeeds or fails. */
    usb_core_reset();
    ring_reset();
    slots_closed = 0;
    d = stick_at(0, ST_CLOSING, 1);
    {
        int want[1] = {CMD_DISABLE};

        usb_core_step(1);
        CHECK("a closing stick asks for its slot back", issued_is(want, 1) && d->closing_asked);
        CHECK("and its driver has not heard yet", slots_closed == 0 && d->state == ST_CLOSING);
        usb_core_step(1);
        CHECK("nor while the answer is awaited", slots_closed == 0);
        ring.answer = 1;
        ring.status = USB_XFER_OK;
        usb_core_step(1);
        CHECK("the disable's success tells the driver once", slots_closed == 1);
        CHECK("and frees the entry", usb_core_count() == 0);
    }
    usb_core_reset();
    ring_reset();
    slots_closed = 0;
    d = stick_at(0, ST_CLOSING, 1);
    usb_core_step(1);
    ring.answer = 1;
    ring.status = USB_XFER_FAILED;
    usb_core_step(1);
    CHECK("a disable answered with a failure leaves a tombstone",
          d->state == ST_TOMBSTONE && slots_closed == 0);
    usb_core_reset();
    ring_reset();
    slots_closed = 0;
    d = stick_at(0, ST_CLOSING, 1);
    usb_core_step(1);
    usb_core_step(CLOSE_LIMIT_MS);
    CHECK("a disable never answered leaves a tombstone",
          d->state == ST_TOMBSTONE && slots_closed == 0);
    usb_core_reset();
    ring_reset();
    slots_closed = 0;
    d = stick_at(0, ST_CLOSING, 1);
    ring.refuse_issue = 1;
    usb_core_step(1);
    CHECK("a disable the driver will not issue is asked for again", d->state == ST_CLOSING);
    usb_core_step(STEP_MS);
    CHECK("until the deadline, which leaves a tombstone",
          d->state == ST_TOMBSTONE && slots_closed == 0 && ring.count == 0);
    usb_core_reset();
}

/** Put the stick of `known_rows` in entry `i`, which stands in `state`, on slot
 * `slot` of root port 0. */
static struct usb_device_state *same_stick(int i, int state, int slot)
{
    static const char serial[] = "0123AB";
    struct usb_device_state *d = stick_at(i, state, slot);
    unsigned k;

    d->port = 0;
    d->vendor = 0x46F4;
    d->product = 1;
    d->release = 0x100;
    for (k = 0; k < sizeof(serial); k++) {
        d->serial[k] = serial[k];
    }
    return d;
}

/**
 * Check how a stick is known again after a reset of its port: a running one
 * says what it is, one enumerated on the same port is the same when the port
 * had no connection change and every name agrees, and one is waited for while
 * the port is connected, was not refused and has no device that runs or was
 * given up.
 */
static void known_rows(void)
{
    static const struct {
        int state, coming;
    } ways[] = {{ST_CLOSING, 1}, {ST_SETTLING, 1}, {ST_STRINGS, 1},
                {ST_RUNNING, 0}, {ST_HALTED, 0},   {ST_TOMBSTONE, 0}};
    struct usb_known was;
    struct usb_device_state *d;
    unsigned k;

    usb_core_reset();
    port_present = 1;
    port_connects = 7;
    d = same_stick(0, ST_RUNNING, 1);
    d->connects = 7;
    CHECK("a running stick is known", usb_core_known(the_ctrl, 1, &was) == 0 && was.port == 0 &&
                                          was.owner == -1 && was.connects == 7 &&
                                          was.vendor == 0x46F4 && was.serial[5] == 'B');
    CHECK("and one on another slot is not", usb_core_known(the_ctrl, 2, &was) != 0);
    d->state = ST_CLOSING;
    CHECK("nor one that is being closed", usb_core_known(the_ctrl, 1, &was) != 0);

    usb_core_reset();
    d = same_stick(1, ST_STRINGS, 2);
    CHECK("the same stick is known again", usb_core_again(&was, the_ctrl, 2));
    CHECK("but not on another slot", !usb_core_again(&was, the_ctrl, 1));
    port_connects = 8;
    CHECK("nor once the port had a connection change", !usb_core_again(&was, the_ctrl, 2));
    port_connects = 7;
    d->port = 1;
    CHECK("nor on another port", !usb_core_again(&was, the_ctrl, 2));
    d = same_stick(1, ST_STRINGS, 2);
    d->vendor++;
    CHECK("nor one of another vendor", !usb_core_again(&was, the_ctrl, 2));
    d = same_stick(1, ST_STRINGS, 2);
    d->product++;
    CHECK("nor another product", !usb_core_again(&was, the_ctrl, 2));
    d = same_stick(1, ST_STRINGS, 2);
    d->release++;
    CHECK("nor of another release", !usb_core_again(&was, the_ctrl, 2));
    d = same_stick(1, ST_STRINGS, 2);
    d->serial[5] = 'C';
    CHECK("nor with another serial", !usb_core_again(&was, the_ctrl, 2));
    d = same_stick(1, ST_STRINGS, 2);
    d->serial[4] = 0;
    CHECK("nor a part of it", !usb_core_again(&was, the_ctrl, 2));

    for (k = 0; k < sizeof(ways) / sizeof(ways[0]); k++) {
        usb_core_reset();
        (void)same_stick(1, ways[k].state, 2);
        CHECK("a stick on its way is waited for, and one that is there or lost is not",
              usb_core_coming(&was) == ways[k].coming);
    }
    usb_core_reset();
    CHECK("and one whose port is connected with no device yet", usb_core_coming(&was));
    port_refuse(the_ctrl, -1, 0);
    CHECK("but not at a port that was refused", !usb_core_coming(&was));
    usb_core_reset();
    port_present = 0;
    CHECK("nor at an empty one", !usb_core_coming(&was));
    port_present = 1;
    was.owner = 3;
    CHECK("nor below a hub that has gone", !usb_core_coming(&was));
    port_present = 0;
    port_connects = 0;
    usb_core_reset();
}

/**
 * Check the cleanup of an Enable Slot that outlives the enumeration deadline,
 * once answered with a failure and once with a slot, which must be closed.
 */
static void slot_timeout_rows(void)
{
    struct usb_device_state *d;
    int refused;

    for (refused = 0; refused < 2; refused++) {
        usb_core_reset();
        ring_reset();
        port_present = 1;
        d = stick_at(0, ST_SLOT, 0);
        d->interface.kind = USB_KIND_NONE;
        enumerating[0] = 0;
        CHECK("enable slot is outstanding", ring_issue(CMD_ENABLE, 0) == 0);
        usb_core_step(STEP_MS - 1u);
        CHECK("enable slot waits before the deadline", d->state == ST_SLOT);
        usb_core_step(1);
        CHECK("slot timeout retains the device and command turn",
              devices[0] == d && d->state == ST_CLOSING && d->abandoned && enumerating[0] == 0 &&
                  ring.count == 1);
        usb_core_step(100);
        CHECK("slot cleanup waits for the outstanding enable",
              devices[0] == d && d->state == ST_CLOSING && ring.pending && ring.count == 1);
        ring.answer = 1;
        ring.result_device = refused ? 0 : 7;
        ring.status = refused ? USB_XFER_FAILED : USB_XFER_OK;
        usb_core_step(100);
        if (refused) {
            CHECK("failed enable releases the entry without disable",
                  d->state == ST_FREE && enumerating[0] == -1 && ring.count == 1 &&
                      ring.disabled_device == 0);
        } else {
            CHECK("late enable closes the returned slot",
                  d->state == ST_CLOSING && d->slot == 7 && d->closing_asked &&
                      enumerating[0] == 0 && ring.count == 2 && ring.issued[1] == CMD_DISABLE &&
                      ring.disabled_device == 7);
            CHECK("slot record remains until disable completes", ring.closed_device == 0);
            ring.answer = 1;
            usb_core_step(1);
            CHECK("disable completion releases the late slot",
                  ring.closed_device == 7 && d->state == ST_FREE && enumerating[0] == -1);
        }
        usb_core_step(1);
        CHECK("resolved slot cleanup frees the device frame", devices[0] == 0);
    }
    port_present = 0;
    usb_core_reset();
}

/**
 * Check that the endpoints the walk selects all belong to one complete
 * interface: a storage interface split across two, on an alternate setting,
 * or cut short is not taken, and a complete interface after an incomplete
 * one of another class is.
 */
static void interface_rows(void)
{
    unsigned char config[] = {9,    2, 48, 0, 2,    1, 0,   0x80, 50, 9, 4, 0,    0, 1, 8, 6,
                              0x50, 0, 7,  5, 0x81, 2, 64,  0,    0,  9, 4, 1,    0, 2, 8, 6,
                              0x50, 0, 7,  5, 0x02, 2, 128, 0,    0,  7, 5, 0x83, 2, 0, 2, 0};
    unsigned char cross_class[] = {9, 2,    41, 0, 2, 1, 0, 0x80, 50,   9, 4, 0,    0, 1,
                                   3, 1,    1,  0, 9, 4, 1, 0,    2,    8, 6, 0x50, 0, 7,
                                   5, 0x82, 2,  0, 2, 0, 7, 5,    0x03, 2, 0, 2,    0};
    struct usb_interface_info info;

    walk(config, 41, &info);
    CHECK("split storage interfaces are incomplete", !info.found);
    walk(config, sizeof(config), &info);
    CHECK("complete storage interface replaces incomplete candidate",
          info.found && info.kind == USB_KIND_STORAGE && info.number == 1 && info.ep_number == 3 &&
              info.ep_max_packet == 512 && info.ep_out_number == 2 &&
              info.ep_out_max_packet == 128);
    config[28] = 1;
    walk(config, sizeof(config), &info);
    CHECK("alternate setting cannot complete a storage candidate", !info.found);
    config[28] = 0;
    config[27] = 0;
    walk(config, sizeof(config), &info);
    CHECK("repeated interface descriptor starts a fresh candidate",
          info.found && info.number == 0 && info.ep_number == 3);
    config[27] = 1;
    config[31] = 0xFF;
    walk(config, sizeof(config), &info);
    CHECK("unsupported interface cannot complete a storage candidate", !info.found);
    config[25] = 2;
    config[27] = 7;
    config[28] = 5;
    config[29] = 0x02;
    config[30] = 2;
    walk(config, 34, &info);
    CHECK("short interface descriptor ends endpoint collection", !info.found);

    walk(cross_class, sizeof(cross_class), &info);
    CHECK("complete storage follows incomplete HID", info.found && info.kind == USB_KIND_STORAGE &&
                                                         info.number == 1 && info.ep_number == 2 &&
                                                         info.ep_out_number == 3);
    cross_class[14] = 8;
    cross_class[15] = 6;
    cross_class[16] = 0x50;
    cross_class[23] = 3;
    cross_class[24] = 1;
    cross_class[25] = 2;
    cross_class[30] = 3;
    cross_class[33] = 10;
    walk(cross_class, sizeof(cross_class), &info);
    CHECK("complete HID follows incomplete storage",
          info.found && info.kind == USB_KIND_HID && info.number == 1 &&
              info.protocol == USB_PROTOCOL_MOUSE && info.ep_number == 2 &&
              info.ep_interval == 10 && info.ep_out_number == 0);
    cross_class[23] = 9;
    cross_class[24] = 0;
    cross_class[25] = 0;
    walk(cross_class, sizeof(cross_class), &info);
    CHECK("complete hub follows incomplete storage",
          info.found && info.kind == USB_KIND_HUB && info.number == 1 && info.ep_number == 2);
    cross_class[14] = 3;
    cross_class[15] = 1;
    cross_class[16] = 1;
    cross_class[18] = 7;
    cross_class[19] = 5;
    cross_class[20] = 0x84;
    cross_class[21] = 3;
    cross_class[22] = 8;
    cross_class[23] = 0;
    cross_class[24] = 4;
    walk(cross_class, sizeof(cross_class), &info);
    CHECK("first complete interface remains selected",
          info.found && info.kind == USB_KIND_HID && info.number == 0 && info.ep_number == 4);
}

/* ---- a keyboard's LEDs ---- */

/** Complete the control transfer outstanding on `d` with `status`. */
static void control_done(struct usb_device_state *d, int status)
{
    d->control.status = status;
    d->control.endpoint = 1;
    d->have_control = 1;
}

/** Fetch and set a HID feature before the interface is made live. */
static void feature_setup_rows(void)
{
    struct usb_device_state *d;

    usb_core_reset();
    ring_reset();
    d = hid_at(0, 1, USB_PROTOCOL_MOUSE);
    d->hid->at[0].features = 1;
    d->hid->at[0].live = 0;
    d->hid_if = 0;
    led_length = sizeof(d->buffer) + 1;
    feature_requests = feature_registered = 0;
    hid_advance(d, HS_REPORT);
    CHECK("a numbered GET_REPORT goes to the interface before registration",
          ring.control_submits == 1 && ring.setup[0] == TYPE_GET_REPORT &&
              ring.setup[1] == REQ_GET_REPORT && ring.setup[2] == 5 && ring.setup[3] == 3 &&
              ring.setup[4] == 2 && ring.length == 4 && ring.direction == USB_DIR_IN &&
              !feature_registered && !d->hid->at[0].live);
    if (d->long_output) {
        d->long_output[0] = 5;
    }
    d->short_by = 1;
    hid_answer(d, 1);
    CHECK("the driver reads the actual bytes in the heap buffer before SET_REPORT",
          feature_bytes == 3 && feature_first == 5 && ring.control_submits == 2 &&
              ring.setup[0] == TYPE_TO_INTERFACE && ring.setup[1] == REQ_SET_REPORT &&
              ring.direction == USB_DIR_OUT && ring.data == 5 && !feature_registered);
    d->short_by = 0;
    hid_answer(d, 1);
    CHECK("the interface is published after its last feature",
          feature_registered == 1 && d->hid->at[0].live && d->state == ST_RUNNING);
    feature_requests = -1;
    led_length = 1;
    usb_core_reset();
}

/** Check the LED report's stall on `d`, whose report 0x05 is out: the
 * halted control endpoint is reset and moved on before the next goes out. */
static void leds_stall_rows(struct usb_device_state *d)
{
    control_done(d, USB_XFER_STALLED);
    ring.ep_state = XHCI_EP_HALTED;
    led_wanted = 0x01;
    step_running(d);
    CHECK("leds: a stall is a failure",
          led_sent_count == 2 && led_sent_report == 0x05 && !led_sent_ok);
    CHECK("leds: and the halted control endpoint is reset before another report goes out",
          ring.count == 1 && ring.issued[0] == CMD_RESET && ring.endpoint[0] == 1 &&
              ring.quiescing[1] && d->output_quiesce && ring.control_submits == 2);
    step_running(d);
    CHECK("leds: none goes out while the reset is awaited", ring.control_submits == 2);
    ring.answer = 1;
    step_running(d);
    CHECK("leds: the reset's success moves the endpoint on",
          ring.count == 2 && ring.issued[1] == CMD_DEQUEUE && ring.control_submits == 2);
    ring.answer = 1;
    step_running(d);
    CHECK("leds: sent again once the endpoint is usable",
          ring.retired_all == 1 && !d->output_quiesce && ring.control_submits == 3 &&
              ring.data == 0x01);
}

/** Check the LED report on `d` that is never answered: its transfer is
 * stopped and moved on before the next goes out, and a completion that
 * comes meanwhile is told to nobody. */
static void leds_timeout_rows(struct usb_device_state *d)
{
    core_ms += STEP_MS - 1;
    step_running(d);
    CHECK("leds: still out within STEP_MS", led_sent_count == 2 && ring.control_submits == 3);
    core_ms += 1;
    ring.ep_state = XHCI_EP_RUNNING;
    led_wanted = 0x04;
    step_running(d);
    CHECK("leds: no completion in STEP_MS is a failure", led_sent_count == 3 && !led_sent_ok);
    CHECK("leds: and the transfer is no longer out", d->output_out == 0 && d->output_quiesce);
    step_running(d);
    CHECK("leds: its transfer is stopped before another report reuses its buffer",
          ring.count == 3 && ring.issued[2] == CMD_STOP && ring.endpoint[2] == 1 &&
              ring.control_submits == 3);
    control_done(d, USB_XFER_OK);
    step_running(d);
    CHECK("leds: a completion that comes meanwhile is told to nobody",
          led_sent_count == 3 && ring.control_submits == 3);
    ring.answer = 1;
    step_running(d);
    ring.answer = 1;
    step_running(d);
    CHECK("leds: the next report goes out once the endpoint is stopped and moved on",
          ring.count == 4 && ring.issued[3] == CMD_DEQUEUE && ring.retired_all == 2 &&
              ring.control_submits == 4 && ring.data == 0x04);
    control_done(d, USB_XFER_OK);
    led_wanted = -1;
    step_running(d);
    CHECK("leds: and its completion is told", led_sent_count == 4 && led_sent_ok);
}

/** Check that `d`, whose LED report 0x06 is out, fails when its control
 * endpoint will not reset after that report stalls. */
static void leds_unrecovered_rows(struct usb_device_state *d)
{
    int submits;

    control_done(d, USB_XFER_STALLED);
    ring.ep_state = XHCI_EP_HALTED;
    led_wanted = -1;
    step_running(d);
    ring.answer = 1;
    ring.status = USB_XFER_FAILED;
    submits = ring.submits;
    step_running(d);
    CHECK("leds: a control endpoint that will not reset fails the device",
          d->state == ST_CLOSING && !d->output_quiesce && ring.submits == submits);
    ring.status = USB_XFER_OK;
}

/**
 * Check a running keyboard's LED report: SET_REPORT of the Output report to
 * its interface, a one-byte OUT data stage with the byte the HID driver
 * offers, one at a time, its outcome told to the HID driver on its
 * completion, as a failure on a stall and after STEP_MS with none, offered
 * again while the control endpoint refuses transfers, and asked of a
 * mouse's driver too. After a stall the halted control endpoint is reset,
 * and after a report never answered its transfer is stopped, each moved on
 * past what was queued, before another report goes out; a completion that
 * comes meanwhile is told to nobody, and an endpoint that will not recover
 * fails the device.
 */
static void leds_rows(void)
{
    static const uint8_t set_report[8] = {0x21, 0x09, 0x00, 0x02, 0x02, 0x00, 0x01, 0x00};
    struct usb_device_state *d;
    int i;
    int same = 1;

    usb_core_reset();
    ring_reset();
    d = hid_at(0, 1, USB_PROTOCOL_KBD);
    led_wanted = 0x02;
    led_sent_count = 0;
    step_running(d);
    for (i = 0; i < 8; i++) {
        same = same && ring.setup[i] == set_report[i];
    }
    CHECK("leds: one control transfer", ring.control_submits == 1);
    CHECK("leds: SET_REPORT Output to the interface", same);
    CHECK("leds: one byte out, the report",
          ring.length == 1 && ring.direction == USB_DIR_OUT && ring.data == 0x02);
    step_running(d);
    CHECK("leds: none while one is out", ring.control_submits == 1 && led_sent_count == 0);
    control_done(d, USB_XFER_OK);
    led_wanted = -1;
    step_running(d);
    CHECK("leds: the completion is told",
          led_sent_count == 1 && led_sent_device == 1 && led_sent_report == 0x02 && led_sent_ok);
    CHECK("leds: none when the driver asks for none", ring.control_submits == 1);

    led_wanted = 0x05;
    step_running(d);
    CHECK("leds: a change is sent", ring.control_submits == 2 && ring.data == 0x05);
    leds_stall_rows(d);
    leds_timeout_rows(d);

    led_wanted = 0x06;
    ring.quiescing[1] = 1;
    step_running(d);
    CHECK("leds: a refused transfer is not out", d->output_out == 0 && led_sent_count == 4);
    ring.quiescing[1] = 0;
    step_running(d);
    CHECK("leds: and is tried at the next step", ring.control_submits == 5 && ring.data == 0x06);

    leds_unrecovered_rows(d);

    usb_core_reset();
    ring_reset();
    d = hid_at(0, 1, USB_PROTOCOL_MOUSE);
    led_wanted = -1;
    led_asked = 0;
    step_running(d);
    CHECK("leds: a mouse's driver is asked too, and offers none",
          led_asked == 1 && ring.control_submits == 0 && ring.submits == 1);
    usb_core_reset();
}

/**
 * Check a device whose reports pass 64 bytes: its input reports are asked
 * for and handed on whole, in a buffer of its longest report, as usbhid
 * sizes its buffer, and an output report of 100 bytes goes out whole. A
 * long output report never answered keeps its buffer until its transfer is
 * stopped, and only then is the buffer given back for a longer one.
 */
static void long_report_rows(void)
{
    struct usb_device_state *d;
    uint8_t *held;

    usb_core_reset();
    ring_reset();
    d = hid_at(0, 1, USB_PROTOCOL_MOUSE);
    report_size_model = 200;
    led_wanted = -1;
    step_running(d);
    CHECK("long: a report of 200 bytes is asked for whole",
          ring.in_length == 200 && d->hid->at[0].long_report &&
              ring.in_buffer == d->hid->at[0].long_report);
    d->hid->at[0].report_done.status = USB_XFER_OK;
    d->hid->at[0].report_done.length = 200;
    d->hid->at[0].report_done.residual = 0;
    d->hid->at[0].have_report = 1;
    step_running(d);
    CHECK("long: and handed on whole",
          report_seen_len == 200 && report_seen == d->hid->at[0].long_report);
    led_wanted = 0x07;
    led_length = 100;
    step_running(d);
    CHECK("long: an output report of 100 bytes goes out whole",
          ring.control_submits == 1 && ring.length == 100 && ring.data == 0x07);
    control_done(d, USB_XFER_OK);
    led_wanted = 0x09;
    led_length = 5000;
    step_running(d);
    CHECK("long: and one of 5000 bytes, from a buffer of its length",
          ring.control_submits == 2 && ring.length == 5000 && ring.data == 0x09 && d->long_output &&
              d->long_output_cap == 5000);
    held = d->long_output;
    core_ms += STEP_MS;
    ring.ep_state = XHCI_EP_RUNNING;
    led_wanted = 0x0A;
    led_length = 6000;
    step_running(d);
    step_running(d);
    CHECK("long: one never answered keeps its buffer while its transfer is stopped",
          d->long_output == held && d->long_output_cap == 5000 && ring.control_submits == 2 &&
              ring.pending && ring.issued[0] == CMD_STOP);
    ring.answer = 1;
    step_running(d);
    ring.answer = 1;
    step_running(d);
    CHECK("long: and a longer one goes out only after",
          ring.control_submits == 3 && ring.length == 6000 && ring.data == 0x0A &&
              d->long_output_cap == 6000);
    led_wanted = -1;
    led_length = 1;
    report_size_model = 0;
    usb_core_reset();
}

/**
 * Check what the walk reads of a HID interface: its HID descriptor's bcdHID
 * and report descriptor length, and an interface of any subclass and
 * protocol taken, since its report descriptor says what it reports.
 */
static void hid_interface_rows(void)
{
    struct usb_interface_info info;
    unsigned char broken[sizeof(keyboard_config)];
    unsigned i;

    walk(keyboard_config, (int)sizeof(keyboard_config), &info);
    CHECK("a HID interface's bcdHID and report descriptor length",
          info.hid_version == 0x0111 && info.report_length == 63);

    for (i = 0; i < sizeof(broken); i++) {
        broken[i] = keyboard_config[i];
    }
    broken[16] = 5; /* HID, boot, but a protocol with no boot layout */
    walk(broken, (int)sizeof(broken), &info);
    CHECK("a HID interface of another protocol is taken, for its report descriptor",
          info.found == 1 && info.kind == USB_KIND_HID && info.protocol == 5);

    broken[15] = 0; /* and with no boot protocol */
    walk(broken, (int)sizeof(broken), &info);
    CHECK("an interface with no boot protocol is taken, for its report descriptor",
          info.found == 1 && info.kind == USB_KIND_HID && info.subclass == 0);
}

/* ---- a device of several HID interfaces ---- */

/*
 * A keyboard whose media keys are a second interface, as many are: a boot
 * keyboard on interface 0 and, on interface 1, a HID interface with no boot
 * protocol whose report descriptor gives its consumer keys.
 */
static const unsigned char two_config[] = {
    9, 2,  59,   0, 2, 1, 0,  0xA0, 50, /* configuration, value 1 */
    9, 4,  0,    0, 1, 3, 1,  1,    0,  /* interface 0: HID, boot, keyboard */
    9, 33, 0x11, 1, 0, 1, 34, 63,   0,  /* HID 1.11, a report descriptor of 63 */
    7, 5,  0x81, 3, 8, 0, 10,           /* endpoint 1, in, interrupt, 8 bytes */
    9, 4,  1,    0, 1, 3, 0,  0,    0,  /* interface 1: HID, no boot protocol */
    9, 33, 0x11, 1, 0, 1, 34, 25,   0,  /* a report descriptor of 25 */
    7, 5,  0x82, 3, 4, 0, 10            /* endpoint 2, in, interrupt, 4 bytes */
};

/*
 * Three HID interfaces and a vendor's interface among them: the keyboard of
 * `two_config`, an interface 1 whose report descriptor the rows refuse, a
 * vendor's interface 2, an alternate setting of interface 1, and a HID
 * interface 3 with its HID descriptor after its endpoint.
 */
static const unsigned char three_config[] = {
    9, 2,  116,  0, 4, 1,    0,  0xA0, 50, /* configuration, value 1 */
    9, 4,  0,    0, 1, 3,    1,  1,    0,  /* interface 0: boot keyboard */
    9, 33, 0x11, 1, 0, 1,    34, 63,   0,  /* its HID descriptor */
    7, 5,  0x81, 3, 8, 0,    10,           /* endpoint 1 */
    9, 4,  1,    0, 1, 3,    0,  0,    0,  /* interface 1: HID */
    9, 33, 0x11, 1, 0, 1,    34, 25,   0,  /* its HID descriptor */
    7, 5,  0x82, 3, 4, 0,    10,           /* endpoint 2 */
    9, 4,  2,    0, 1, 0xFF, 0,  0,    0,  /* interface 2: a vendor's */
    7, 5,  0x84, 3, 8, 0,    10,           /* endpoint 4 */
    9, 4,  1,    1, 1, 3,    0,  0,    0,  /* interface 1, setting 1 */
    7, 5,  0x85, 3, 8, 0,    10,           /* endpoint 5 */
    9, 4,  3,    0, 1, 3,    0,  0,    0,  /* interface 3: HID */
    7, 5,  0x83, 3, 8, 0,    10,           /* endpoint 3 */
    9, 33, 0x11, 1, 0, 1,    34, 50,   0   /* its HID descriptor, after */
};

/** Walk a copy of `length` bytes of `bytes`, as `walk` does, keeping up to
 * `max` interfaces in `out`; return how many were kept. */
static int walk_all(const unsigned char *bytes, int length, struct usb_interface_info *out, int max)
{
    unsigned char *copy = (unsigned char *)malloc((unsigned long)(length > 0 ? length : 1));
    int i, kept;

    for (i = 0; i < length; i++) {
        copy[i] = bytes[i];
    }
    kept = usb_parse_config(copy, length, out, max);
    free(copy);
    return kept;
}

/* The place of the interface whose setup `enumerate` stops at, once that
 * setup has begun; -1 to go on to the end. */
static int enumerate_stop_if = -1;

/**
 * Enumerate the configuration `config` of `length` bytes on entry 0, from
 * its whole configuration read to its running or its failure, in at most
 * 200 steps: each command is answered with success, and each control
 * request too, but a GET_DESCRIPTOR of the report descriptor of interface
 * `refuse`, which stalls. Return the entry.
 */
static struct usb_device_state *enumerate(const unsigned char *config, int length, int refuse)
{
    struct usb_device_state *d;
    int n, i, seen = 0;

    usb_core_reset();
    ring_reset();
    ring.open_ok = 1;
    attached = 0;
    attached_boot = 0;
    d = dev_take(0);
    d->state = ST_CONFIGALL;
    d->slot = 1;
    d->hc = the_ctrl;
    d->owner = -1;
    d->port = 0;
    d->ops = &root_ops;
    d->config_length = (uint32_t)length;
    for (i = 0; i < length; i++) {
        d->buffer[i] = config[i];
    }
    d->deadline = core_ms + STEP_MS;
    enumerating[0] = 0;
    d->control.residual = 0;
    control_done(d, USB_XFER_OK);
    for (n = 0; n < 200 && d->state != ST_RUNNING && d->state != ST_CLOSING &&
                d->state != ST_FREE && !(d->state == ST_HIDSETUP && d->hid_if == enumerate_stop_if);
         n++) {
        if (ring.pending) {
            ring.answer = 1;
        }
        if (ring.control_submits > seen) {
            seen = ring.control_submits;
            control_done(d, ring.last_request == request(6, 0x22, refuse) ? USB_XFER_STALLED
                                                                          : USB_XFER_OK);
        }
        step_device(d);
    }
    return d;
}

/** Whether the first 32 control requests of the ring include `want`. */
static int requested(int want)
{
    int i;

    for (i = 0; i < ring.requests && i < 32; i++) {
        if (ring.request[i] == want) {
            return 1;
        }
    }
    return 0;
}

/** Check the walk of a configuration of several HID interfaces: it keeps
 * each HID interface on alternate setting 0, up to the room it is given, and
 * passes over the rest. */
static void multi_walk_rows(void)
{
    struct usb_interface_info info[USB_HID_INTERFACES];

    CHECK("multi: two HID interfaces are kept",
          walk_all(two_config, (int)sizeof(two_config), info, USB_HID_INTERFACES) == 2 &&
              info[0].number == 0 && info[0].ep_number == 1 && info[0].report_length == 63 &&
              info[1].found && info[1].number == 1 && info[1].ep_number == 2 &&
              info[1].ep_max_packet == 4 && info[1].report_length == 25 &&
              info[1].config_value == 1);
    CHECK("multi: three of them, past a vendor's interface and an alternate setting",
          walk_all(three_config, (int)sizeof(three_config), info, USB_HID_INTERFACES) == 3 &&
              info[1].number == 1 && info[1].ep_number == 2 && info[2].number == 3 &&
              info[2].ep_number == 3 && info[2].report_length == 50);
    CHECK("multi: no more than the room given",
          walk_all(three_config, (int)sizeof(three_config), info, 2) == 2 && info[1].number == 1);
    CHECK("multi: the first alone with room for one",
          walk_all(two_config, (int)sizeof(two_config), info, 1) == 1 && info[0].number == 0);
}

/**
 * Check on `d`, the running keyboard of `two_config` whose second interface
 * was sent a report last, that one interface's stalled output report has
 * the control endpoint every interface shares reset before the other's
 * goes out, and that a report endpoint halting meanwhile waits for that
 * reset; `completion` is a report completion on the second interface's
 * endpoint.
 */
static void multi_shared_rows(struct usb_device_state *d, struct usb_completion *completion)
{
    led_wanted = 0x02;
    step_running(d);
    CHECK("multi: another output report to the second interface",
          d->output_out && d->output_if == 1);
    control_done(d, USB_XFER_STALLED);
    ring.ep_state = XHCI_EP_HALTED;
    led_iface = 0;
    step_running(d);
    CHECK("multi: its stall resets the control endpoint every interface shares",
          d->output_quiesce && !d->output_out && ring.pending);
    ring.answer = 1;
    step_running(d);
    ring.answer = 1;
    step_running(d);
    CHECK("multi: after which the first interface's report goes out",
          !d->output_quiesce && d->output_out && d->output_if == 0 && ring.setup[4] == 0);

    control_done(d, USB_XFER_STALLED);
    ring.ep_state = XHCI_EP_HALTED;
    led_wanted = -1;
    step_running(d);
    completion->status = USB_XFER_FAILED;
    report_route(d->hid, completion);
    step_running(d);
    CHECK("multi: a report endpoint that halts meanwhile waits for the control endpoint",
          d->state == ST_HALTED && d->hid_if == 1 && d->output_quiesce && d->quiesce_dci == 1);
    ring.answer = 1;
    step_device(d);
    ring.answer = 1;
    step_device(d);
    CHECK("multi: whose recovery ends first, and then the report endpoint's begins",
          !d->output_quiesce && d->quiesce_dci == 5 && d->quiesce_stage != 0);
    ring.answer = 1;
    step_device(d);
    CHECK("multi: after which the device runs again", d->state == ST_RUNNING);
}

/**
 * Check a keyboard of two HID interfaces, as Linux's usbhid binds one to
 * each: the enumeration opens each one's endpoint and runs SET_IDLE and the
 * report descriptor on each one's number; each has its own report transfer,
 * its completions are handed on for it, and an output report goes to the
 * interface whose driver offered it.
 */
static void multi_two_rows(void)
{
    struct usb_completion completion;
    struct usb_sys_row row;
    struct usb_device_state *d;

    d = enumerate(two_config, (int)sizeof(two_config), -1);
    CHECK("multi: a keyboard of two HID interfaces runs",
          d->state == ST_RUNNING && d->hid && d->hid->count == 2 && d->hid->at[0].live &&
              d->hid->at[1].live);
    CHECK("multi: each interface's endpoint is opened",
          ring.opened == ((1u << 3) | (1u << 5)) && d->hid->at[1].ep_dci == 5);
    CHECK("multi: SET_IDLE and the report descriptor go to each interface",
          requested(request(10, 0, 0)) && requested(request(6, 0x22, 0)) &&
              requested(request(10, 0, 1)) && requested(request(6, 0x22, 1)));
    CHECK("multi: the driver takes each, by its place and its number",
          attached == 3 && attached_number[0] == 0 && attached_number[1] == 1);
    led_wanted = -1;
    step_running(d);
    CHECK("multi: each interface has its report transfer",
          ring.in_endpoints == ((1u << 3) | (1u << 5)));
    completion.hc = the_ctrl;
    completion.device = 1;
    completion.endpoint = 5;
    completion.status = USB_XFER_OK;
    completion.length = 4;
    completion.residual = 1;
    report_route(d->hid, &completion);
    report_seen_iface = -1;
    step_running(d);
    CHECK("multi: a report on the second endpoint goes to the second interface",
          report_seen_iface == 1 && report_seen_len == 3 && d->hid->at[1].reports == 1 &&
              d->hid->at[0].reports == 0);
    CHECK("multi: and the interface gets its next transfer", d->hid->at[1].reporting == 1);
    CHECK("multi: /sys names each interface",
          usb_core_interface(0, 1, &row) == 0 && row.ifnum == 1 && row.ifsubclass == 0 &&
              usb_core_row(0, &row) == 0 && row.ifnum == 0 && row.ifprotocol == 1 &&
              usb_core_interface(0, 2, &row) == -1);
    led_wanted = 0x02;
    led_iface = 1;
    step_running(d);
    CHECK("multi: an output report goes to the interface that offered it",
          ring.setup[1] == 9 && ring.setup[4] == 1 && d->output_out && d->output_if == 1);
    control_done(d, USB_XFER_OK);
    led_wanted = -1;
    step_running(d);
    CHECK("multi: and its completion is told to that interface",
          led_sent_iface == 1 && led_sent_ok && !d->output_out);

    multi_shared_rows(d, &completion);
    led_iface = -1;
    usb_core_reset();
}

/** Check a device of three HID interfaces whose second refuses its report
 * descriptor, which is given up alone, and a device of one that refuses it,
 * which fails. */
static void multi_three_rows(void)
{
    struct usb_sys_row row;
    struct usb_device_state *d;
    unsigned char lone[sizeof(keyboard_config)];
    unsigned i;

    d = enumerate(three_config, (int)sizeof(three_config), 1);
    CHECK("multi: a device whose second interface refuses its descriptor runs",
          d->state == ST_RUNNING && d->hid && d->hid->count == 3);
    CHECK("multi: with that interface given up alone", d->hid->at[0].live && !d->hid->at[1].live &&
                                                           d->hid->at[1].given_up &&
                                                           d->hid->at[2].live && attached == 5);
    CHECK("multi: the third interface was set up after the refusal",
          requested(request(10, 0, 3)) && requested(request(6, 0x22, 3)) &&
              ring.opened == ((1u << 3) | (1u << 5) | (1u << 7)));
    step_running(d);
    CHECK("multi: no report is asked of the interface given up",
          ring.in_endpoints == ((1u << 3) | (1u << 7)));
    CHECK("multi: and /sys has no directory for it", usb_core_interface(0, 1, &row) == -1 &&
                                                         usb_core_interface(0, 3, &row) == 0 &&
                                                         row.ifclass == 3);

    for (i = 0; i < sizeof(lone); i++) {
        lone[i] = keyboard_config[i];
    }
    lone[15] = 0; /* no boot protocol */
    d = enumerate(lone, (int)sizeof(lone), 0);
    CHECK("multi: a device whose one interface refuses its descriptor fails",
          d->state == ST_CLOSING && attached == 0);
    usb_core_reset();
}

/**
 * Check a device of two HID interfaces unplugged after its first interface
 * was taken and while its second is being set up: the HID driver hears that
 * it went, so the first interface's event devices and state go with it; and
 * a device whose first interface is given up, whose /sys row names the
 * second.
 */
static void multi_gone_rows(void)
{
    struct usb_sys_row row;
    struct usb_device_state *d;
    unsigned char first_off[sizeof(two_config)];
    unsigned i;

    enumerate_stop_if = 1;
    d = enumerate(two_config, (int)sizeof(two_config), -1);
    enumerate_stop_if = -1;
    CHECK("multi: the first interface is taken before the second's setup ends",
          d->state == ST_HIDSETUP && d->hid_if == 1 && attached == 1);
    gone_count = 0;
    gone_device = 0;
    device_gone(0);
    CHECK("multi: a device gone during its second interface's setup is told to the HID driver",
          gone_count == 1 && gone_device == 1 && d->state == ST_CLOSING);
    usb_core_reset();

    for (i = 0; i < sizeof(first_off); i++) {
        first_off[i] = two_config[i];
    }
    first_off[15] = 0; /* interface 0 with no boot protocol */
    first_off[16] = 0;
    d = enumerate(first_off, (int)sizeof(first_off), 0);
    CHECK("multi: a device whose first interface is given up runs on its second",
          d->state == ST_RUNNING && !d->hid->at[0].live && d->hid->at[1].live);
    CHECK("multi: and /sys names the second as its first",
          usb_core_row(0, &row) == 0 && row.ifnum == 1);
    usb_core_reset();
}

/**
 * Check a device whose second interface, a boot mouse, refuses its report
 * descriptor: that interface alone falls back to the boot protocol, with
 * SET_PROTOCOL to its own number, and the first runs in the report protocol.
 */
static void multi_boot_rows(void)
{
    unsigned char mouse_second[sizeof(two_config)];
    struct usb_device_state *d;
    unsigned i;

    for (i = 0; i < sizeof(mouse_second); i++) {
        mouse_second[i] = two_config[i];
    }
    mouse_second[40] = 1; /* interface 1: boot subclass, mouse protocol */
    mouse_second[41] = 2;
    d = enumerate(mouse_second, (int)sizeof(mouse_second), 1);
    CHECK("multi: a second interface that refuses its descriptor runs in the boot protocol",
          d->state == ST_RUNNING && d->hid->at[0].live && d->hid->at[1].live &&
              d->hid->at[1].boot && !d->hid->at[0].boot);
    CHECK("multi: with SET_PROTOCOL to that interface alone",
          requested(request(11, 0, 1)) && !requested(request(11, 0, 0)));
    CHECK("multi: and the driver takes it as a boot mouse, the first in the report protocol",
          attached == 1 && attached_boot == 2 && attached_kind == HID_MOUSE &&
              attached_number[1] == 1);
    usb_core_reset();
}

/**
 * Write in `out` a configuration of sixteen HID interfaces, numbered 0 to
 * 15, each with a report descriptor of 25 bytes and an interrupt IN
 * endpoint: 1 to 15 for the first fifteen, and 1 again for the last, which
 * no configuration may have. Return its length.
 */
static int full_config(unsigned char *out)
{
    static const unsigned char iface[9] = {9, 4, 0, 0, 1, 3, 0, 0, 0};
    static const unsigned char hid[9] = {9, 33, 0x11, 1, 0, 1, 34, 25, 0};
    static const unsigned char ep[7] = {7, 5, 0x81, 3, 8, 0, 10};
    int at = 9, k, i;

    for (k = 0; k < 16; k++) {
        for (i = 0; i < 9; i++) {
            out[at + i] = iface[i];
            out[at + 9 + i] = hid[i];
        }
        out[at + 2] = (unsigned char)k;
        at += 18;
        for (i = 0; i < 7; i++) {
            out[at + i] = ep[i];
        }
        out[at + 2] = (unsigned char)(0x81 + (k < 15 ? k : 0));
        at += 7;
    }
    out[0] = 9;
    out[1] = 2;
    out[2] = (unsigned char)(at & 0xFF);
    out[3] = (unsigned char)(at >> 8);
    out[4] = 16;
    out[5] = 1;
    out[6] = 0;
    out[7] = 0xA0;
    out[8] = 50;
    return at;
}

/**
 * Check a device of every HID interface a configuration can have: fifteen,
 * one on each IN endpoint, each kept, opened, set up and driven, and a
 * sixteenth on an endpoint another has passed over, as Linux drops it.
 */
static void multi_full_rows(void)
{
    unsigned char config[9 + 16 * 25];
    struct usb_interface_info info[USB_HID_INTERFACES + 1];
    struct usb_device_state *d;
    uint32_t want = 0;
    int length = full_config(config);
    int k;

    CHECK("multi: fifteen HID interfaces are kept, and one on a repeated endpoint is not",
          walk_all(config, length, info, USB_HID_INTERFACES + 1) == 15 && info[14].number == 14 &&
              info[14].ep_number == 15);
    d = enumerate(config, length, -1);
    for (k = 1; k <= 15; k++) {
        want |= 1u << (2 * k + 1);
    }
    CHECK("multi: a device of fifteen runs with each one driven",
          d->state == ST_RUNNING && d->hid->count == 15 && attached == 0x7FFFu &&
              ring.opened == want && requested(request(6, 0x22, 14)));
    usb_core_reset();
}

/* ---- a camera's function, given to a class driver ---- */

/*
 * The configuration of the Lenovo EasyCamera (0bda:579a), 971 bytes, as
 * dev-log/88-desktops/88-8.md lists it: an association of interfaces 0 and
 * 1, VideoControl with its interrupt endpoint 0x83, and VideoStreaming with
 * no endpoint at alternate setting 0 and the isochronous endpoint 0x81 at
 * settings 1 to 7, up to three 1024-byte transactions a microframe. The
 * standard descriptors are the device's; each class-specific one keeps its
 * length, type and subtype, its other bytes zero, since the core keeps them
 * raw and reads none of them.
 */
static const unsigned char camera_config[971] = {
    9,   2,   203, 3,  2,   1,   4,  128, 250, 8,   11,  0,   2,  14, 3,  0,   5,  9,  4,  0,  0,
    1,   14,  1,   0,  5,   13,  36, 1,   0,   0,   0,   0,   0,  0,  0,  0,   0,  0,  18, 36, 2,
    0,   0,   0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  0,  0,  11,  36, 5,  0,  0,  0,
    0,   0,   0,   0,  0,   9,   36, 3,   0,   0,   0,   0,   0,  0,  27, 36,  6,  0,  0,  0,  0,
    0,   0,   0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  7,
    5,   131, 3,   16, 0,   6,   5,  37,  3,   0,   0,   9,   4,  1,  0,  0,   14, 2,  0,  0,  16,
    36,  1,   0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  0,  0,  11,  36, 6,  0,  0,  0,
    0,   0,   0,   0,  0,   30,  36, 7,   0,   0,   0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  0,
    0,   0,   0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  0,  30, 36,  7,  0,  0,  0,  0,
    0,   0,   0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  0,
    0,   0,   30,  36, 7,   0,   0,  0,   0,   0,   0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  0,
    0,   0,   0,   0,  0,   0,   0,  0,   0,   0,   0,   30,  36, 7,  0,  0,   0,  0,  0,  0,  0,
    0,   0,   0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  30,
    36,  7,   0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  0,
    0,   0,   0,   0,  0,   0,   0,  0,   30,  36,  7,   0,   0,  0,  0,  0,   0,  0,  0,  0,  0,
    0,   0,   0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  0,  0,  0,   0,  10, 36, 3,  0,
    0,   0,   0,   0,  0,   0,   6,  36,  13,  0,   0,   0,   27, 36, 4,  0,   0,  0,  0,  0,  0,
    0,   0,   0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  0,  0,  0,   0,  0,  30, 36, 5,
    0,   0,   0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  0,
    0,   0,   0,   0,  0,   0,   34, 36,  5,   0,   0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  0,
    0,   0,   0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  0,  0,  0,   0,  0,  0,  34, 36,
    5,   0,   0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  0,
    0,   0,   0,   0,  0,   0,   0,  0,   0,   0,   0,   34,  36, 5,  0,  0,   0,  0,  0,  0,  0,
    0,   0,   0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  0,
    0,   0,   0,   34, 36,  5,   0,  0,   0,   0,   0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  0,
    0,   0,   0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  0,  0,  0,   30, 36, 5,  0,  0,
    0,   0,   0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  0,
    0,   0,   0,   0,  10,  36,  3,  0,   0,   0,   0,   0,   0,  0,  6,  36,  13, 0,  0,  0,  56,
    36,  14,  0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  0,
    0,   0,   0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  0,
    0,   0,   0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  34, 36, 15,  0,  0,  0,  0,  0,
    0,   0,   0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  0,
    0,   0,   0,   0,  0,   30,  36, 15,  0,   0,   0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  0,
    0,   0,   0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  0,  30, 36,  15, 0,  0,  0,  0,
    0,   0,   0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  0,
    0,   0,   30,  36, 15,  0,   0,  0,   0,   0,   0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  0,
    0,   0,   0,   0,  0,   0,   0,  0,   0,   0,   0,   30,  36, 15, 0,  0,   0,  0,  0,  0,  0,
    0,   0,   0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  46,
    36,  15,  0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  0,
    0,   0,   0,   0,  0,   0,   0,  0,   0,   0,   0,   0,   0,  0,  0,  0,   0,  0,  0,  0,  0,
    0,   0,   0,   10, 36,  3,   0,  0,   0,   0,   0,   0,   0,  6,  36, 13,  0,  0,  0,  9,  4,
    1,   1,   1,   14, 2,   0,   0,  7,   5,   129, 5,   128, 0,  1,  9,  4,   1,  2,  1,  14, 2,
    0,   0,   7,   5,  129, 5,   0,  2,   1,   9,   4,   1,   3,  1,  14, 2,   0,  0,  7,  5,  129,
    5,   0,   4,   1,  9,   4,   1,  4,   1,   14,  2,   0,   0,  7,  5,  129, 5,  0,  11, 1,  9,
    4,   1,   5,   1,  14,  2,   0,  0,   7,   5,   129, 5,   0,  12, 1,  9,   4,  1,  6,  1,  14,
    2,   0,   0,   7,  5,   129, 5,  128, 19,  1,   9,   4,   1,  7,  1,  14,  2,  0,  0,  7,  5,
    129, 5,   0,   20, 1};

/* The calls of the class driver the core has made, and how many of them with
 * the core's lock held. */
static int calls_made, calls_wrong;

/** Count a call of the class driver's. */
static void call_note(void)
{
    calls_made++;
    calls_wrong += class_lock.locked;
}

/* The model class driver's calls, its function and what it was given: the
 * completions, the last of them, and how many said FAILED. */
static struct usb_function *cam_fn;
static int cam_attached, cam_gone, cam_detached, cam_completions, cam_failed;
static int cam_refusals; /* how many more times it finds no memory */
static struct usb_completion cam_last;
static uint32_t cam_order[16]; /* the generations completed, in order */

/** Claim a video function, as uvcvideo does. */
static int cam_match(const struct usb_function *function)
{
    return function->class_code == 14 && function->subclass == 3;
}

/** Take the function, once `cam_refusals` tries have found no memory. */
static int cam_attach(struct usb_function *function)
{
    call_note();
    if (cam_refusals > 0) {
        cam_refusals--;
        return -ENOMEM;
    }
    cam_fn = function;
    cam_attached++;
    return 0;
}

/** Count a completion, its order and its outcome. */
static void cam_completion(struct usb_function *function, const struct usb_completion *done)
{
    (void)function;
    call_note();
    if (cam_completions < 16) {
        cam_order[cam_completions] = done->generation;
    }
    cam_completions++;
    cam_failed += done->status == USB_XFER_FAILED;
    cam_last = *done;
    cm_log(done->status == USB_XFER_FAILED ? 'F' : 'K');
}

/** Count the first step of a removal. */
static void cam_gone_call(struct usb_function *function)
{
    (void)function;
    call_note();
    cam_gone++;
    cm_log('G');
}

/** Count the last. */
static void cam_detach(struct usb_function *function)
{
    (void)function;
    call_note();
    cam_detached++;
    cm_log('D');
}

static const struct usb_class_driver cam_driver = {"uvcvideo",     cam_match,     cam_attach,
                                                   cam_completion, cam_gone_call, cam_detach};

const struct usb_class_driver *const usb_class_drivers[] = {&cam_driver, 0};

/* A call `class_sleep` makes once, at its `sleep_hook_at`th step; and how
 * many times the core woke its sleepers. */
static void (*sleep_hook)(void);
static int sleep_hook_at, class_wakes;

/** Answer the command pending as the class model says: a Stop Endpoint
 * or Disable Slot as `cm` asks, a reconfiguration refused while
 * `cm.reconfig_refuse` counts, the rest with success. */
static void cm_answer(void)
{
    if (!ring.pending || ring.answer) {
        return;
    }
    ring.status = USB_XFER_OK;
    ring.code = 1;
    if (ring.last_what == CMD_STOP && cm.fail_stop) {
        ring.status = USB_XFER_FAILED;
    }
    if (ring.last_what == CMD_DISABLE && cm.disable == 2) {
        return;
    }
    if (ring.last_what == CMD_DISABLE && cm.disable == 1) {
        ring.status = USB_XFER_FAILED;
    }
    if (ring.last_what == CMD_RECONFIG && cm.reconfig_refuse > 0) {
        cm.reconfig_refuse--;
        ring.status = USB_XFER_FAILED;
        ring.code = cm.reconfig_code;
    }
    ring.answer = 1;
}

/** Run the pump `ms` milliseconds, a step each, the model answering. */
static void pump(int ms)
{
    while (ms-- > 0) {
        cm_answer();
        usb_core_step(1);
    }
}

/** Count the wake. */
void class_wake(void)
{
    class_wakes++;
}

/** Sleep as a process would, which here runs the pump a millisecond at a
 * time until `done(arg)` holds, up to 20 s. */
void class_sleep(int (*done)(void *), void *arg)
{
    int n;

    for (n = 0; n < 20000 && !done(arg); n++) {
        if (sleep_hook && n == sleep_hook_at) {
            sleep_hook();
        }
        cm_answer();
        usb_core_step(1);
    }
}

/** Unplug the camera, from inside a sleep. */
static void unplug_hook(void)
{
    device_gone(0);
}

/**
 * Enumerate the camera on entry 0 from its whole configuration read to its
 * running, each command and request answered with success, and return its
 * record; the class model is on and the driver's counts are cleared.
 */
static struct usb_device_state *camera(void)
{
    struct usb_device_state *d;
    int n, i, seen;

    usb_core_reset();
    ring_reset();
    k_memset(&cm, 0, sizeof(cm));
    cm.active = 1;
    ring.open_ok = 1;
    port_present = 1;
    sleep_hook = 0;
    cam_fn = 0;
    cam_attached = cam_gone = cam_detached = cam_completions = cam_failed = 0;
    sysfs_added = sysfs_removed = 0;
    d = dev_take(0);
    d->state = ST_CONFIGALL;
    d->slot = 1;
    d->hc = the_ctrl;
    d->owner = -1;
    d->port = 0;
    d->ops = &root_ops;
    d->speed = USB_SPEED_HIGH;
    d->vendor = 0x0bda;
    d->product = 0x579a;
    d->release = 0x0006;
    d->config_length = (uint32_t)sizeof(camera_config);
    for (i = 0; i < (int)sizeof(camera_config); i++) {
        d->buffer[i] = camera_config[i];
    }
    d->deadline = core_ms + STEP_MS;
    enumerating[0] = 0;
    d->control.residual = 0;
    control_done(d, USB_XFER_OK);
    seen = ring.control_submits;
    for (n = 0; n < 400 && d->state != ST_RUNNING && d->state != ST_CLOSING && d->state != ST_FREE;
         n++) {
        if (ring.pending) {
            ring.answer = 1;
        }
        if (ring.control_submits > seen) {
            seen = ring.control_submits;
            control_done(d, USB_XFER_OK);
        }
        step_device(d);
    }
    for (n = 0; n < 10 && d->state == ST_RUNNING && !cam_attached; n++) {
        cm_answer();
        usb_core_step(1);
    }
    return d;
}

/* The isochronous transfers the rows queue, and their packets. */
static struct usb_iso_packet iso_packets[4][2];
static struct usb_iso_transfer iso_t[4];
static uint8_t iso_buffer[4][2048];

/** Queue isochronous transfer `k`, of two 1024-byte packets and generation
 * `k` + 1, on `handle` of the camera's function. */
static int iso_queue(int k, int handle)
{
    iso_packets[k][0].offset = 0;
    iso_packets[k][0].length = 1024;
    iso_packets[k][1].offset = 1024;
    iso_packets[k][1].length = 1024;
    iso_t[k].buffer = iso_buffer[k];
    iso_t[k].length = 2048;
    iso_t[k].packets = iso_packets[k];
    iso_t[k].count = 2;
    iso_t[k].generation = (uint32_t)k + 1;
    iso_t[k].asap = 1;
    return usb_core_iso_submit(cam_fn, handle, &iso_t[k]);
}

/** Complete the oldest transfer the model holds on `dci` with every byte
 * moved; 0 when it holds none. */
static int cm_complete(int dci)
{
    struct usb_completion c;
    int i, p;

    for (i = 0; i < cm.outs && cm.out[i].dci != dci; i++) {
    }
    if (i == cm.outs) {
        return 0;
    }
    k_memset(&c, 0, sizeof(c));
    c.hc = the_ctrl;
    c.device = 1;
    c.endpoint = dci;
    c.status = USB_XFER_OK;
    c.length = cm.out[i].length;
    c.generation = cm.out[i].generation;
    c.iso = cm.out[i].iso;
    for (p = 0; c.iso && p < c.iso->count; p++) {
        c.iso->packets[p].actual = c.iso->packets[p].length;
        c.iso->packets[p].status = USB_XFER_OK;
    }
    for (; i + 1 < cm.outs; i++) {
        cm.out[i] = cm.out[i + 1];
    }
    cm.outs--;
    cm_queue(&c);
    return 1;
}

/** Whether `log` holds the letters of `want` in their order. */
static int log_has(const char *log, const char *want)
{
    for (; *log && *want; log++) {
        if (*log == *want) {
            want++;
        }
    }
    return *want == '\0';
}

/** Whether the block `cfg` is on the list of those the core keeps after
 * their records let them go. */
static int cfg_kept(const struct usb_cfg *cfg)
{
    const struct usb_cfg *at;

    for (at = cfg_dead; at; at = at->next) {
        if (at == cfg) {
            return 1;
        }
    }
    return 0;
}

/** Enumerate the camera and put its streaming interface on setting 7,
 * its endpoint's handle in `handles[0]`; 0 when that failed. */
static struct usb_device_state *camera_streaming(int *handles)
{
    struct usb_device_state *d = camera();

    if (!cam_fn || usb_core_set_interface_wait(cam_fn, 1, 7, handles) != 0) {
        CHECK("class: the camera streams on setting 7", 0);
        return 0;
    }
    return d;
}

/** Check the endpoints of the camera's function `d` runs, and its
 * class-specific descriptors, kept raw up to the next interface. */
static void class_endpoint_rows(const struct usb_device_state *d)
{
    const struct usb_function_interface *vc = &cam_fn->interface[0];
    const struct usb_function_interface *vs = &cam_fn->interface[1];
    const struct usb_endpoint *ep = &vc->setting[0].endpoint[0];

    CHECK("class: VideoControl's interrupt endpoint is opened before SET_CONFIGURATION",
          vc->setting[0].endpoints == 1 && ep->number == 3 && ep->direction == USB_DIR_IN &&
              ep->type == USB_EP_INTERRUPT && ep->max_packet == 16 && ep->interval == 6 &&
              (ring.opened & (1u << 7)) && requested(request(9, 0, 0)));
    ep = &vs->setting[7].endpoint[0];
    CHECK("class: setting 7's isochronous endpoint has three 1024-byte transactions",
          ep->number == 1 && ep->direction == USB_DIR_IN && ep->type == USB_EP_ISOCHRONOUS &&
              ep->max_packet == 1024 && ep->mult == 2 && ep->max_esit_payload == 3072);
    CHECK("class: settings 1 and 6 have their own packet sizes",
          vs->setting[1].endpoint[0].max_packet == 128 &&
              vs->setting[6].endpoint[0].max_packet == 896 && vs->setting[6].endpoint[0].mult == 2);
    CHECK("class: the class-specific descriptors are kept raw, up to the next interface",
          vc->setting[0].extra == d->cfg->bytes + 26 && vc->setting[0].extra_length == 90 &&
              vc->setting[0].extra[1] == 36 && vs->setting[0].extra == d->cfg->bytes + 125 &&
              vs->setting[0].extra_length == 734 && vs->setting[7].extra_length == 7);
}

/** Check what /sys reads of the camera on entry 0: both interfaces, bound
 * to the class driver. */
static void class_sys_rows(void)
{
    struct usb_sys_device *sys = (struct usb_sys_device *)malloc(sizeof(*sys));
    const struct usb_sys_interface *in = sys ? &sys->interface[1] : 0;

    CHECK("class: /sys reads both interfaces bound to uvcvideo",
          sys && usb_core_sys_device(0, sys) == 0 && sys->interfaces == 2 && in->number == 1 &&
              in->class_code == 14 && in->subclass == 2 && in->driver != 0 &&
              in->driver == sys->interface[0].driver && !in->hid);
    free(sys);
}

/**
 * The camera's function: its association of two interfaces given to the
 * class driver whole, every alternate setting of each with its endpoints
 * and its class-specific descriptors raw, the endpoint of setting zero
 * opened before the configuration is set, and /sys told of the device.
 */
static void class_function_rows(void)
{
    struct usb_device_state *d = camera();
    const struct usb_function_interface *vc, *vs;
    int k, numbered = 1;

    CHECK("class: the camera runs, its function attached once",
          d->state == ST_RUNNING && d->interface.kind == USB_KIND_CLASS && cam_attached == 1 &&
              cam_fn != 0 && sysfs_added == 2);
    if (!cam_fn) {
        return;
    }
    vc = &cam_fn->interface[0];
    vs = &cam_fn->interface[1];
    CHECK("class: the association is one function of two interfaces, of its class",
          cam_fn->interfaces == 2 && cam_fn->class_code == 14 && cam_fn->subclass == 3 &&
              cam_fn->config == 1 && vc->number == 0 && vs->number == 1 && d->cfg->length == 971);
    for (k = 0; k < vs->settings; k++) {
        numbered &= vs->setting[k].number == k && vs->setting[k].endpoints == (k ? 1 : 0);
    }
    CHECK("class: VideoStreaming keeps its eight settings, each with its endpoint",
          vc->settings == 1 && vs->settings == 8 && numbered && vc->current == 0 &&
              vs->current == 0);
    class_endpoint_rows(d);
    class_sys_rows();
    usb_core_reset();
    port_present = 0;
}

/** Step `d` alone for `ms` milliseconds. */
static void steps(struct usb_device_state *d, int ms)
{
    while (ms-- > 0) {
        core_ms++;
        step_device(d);
    }
}

/** The address of a device, which finds no memory for its slot: asked for
 * again each MEMORY_TRY_MS, the turn lent, and never given up. No other device
 * is reset meanwhile. */
static void memory_address_rows(void)
{
    struct usb_device_state *d, *other;
    uint32_t tries;

    usb_core_reset();
    ring_reset();
    d = stick_at(0, ST_RECOVERY, 1);
    enumerating[0] = 0;
    address_asked = 0;
    address_answer = -ENOMEM;
    tries = usb_core_memory_tries();
    step_device(d);
    CHECK("memory: a slot refused memory leaves the device waiting",
          d->state == ST_RECOVERY && address_asked == 1 && usb_core_memory_tries() == tries + 1);
    CHECK("memory: with the turn lent, since a disk may need it", enumerating[0] == -1);
    steps(d, MEMORY_TRY_MS - 1);
    CHECK("memory: it is not asked for again at once", address_asked == 1);
    steps(d, 1);
    CHECK("memory: but after a while", address_asked == 2 && d->state == ST_RECOVERY);
    address_answer = 0;
    steps(d, MEMORY_TRY_MS);
    CHECK("memory: and the device goes on once there is some",
          address_asked == 3 && d->state == ST_ADDRESS);

    usb_core_reset();
    d = stick_at(0, ST_RECOVERY, 1);
    enumerating[0] = 0;
    address_answer = -ENOMEM;
    step_device(d);
    steps(d, MEMORY_MS - 1);
    CHECK("memory: it waits for four seconds", d->state == ST_RECOVERY && !port_refused[0]);
    steps(d, 60000);
    CHECK("memory: and for as long as there is none, its port not refused",
          d->state == ST_RECOVERY && !port_refused[0]);
    tries = usb_core_memory_tries();
    steps(d, 10 * MEMORY_SLOW_MS);
    CHECK("memory: with fewer tries after that", usb_core_memory_tries() - tries == 10);
    other = stick_at(1, ST_SETTLING, 0);
    port_settled = 1;
    steps(other, 100);
    CHECK("memory: another device is not reset while it has no address",
          other->state == ST_SETTLING && enumerating[0] == -1);
    address_answer = 0;
    steps(d, MEMORY_SLOW_MS);
    steps(other, 100);
    CHECK("memory: it is addressed once there is some, with the turn its own",
          d->state == ST_ADDRESS && enumerating[0] == 0 && other->state == ST_SETTLING);
    d->state = ST_RUNNING;
    enumerating[0] = -1;
    steps(other, 1);
    CHECK("memory: and the other device is reset then",
          other->state == ST_RESETTING && enumerating[0] == 1);
    port_settled = 0;
    address_answer = -1;
}

/** The endpoints of a stick, which find no memory: the turn is another device's
 * meanwhile, and each is asked for until it is open. */
static void memory_endpoint_rows(void)
{
    struct usb_device_state *d;

    usb_core_reset();
    ring_reset();
    d = stick_at(0, ST_OPEN_IN, 1);
    d->interface.ep_number = 1;
    d->interface.ep_out_number = 2;
    enumerating[0] = 0;
    ring.open_ok = 1;
    ring.open_error = -ENOMEM;
    step_device(d);
    CHECK("memory: an endpoint refused memory lends the turn",
          d->state == ST_OPEN_IN && enumerating[0] == -1 && ring.open_asked == 1);
    enumerating[0] = 3;
    ring.open_error = 0;
    steps(d, 5 * MEMORY_TRY_MS);
    CHECK("memory: and is not asked for while another has it",
          ring.open_asked == 1 && enumerating[0] == 3 && d->state == ST_OPEN_IN);
    enumerating[0] = -1;
    steps(d, 1);
    CHECK("memory: but as soon as the turn is free",
          ring.open_asked == 2 && enumerating[0] == 0 && d->state == ST_OPEN_EP);
    ring.answer = 1;
    ring.open_error = -ENOMEM;
    steps(d, 1);
    CHECK("memory: a stick's second endpoint waits as the first",
          d->state == ST_OPEN_OUT && ring.open_asked == 3 && enumerating[0] == -1);
    ring.open_error = 0;
    steps(d, MEMORY_TRY_MS);
    CHECK("memory: and is opened", d->state == ST_OPEN_EP2 && ring.opened == (1u << 3 | 1u << 4));
}

/** A device that has appeared, whose record finds no frame: its port is tried
 * until there is one. */
static void memory_arrive_rows(void)
{
    uint8_t taken[FRAME_COUNT];

    usb_core_reset();
    ring_reset();
    k_memcpy(taken, frame_taken, sizeof(taken));
    k_memset(frame_taken, 1, sizeof(frame_taken));
    port_present = port_count = 1;
    pump(MEMORY_MS + 60000);
    CHECK("memory: a device that has appeared waits for its record",
          dev_at(0)->state == ST_FREE && !port_refused[0] && usb_core_waiting());
    k_memcpy(frame_taken, taken, sizeof(taken));
    pump(1);
    CHECK("memory: and has it once there is a frame", dev_at(0)->state == ST_SETTLING);
    port_present = port_count = 0;
    usb_core_reset();
}

/** The class driver of a camera, which finds no memory: it is offered the
 * function again, until it takes it. */
static void memory_class_rows(void)
{
    struct usb_device_state *d;

    cam_refusals = 3;
    d = camera();
    CHECK("memory: a driver without memory leaves the camera waiting",
          d->state == ST_RUNNING && !cam_attached && cam_refusals == 2 && usb_core_waiting());
    pump(2 * MEMORY_TRY_MS - 1);
    CHECK("memory: and is offered it again", cam_refusals == 0 && !cam_attached);
    pump(MEMORY_TRY_MS + 1);
    CHECK("memory: until it takes it", cam_attached == 1 && d->state == ST_RUNNING);

    cam_refusals = 1000000;
    d = camera();
    pump(MEMORY_MS + 60000);
    CHECK("memory: a driver waits for as long as there is none",
          d->state == ST_RUNNING && usb_core_waiting() && !port_refused[0]);
    cam_refusals = 0;
    pump(MEMORY_SLOW_MS);
    CHECK("memory: and the camera has its driver then", cam_attached == 1);
    usb_core_reset();
    port_present = 0;
}

/** Run the rows of a device that waits for memory. */
static void memory_rows(void)
{
    memory_address_rows();
    memory_endpoint_rows();
    memory_arrive_rows();
    memory_class_rows();
}

/**
 * SET_INTERFACE in Linux's order: the old setting's endpoints quiesced, the
 * new setting's endpoint exchanged in by one Configure Endpoint, and
 * SET_INTERFACE only then; the handles of the new endpoints given back. A
 * setting the controller has no bandwidth for is refused with the old one
 * kept.
 */
static void class_set_interface_rows(void)
{
    struct usb_device_state *d = camera();
    int handles[4] = {0, 0, 0, 0};
    int rc;

    if (!cam_fn) {
        CHECK("class: the camera runs", 0);
        return;
    }
    cm.logged = 0;
    rc = usb_core_set_interface_wait(cam_fn, 1, 7, handles);
    CHECK("class: SET_INTERFACE to setting 7 succeeds with the endpoint's handle",
          rc == 0 && handles[0] == USB_ENDPOINT_HANDLE(1, USB_DIR_IN) &&
              cam_fn->interface[1].current == 7);
    CHECK("class: the controller takes the endpoint before the device is told",
          cm.reconfigs == 1 && cm.drops == 0 && cm.adds == 1 && cm.add[0].mult == 2 &&
              log_has(cm.log, "CI") && !log_has(cm.log, "IC"));
    CHECK("class: SET_INTERFACE names the setting and the interface",
          cm.class_setup[0] == 0x01 && cm.class_setup[1] == 11 && cm.class_setup[2] == 7 &&
              cm.class_setup[4] == 1 && cm.class_setup[6] == 0);
    CHECK("class: a setting or an interface the function lacks is refused",
          usb_core_set_interface_wait(cam_fn, 1, 8, handles) == -EINVAL &&
              usb_core_set_interface_wait(cam_fn, 2, 0, handles) == -EINVAL);
    cm.reconfig_refuse = 1;
    cm.reconfig_code = USB_NO_BANDWIDTH;
    CHECK("class: a setting the controller has no bandwidth for is refused as -ENOSPC",
          usb_core_set_interface_wait(cam_fn, 1, 6, handles) == -ENOSPC &&
              cam_fn->interface[1].current == 7 && d->state == ST_RUNNING);
    usb_core_reset();
    port_present = 0;
}

/**
 * A refused SET_INTERFACE with transfers queued at the start: they come
 * back failed, in order, before the call returns; the old endpoint is
 * exchanged back in, and the interface stays on its old setting.
 */
static void class_rollback_rows(void)
{
    struct usb_device_state *d;
    int handles[4];
    int rc;

    d = camera_streaming(handles);
    if (!d) {
        return;
    }
    CHECK("class: two transfers are queued on the streaming endpoint",
          iso_queue(0, handles[0]) == 0 && iso_queue(1, handles[0]) == 0 && cm.outs == 2);
    cm.refuse_set_interface = 1;
    cm.logged = 0;
    cam_completions = cam_failed = 0;
    rc = usb_core_set_interface_wait(cam_fn, 1, 5, handles);
    CHECK("class: the device's refusal of SET_INTERFACE is given back as -EPIPE",
          rc == -EPIPE && cam_fn->interface[1].current == 7 && d->state == ST_RUNNING);
    CHECK("class: the queued transfers came back failed, in order, each packet too",
          cam_completions == 2 && cam_failed == 2 && cam_order[0] == 1 && cam_order[1] == 2 &&
              iso_packets[1][1].status == USB_XFER_FAILED && iso_packets[1][1].actual == 0);
    CHECK("class: stopped, reported, exchanged, refused, and exchanged back",
          log_has(cm.log, "sFFCIC") && cm.reconfigs == 3);
    CHECK("class: the last exchange puts the old setting's endpoint back",
          cm.drops == 1 && cm.drop[0] == USB_ENDPOINT_HANDLE(1, USB_DIR_IN) && cm.adds == 1 &&
              cm.add[0].max_packet == 1024 && cm.add[0].mult == 2);
    usb_core_reset();
    port_present = 0;
}

/** After a rollback the old setting streams again: a transfer queued on
 * its handle is taken and its completion reaches the driver. */
static void class_stream_again_rows(void)
{
    int handles[4];

    if (!camera_streaming(handles)) {
        return;
    }
    cm.refuse_set_interface = 1;
    (void)iso_queue(0, handles[0]);
    CHECK("class: a refused change rolls back",
          usb_core_set_interface_wait(cam_fn, 1, 4, handles) == -EPIPE);
    cam_completions = cam_failed = 0;
    CHECK("class: the old handle takes a transfer again",
          iso_queue(2, USB_ENDPOINT_HANDLE(1, USB_DIR_IN)) == 0 &&
              cm_complete(USB_ENDPOINT_HANDLE(1, USB_DIR_IN)));
    pump(2);
    CHECK("class: and its completion reaches the driver whole",
          cam_completions == 1 && cam_failed == 0 && cam_last.status == USB_XFER_OK &&
              cam_last.iso == &iso_t[2] && iso_packets[2][1].actual == 1024);
    usb_core_reset();
    port_present = 0;
}

/** Setting 0 has no endpoint; back on setting 7, the endpoint has the
 * same address, and so the same handle, and streams. */
static void class_same_address_rows(void)
{
    int handles[4] = {0, 0, 0, 0};
    int first;

    if (!camera_streaming(handles)) {
        return;
    }
    first = handles[0];
    CHECK("class: setting 0 drops the endpoint and takes none",
          usb_core_set_interface_wait(cam_fn, 1, 0, handles) == 0 && cm.drops == 1 &&
              cm.adds == 0 && cam_fn->interface[1].current == 0 && iso_queue(0, first) == -EINVAL);
    handles[0] = 0;
    CHECK("class: setting 7 again gives the same handle",
          usb_core_set_interface_wait(cam_fn, 1, 7, handles) == 0 && handles[0] == first &&
              cm.drops == 0 && cm.adds == 1);
    CHECK("class: which streams", iso_queue(1, first) == 0 && cm_complete(first));
    cam_completions = 0;
    pump(2);
    CHECK("class: its completion reaches the driver",
          cam_completions == 1 && cam_last.status == USB_XFER_OK);
    usb_core_reset();
    port_present = 0;
}

/**
 * A removal while the camera streams and a control request waits: the
 * request ends with -ENODEV, `gone` comes first, each endpoint is stopped,
 * endpoint zero last since the request was on it, the transfers come back
 * failed, `detach` comes once after the last of them, and the slot is
 * given back.
 */
static void class_removal_rows(void)
{
    struct usb_device_state *d;
    uint8_t setup[8] = {0xA1, 0x81, 0, 2, 0, 1, 26, 0}; /* a UVC GET_CUR of 26 bytes */
    uint8_t answer[26];
    struct usb_cfg *cfg;
    int handles[4];
    int rc;

    d = camera_streaming(handles);
    if (!d) {
        return;
    }
    cfg = d->cfg;
    (void)iso_queue(0, handles[0]);
    (void)iso_queue(1, handles[0]);
    CHECK("class: a control request is answered",
          usb_core_control_wait(cam_fn, setup, answer, 26) == 26 && answer[1] == 0xA1);
    cm.control_hold = 1;
    cm.logged = 0;
    cam_completions = cam_failed = 0;
    sleep_hook = unplug_hook;
    sleep_hook_at = 3;
    rc = usb_core_control_wait(cam_fn, setup, answer, 26);
    sleep_hook = 0;
    CHECK("class: the request waiting at the removal ends with -ENODEV",
          rc == -ENODEV && cam_gone == 1 && cam_detached == 0 && d->state == ST_CLOSING &&
              sysfs_removed == 1);
    CHECK("class: later calls are refused with -ENODEV",
          usb_core_control_wait(cam_fn, setup, answer, 26) == -ENODEV &&
              iso_queue(2, handles[0]) == -ENODEV &&
              usb_core_set_interface_wait(cam_fn, 1, 0, handles) == -ENODEV);
    pump(2000);
    CHECK("class: the streaming transfers come back failed",
          cam_completions == 2 && cam_failed == 2 && cam_order[0] == 1 && cam_order[1] == 2);
    CHECK("class: gone, each endpoint stopped, endpoint zero last, the failures, detach once "
          "the last is reported, then the slot",
          log_has(cm.log, "cGsqqqFFDx") && ring.closed_device == 1 && cam_detached == 1 &&
              d->state == ST_FREE);
    pump(1);
    CHECK("class: and the function's storage is freed", !cfg_kept(cfg));
    usb_core_reset();
    port_present = 0;
}

/**
 * A removal whose Stop Endpoint the controller fails: the slot is disabled
 * at once, and the function's storage stays until Disable Slot succeeds,
 * with `detach` after it; when Disable Slot fails or is never answered,
 * the storage stays and `detach` never comes.
 */
static void class_stop_fails_rows(void)
{
    struct usb_device_state *d;
    struct usb_cfg *cfg;
    int handles[4];
    int mode;

    for (mode = 0; mode < 3; mode++) {
        d = camera_streaming(handles);
        if (!d) {
            return;
        }
        cfg = d->cfg;
        (void)iso_queue(0, handles[0]);
        cm.fail_stop = 1;
        cm.disable = 2;
        cm.logged = 0;
        cam_completions = cam_failed = 0;
        device_gone(0);
        pump(50);
        CHECK("class: a failed stop goes on to Disable Slot, the function still attached",
              log_has(cm.log, "Gsx") && cam_detached == 0 && cam_completions == 0 && d->cfg == cfg);
        cm.disable = mode;
        pump(6000);
        if (mode == 0) {
            CHECK("class: once Disable Slot succeeds, the transfer comes back failed and "
                  "detach follows",
                  d->state == ST_FREE && cam_failed == 1 && cam_detached == 1 &&
                      log_has(cm.log, "xFD"));
            pump(1);
            CHECK("class: and the storage is freed", !cfg_kept(cfg));
        } else {
            CHECK(mode == 1 ? "class: when Disable Slot fails, the entry is a tombstone and "
                              "the function is not detached"
                            : "class: when Disable Slot is never answered, the entry is a "
                              "tombstone and the function is not detached",
                  d->state == ST_TOMBSTONE && cam_detached == 0 && cam_completions == 0 &&
                      d->cfg == cfg);
            usb_core_reset();
            pump(1);
            CHECK("class: and its storage is held after its record lets it go", cfg_kept(cfg));
        }
        usb_core_reset();
    }
    port_present = 0;
}

/** A configuration longer than USB_DESC_MAX is asked for whole, into a
 * buffer of its own, and the record keeps its frame. The camera's
 * configuration value is carried out of that buffer. */
static void class_long_config_rows(void)
{
    struct usb_device_state *d;

    usb_core_reset();
    ring_reset();
    d = dev_take(0);
    d->state = ST_CONFIG9;
    d->slot = 1;
    d->hc = the_ctrl;
    d->owner = -1;
    d->ops = &root_ops;
    k_memcpy(d->buffer, camera_config, 9);
    d->buffer[2] = 0xA0; /* wTotalLength 4000 */
    d->buffer[3] = 0x0F;
    d->buffer[5] = 2;
    d->deadline = core_ms + STEP_MS;
    enumerating[0] = 0;
    d->control.residual = 0;
    control_done(d, USB_XFER_OK);
    step_device(d);
    CHECK("class: a configuration of 4000 bytes is asked for whole, into a buffer of its own",
          d->state == ST_CONFIGALL && d->config_long != 0 && d->config_length == 4000 &&
              ring.length == 4000 && ring.setup[6] == 0xA0 && ring.setup[7] == 0x0F &&
              sizeof(*d) <= 4096);
    if (d->state == ST_CONFIGALL && d->config_long && d->config_length == 4000) {
        k_memcpy(d->config_long, camera_config, sizeof(camera_config));
        k_memcpy(d->config_long, d->buffer, 9);
        d->control.residual = d->config_length - (uint32_t)sizeof(camera_config);
        control_done(d, USB_XFER_SHORT);
        step_device(d);
        CHECK("class: the configuration value survives the long buffer's release",
              d->interface.kind == USB_KIND_CLASS && d->interface.config_value == 2 &&
                  !d->config_long);
    }
    usb_core_reset();
}

/* The camera's rows, each of which a selector runs alone. */
static const struct {
    const char *selector;
    void (*rows)(void);
} class_rows[] = {{"--class-function", class_function_rows},
                  {"--class-set-interface", class_set_interface_rows},
                  {"--class-rollback", class_rollback_rows},
                  {"--class-stream-again", class_stream_again_rows},
                  {"--class-same-address", class_same_address_rows},
                  {"--class-removal", class_removal_rows},
                  {"--class-stop-fails", class_stop_fails_rows},
                  {"--class-long-config", class_long_config_rows}};

/** Print the result and return the exit status: 1 when a row failed. */
static int result(void)
{
    if (fails == 0) {
        printf("usb_hosttest: OK\n");
        return 0;
    }
    printf("usb_hosttest: %d failures\n", fails);
    return 1;
}

/** Run the camera's rows `selector` names, alone, and return the exit
 * status; 2 for a selector of none. */
static int run_selected(const char *selector)
{
    unsigned k;

    for (k = 0; k < sizeof(class_rows) / sizeof(class_rows[0]); k++) {
        if (__builtin_strcmp(selector, class_rows[k].selector) == 0) {
            class_rows[k].rows();
            return result();
        }
    }
    printf("usb_hosttest: %s: no such rows\n", selector);
    return 2;
}

/**
 * Run the rows, or with a selector the camera's rows it names alone, and
 * print the result; return 1 when a row failed.
 *
 * The walk is given a boot keyboard's configuration, then copies with a
 * few bytes changed: interfaces and endpoints of kinds the core does not drive,
 * and lengths no device would send, which a walk that trusted them would
 * read past or never finish. The last descriptor cut short is read past
 * only by a walk that trusts its length, which the sanitizer reports.
 */
int main(int argc, char **argv)
{
    struct usb_interface_info info;
    unsigned char broken[sizeof(keyboard_config)];
    unsigned i, k;

    if (argc > 1) {
        return run_selected(argv[1]);
    }
    quiesce_rows();
    clear_rows();
    known_rows();
    slot_timeout_rows();
    leds_rows();
    long_report_rows();
    interface_rows();
    hid_interface_rows();
    multi_walk_rows();
    multi_two_rows();
    multi_three_rows();
    multi_gone_rows();
    multi_boot_rows();
    multi_full_rows();
    feature_setup_rows();
    memory_rows();

    /* A configuration as a device sends it. */
    walk(keyboard_config, (int)sizeof(keyboard_config), &info);
    CHECK("a boot keyboard's interface is found", info.found == 1);
    CHECK("with its configuration's value", info.config_value == 1);
    CHECK("its interface number", info.number == 0);
    CHECK("its class, subclass and protocol",
          info.class_code == 3 && info.subclass == 1 && info.protocol == 1);
    CHECK("its endpoint", info.ep_number == 1);
    CHECK("that endpoint's packet size", info.ep_max_packet == 8);
    CHECK("and the interval it asked for", info.ep_interval == 10);

    /* A descriptor after the interface is skipped by its length alone. */
    for (i = 0; i < sizeof(broken); i++) {
        broken[i] = keyboard_config[i];
    }
    broken[19] = 0x22; /* the HID descriptor, given a type with no case */
    walk(broken, (int)sizeof(broken), &info);
    CHECK("a descriptor this kernel does not know is stepped over by its length",
          info.found == 1 && info.report_length == 0);

    for (i = 0; i < sizeof(broken); i++) {
        broken[i] = keyboard_config[i];
    }
    broken[12] = 1; /* an alternate setting, which this kernel never selects */
    walk(broken, (int)sizeof(broken), &info);
    CHECK("an interface on an alternate setting is not taken", info.found == 0);

    for (i = 0; i < sizeof(broken); i++) {
        broken[i] = keyboard_config[i];
    }
    broken[5] = 0; /* a configuration numbered zero, which selects none */
    walk(broken, (int)sizeof(broken), &info);
    CHECK("a configuration numbered zero is not taken", info.found == 0);

    for (i = 0; i < sizeof(broken); i++) {
        broken[i] = keyboard_config[i];
    }
    broken[29] = 0x80; /* endpoint zero, which is the control endpoint */
    walk(broken, (int)sizeof(broken), &info);
    CHECK("the control endpoint is not taken as a reporting one", info.found == 0);

    /* A device that is not one this kernel drives. */
    for (i = 0; i < sizeof(broken); i++) {
        broken[i] = keyboard_config[i];
    }
    broken[14] = 8; /* a mass-storage interface */
    walk(broken, (int)sizeof(broken), &info);
    CHECK("an interface of another class is not taken", info.found == 0);

    for (i = 0; i < sizeof(broken); i++) {
        broken[i] = keyboard_config[i];
    }
    broken[29] = 0x01; /* the endpoint is out, not in */
    walk(broken, (int)sizeof(broken), &info);
    CHECK("an endpoint that reports nothing is not taken", info.found == 0);

    for (i = 0; i < sizeof(broken); i++) {
        broken[i] = keyboard_config[i];
    }
    broken[30] = 2; /* bulk, not interrupt */
    walk(broken, (int)sizeof(broken), &info);
    CHECK("an endpoint of the wrong kind is not taken", info.found == 0);

    /* Descriptors no device would send. */
    for (i = 0; i < sizeof(broken); i++) {
        broken[i] = keyboard_config[i];
    }
    broken[9] = 0; /* an interface descriptor of length zero */
    walk(broken, (int)sizeof(broken), &info);
    CHECK("a descriptor of length zero ends the walk", info.found == 0);

    for (i = 0; i < sizeof(broken); i++) {
        broken[i] = keyboard_config[i];
    }
    broken[9] = 200; /* an interface descriptor longer than what arrived */
    walk(broken, (int)sizeof(broken), &info);
    CHECK("a descriptor longer than the buffer ends the walk", info.found == 0);

    for (i = 0; i < sizeof(broken); i++) {
        broken[i] = keyboard_config[i];
    }
    broken[0] = 1; /* a descriptor shorter than its own header */
    walk(broken, (int)sizeof(broken), &info);
    CHECK("a descriptor shorter than its header ends the walk", info.found == 0);

    walk(keyboard_config, 20, &info);
    CHECK("a configuration cut short is walked only as far as it goes", info.found == 0);

    /* The last descriptor cut short: it says seven bytes and three arrived. */
    walk(keyboard_config, (int)sizeof(keyboard_config) - 4, &info);
    CHECK("a descriptor cut off at the end is not read", info.found == 0);

    walk(keyboard_config, 4, &info);
    CHECK("one shorter than a configuration descriptor is refused", info.found == 0);

    walk(keyboard_config, 0, &info);
    CHECK("and an empty one is refused", info.found == 0);

    usb_parse_config(0, 9, &info, 1);
    CHECK("as is nothing at all", info.found == 0);

    /* The device table. */
    usb_core_reset();
    CHECK("nothing is configured to begin with", usb_core_count() == 0);
    CHECK("and nothing is part way through", usb_core_busy() == 0);

    for (k = 0; k < sizeof(class_rows) / sizeof(class_rows[0]); k++) {
        class_rows[k].rows();
    }
    CHECK("each call of a class driver is made with the core's lock let go",
          calls_made > 0 && calls_wrong == 0);
    return result();
}
