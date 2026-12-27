/*
 * xhci.c: the xHCI host controller driver: bring-up, registers, rings,
 * contexts, commands, transfers and events.
 *
 * One xHCI controller handles every device speed, so a low-speed keyboard on
 * a root port needs no companion controller and no split transactions. This
 * kernel has no EHCI driver: a companion EHCI is taken from the firmware and
 * halted, and on an Intel chipset its pins are routed here. Descriptors,
 * classes and what a keyboard is belong to `core.c` and the class drivers
 * above it, which touch no register.
 *
 * Bring-up is the only part that waits, and it runs once at boot. Everything
 * after it is queued and polled, since the one thread that drains the events
 * steps every device, and a wait for one would stop the others.
 */

#include "xhci.h"

#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/spinlock.h"
#include "../mm/kheap.h"
#include "../mm/paging.h"
#include "../pci.h"
#include "../udelay.h"
#include "usb.h"

/*
 * Capability registers, at the start of the aperture. The first word gives the
 * length of this register set in its low byte, which is where the operational
 * registers begin, and the interface version in its high half.
 */
#define XHCI_CAPLENGTH  0x00
#define XHCI_HCSPARAMS1 0x04
#define XHCI_HCSPARAMS2 0x08
#define XHCI_HCCPARAMS1 0x10
#define XHCI_DBOFF      0x14
#define XHCI_RTSOFF     0x18

/* Operational registers, at `CAPLENGTH` from the start of the aperture. */
#define XHCI_USBCMD   0x00
#define XHCI_USBSTS   0x04
#define XHCI_PAGESIZE 0x08
#define XHCI_CONFIG   0x38
#define XHCI_PORTSC   0x400 /* the first port; each port is 16 bytes */

#define USBCMD_RS    0x00000001u
#define USBCMD_HCRST 0x00000002u
#define USBCMD_INTE  0x00000004u

#define USBSTS_HCH  0x00000001u
#define USBSTS_EINT 0x00000008u /* an event interrupt; written as one to clear it */
#define USBSTS_CNR  0x00000800u

/*
 * Extended capabilities, a linked list in the aperture whose head
 * `HCCPARAMS1` gives. Each entry's low byte is its identifier and its second
 * byte is the offset to the next one, in dwords, with zero ending the list.
 */
#define XECP_ID_LEGACY 1

/* The legacy support capability: who owns the controller, and the interrupts
 * the firmware was using to keep that ownership useful. */
#define LEGSUP_BIOS_OWNED     0x00010000u
#define LEGSUP_OS_OWNED       0x01000000u
#define LEGCTLSTS             0x04
/* Every system-management interrupt enable in the control register, and the
 * three write-one-to-clear status bits above them. Ownership is taken by
 * clearing the first group and clearing the second, which is what stops the
 * firmware being called back into a controller it no longer owns. */
#define LEGCTLSTS_SMI_ENABLES 0x0000E1FEu
#define LEGCTLSTS_SMI_EVENTS  0xE0000000u

/* How long each wait may take, in microseconds and in polls of that length.
 * The firmware handoff gets a second, which is what other operating systems
 * give it; the halt gets the sixteen milliseconds the specification allows a
 * controller to take; the reset gets a second. */
#define XHCI_POLL_US       1000u
#define XHCI_HANDOFF_POLLS 1000u
#define XHCI_HALT_POLLS    16u
#define XHCI_RESET_POLLS   1000u

/*
 * The pause an Intel controller needs after its reset is asserted, before any
 * register of it may be read again. It is not in the specification; it is in
 * every driver that runs on this hardware, and a driver without it reads
 * rubbish out of a controller that has not finished starting.
 */
#define XHCI_RESET_PAUSE_US 1000u

/*
 * How much of the aperture is mapped. Real controllers publish 64 KiB, and
 * the register sets this driver reaches (the ports at the end of the
 * operational set, the runtime registers, the doorbells) all lie inside it.
 * `xhci_read_caps` rejects a controller that says otherwise rather than
 * writing past the window.
 */
#define XHCI_MAP_SIZE 0x10000u

/* The PCI power-management capability, whose control register holds the power
 * state in its low two bits. A controller left in D3 by the firmware answers
 * its configuration space and not its registers. */
#define PCI_CAP_ID_PM  0x01
#define PCI_PM_CONTROL 0x04

#define XHCI_PCI_PROGIF 0x30

/*
 * Intel routes each USB2 pin to either this controller or the companion EHCI,
 * and each SuperSpeed pin to either the SuperSpeed side of a port or nothing.
 * The two mask registers say which pins may be moved; the two others say where
 * each movable pin currently goes. 8 Series PCH datasheet, xHCI configuration
 * registers.
 */
#define PCI_VENDOR_INTEL 0x8086
#define INTEL_XUSB2PR    0xD0
#define INTEL_XUSB2PRM   0xD4
#define INTEL_USB3PSSEN  0xD8
#define INTEL_USB3PRM    0xDC
/*
 * How many root ports a controller may have. The specification's field is a
 * byte, so this is its whole range; the state below is sized from what the
 * controller says it has, not from a number compiled in.
 */
#define XHCI_MAX_PORTS   255

/* A transfer request block is four words. */
#define TRB_WORDS 4

/* Endpoint numbers run to 15 in each direction, so a device context has 31
 * endpoint contexts and its index runs to 31; the tables below are indexed by
 * it, whatever endpoint numbers a device chose. */
#define XHCI_MAX_DCI      32
/* An endpoint's ring is one page: 4096 bytes of sixteen-byte blocks. */
#define XHCI_EP_RING_TRBS 256

/* Completions waiting to be reported. A transfer's end is found by the drain
 * of the event ring, so what it ended as is kept until `xhci_poll` takes it.
 * One event, or a stop, may end every isochronous transfer of an endpoint at
 * once; what does not fit waits in the records of its transfers
 * (`completion_post`). */
#define XHCI_COMPLETIONS   32
/* The pages of an isochronous endpoint's ring, linked in a loop: room for
 * every block its USB_ISO_IN_FLIGHT records hold, 8 of XHCI_TD_TRBS, so a
 * submission waits on a record and never on the ring. Any other ring is one
 * page. */
#define XHCI_ISO_RING_SEGS 5

/* The endpoints a transfer record is kept for: all of them. */
#define XHCI_TD_DCI     XHCI_MAX_DCI
/* The first address a controller whose AC64 is clear cannot reach. */
#define XHCI_FOUR_GIB   0x100000000ULL
/* The blocks a record holds: a 512 KiB buffer that starts within a page is
 * 129 pieces; a control transfer adds its setup and status stages to its
 * pieces, so it may have XHCI_TD_TRBS - 2 of them. */
#define XHCI_TD_TRBS    130
/* The records per endpoint: a stick has a data transfer and a command
 * wrapper outstanding on one endpoint at most, and its driver lets a record
 * go at its command's end. */
#define XHCI_TD_RECORDS 2

/* The pages a transfer's pieces above 4 GiB move through on a controller
 * that takes only 32-bit addresses, one for each piece, taken from the DMA
 * pool when a piece first needs it and kept with the record: an OUT piece is
 * copied in when the transfer is given, and an IN piece, whose `to` is where
 * its bytes go back, or `frame` the page frame they go to when the transfer
 * names frames (`xhci_submit_frames`), both 0 for a piece the controller
 * reached directly, is copied back before the transfer's completion is posted.
 * `pieces` is the pieces of the transfer last given. */
struct xhci_bounce {
    uint8_t *page[XHCI_TD_TRBS];
    uint8_t *to[XHCI_TD_TRBS];
    uintptr_t frame[XHCI_TD_TRBS];
    uint32_t len[XHCI_TD_TRBS];
    uint32_t pieces;
};

/*
 * One transfer the controller was given: which ring entries it occupies,
 * what each moves, and what the events said about it so far. The record
 * outlives the transfer: it is `retired` once the controller moves no more of
 * its bytes, which an event for its last block says, or a short packet, a
 * stop, a reset with a dequeue, or a completed Disable Slot; and a retired
 * record is free for a new submission unless its caller holds it, which a
 * caller that checks its transfers after their events does until it lets the
 * record go.
 */
struct xhci_td {
    int used;
    int retired;
    int held;      /* the caller checks it until it lets it go */
    int delivered; /* one completion per transfer */
    int control;   /* setup, data and status blocks; the data blocks from `idx[1]` */
    int outcome;   /* the first outcome an event gave, a USB_XFER_ value, or -1 */
    int code;
    uint32_t generation;
    uint32_t total;             /* bytes to move, the data stage's for a control transfer */
    uint32_t moved;             /* bytes the events accounted for */
    uint32_t count;             /* blocks, Links not counted */
    uint32_t idx[XHCI_TD_TRBS]; /* each block's ring index */
    uint32_t len[XHCI_TD_TRBS]; /* each block's bytes */
    struct xhci_bounce *bounce; /* NULL until a piece first needs a page */
    /* An isochronous transfer's own structure, NULL for any other. Its
     * blocks are its packets' pieces, `pkt` saying whose; `done` has a bit
     * for each packet whose outcome is in, and `order` is the endpoint's
     * count of submissions when it was given, which orders the records on
     * the ring. */
    const struct usb_iso_transfer *iso;
    uint8_t pkt[XHCI_TD_TRBS];
    uint32_t done;
    uint32_t order;
    /* A completion that found the queue full waits as its record, on the list
     * from the controller's `late_head`, until `xhci_poll` takes it: `late` is
     * set meanwhile, and the record is given no other transfer. `device` and
     * `dci` say whose it is. */
    struct xhci_td *late_next;
    int late;
    int device;
    uint32_t dci;
};

/* The pages of an isochronous endpoint's ring after its first, which is the
 * slot's `ring`; entry 0 is not used. */
struct xhci_ring_more {
    uint32_t *seg[XHCI_ISO_RING_SEGS];
    uintptr_t phys[XHCI_ISO_RING_SEGS];
};

/* What an endpoint is given apart from its context: its ring and its
 * transfer records, held here while they are not the slot's, between a
 * reconfiguration's command and its answer. */
struct xhci_ep_res {
    uint32_t *ring;
    uintptr_t ring_phys;
    struct xhci_ring_more *more;
    uint32_t segs;
    struct xhci_td *td;
    uint32_t tds;
};

/* An endpoint's parameters that the driver keeps beside its context. */
struct xhci_ep_kind {
    uint32_t max_packet;
    uint8_t iso;
    uint8_t interval; /* the context's Interval: 2^n units of 125 us */
    uint8_t burst;    /* the context's Max Burst Size */
};

struct xhci_slot {
    int used;
    int port;  /* the root port it is under, numbered from zero */
    int speed; /* as the port reported it */
    struct usb_location where;
    /* What the device is when it is a hub: its port count, and for a
     * high-speed hub its translators, which go in its own slot context. */
    int hub_ports;
    int hub_multi_tt;
    int hub_think_time;
    /* The device context the controller reads for this slot, and a ring per
     * endpoint opened on it. Each is one page, taken when the slot or the
     * endpoint is first opened and given back when the slot is disabled, and
     * each is read by the controller at the physical address recorded beside
     * it. */
    uint8_t *ctx;
    uintptr_t ctx_phys;
    uint32_t *ring[XHCI_MAX_DCI];
    uintptr_t ring_phys[XHCI_MAX_DCI];
    uint32_t enqueue[XHCI_MAX_DCI];
    uint32_t cycle[XHCI_MAX_DCI];
    uint8_t open[XHCI_MAX_DCI];
    /* The transfer records of each endpoint, `tds` of them, allocated on
     * first use. */
    struct xhci_td *td[XHCI_TD_DCI];
    /* Each endpoint's packet size, for the TD size field of its blocks. */
    uint32_t max_packet[XHCI_MAX_DCI];
    uint8_t ep_state[XHCI_MAX_DCI];  /* XHCI_EP_RUNNING, _HALTED, _STOPPED or _ERROR */
    uint8_t quiescing[XHCI_MAX_DCI]; /* the core is stopping it: nothing is submitted */
    uint32_t dropped_events;         /* transfer events that matched no transfer */
    /* A ring of more than one page, and its page count, 0 for one; the
     * records of each endpoint, 0 for XHCI_TD_RECORDS. */
    struct xhci_ring_more *more[XHCI_MAX_DCI];
    uint8_t segs[XHCI_MAX_DCI];
    uint8_t tds[XHCI_TD_DCI];
    /* What an isochronous endpoint needs to build its blocks, and `skip`,
     * set by a Missed Service Error event: the transfers it skipped are
     * found by the next event (`iso_event`). */
    struct xhci_ep_kind kind[XHCI_MAX_DCI];
    uint8_t skip[XHCI_MAX_DCI];
    uint32_t order[XHCI_MAX_DCI];
    /* The blocks of the bulk or interrupt transfer a short packet retired
     * last that the controller may still walk, moving nothing: the ring index
     * of the block the packet ended in, plus one, 0 for none, and that of the
     * transfer's last block, whose event may still come (`tail_begin`). */
    uint16_t tail[XHCI_MAX_DCI];
    uint16_t tail_last[XHCI_MAX_DCI];
};

/*
 * One controller. Every register window, ring, context and piece of port and
 * command state belongs to the controller it describes, so two controllers on
 * one machine run beside each other: each has its own aperture, its own
 * interrupt, its own rings and its own completions, and nothing one of them
 * does reaches the other.
 *
 * The command ring, event ring, segment table and input context are embedded
 * in this static record, in the image below 4 GiB, and the controller is
 * given `virt_to_phys` of each, both halves. The context base array,
 * scratchpads, device contexts and endpoint rings are pages from the heap,
 * anywhere in memory, or from the DMA pool, below 4 GiB, for a controller
 * that takes only 32-bit addresses (`dma_page`); their physical addresses
 * are recorded separately from their virtual ones.
 */
struct xhci_ctrl {
    int used;
    int number; /* its place in the table, and the name it is logged by */

    /* The controller's lock, taken with interrupts off by every call of
     * xhci.h after bring-up, around everything the event ring's drain
     * reads or writes: the rings, the command, the slots, their transfer
     * records and endpoint states, the ports' state and the completions.
     * The interrupt, the timer's look, the USB thread's passes and a class
     * driver's submit meet on it from different processors, and it keeps
     * them apart, as Linux's `xhci->lock` does. Nothing is called with it held
     * that takes a lock of the core's. */
    struct spinlock lock;
    /* An interrupt was acknowledged and no drain has run since
     * (`xhci_interrupt_note`): the next drain writes the dequeue pointer
     * back with the busy bit whatever it takes, as the interrupt's own
     * drain does. */
    int drain_wanted;

    /* Where the legacy-support capability is, and what it held before this
     * kernel touched it. Taking a controller from the firmware and then
     * failing would otherwise leave the firmware's interrupts off and its
     * claim gone, with no driver: on a machine whose firmware is emulating a
     * PS/2 keyboard out of a USB one, that is the keyboard. */
    uint32_t legacy_offset;
    uint32_t legacy_saved_sup;
    uint32_t legacy_saved_ctl;
    int legacy_taken;

    uintptr_t base;
    struct xhci_caps caps;
    const char *err;
    /* Whether the pages the controller reads may lie above 4 GiB: AC64,
     * unless the boot line's `rach2.dma32` says to treat it as clear. */
    int dma64;

    /* Where the controller is on the bus, kept from the walk that found it:
     * the MSI capability is programmed through configuration space, long
     * after. */
    pci_device_t pci;

    /* Whether this controller sends its interrupts as messages, and whether
     * it raises them on its PCI line instead. */
    int msi_on;
    int line_on;

    const struct xhci_io *io;

    /* The scratchpad pages this controller requires, and the page holding
     * the array of their physical addresses. Both are read by the
     * controller, so each page's physical address is kept beside the
     * address this kernel reaches it by. */
    uint64_t *scratchpad_array;
    uintptr_t scratchpad_array_phys;
    /* The addresses this kernel reaches those pages by, beside the physical
     * ones the array holds for the controller: a page whose only record was
     * its physical address could never be given back. */
    void **scratchpad_page;
    uint32_t scratchpads;

    /* The rings, the context base array and the event ring segment table. */
    uint32_t cmd_ring[XHCI_RING_TRBS * TRB_WORDS] __attribute__((aligned(64)));
    uint32_t event_ring[XHCI_RING_TRBS * TRB_WORDS] __attribute__((aligned(64)));
    /* The context base array, one page: the controller reads it by its
     * physical address, and a page holds 512 entries, more than the 255
     * slots the standard's field can name. */
    uint64_t *dcbaa;
    uintptr_t dcbaa_phys;
    uint32_t nslots; /* the slots this controller was told to enable */
    uint32_t erst[4] __attribute__((aligned(64)));

    uint32_t cmd_enqueue; /* the block this driver writes next */
    uint32_t cmd_cycle;   /* the cycle value it writes */
    uint32_t event_index; /* the block it reads next */
    uint32_t event_cycle; /* the cycle value it expects there */

    /* Whether the controller is running: set at the end of `xhci_start` and
     * cleared by `xhci_stop`. While it is clear nothing is read from the
     * event ring and no interrupt is enabled. */
    int running;

    /* The command in flight, if any, and what it ended as. `command_trb` is
     * the physical address of its block, which its completion event gives.
     * `command_aborting` is set from an abort until the next command is
     * issued, and `command_stop_seen` once the abort's Command Ring Stopped
     * event has arrived. */
    int command_running;
    int command_finished;
    int command_aborting;
    int command_stop_seen;
    struct usb_command_result command_result;
    uint32_t command_deadline;
    uint64_t command_trb;
    uint32_t command_type;

    /* This driver's own clock, in milliseconds, and the per-port state that
     * is counted against it. */
    uint32_t now_ms;
    /* How often something moved after which a caller may wait by the clock
     * (`xhci_activity`). */
    uint32_t activity;
    /* One entry per root port the controller says it has, taken at
     * bring-up. */
    uint32_t *port_deadline;
    uint32_t *port_connect_at;
    uint8_t *port_connected;
    /* How many connection changes the scan has seen, one that ended before the
     * scan among them, which only the port's change bit shows. */
    uint32_t *port_connects;
    /* 1 from `xhci_port_reset_begin` until `xhci_port_reset_done` answers or
     * the scan sees the port disconnected, which ends the core's reset; the
     * scan clears the reset's change bit only on a port where this is 0. */
    uint8_t *port_resetting;
    /* When the ports are read again (`port_scan`): a port change event has
     * come since the last scan, a connect is inside its debounce, or the
     * clock has reached `port_scan_at`. */
    int port_change;
    int port_settling;
    uint32_t port_scan_at;

    struct usb_completion completions[XHCI_COMPLETIONS];
    uint32_t completion_head;
    uint32_t completion_tail;
    /* The completions that found the queue full, oldest first, all newer
     * than any in the queue; and those lost for want of memory. */
    struct xhci_td *late_head;
    struct xhci_td *late_tail;

    /* Whether the controller takes a Frame ID for an isochronous TD
     * (HCCPARAMS1.CFC); one that does not starts each as soon as it can. */
    int cfc;

    /* The Configure Endpoint of `xhci_endpoints_reconfigure` in flight: the
     * endpoints it drops and adds, as masks of device context indices, and
     * what each added one is given, the slot's only once the command
     * succeeds. */
    struct {
        int active;
        int device;
        uint32_t drop;
        uint32_t add;
        struct xhci_ep_res res[XHCI_MAX_DCI];
        struct xhci_ep_kind kind[XHCI_MAX_DCI];
    } reconf;

    /* The contexts and the rings. The input context is one, used for one
     * command at a time, which is all this driver issues. Each device has its
     * own output context and a ring for each endpoint it opens. */
    uint8_t input_ctx[(XHCI_MAX_DCI + 1) * 64] __attribute__((aligned(64)));
    struct xhci_slot *slots;

    /* The port and speed a slot is being taken for. The controller decides
     * which slot that will be and does not say so until the command answers,
     * so what the slot will describe is kept here in the meantime. */
    int pending_port;
    int pending_speed;
    struct usb_location pending_where;
};

static struct xhci_ctrl ctrls[XHCI_MAX_CONTROLLERS];
static int nctrls;

/*
 * A compiler barrier. The controller reads what this driver writes and writes
 * what it reads, so the order of a fill and the doorbell that publishes it
 * matters. x86 gives the store ordering; this stops the compiler from
 * reordering or eliding what it cannot see another party doing.
 */
#ifndef xhci_barrier
#define xhci_barrier() k_barrier()
#endif

/** Read the register at `offset` in the controller's mapped aperture. */
static uint32_t xhci_mmio_r32(struct xhci_ctrl *hc, uint32_t offset)
{
    return mmio_read32(hc->base + offset);
}

/** Write the register at `offset` in the controller's mapped aperture. */
static void xhci_mmio_w32(struct xhci_ctrl *hc, uint32_t offset, uint32_t value)
{
    mmio_write32(hc->base + offset, value);
}

static const struct xhci_io xhci_mmio_io = {xhci_mmio_r32, xhci_mmio_w32, k_udelay};

/*
 * The register accessors a controller found from now on will use. A host test
 * supplies its model before discovery runs, and each controller keeps the
 * pointer it was created with, so two controllers may be driven through two
 * different models.
 */
static const struct xhci_io *xhci_default_io = &xhci_mmio_io;

void xhci_set_io(const struct xhci_io *ops)
{
    xhci_default_io = ops ? ops : &xhci_mmio_io;
}

/** Read a register, at `offset` from the aperture's start, through the
 * controller's accessors. */
static uint32_t r32(struct xhci_ctrl *hc, uint32_t offset)
{
    return hc->io->r32(hc, offset);
}

/** Write a register through the controller's accessors. */
static void w32(struct xhci_ctrl *hc, uint32_t offset, uint32_t value)
{
    hc->io->w32(hc, offset, value);
}

/** Read an operational register, `offset` past the capability registers. */
static uint32_t op_r32(struct xhci_ctrl *hc, uint32_t offset)
{
    return r32(hc, hc->caps.caplength + offset);
}

/** Write an operational register. */
static void op_w32(struct xhci_ctrl *hc, uint32_t offset, uint32_t value)
{
    w32(hc, hc->caps.caplength + offset, value);
}

const struct xhci_caps *xhci_capabilities(struct xhci_ctrl *hc)
{
    return &hc->caps;
}

static void slot_pages_free(struct xhci_ctrl *hc, struct xhci_slot *s);
static void td_bounce_free(struct xhci_td *r, int count);
static void td_unbounce(struct xhci_td *t);
static void *dma_page(struct xhci_ctrl *hc, uintptr_t *phys);
static void dma_page_free(struct xhci_ctrl *hc, void *page);
static void ctrl_free_tables(struct xhci_ctrl *hc);
static struct xhci_td *td_at(struct xhci_slot *s, uint32_t dci, uint32_t at, uint32_t *k);
static int ring_index_of(const struct xhci_slot *s, uint32_t dci, uint64_t addr, uint32_t *at);
static struct xhci_td *td_of_event(struct xhci_slot *s, uint32_t dci, const uint32_t *trb,
                                   uint32_t *k);
static void tail_begin(struct xhci_slot *s, uint32_t dci, const struct xhci_td *t, uint32_t k);
static int tail_ends(struct xhci_slot *s, uint32_t dci, const uint32_t *trb);
static void iso_event(struct xhci_ctrl *hc, int device, uint32_t dci, const uint32_t *trb);
static void completion_post(struct xhci_ctrl *hc, int device, uint32_t dci, struct xhci_td *t);
static void late_drop(struct xhci_ctrl *hc, struct xhci_td *r, uint32_t count);
static void late_empty(struct xhci_ctrl *hc);
static void reconf_end(struct xhci_ctrl *hc, int success);
static void iso_retire(struct xhci_ctrl *hc, int device, uint32_t dci);

int xhci_dma32;

/* Why the last discovery took no controller, or "none"; with no record taken
 * there is nowhere else to keep it. */
static const char *discover_err = "not tried";

const char *xhci_error(struct xhci_ctrl *hc)
{
    return hc ? hc->err : discover_err;
}

/**
 * Put a PCI function in power state D0, so that its registers answer.
 *
 * A controller the firmware left in a low power state answers configuration
 * space and reads as all ones from its aperture, which looks like a
 * controller that is present and broken. A function with no power management
 * capability is left as it is; one still out of D0 10 ms after the write is
 * logged.
 */
static void power_up(const pci_device_t *dev)
{
    uint8_t cap = pci_find_capability(dev->bus, dev->device, dev->function, PCI_CAP_ID_PM);

    if (cap != 0) {
        uint16_t pmcsr = pci_read_config16(dev->bus, dev->device, dev->function,
                                           (uint8_t)(cap + PCI_PM_CONTROL));
        if ((pmcsr & 0x3u) != 0) {
            pci_write_config16(dev->bus, dev->device, dev->function,
                               (uint8_t)(cap + PCI_PM_CONTROL), (uint16_t)(pmcsr & ~0x3u));
            /* A function leaving D3 has 10 ms before it must answer. */
            k_udelay(10000);
            pmcsr = pci_read_config16(dev->bus, dev->device, dev->function,
                                      (uint8_t)(cap + PCI_PM_CONTROL));
            if ((pmcsr & 0x3u) != 0) {
                klog(KLOG_WARN, "usb", "power: the controller stayed in state %d",
                     (int)(pmcsr & 0x3u));
            }
        }
    }
}

/*
 * The companion EHCI's registers this driver touches to quiet it: the
 * capability length and parameters, the operational command, status,
 * interrupt-enable and configure-flag registers, and the legacy-support
 * capability in configuration space. EHCI specification 1.0, sections 2.2,
 * 2.3 and 5.1.
 */
#define EHCI_PCI_PROGIF        0x20
#define EHCI_HCCPARAMS         0x08
#define EHCI_USBCMD            0x00
#define EHCI_USBSTS            0x04
#define EHCI_USBINTR           0x08
#define EHCI_CONFIGFLAG        0x40
#define EHCI_USBCMD_RUN        0x00000001u
#define EHCI_USBSTS_HALTED     0x00001000u
#define EHCI_USBSTS_CHANGES    0x0000003Fu
#define EHCI_LEGSUP_ID         0x01u
#define EHCI_LEGSUP_BIOS_OWNED 0x00010000u
#define EHCI_LEGSUP_OS_OWNED   0x01000000u
/* How many extended capabilities are followed before the list is taken for
 * a loop; configuration space has room for 48 above 0x40. */
#define EHCI_EXTCAP_HOPS       48u

/**
 * Take one EHCI controller from the firmware and stop it, before its pins
 * are moved to the xHCI controller.
 *
 * A firmware's own USB driver runs the EHCI controller for the keyboard and
 * the disk it boots from, and may leave it running, its system-management
 * handler still answering for it, when it starts the operating system. A pin
 * moved away from a controller in the middle of a transfer leaves the device
 * half way through one, and such a device can fail to answer the xHCI
 * controller's Set Address, which then never completes. So the controller is
 * claimed through its legacy-support capability, found by following the
 * extended-capability list, its system-management interrupts are turned off,
 * and it is halted with its interrupts masked, the halt waited for even when
 * the firmware had already cleared the run bit: what Linux does to every EHCI
 * controller before any USB driver starts. A firmware that owned it gets its
 * configure flag cleared too, since nothing it set up survives the handoff.
 * The firmware is given up to a second, and the halt 16 ms.
 */
static void quiesce_ehci(const pci_device_t *dev)
{
    uint8_t bus = dev->bus, slot = dev->device, function = dev->function;
    uint64_t base;
    uintptr_t cap;
    uintptr_t op;
    uint32_t eecp;
    uint32_t hops;
    uint32_t polls;
    int owned = 0;

    if (!pci_bar_is_memory(dev->bar[0]) ||
        !(pci_read_config16(bus, slot, function, 0x04) & 0x0002u)) {
        return; /* no memory window, or one the firmware never enabled */
    }
    base = pci_bar_address64(dev, 0);
    if (base == 0 || (uint64_t)(uintptr_t)base != base) {
        return;
    }
    cap = map_mmio((uintptr_t)base, 0x100u);
    if (cap == 0) {
        return;
    }
    op = cap + *(volatile uint8_t *)cap;

    eecp = (*(volatile uint32_t *)(cap + EHCI_HCCPARAMS) >> 8) & 0xFCu;
    for (hops = 0; eecp >= 0x40u && hops < EHCI_EXTCAP_HOPS; hops++) {
        uint32_t word = pci_read_config32(bus, slot, function, (uint8_t)eecp);

        if ((word & 0xFFu) == EHCI_LEGSUP_ID) {
            break;
        }
        eecp = (word >> 8) & 0xFCu;
    }
    if (eecp >= 0x40u && hops < EHCI_EXTCAP_HOPS) {
        uint32_t legsup = pci_read_config32(bus, slot, function, (uint8_t)eecp);

        if (legsup & EHCI_LEGSUP_BIOS_OWNED) {
            owned = 1;
            pci_write_config32(bus, slot, function, (uint8_t)eecp, legsup | EHCI_LEGSUP_OS_OWNED);
            for (polls = 0; polls < XHCI_HANDOFF_POLLS; polls++) {
                if (!(pci_read_config32(bus, slot, function, (uint8_t)eecp) &
                      EHCI_LEGSUP_BIOS_OWNED)) {
                    break;
                }
                k_udelay(XHCI_POLL_US);
            }
            if (pci_read_config32(bus, slot, function, (uint8_t)eecp) & EHCI_LEGSUP_BIOS_OWNED) {
                klog(KLOG_WARN, "usb", "handoff: ehci at %02x:%02x.%d: the firmware kept it",
                     (int)bus, (int)slot, (int)function);
                pci_write_config32(bus, slot, function, (uint8_t)eecp,
                                   (legsup | EHCI_LEGSUP_OS_OWNED) & ~EHCI_LEGSUP_BIOS_OWNED);
            }
        }
        pci_write_config32(bus, slot, function, (uint8_t)(eecp + 4), 0);
    }

    if (*(volatile uint32_t *)(op + EHCI_USBCMD) & EHCI_USBCMD_RUN) {
        *(volatile uint32_t *)(op + EHCI_USBCMD) &= ~EHCI_USBCMD_RUN;
    }
    for (polls = 0; polls < XHCI_HALT_POLLS; polls++) {
        if (*(volatile uint32_t *)(op + EHCI_USBSTS) & EHCI_USBSTS_HALTED) {
            break;
        }
        k_udelay(XHCI_POLL_US);
    }
    *(volatile uint32_t *)(op + EHCI_USBINTR) = 0;
    *(volatile uint32_t *)(op + EHCI_USBSTS) = EHCI_USBSTS_CHANGES;
    if (owned) {
        *(volatile uint32_t *)(op + EHCI_CONFIGFLAG) = 0;
    }
    klog(KLOG_INFO, "usb", "handoff: ehci at %02x:%02x.%d: %s, %s", (int)bus, (int)slot,
         (int)function, owned ? "taken from the firmware" : "the firmware did not own it",
         (*(volatile uint32_t *)(op + EHCI_USBSTS) & EHCI_USBSTS_HALTED) ? "halted"
                                                                         : "would not halt");
}

/**
 * Route to this controller every USB 2 and SuperSpeed pin of an Intel
 * chipset that its masks let move; another maker's controller is left as it
 * is.
 *
 * A firmware leaves some USB 2 pins on the companion EHCI so that an operating
 * system with no xHCI driver still has working ports. This kernel has no EHCI
 * driver, so a pin left there is a socket nothing can reach: on the Lenovo
 * G50-70 the firmware routed two of the nine pins here (`XUSB2PR` 0x00A of
 * mask 0x1FF), and the sockets a person plugs into were among the other seven.
 *
 * Linux moves the pins at the same point. The masks are read rather than
 * assumed, and a write to a pin the chipset will not move has no effect. The
 * routing is the firmware's again after the next power cycle, so this runs on
 * every boot.
 */
static void take_ports(const pci_device_t *dev)
{
    uint32_t usb2_mask;
    uint32_t usb2_before;
    uint32_t usb3_mask;
    uint32_t usb3_before;

    if (dev->vendor_id != PCI_VENDOR_INTEL) {
        return; /* another maker's controller routes its pins another way */
    }

    usb2_before = pci_read_config32(dev->bus, dev->device, dev->function, INTEL_XUSB2PR);
    usb2_mask = pci_read_config32(dev->bus, dev->device, dev->function, INTEL_XUSB2PRM);
    usb3_before = pci_read_config32(dev->bus, dev->device, dev->function, INTEL_USB3PSSEN);
    usb3_mask = pci_read_config32(dev->bus, dev->device, dev->function, INTEL_USB3PRM);

    if ((usb2_before & usb2_mask) != usb2_mask) {
        pci_write_config32(dev->bus, dev->device, dev->function, INTEL_XUSB2PR,
                           usb2_before | usb2_mask);
    }
    if ((usb3_before & usb3_mask) != usb3_mask) {
        pci_write_config32(dev->bus, dev->device, dev->function, INTEL_USB3PSSEN,
                           usb3_before | usb3_mask);
    }

    klog(KLOG_INFO, "usb", "routing: usb2 0x%X of 0x%X, usb3 0x%X of 0x%X, taken",
         pci_read_config32(dev->bus, dev->device, dev->function, INTEL_XUSB2PR), usb2_mask,
         pci_read_config32(dev->bus, dev->device, dev->function, INTEL_USB3PSSEN), usb3_mask);
}

/**
 * Take one controller found on the bus into the record `hc`: put it in D0,
 * route the Intel pins to it, enable its memory space and bus mastering, and
 * map its aperture into the kernel MMIO region, whose virtual address is used
 * for register access from then on.
 *
 * A 64-bit aperture is legal and common, and is taken whole: the x86-64
 * kernel maps one anywhere, and the i686 kernel, whose addresses are 32
 * bits, does not drive one above 4 GiB, since taking its low half would point
 * the driver at some other device's registers.
 *
 * @return 0, or -1 with `hc->err` saying what stopped it.
 */
static int discover_one(struct xhci_ctrl *hc, pci_device_t *dev)
{
    uint64_t base;
    uintptr_t mapped;

    if (!pci_bar_is_memory(dev->bar[0])) {
        hc->err = "the controller's aperture is not a memory window";
        return -1;
    }
    base = pci_bar_address64(dev, 0);
    if (base == 0) {
        hc->err = "the controller's aperture was never programmed";
        return -1;
    }
    if ((uint64_t)(uintptr_t)base != base) {
        hc->err = "the controller's aperture is above the addresses this kernel maps";
        return -1;
    }

    hc->pci = *dev;
    power_up(dev);
    take_ports(dev);
    pci_enable_memory_space(dev);
    pci_enable_bus_master(dev);

    mapped = map_mmio((uintptr_t)base, XHCI_MAP_SIZE);
    if (mapped == 0) {
        hc->err = "the controller's aperture could not be mapped";
        return -1;
    }
    hc->base = mapped;

    klog(KLOG_INFO, "usb", "found: xhci%d: %x:%x at %d:%d.%d, aperture 0x%lX", hc->number,
         (int)dev->vendor_id, (int)dev->device_id, (int)dev->bus, (int)dev->device,
         (int)dev->function, (unsigned long)base);
    hc->err = "none";
    return 0;
}

/** Make `hc`'s lock free, as one lock class for every controller, for a
 * record just cleared or just moved in the table, which no other processor
 * reaches while bring-up runs. */
static void ctrl_lock_init(struct xhci_ctrl *hc)
{
    spin_lock_init(&hc->lock, "xhci");
}

/**
 * The EHCI controllers are quieted in a walk of their own, before any xHCI
 * routes their pins away. The second walk goes on past a controller it does
 * not drive, so the log lists everything the machine has, and a controller
 * that fails leaves the others' records as they are. A record reused from an
 * earlier discovery gives its tables back before it is cleared.
 */
int xhci_discover(void)
{
    pci_device_t dev;
    pci_device_t skip;
    pci_device_t *skip_dev = 0;
    int refused = 0;
    int said_full = 0;

    nctrls = 0;
    while (pci_find_device_skip(PCI_CLASS_SERIAL_BUS, PCI_SUBCLASS_USB, skip_dev, &dev)) {
        skip = dev;
        skip_dev = &skip;
        if (dev.prog_if == EHCI_PCI_PROGIF) {
            quiesce_ehci(&dev);
        }
    }
    skip_dev = 0;
    while (pci_find_device_skip(PCI_CLASS_SERIAL_BUS, PCI_SUBCLASS_USB, skip_dev, &dev)) {
        skip = dev;
        skip_dev = &skip;
        if (dev.prog_if != XHCI_PCI_PROGIF) {
            klog(KLOG_INFO, "usb", "unsupported: %s at %02x:%02x.%d",
                 usb_interface_name(dev.prog_if), (int)dev.bus, (int)dev.device, (int)dev.function);
            continue;
        }
        if (nctrls == XHCI_MAX_CONTROLLERS) {
            if (!said_full) {
                said_full = 1;
                klog(KLOG_WARN, "usb", "refused: more than %d controllers; the rest are not driven",
                     XHCI_MAX_CONTROLLERS);
            }
            klog(KLOG_INFO, "usb", "not driven: an xHCI controller at %02x:%02x.%d", (int)dev.bus,
                 (int)dev.device, (int)dev.function);
            continue;
        }
        {
            struct xhci_ctrl *hc = &ctrls[nctrls];

            ctrl_free_tables(hc);
            k_memset(hc, 0, sizeof(*hc));
            ctrl_lock_init(hc);
            hc->number = nctrls;
            hc->io = xhci_default_io;
            hc->err = "not tried";
            if (discover_one(hc, &dev) != 0) {
                klog(KLOG_WARN, "usb", "refused: a controller at %02x:%02x.%d: %s", (int)dev.bus,
                     (int)dev.device, (int)dev.function, hc->err);
                refused++;
                continue;
            }
            hc->used = 1;
            nctrls++;
        }
    }
    if (nctrls == 0) {
        discover_err = refused ? "every xHCI controller on the bus was refused"
                               : "no xHCI controller on the bus";
        return -1;
    }
    discover_err = "none";
    return 0;
}

int xhci_controllers(void)
{
    return nctrls;
}

/** Discovery puts a controller in the table before its bring-up is tried,
 * and this takes it out again. */
void xhci_forget(struct xhci_ctrl *hc)
{
    int i;
    int at = -1;

    for (i = 0; i < nctrls; i++) {
        if (&ctrls[i] == hc) {
            at = i;
            break;
        }
    }
    if (at < 0) {
        return;
    }
    ctrl_free_tables(&ctrls[at]);
    for (i = at; i + 1 < nctrls; i++) {
        ctrls[i] = ctrls[i + 1];
        ctrl_lock_init(&ctrls[i]);
        ctrls[i].number = i;
    }
    nctrls--;
}

struct xhci_ctrl *xhci_controller(int n)
{
    return n >= 0 && n < nctrls ? &ctrls[n] : 0;
}

int xhci_number(const struct xhci_ctrl *hc)
{
    return hc ? hc->number : -1;
}

int xhci_pci_address(int n)
{
    const struct xhci_ctrl *hc = xhci_controller(n);

    return hc ? hc->pci.bus << 8 | hc->pci.device << 3 | hc->pci.function : -1;
}

/**
 * The capability list is the controller's, so where it leads is checked
 * rather than trusted. A next-pointer only ever moves forward, and every step
 * that continues moves at least four bytes, so the mapped window is what ends
 * the walk: a list that reaches the end of it fails rather than being
 * followed into whatever the aperture is next to.
 *
 * Ownership is both bits, the firmware's claim gone and this kernel's in
 * place: a controller that dropped the write keeps the OS-owned bit clear,
 * and a driver that looked only at the BIOS-owned bit would drive a
 * controller it does not own. The system-management interrupts are turned
 * off even on a controller the firmware did not claim, since a firmware that
 * released ownership may have left its callbacks enabled.
 */
int xhci_own(struct xhci_ctrl *hc)
{
    uint32_t offset = hc->caps.xecp;
    uint32_t polls;

    while (offset != 0) {
        uint32_t entry;
        uint32_t next;

        if (offset + 8u > XHCI_MAP_SIZE) {
            hc->err = "the controller's capability list leaves its aperture";
            return -1;
        }
        entry = r32(hc, offset);
        next = (entry >> 8) & 0xFFu;

        if ((entry & 0xFFu) == XECP_ID_LEGACY) {
            uint32_t control;

            hc->legacy_offset = offset;
            hc->legacy_saved_sup = entry;
            hc->legacy_saved_ctl = r32(hc, offset + LEGCTLSTS);
            klog(KLOG_DEBUG, "usb", "handoff: legsup 0x%X legctl 0x%X before", hc->legacy_saved_sup,
                 hc->legacy_saved_ctl);

            if (!(entry & LEGSUP_BIOS_OWNED)) {
                w32(hc, offset, entry | LEGSUP_OS_OWNED);
            } else {
                w32(hc, offset, entry | LEGSUP_OS_OWNED);
                for (polls = 0; polls < XHCI_HANDOFF_POLLS; polls++) {
                    if (!(r32(hc, offset) & LEGSUP_BIOS_OWNED)) {
                        break;
                    }
                    hc->io->udelay(XHCI_POLL_US);
                }
                if (r32(hc, offset) & LEGSUP_BIOS_OWNED) {
                    hc->err = "the firmware never gave up the controller";
                    return -1;
                }
            }
            if (!(r32(hc, offset) & LEGSUP_OS_OWNED)) {
                hc->err = "the controller did not take this kernel's claim";
                return -1;
            }

            control = r32(hc, offset + LEGCTLSTS);
            control &= ~LEGCTLSTS_SMI_ENABLES;
            control |= LEGCTLSTS_SMI_EVENTS;
            w32(hc, offset + LEGCTLSTS, control);
            hc->legacy_taken = 1;
            klog(KLOG_DEBUG, "usb", "handoff: legsup 0x%X legctl 0x%X after", r32(hc, offset),
                 r32(hc, offset + LEGCTLSTS));
            hc->err = "none";
            return 0;
        }

        if (next == 0) {
            break;
        }
        offset += next * 4;
    }

    /* No legacy capability: the controller was never the firmware's to hold. */
    hc->err = "none";
    return 0;
}

/**
 * The controller is waited for while its status says it is not ready, since
 * such a controller may have no register written but its status, and one
 * coming out of D3 or out of a reset the firmware started is not ready for
 * milliseconds. The halt has the sixteen milliseconds the specification
 * allows.
 */
int xhci_halt_reset(struct xhci_ctrl *hc)
{
    uint32_t polls;
    uint32_t cmd;

    for (polls = 0; polls < XHCI_RESET_POLLS; polls++) {
        if (!(op_r32(hc, XHCI_USBSTS) & USBSTS_CNR)) {
            break;
        }
        hc->io->udelay(XHCI_POLL_US);
    }
    if (op_r32(hc, XHCI_USBSTS) & USBSTS_CNR) {
        hc->err = "the controller was not ready to be halted";
        return -1;
    }

    cmd = op_r32(hc, XHCI_USBCMD);
    op_w32(hc, XHCI_USBCMD, cmd & ~(USBCMD_RS | USBCMD_INTE));
    for (polls = 0; polls < XHCI_HALT_POLLS; polls++) {
        if (op_r32(hc, XHCI_USBSTS) & USBSTS_HCH) {
            break;
        }
        hc->io->udelay(XHCI_POLL_US);
    }
    if (!(op_r32(hc, XHCI_USBSTS) & USBSTS_HCH)) {
        hc->err = "the controller never halted";
        return -1;
    }

    op_w32(hc, XHCI_USBCMD, op_r32(hc, XHCI_USBCMD) | USBCMD_HCRST);
    hc->io->udelay(XHCI_RESET_PAUSE_US);
    for (polls = 0; polls < XHCI_RESET_POLLS; polls++) {
        if (!(op_r32(hc, XHCI_USBCMD) & USBCMD_HCRST) && !(op_r32(hc, XHCI_USBSTS) & USBSTS_CNR)) {
            break;
        }
        hc->io->udelay(XHCI_POLL_US);
    }
    if (op_r32(hc, XHCI_USBCMD) & USBCMD_HCRST) {
        hc->err = "the controller's reset never completed";
        return -1;
    }
    if (op_r32(hc, XHCI_USBSTS) & USBSTS_CNR) {
        hc->err = "the controller never became ready";
        return -1;
    }

    hc->err = "none";
    return 0;
}

/**
 * Give back the tables sized from a controller's capability registers, and
 * every slot's own pages with the slot table.
 *
 * Reading those registers again sizes the tables again, so what was taken for
 * the old sizes goes back first; a record reused by a later discovery, and a
 * controller forgotten, give theirs back here too. A slot's own pages are
 * otherwise taken when the slot is addressed and given back when it closes.
 */
static void ctrl_free_tables(struct xhci_ctrl *hc)
{
    uint32_t i;

    late_empty(hc);
    if (hc->reconf.active && hc->slots) {
        reconf_end(hc, 0);
    }
    if (hc->slots) {
        for (i = 0; i <= hc->nslots; i++) {
            slot_pages_free(hc, &hc->slots[i]);
        }
        kfree(hc->slots);
        hc->slots = 0;
    }
    if (hc->dcbaa) {
        dma_page_free(hc, hc->dcbaa);
        hc->dcbaa = 0;
        hc->dcbaa_phys = 0;
    }
    if (hc->scratchpad_page) {
        for (i = 0; i < hc->scratchpads; i++) {
            if (hc->scratchpad_page[i]) {
                dma_page_free(hc, hc->scratchpad_page[i]);
            }
        }
        kfree(hc->scratchpad_page);
        hc->scratchpad_page = 0;
    }
    if (hc->scratchpad_array) {
        dma_page_free(hc, hc->scratchpad_array);
        hc->scratchpad_array = 0;
        hc->scratchpad_array_phys = 0;
    }
    hc->scratchpads = 0;
    kfree(hc->port_deadline);
    kfree(hc->port_connect_at);
    kfree(hc->port_connected);
    kfree(hc->port_connects);
    kfree(hc->port_resetting);
    hc->port_deadline = 0;
    hc->port_connect_at = 0;
    hc->port_connected = 0;
    hc->port_connects = 0;
    hc->port_resetting = 0;
    hc->nslots = 0;
}

/** Take the tables of the root ports, a cleared entry for each: 0, or -1 when
 * there is no memory for one, and the caller frees the others. */
static int ports_alloc(struct xhci_ctrl *hc)
{
    hc->port_deadline = (uint32_t *)kzalloc(hc->caps.max_ports * sizeof(uint32_t));
    hc->port_connect_at = (uint32_t *)kzalloc(hc->caps.max_ports * sizeof(uint32_t));
    hc->port_connected = (uint8_t *)kzalloc(hc->caps.max_ports);
    hc->port_connects = (uint32_t *)kzalloc(hc->caps.max_ports * sizeof(uint32_t));
    hc->port_resetting = (uint8_t *)kzalloc(hc->caps.max_ports);
    return hc->port_deadline && hc->port_connect_at && hc->port_connected && hc->port_connects &&
                   hc->port_resetting
               ? 0
               : -1;
}

/**
 * The register ranges are checked before any table is taken. The raw
 * capability words are logged beside the fields read out of them, so that
 * the log of a machine this kernel has not run on can be compared with its
 * controller's datasheet.
 */
int xhci_read_caps(struct xhci_ctrl *hc)
{
    uint32_t word;
    uint32_t ports_end;
    uint32_t doorbells_bytes;
    uint32_t runtime_bytes;

    word = r32(hc, XHCI_CAPLENGTH);
    hc->caps.caplength = word & 0xFFu;
    hc->caps.hciversion = (word >> 16) & 0xFFFFu;

    word = r32(hc, XHCI_HCSPARAMS1);
    hc->caps.max_slots = word & 0xFFu;
    hc->caps.max_intrs = (word >> 8) & 0x7FFu;
    hc->caps.max_ports = (word >> 24) & 0xFFu;

    /* The scratchpad count's high five bits are at bit 21, its low at 27. */
    word = r32(hc, XHCI_HCSPARAMS2);
    hc->caps.erst_max = (word >> 4) & 0xFu;
    hc->caps.scratchpads = (((word >> 21) & 0x1Fu) << 5) | ((word >> 27) & 0x1Fu);

    word = r32(hc, XHCI_HCCPARAMS1);
    hc->caps.ac64 = (int)(word & 0x1u);
    hc->dma64 = hc->caps.ac64 && !xhci_dma32;
    hc->caps.context_size = (word & 0x4u) ? 64u : 32u;
    hc->cfc = (int)((word >> 11) & 0x1u);
    hc->caps.xecp = ((word >> 16) & 0xFFFFu) * 4u;

    hc->caps.dboff = r32(hc, XHCI_DBOFF) & ~0x3u;
    hc->caps.rtsoff = r32(hc, XHCI_RTSOFF) & ~0x1Fu;

    if (hc->caps.caplength < 0x20u || hc->caps.max_ports == 0 || hc->caps.max_slots == 0 ||
        hc->caps.max_intrs == 0) {
        hc->err = "the controller's capability registers describe no controller";
        return -1;
    }

    ports_end = hc->caps.caplength + XHCI_PORTSC + hc->caps.max_ports * 0x10u;
    doorbells_bytes = (hc->caps.max_slots + 1u) * 4u;
    runtime_bytes = 0x20u + hc->caps.max_intrs * 0x20u;
    if (ports_end > XHCI_MAP_SIZE || hc->caps.dboff == 0 || hc->caps.rtsoff == 0 ||
        hc->caps.dboff > XHCI_MAP_SIZE || hc->caps.rtsoff > XHCI_MAP_SIZE ||
        doorbells_bytes > XHCI_MAP_SIZE - hc->caps.dboff ||
        runtime_bytes > XHCI_MAP_SIZE - hc->caps.rtsoff) {
        hc->err = "the controller's registers do not fit the mapped aperture";
        return -1;
    }

    if (hc->caps.max_ports > XHCI_MAX_PORTS) {
        hc->err = "the controller says it has a number of ports the standard does not allow";
        return -1;
    }
    ctrl_free_tables(hc);

    if (hc->caps.max_slots == 0 || hc->caps.max_slots > XHCI_SLOTS) {
        hc->err = "the controller says it has a number of slots the standard does not allow";
        return -1;
    }
    hc->nslots = hc->caps.max_slots;
    hc->slots = (struct xhci_slot *)kzalloc((hc->nslots + 1) * sizeof(struct xhci_slot));
    hc->dcbaa = (uint64_t *)dma_page(hc, &hc->dcbaa_phys);
    if (!hc->slots || !hc->dcbaa) {
        hc->err = "the slot table could not be allocated";
        return -1;
    }
    k_memset(hc->dcbaa, 0, 4096);

    if (ports_alloc(hc) != 0) {
        hc->err = "the port state could not be allocated";
        return -1;
    }

    hc->caps.pagesize = op_r32(hc, XHCI_PAGESIZE) & 0xFFFFu;
    klog(KLOG_DEBUG, "usb", "caps: hcs1 0x%X hcs2 0x%X hcc1 0x%X pagesize 0x%X",
         r32(hc, XHCI_HCSPARAMS1), r32(hc, XHCI_HCSPARAMS2), r32(hc, XHCI_HCCPARAMS1),
         hc->caps.pagesize);
    klog(KLOG_DEBUG, "usb", "caps: scratchpads %d, contexts %d bytes, 64-bit %d",
         (int)hc->caps.scratchpads, (int)hc->caps.context_size, hc->caps.ac64);
    if (!hc->dma64) {
        klog(KLOG_INFO, "usb",
             "%d: 32-bit addresses: its pages from the DMA pool, a buffer above 4 GiB through it",
             hc->number);
    }
    if (!(hc->caps.pagesize & 0x1u)) {
        hc->err = "the controller does not take 4 KiB pages";
        return -1;
    }

    hc->err = "none";
    return 0;
}

/**
 * The count is the controller's own, so a controller that requires a hundred
 * pages gets a hundred, up to what the one page of the array holds. The
 * array and the pages are read by the controller at their physical
 * addresses, so each is taken a page at a time and its physical address
 * recorded: the heap's pages are contiguous where this kernel reaches them
 * and scattered where the controller does.
 */
int xhci_scratchpads(struct xhci_ctrl *hc)
{
    uint32_t i;
    uintptr_t phys;

    hc->scratchpads = hc->caps.scratchpads;
    if (hc->scratchpads == 0) {
        hc->err = "none";
        return 0;
    }
    if (hc->scratchpads > XHCI_MAX_SCRATCHPADS) {
        klog(KLOG_ERR, "usb", "scratchpad: the controller requires %d pages and the array holds %d",
             (int)hc->scratchpads, (int)XHCI_MAX_SCRATCHPADS);
        hc->err = "the controller requires more scratchpad pages than the array holds";
        return -1;
    }
    hc->scratchpad_array = (uint64_t *)dma_page(hc, &hc->scratchpad_array_phys);
    hc->scratchpad_page = (void **)kzalloc(hc->scratchpads * sizeof(void *));
    if (!hc->scratchpad_array || !hc->scratchpad_page) {
        hc->err = "the scratchpad array could not be allocated";
        return -1;
    }
    k_memset(hc->scratchpad_array, 0, 4096);
    for (i = 0; i < hc->scratchpads; i++) {
        void *page = dma_page(hc, &phys);

        if (!page) {
            hc->err = "a scratchpad page could not be allocated";
            return -1;
        }
        k_memset(page, 0, 4096);
        hc->scratchpad_page[i] = page;
        hc->scratchpad_array[i] = (uint64_t)phys;
    }

    hc->err = "none";
    return 0;
}

/* the rings */

/*
 * A transfer request block is four words: two of parameter, one of status, and
 * one of control whose lowest bit is the cycle bit and whose bits 15 to 10 are
 * the type. The cycle bit is how the controller and this driver tell whose
 * turn a block is: each writes blocks with the current cycle value and toggles
 * that value when it wraps past the end of its ring, so a block the other side
 * has not reached yet always reads as the wrong cycle.
 */
#define TRB_CYCLE      0x1u
#define TRB_TYPE_SHIFT 10
#define TRB_TYPE_MASK  0x3Fu
#define TRB_TOGGLE     0x2u /* on a Link block: toggle the cycle here */
#define TRB_SLOT_SHIFT 24

#define TRB_TYPE_LINK             6
#define TRB_TYPE_NOOP_COMMAND     23
#define TRB_TYPE_TRANSFER_EVENT   32
#define TRB_TYPE_COMMAND_COMPLETE 33
#define TRB_TYPE_PORT_CHANGE      34

/* The completion code a controller reports in the third word of an event. One
 * is success; everything else is a failure this driver reports upwards. */
#define TRB_COMPLETION_SHIFT   24
#define TRB_COMPLETION_SUCCESS 1

/* Operational registers of the command ring and the context base array. */
#define XHCI_CRCR   0x18
#define XHCI_DCBAAP 0x30

#define CRCR_RCS 0x1u /* the ring cycle state the controller should start at */
#define CRCR_CA  0x4u /* abort the command in flight */
#define CRCR_CRR 0x8u /* a command is running */

/* Runtime registers, at `RTSOFF`. The first interrupter is 32 bytes in. */
#define XHCI_IR0     0x20
#define IR_IMAN      0x00
#define IR_IMOD      0x04
#define IR_ERSTSZ    0x08
#define IR_ERSTBA    0x10
#define IR_ERDP      0x18
#define ERDP_HANDLER 0x8u /* write it back to say the events were taken */

#define IMAN_IP 0x1u /* an interrupt is pending; written as one to clear it */
#define IMAN_IE 0x2u /* the interrupter may raise one */

/* Port status and control, one per port, sixteen bytes apart. */
#define PORTSC_CCS         0x00000001u /* a device is connected */
#define PORTSC_PED         0x00000002u /* the port is enabled; write-one-to-clear */
#define PORTSC_PR          0x00000010u /* reset the port */
#define PORTSC_PP          0x00000200u /* the port has power */
#define PORTSC_SPEED_SHIFT 10
#define PORTSC_SPEED_MASK  0xFu
/* Every change bit, all of them write-one-to-clear. A write that does not mask
 * these off clears whichever of them happened to be set, and the connect this
 * driver had not noticed yet is gone. */
#define PORTSC_CHANGES     0x00FE0000u
#define PORTSC_CSC         0x00020000u
#define PORTSC_PRC         0x00200000u
/* The change bits a scan clears on a port with a reset under way: all but
 * the reset's, which `xhci_port_reset_done` reads and clears. On any other
 * port the scan clears the reset's too. */
#define PORTSC_SCAN_CLEARS (PORTSC_CHANGES & ~PORTSC_PRC)
/* The bits that, written back as read, leave the port as it is: the
 * read-only ones and those a write of 0 clears and of 1 sets, and none that a
 * write of 1 acts on, the reset and the enable among them. Linux's
 * `xhci_port_state_to_neutral` (drivers/usb/host/xhci-hub.c:392-449). */
#define PORTSC_NEUTRAL     0x4E00FFE9u

/* How long a port is given to settle after a connect, and to finish a reset.
 * The debounce is the interval the USB specification requires between seeing a
 * connect and driving a reset. */
#define PORT_DEBOUNCE_MS 100u
#define PORT_RESET_MS    500u
/* The period of the scan that no port change event asked for: Linux's root
 * hub timer, a quarter second (drivers/usb/core/hcd.c:764-770). */
#define PORT_POLL_MS     250u

/**
 * Whether a moment has passed, in a way that survives the clock wrapping.
 *
 * The clock is milliseconds in 32 bits, which wraps after seven weeks. A plain
 * comparison against a deadline computed before the wrap says the deadline has
 * not arrived for another seven weeks; the difference, read as signed, says
 * what it should.
 */
static int past(struct xhci_ctrl *hc, uint32_t deadline)
{
    return (int32_t)(hc->now_ms - deadline) >= 0;
}

/* devices, endpoints and transfers */

/*
 * A device's context is an array of entries indexed by the endpoint's device
 * context index: one for the slot, then one per endpoint direction. Endpoint
 * numbered N is index 2N for the direction out and 2N plus one for in.
 * Endpoint numbers 1 through 15 use indices 2 through 31. Endpoint zero uses
 * index 1.
 */

/* Command and transfer block types. */
#define TRB_TYPE_NORMAL         1
#define TRB_TYPE_SETUP          2
#define TRB_TYPE_DATA           3
#define TRB_TYPE_STATUS         4
#define TRB_TYPE_ISOCH          5
#define TRB_TYPE_ENABLE_SLOT    9
#define TRB_TYPE_DISABLE_SLOT   10
#define TRB_TYPE_ADDRESS_DEVICE 11
#define TRB_TYPE_CONFIG_EP      12
#define TRB_TYPE_EVALUATE_CTX   13
#define TRB_TYPE_RESET_EP       14
#define TRB_TYPE_STOP_EP        15
#define TRB_TYPE_SET_TR_DEQUEUE 16

#define TRB_IOC           0x20u /* raise an event when this block is done */
#define TRB_IDT           0x40u /* the parameter is the data, not a pointer to it */
#define TRB_ISP           0x4u  /* an event for a short packet on this block */
#define TRB_CHAIN         0x10u /* the next block is part of the same transfer */
#define TRB_TD_SIZE_SHIFT 17
#define TRB_DIR_IN        0x10000u
#define TRB_TRT_NO_DATA   0u
#define TRB_TRT_OUT       (2u << 16)
#define TRB_TRT_IN        (3u << 16)
/* An Isoch block's fields in its last word (xHCI 1.2, 6.4.1.3): the bursts
 * of its TD less one, the packets of the last burst less one, the frame it
 * goes out in, or Start Isoch ASAP in place of a frame; and Block Event
 * Interrupt, which posts the block's event without an interrupt. */
#define TRB_TBC_SHIFT     7
#define TRB_TLBPC_SHIFT   16
#define TRB_FRAME_SHIFT   20
#define TRB_SIA           0x80000000u
#define TRB_BEI           0x200u

/* Completion codes this driver tells apart from every other failure. */
#define TRB_COMPLETION_SHORT         13
#define TRB_COMPLETION_STALL         6
#define TRB_COMPLETION_TXN_ERROR     4
#define TRB_COMPLETION_BABBLE        3
#define TRB_COMPLETION_SPLIT_ERROR   36
#define TRB_COMPLETION_CTX_STATE     19
#define TRB_COMPLETION_RING_STOPPED  24
#define TRB_COMPLETION_STOPPED       26
#define TRB_COMPLETION_STOPPED_LEN   27
#define TRB_COMPLETION_STOPPED_SHORT 28
#define TRB_COMPLETION_TRB_ERROR     5
/* An isochronous ring found empty, going OUT and IN, and an isochronous TD
 * the controller could not run in its service interval. */
#define TRB_COMPLETION_UNDERRUN      14
#define TRB_COMPLETION_OVERRUN       15
#define TRB_COMPLETION_MISSED        23

static void command_abort(struct xhci_ctrl *hc);
static int command_busy(struct xhci_ctrl *hc);

/**
 * The command is aborted whether or not anyone still waits for it. The
 * device that issued it may have been given up on at its own, shorter
 * deadline, and a command left running keeps the ring from every device
 * after it: an Address Device that is never completed would otherwise cost
 * the controller every device.
 */
static void advance(struct xhci_ctrl *hc, uint32_t milliseconds)
{
    hc->now_ms += milliseconds;
    if (hc->command_running && !hc->command_aborting && past(hc, hc->command_deadline)) {
        command_abort(hc);
    }
}

/** A word of a block in a ring. */
static uint32_t *trb_at(uint32_t *ring, uint32_t index)
{
    return &ring[index * TRB_WORDS];
}

/** The high half of the physical address `a`, which the controller takes
 * apart from its low half. */
static uint32_t phys_hi(uintptr_t a)
{
    return (uint32_t)((uint64_t)a >> 32);
}

/** A TRB's address as the controller takes it, the physical one: the
 * command and event rings are in the controller's record, in the kernel
 * image's .bss. */
static uint64_t trb_addr(uint32_t *trb)
{
    return (uint64_t)virt_to_phys(trb);
}

/**
 * A page the controller reads or writes, its physical address in `*phys`:
 * from the heap, anywhere in memory, for a controller that takes 64-bit
 * addresses, and from the DMA pool, below 4 GiB, for one whose AC64 is
 * clear (xHCI 1.2, 5.3.6). NULL when there is none. Not zeroed.
 */
static void *dma_page(struct xhci_ctrl *hc, uintptr_t *phys)
{
    void *page;

    if (hc->dma64) {
        return kalloc_pages(1, phys);
    }
    page = alloc_kernel_frame();
    if (page) {
        *phys = (uintptr_t)virt_to_phys(page);
    }
    return page;
}

/** Give back a page `dma_page` gave for `hc`. */
static void dma_page_free(struct xhci_ctrl *hc, void *page)
{
    if (hc->dma64) {
        kfree_pages(page, 1);
    } else {
        free_kernel_frame(page);
    }
}

/**
 * The address of a port's status and control register.
 *
 * Ports are numbered from one in every xHCI document, and from zero in every
 * loop here, so the conversion happens in one place.
 */
static uint32_t portsc_offset(struct xhci_ctrl *hc, int port)
{
    return hc->caps.caplength + XHCI_PORTSC + (uint32_t)port * 0x10u;
}

/**
 * Write a port register without disturbing what the write would otherwise
 * clear.
 *
 * Half the bits in this register are write-one-to-clear, including the one
 * that enables the port, so a driver that reads the register, sets its bit and
 * writes the result back disables the port and throws away every change it had
 * not noticed. What is written here is the register with those bits masked
 * off, plus the bits the caller sets.
 */
static void portsc_write(struct xhci_ctrl *hc, int port, uint32_t set)
{
    uint32_t value = r32(hc, portsc_offset(hc, port));

    value &= ~(PORTSC_CHANGES | PORTSC_PED);
    w32(hc, portsc_offset(hc, port), value | set);
}

int xhci_ports(struct xhci_ctrl *hc)
{
    return hc ? (int)hc->caps.max_ports : 0;
}

/** `xhci_port_status`, with the controller's lock held. */
static int port_status(struct xhci_ctrl *hc, int port, struct usb_port_status *out)
{
    uint32_t value;

    if (port < 0 || (uint32_t)port >= hc->caps.max_ports) {
        return -1;
    }
    value = r32(hc, portsc_offset(hc, port));
    out->connected = (value & PORTSC_CCS) ? 1 : 0;
    out->enabled = (value & PORTSC_PED) ? 1 : 0;
    out->speed = (int)((value >> PORTSC_SPEED_SHIFT) & PORTSC_SPEED_MASK);
    return 0;
}

/** `xhci_port_reset_begin`, with the controller's lock held. */
static int port_reset_begin(struct xhci_ctrl *hc, int port)
{
    uint32_t value;

    if (port < 0 || (uint32_t)port >= hc->caps.max_ports) {
        return -1;
    }
    value = r32(hc, portsc_offset(hc, port));
    if (!(value & PORTSC_CCS)) {
        return -1;
    }
    /* A reset change bit an abandoned reset left is cleared by the write that
     * starts this one, so that the first poll does not take it for this
     * reset's end. */
    portsc_write(hc, port, PORTSC_PR | (value & PORTSC_PRC));
    hc->port_deadline[port] = hc->now_ms + PORT_RESET_MS;
    hc->port_resetting[port] = 1;
    hc->activity++;
    return 0;
}

/** `xhci_port_reset_done`, with the controller's lock held. */
static int port_reset_done(struct xhci_ctrl *hc, int port)
{
    uint32_t value;

    if (port < 0 || (uint32_t)port >= hc->caps.max_ports) {
        return -1;
    }
    value = r32(hc, portsc_offset(hc, port));
    if (value & PORTSC_PRC) {
        /* Clear the change and nothing else. */
        w32(hc, portsc_offset(hc, port), (value & ~(PORTSC_CHANGES | PORTSC_PED)) | PORTSC_PRC);
        hc->port_resetting[port] = 0;
        return (value & PORTSC_PED) ? 1 : -1;
    }
    if (past(hc, hc->port_deadline[port])) {
        hc->port_resetting[port] = 0;
        return -1;
    }
    return 0;
}

/** Ring the doorbell of a slot's endpoint, or of the command ring, slot 0 and
 * endpoint 0, once the blocks are written; those of an endpoint beside zero
 * are no activity (`xhci_activity`). */
static void doorbell_ring(struct xhci_ctrl *hc, uint32_t slot, uint32_t dci)
{
    xhci_barrier(); /* the blocks are written before the controller is told */
    if (dci <= 1u) {
        hc->activity++;
    }
    w32(hc, hc->caps.dboff + slot * 4u, dci);
}

/**
 * After an abort the ring pointer is written again, which waits for both the
 * Command Ring Stopped event and CRR clear: the stop event can have the
 * address of the next command's block, and must be consumed before that
 * block is reused. The last block of the ring is the Link back to its start:
 * giving it the current cycle hands it to the controller, and its toggle bit
 * makes both sides change cycle at the same place.
 */
static int command_issue(struct xhci_ctrl *hc, uint32_t type, uint64_t parameter, uint32_t slot)
{
    uint32_t *trb;

    if (hc->command_running) {
        return -1;
    }
    if (hc->command_aborting) {
        if (!hc->command_stop_seen || (op_r32(hc, XHCI_CRCR) & CRCR_CRR)) {
            return -1;
        }
        hc->command_aborting = 0;
        op_w32(hc, XHCI_CRCR,
               (uint32_t)trb_addr(trb_at(hc->cmd_ring, hc->cmd_enqueue)) | hc->cmd_cycle);
        op_w32(hc, XHCI_CRCR + 4, phys_hi(trb_addr(trb_at(hc->cmd_ring, hc->cmd_enqueue))));
    }

    trb = trb_at(hc->cmd_ring, hc->cmd_enqueue);
    hc->command_trb = trb_addr(trb);
    trb[0] = (uint32_t)(parameter & 0xFFFFFFFFu);
    trb[1] = (uint32_t)(parameter >> 32);
    trb[2] = 0;
    /* The slot goes in the top byte, the endpoint in bits 16 to 20. */
    trb[3] = ((type & TRB_TYPE_MASK) << TRB_TYPE_SHIFT) | ((slot & 0xFFu) << TRB_SLOT_SHIFT) |
             (slot & 0x1F0000u) | hc->cmd_cycle;

    hc->cmd_enqueue++;
    if (hc->cmd_enqueue == XHCI_RING_TRBS - 1) {
        uint32_t *link = trb_at(hc->cmd_ring, hc->cmd_enqueue);

        link[0] = (uint32_t)trb_addr(hc->cmd_ring);
        link[1] = phys_hi(trb_addr(hc->cmd_ring));
        link[2] = 0;
        link[3] = (TRB_TYPE_LINK << TRB_TYPE_SHIFT) | TRB_TOGGLE | hc->cmd_cycle;
        hc->cmd_enqueue = 0;
        hc->cmd_cycle ^= TRB_CYCLE;
    }

    hc->command_running = 1;
    hc->command_finished = 0;
    hc->command_type = type;
    hc->command_deadline = hc->now_ms + XHCI_COMMAND_MS;
    doorbell_ring(hc, 0, 0);
    return 0;
}

/** `xhci_state_record`, with the controller's lock held. */
static void state_record(struct xhci_ctrl *hc)
{
    static int recorded;

    if (recorded || !hc->running) {
        return;
    }
    recorded = 1;
    klog(KLOG_WARN, "usb",
         "state: usbsts %x crcr %x iman %x erdp %x; command running %d finished %d aborting %d "
         "type %d; events at %d cycle %d",
         op_r32(hc, XHCI_USBSTS), op_r32(hc, XHCI_CRCR),
         r32(hc, hc->caps.rtsoff + XHCI_IR0 + IR_IMAN),
         r32(hc, hc->caps.rtsoff + XHCI_IR0 + IR_ERDP), hc->command_running, hc->command_finished,
         hc->command_aborting, (int)hc->command_type, (int)hc->event_index, (int)hc->event_cycle);
    klog(
        KLOG_WARN, "usb", "state: event ring at %x, the block there %x %x %x %x, the one before %x",
        (unsigned)trb_addr(hc->event_ring), trb_at(hc->event_ring, hc->event_index)[0],
        trb_at(hc->event_ring, hc->event_index)[1], trb_at(hc->event_ring, hc->event_index)[2],
        trb_at(hc->event_ring, hc->event_index)[3],
        trb_at(hc->event_ring, hc->event_index == 0 ? XHCI_RING_TRBS - 1 : hc->event_index - 1)[3]);
}

/** `xhci_command_done`, with the controller's lock held. */
static int command_done(struct xhci_ctrl *hc, struct usb_command_result *out)
{
    if (!hc->command_running && !hc->command_finished) {
        return -1;
    }
    if (hc->command_finished) {
        hc->command_finished = 0;
        if (out) {
            *out = hc->command_result;
        }
        return hc->command_result.status == USB_XFER_OK ? 1 : -1;
    }
    if (!hc->command_aborting && past(hc, hc->command_deadline)) {
        command_abort(hc);
    }
    return 0;
}

/**
 * Set Command Abort and log it, keeping the command in flight.
 *
 * The command's own completion may still arrive and give out a slot, so the
 * command stays the one a completion is matched against until that event or
 * the Command Ring Stopped event ends the abort.
 */
static void command_abort(struct xhci_ctrl *hc)
{
    hc->command_stop_seen = 0;
    hc->command_aborting = 1;
    op_w32(hc, XHCI_CRCR, CRCR_CA);
    op_w32(hc, XHCI_CRCR + 4, 0);
    klog(KLOG_ERR, "usb", "command: no answer; the ring was asked back");
}

/** `xhci_command_free`, with the controller's lock held. */
static int command_free(struct xhci_ctrl *hc)
{
    if (!hc->running || hc->command_running) {
        return 0;
    }
    if (hc->command_aborting && (!hc->command_stop_seen || (op_r32(hc, XHCI_CRCR) & CRCR_CRR))) {
        return 0;
    }
    return 1;
}

/** 1 for an event that `xhci_activity` counts, and 0 for a transfer that ended
 * well on an endpoint beside zero, as a report of a mouse does. */
static uint32_t event_is_activity(const uint32_t *trb)
{
    uint32_t code = (trb[2] >> TRB_COMPLETION_SHIFT) & 0xFFu;

    return ((trb[3] >> TRB_TYPE_SHIFT) & TRB_TYPE_MASK) != TRB_TYPE_TRANSFER_EVENT ||
           ((trb[3] >> 16) & 0x1Fu) <= 1u ||
           (code != TRB_COMPLETION_SUCCESS && code != TRB_COMPLETION_SHORT);
}

/** Whether completion `code` is one of the three a Stop Endpoint gives the
 * transfer it stops. */
static int code_stopped(uint32_t code)
{
    return code == TRB_COMPLETION_STOPPED || code == TRB_COMPLETION_STOPPED_LEN ||
           code == TRB_COMPLETION_STOPPED_SHORT;
}

/**
 * Take one event and act on it.
 *
 * A command's completion ends the command in flight, and a slot an Enable
 * Slot has just given out is recorded here, where its number arrives; a
 * completion for any block but the command's is ignored. A Command Ring
 * Stopped event follows earlier command completions and gives the dequeue
 * pointer, which need not be the outstanding command's address. It ends an
 * unanswered abort without replacing a completed result. A port change event
 * marks the ports for `port_scan`, which reads them at the end of the drain.
 *
 * An isochronous endpoint's transfer event goes to `iso_event`. Any other
 * transfer event gives its block's physical address; the block's ring
 * index finds the transfer, and the transfer's record says what the block was
 * to move. An event for a slot not in use, or for no transfer this driver
 * has, is stale and dropped, the second counted: reporting it would let a
 * slot handed to the next device be advanced by the last one's transfer. The
 * event the driver's own Stop Endpoint causes, for the block the endpoint was
 * on, a retired transfer's or none's as well, marks the endpoint stopped and
 * retires and delivers nothing, and its length is not a residual; the stop
 * command's completion is what the quiesce waits for. The bytes an IN
 * transfer moved through pages of the DMA pool are copied back before its
 * completion is queued.
 *
 * An event for a transfer's last block retires it, and so does a short packet
 * before the last block of a bulk or interrupt transfer, as Linux's
 * `finish_td` gives the transfer back there: the controller moves no more of
 * its bytes and goes on to the next transfer (4.10.1.1). A conforming
 * controller posts a second event on the way, for the last block, and QEMU
 * does not; it is passed over (`tail_ends`). An event for a control
 * transfer's data stage, a short packet's among them, or for a chained block
 * that completed whole, records what moved and waits for the last block's
 * event, which for a control transfer is the status stage's and always comes.
 *
 * A failure on the bus (a stall, a transaction, babble or split error) halts
 * the endpoint; one the controller found in the block itself puts it in the
 * Error state, from which a Set TR Dequeue alone moves it on (4.8.3). The
 * blocks after the failing one are not fetched until a reset with its
 * dequeue retires the transfer. The bytes moved are those through the block
 * before, and the failing block's own where the code has a residual. A
 * control transfer's status stage failing after its data stage answered
 * fails the transfer, though the bytes the data stage recorded stand. Each
 * transfer is reported once.
 */
static void event_dispatch(struct xhci_ctrl *hc, const uint32_t *trb)
{
    uint32_t type = (trb[3] >> TRB_TYPE_SHIFT) & TRB_TYPE_MASK;
    uint32_t code = (trb[2] >> TRB_COMPLETION_SHIFT) & 0xFFu;

    if (type == TRB_TYPE_COMMAND_COMPLETE) {
        if (code == TRB_COMPLETION_RING_STOPPED) {
            if (!hc->command_aborting) {
                return;
            }
            hc->command_stop_seen = 1;
        } else if (((uint64_t)trb[0] | ((uint64_t)trb[1] << 32)) != hc->command_trb) {
            return;
        }
        if (!hc->command_running) {
            return;
        }
        hc->command_running = 0;
        hc->command_finished = 1;
        hc->command_result.status =
            (code == TRB_COMPLETION_SUCCESS) ? USB_XFER_OK : USB_XFER_FAILED;
        hc->command_result.code = (int)code;
        hc->command_result.device = (int)((trb[3] >> TRB_SLOT_SHIFT) & 0xFFu);
        if (code != TRB_COMPLETION_SUCCESS) {
            klog(KLOG_DEBUG, "usb", "command: slot %d refused with code %d",
                 hc->command_result.device, (int)code);
        }
        if (hc->reconf.active && hc->command_type == TRB_TYPE_CONFIG_EP) {
            reconf_end(hc, hc->command_result.status == USB_XFER_OK);
        }
        if (hc->command_type == TRB_TYPE_ENABLE_SLOT && hc->command_result.status == USB_XFER_OK &&
            hc->command_result.device > 0 && hc->command_result.device <= (int)hc->nslots &&
            hc->pending_port >= 0) {
            struct xhci_slot *s = &hc->slots[hc->command_result.device];

            s->used = 1;
            s->port = hc->pending_port;
            s->speed = hc->pending_speed;
            s->where = hc->pending_where;
            s->hub_ports = 0;
            s->hub_multi_tt = 0;
            s->hub_think_time = 0;
            hc->pending_port = -1;
        }
        return;
    }
    if (type == TRB_TYPE_PORT_CHANGE) {
        hc->port_change = 1;
        return;
    }
    if (type == TRB_TYPE_TRANSFER_EVENT) {
        int device = (int)((trb[3] >> TRB_SLOT_SHIFT) & 0xFFu);
        uint32_t dci = (trb[3] >> 16) & 0x1Fu;
        uint32_t residual = trb[2] & 0xFFFFFFu;
        struct xhci_slot *s;
        struct xhci_td *t;
        uint32_t k, through, n;
        int last;

        if (device <= 0 || device > (int)hc->nslots || !hc->slots[device].used) {
            return;
        }
        s = &hc->slots[device];
        if (dci == 0 || dci >= XHCI_MAX_DCI || !s->ring[dci]) {
            return;
        }
        if (s->kind[dci].iso) {
            iso_event(hc, device, dci, trb);
            return;
        }
        if (code_stopped(code)) {
            s->ep_state[dci] = XHCI_EP_STOPPED;
            return;
        }
        if (tail_ends(s, dci, trb)) {
            return;
        }
        t = td_of_event(s, dci, trb, &k);
        if (!t) {
            s->dropped_events++;
            return;
        }
        s->tail[dci] = 0; /* events come in the ring's order */
        last = k + 1 == t->count;
        through = 0;
        for (n = 0; n <= k; n++) {
            through += t->len[n];
        }
        if (code == TRB_COMPLETION_SUCCESS || code == TRB_COMPLETION_SHORT) {
            if (t->outcome < 0) {
                t->moved = residual <= through ? through - residual : 0;
                if (t->control && !last && t->len[k] == 0) {
                    t->moved = 0; /* a setup block moves none of the data */
                }
                t->outcome = code == TRB_COMPLETION_SHORT ? USB_XFER_SHORT : USB_XFER_OK;
                t->code = (int)code;
            }
            if (last) {
                t->retired = 1;
                if (t->control && t->outcome == USB_XFER_OK) {
                    t->moved = t->total; /* the status stage's own bytes are none */
                }
            } else if (t->control || code == TRB_COMPLETION_SUCCESS) {
                return;
            } else {
                t->retired = 1;
                tail_begin(s, dci, t, k);
            }
        } else {
            uint32_t before = through - t->len[k];

            s->ep_state[dci] = (code == TRB_COMPLETION_STALL || code == TRB_COMPLETION_TXN_ERROR ||
                                code == TRB_COMPLETION_BABBLE || code == TRB_COMPLETION_SPLIT_ERROR)
                                   ? XHCI_EP_HALTED
                                   : XHCI_EP_ERROR;
            klog(KLOG_DEBUG, "usb", "endpoint: slot %d endpoint %u: transfer failed with code %u",
                 device, dci, code);
            if (t->outcome < 0) {
                t->moved = before;
                if ((code == TRB_COMPLETION_STALL || code == TRB_COMPLETION_TXN_ERROR) &&
                    residual <= t->len[k]) {
                    t->moved = before + (t->len[k] - residual);
                }
            }
            if (t->outcome < 0 || t->control) {
                t->outcome = code == TRB_COMPLETION_STALL ? USB_XFER_STALLED : USB_XFER_FAILED;
                t->code = (int)code;
            }
        }
        if (t->delivered) {
            return;
        }
        td_unbounce(t);
        completion_post(hc, device, dci, t);
        return;
    }
}

/**
 * Read each root port's connect bit, and for a port whose bit changed record
 * the time, by the driver's clock; `xhci_port_settled` measures the debounce
 * from that time. Called at the end of every drain, it reads the ports only
 * when a port change event has come since its last reading, while a connect
 * is inside its debounce, or PORT_POLL_MS after its last reading, and
 * otherwise costs no register access.
 *
 * The controller raises a port change event only when the change bits of a
 * port go from all clear to one set (xHCI 1.2, 4.19.2), so a reading clears
 * the bits it finds set over the neutral bits, as Linux's
 * `xhci_clear_port_change_bit` writes them (drivers/usb/host/xhci-hub.c:
 * 580-623), so that a reset under way is not written again. It leaves the
 * reset's bit to `xhci_port_reset_done` while a reset is under way, and on
 * any other port clears it too, as Linux's `port_event` clears a stray
 * C_RESET (drivers/usb/core/hub.c:5811-5813), since a bit left set would hold
 * back the port's later events. This is Linux's root hub: polled from a port
 * change event until no change is left (drivers/usb/host/xhci-ring.c:
 * 2124-2137, xhci-hub.c:1705-1708), and every quarter second by its timer
 * while it polls (drivers/usb/core/hcd.c:764-770). The quarter-second reading
 * here does not stop, so that a change the reset's bit hid from the events
 * is still read.
 */
static void port_scan(struct xhci_ctrl *hc)
{
    uint32_t i;
    uint32_t limit = hc->caps.max_ports;
    int settling = 0;

    if (!hc->port_change && !hc->port_settling && !past(hc, hc->port_scan_at)) {
        return;
    }
    hc->port_change = 0;
    hc->port_scan_at = hc->now_ms + PORT_POLL_MS;
    for (i = 0; i < limit; i++) {
        uint32_t value = r32(hc, portsc_offset(hc, (int)i));
        int now_connected = (value & PORTSC_CCS) ? 1 : 0;
        uint32_t clears;

        if (!now_connected) {
            hc->port_resetting[i] = 0;
        }
        clears = hc->port_resetting[i] ? PORTSC_SCAN_CLEARS : PORTSC_CHANGES;
        if (value & clears) {
            w32(hc, portsc_offset(hc, (int)i), (value & PORTSC_NEUTRAL) | (value & clears));
        }
        if ((value & PORTSC_CSC) || now_connected != hc->port_connected[i]) {
            hc->port_connects[i]++;
        }
        if (now_connected != hc->port_connected[i]) {
            hc->activity++;
            hc->port_connected[i] = (uint8_t)now_connected;
            hc->port_connect_at[i] = hc->now_ms;
        }
        if (now_connected && !past(hc, hc->port_connect_at[i] + PORT_DEBOUNCE_MS)) {
            settling = 1;
        }
    }
    hc->port_settling = settling;
}

/** `xhci_port_connected`, with the controller's lock held. */
static int port_connected(struct xhci_ctrl *hc, int port)
{
    if (port < 0 || (uint32_t)port >= hc->caps.max_ports) {
        return 0;
    }
    return hc->port_connected[port];
}

/** `xhci_port_settled`, with the controller's lock held. */
static int port_settled(struct xhci_ctrl *hc, int port)
{
    if (port < 0 || (uint32_t)port >= hc->caps.max_ports) {
        return 0;
    }
    if (!hc->port_connected[port]) {
        return 0;
    }
    return past(hc, hc->port_connect_at[port] + PORT_DEBOUNCE_MS) ? 1 : 0;
}

/**
 * In this order: the device's MSI capability, which is where the address and
 * the vector are written and which ends with the device's own enable; the
 * moderation interval to zero, because an interval the firmware left behind
 * would delay every event by that long; the interrupter's own enable; and
 * the controller's last. Nothing can be raised until the last two, so the
 * capability is written while the controller is quiet: a controller whose
 * firmware left MSI enabled with an address of its own would otherwise be
 * free to send a message, on the strength of enables just set, to wherever
 * that stale address points. `msi_on` is set before the enables, since the
 * controller answers a doorbell inside the write that rings it. The pending
 * bit is written back as zero: writing it as one clears it, and an interrupt
 * already pending is the handler's to acknowledge.
 */
static int interrupts_enable(struct xhci_ctrl *hc, uint8_t vector)
{
    uint32_t iman;

    hc->msi_on = 0;
    if (!hc->running) {
        return -1;
    }
    if (pci_msi_enable(&hc->pci, vector) != 0) {
        return -1;
    }
    hc->msi_on = 1;
    w32(hc, hc->caps.rtsoff + XHCI_IR0 + IR_IMOD, 0);
    iman = r32(hc, hc->caps.rtsoff + XHCI_IR0 + IR_IMAN);
    w32(hc, hc->caps.rtsoff + XHCI_IR0 + IR_IMAN, (iman & ~IMAN_IP) | IMAN_IE);
    op_w32(hc, XHCI_USBCMD, op_r32(hc, XHCI_USBCMD) | USBCMD_INTE);
    return 0;
}

int xhci_line_irq(struct xhci_ctrl *hc)
{
    if (!hc->running || hc->pci.irq < 1 || hc->pci.irq > 15) {
        return -1;
    }
    return (int)hc->pci.irq;
}

/**
 * The line is the one the firmware routed for the controller and wrote in
 * its configuration space, and reaches the processor through the I/O APIC
 * when one is in use and through the 8259 otherwise. It is level-triggered
 * and stays asserted until the handler clears `USBSTS.EINT` and `IMAN.IP`,
 * which `xhci_interrupt_ack` does; on the message path it clears `IMAN.IP`
 * alone. The Interrupt Disable bit is cleared because firmware that set MSI
 * up leaves it set.
 */
static int interrupts_enable_line(struct xhci_ctrl *hc)
{
    uint32_t iman;

    hc->line_on = 0;
    if (!hc->running || hc->pci.irq < 1 || hc->pci.irq > 15) {
        return -1;
    }
    pci_enable_interrupts(&hc->pci);
    hc->line_on = 1;
    w32(hc, hc->caps.rtsoff + XHCI_IR0 + IR_IMOD, 0);
    iman = r32(hc, hc->caps.rtsoff + XHCI_IR0 + IR_IMAN);
    w32(hc, hc->caps.rtsoff + XHCI_IR0 + IR_IMAN, (iman & ~IMAN_IP) | IMAN_IE);
    op_w32(hc, XHCI_USBCMD, op_r32(hc, XHCI_USBCMD) | USBCMD_INTE);
    return (int)hc->pci.irq;
}

/**
 * The interrupter's enable goes first and the capability after, so that no
 * message can be raised between the two. A controller on its line needs only
 * the enables cleared.
 */
static void interrupts_disable(struct xhci_ctrl *hc)
{
    uint32_t iman;

    if (!hc->msi_on && !hc->line_on) {
        return;
    }
    iman = r32(hc, hc->caps.rtsoff + XHCI_IR0 + IR_IMAN);
    w32(hc, hc->caps.rtsoff + XHCI_IR0 + IR_IMAN, iman & ~(IMAN_IE | IMAN_IP));
    op_w32(hc, XHCI_USBCMD, op_r32(hc, XHCI_USBCMD) & ~USBCMD_INTE);
    if (hc->msi_on) {
        pci_msi_disable(&hc->pci);
    }
    hc->msi_on = 0;
    hc->line_on = 0;
}

/** `xhci_interrupts_on`, with the controller's lock held. */
static int interrupts_on(struct xhci_ctrl *hc)
{
    return hc->msi_on || hc->line_on;
}

/**
 * `IMAN.IP` is written as one to clear it, and the enable bit beside it is
 * written back as it was read. On the line, `USBSTS.EINT` keeps the line
 * asserted, and 5.4.2 has it cleared before any pending bit; it is written
 * alone, since the other bits of that register are cleared by a one too and
 * a zero leaves them. A controller on messages has its status register left
 * alone. A look of the timer's does not call this: it has nothing to
 * acknowledge.
 */
static void interrupt_ack(struct xhci_ctrl *hc)
{
    uint32_t iman;

    if (!hc->running) {
        return;
    }
    if (hc->line_on) {
        op_w32(hc, XHCI_USBSTS, USBSTS_EINT);
    }
    iman = r32(hc, hc->caps.rtsoff + XHCI_IR0 + IR_IMAN);
    w32(hc, hc->caps.rtsoff + XHCI_IR0 + IR_IMAN, iman | IMAN_IP);
}

static int events_drain(struct xhci_ctrl *hc, int from_interrupt);

/**
 * With the acknowledgement first there is no window: whatever the controller
 * writes after it is either taken by this drain or raises an interrupt of its
 * own. The other way round, an event written between the drain and the
 * acknowledgement would wait for the timer's next look with no interrupt
 * coming for it.
 */
int xhci_interrupt_take(struct xhci_ctrl *hc)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int taken;

    interrupt_ack(hc);
    hc->drain_wanted = 0;
    taken = events_drain(hc, 1);
    spin_unlock_irqrestore(&hc->lock, flags);
    return taken;
}

/**
 * The same order as `xhci_interrupt_take`'s, in two calls: an event the
 * controller writes after the acknowledgement is taken by the drain still to
 * come, which writes the busy bit back whatever it takes, so the controller
 * raises its next interrupt only after that drain.
 */
int xhci_interrupt_note(struct xhci_ctrl *hc)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int running = hc->running;

    if (running) {
        interrupt_ack(hc);
        hc->drain_wanted = 1;
    }
    spin_unlock_irqrestore(&hc->lock, flags);
    return running;
}

/**
 * A block whose cycle bit matches is whole: the bit is read first and the
 * rest after it, with a barrier between. A transfer event that finds the
 * completion queue full, or completions waiting on the late list, stays on
 * the ring, unread, for the next pass, since
 * dropping it would leave whoever queued that transfer waiting for an answer
 * that never comes. One drain takes at most one ring's worth.
 *
 * The event ring's dequeue pointer is then written back with the busy bit,
 * after a drain that took events and after the first drain to follow an
 * interrupt's acknowledgement while the interrupter is on: the controller
 * sets that bit when it raises an interrupt and raises no other until the
 * bit is written back as one, so a drain that took nothing, because the
 * one before it took the event first, would otherwise leave the controller
 * silent from then on. A drain that took nothing, with no acknowledgement
 * before it, writes nothing: the bit it would clear is set
 * only by an interrupt whose events a drain took, which wrote it, or whose
 * acknowledgement is still to come and is followed by a drain that will.
 * Linux writes the pointer in its interrupt handler alone
 * (drivers/usb/host/xhci-ring.c:3139-3187).
 */
int xhci_drain(struct xhci_ctrl *hc, int *noted)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int from_interrupt = hc->drain_wanted;
    int taken;

    hc->drain_wanted = 0;
    taken = events_drain(hc, from_interrupt);
    spin_unlock_irqrestore(&hc->lock, flags);
    if (noted) {
        *noted = from_interrupt;
    }
    return taken;
}

/** The ring is not drained and nothing is reported here: a port whose change
 * the scan reads, and a connection still settling, are the next step's. */
int xhci_look(struct xhci_ctrl *hc, uint32_t milliseconds)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int found = 0;

    if (hc->running) {
        uint32_t before = hc->activity;

        advance(hc, milliseconds);
        port_scan(hc);
        found = hc->activity != before || hc->port_settling ||
                (trb_at(hc->event_ring, hc->event_index)[3] & TRB_CYCLE) == hc->event_cycle;
    }
    spin_unlock_irqrestore(&hc->lock, flags);
    return found;
}

int xhci_events(struct xhci_ctrl *hc)
{
    return xhci_drain(hc, 0);
}

/** The drain of `xhci_events`, after an interrupt's acknowledgement when
 * `from_interrupt`. The caller holds the lock. */
static int events_drain(struct xhci_ctrl *hc, int from_interrupt)
{
    uint32_t taken = 0;
    uint32_t *trb;

    if (!hc->running) {
        return 0;
    }

    for (;;) {
        trb = trb_at(hc->event_ring, hc->event_index);
        if ((trb[3] & TRB_CYCLE) != hc->event_cycle) {
            break;
        }
        xhci_barrier();
        if (((trb[3] >> TRB_TYPE_SHIFT) & TRB_TYPE_MASK) == TRB_TYPE_TRANSFER_EVENT &&
            (hc->late_head || hc->completion_head - hc->completion_tail >= XHCI_COMPLETIONS)) {
            break;
        }
        hc->activity += event_is_activity(trb);
        event_dispatch(hc, trb);
        taken++;
        hc->event_index++;
        if (hc->event_index == XHCI_RING_TRBS) {
            hc->event_index = 0;
            hc->event_cycle ^= TRB_CYCLE;
        }
        if (taken == XHCI_RING_TRBS) {
            break; /* a whole ring in one drain is enough for one turn */
        }
    }

    port_scan(hc);

    if (taken != 0 || (from_interrupt && (hc->msi_on || hc->line_on))) {
        uint64_t erdp = trb_addr(trb_at(hc->event_ring, hc->event_index));

        w32(hc, hc->caps.rtsoff + XHCI_IR0 + IR_ERDP, (uint32_t)erdp | ERDP_HANDLER);
        w32(hc, hc->caps.rtsoff + XHCI_IR0 + IR_ERDP + 4, phys_hi(erdp));
    }
    return (int)taken;
}

int xhci_start(struct xhci_ctrl *hc)
{
    uint32_t i;
    uint32_t slots_enabled;
    uint32_t polls;

    hc->running = 0;
    hc->msi_on = 0; /* a controller being started has no interrupter yet */
    for (i = 0; i < XHCI_RING_TRBS * TRB_WORDS; i++) {
        hc->cmd_ring[i] = 0;
        hc->event_ring[i] = 0;
    }
    for (i = 0; i < hc->nslots + 1; i++) {
        hc->dcbaa[i] = 0;
    }
    hc->cmd_enqueue = 0;
    hc->cmd_cycle = TRB_CYCLE;
    hc->event_index = 0;
    hc->event_cycle = TRB_CYCLE;
    hc->command_running = 0;
    hc->command_finished = 0;
    hc->command_aborting = 0;
    hc->command_stop_seen = 0;
    hc->pending_port = -1;
    hc->completion_head = 0;
    hc->completion_tail = 0;
    hc->drain_wanted = 0;
    late_empty(hc);
    if (hc->reconf.active) {
        reconf_end(hc, 0); /* gives back what the command was to install */
    }
    for (i = 0; i <= hc->nslots; i++) {
        uint32_t j;

        hc->slots[i].used = 0;
        for (j = 0; j < XHCI_MAX_DCI; j++) {
            hc->slots[i].open[j] = 0;
        }
    }
    for (i = 0; i < hc->caps.max_ports; i++) {
        hc->port_deadline[i] = 0;
        hc->port_connect_at[i] = 0;
        hc->port_connected[i] = 0;
        hc->port_resetting[i] = 0;
    }
    hc->port_change = 1;
    hc->port_settling = 0;
    hc->port_scan_at = hc->now_ms;

    /* Entry 0 of the context base array is the scratchpad array's address. */
    if (hc->caps.scratchpads != 0) {
        hc->dcbaa[0] = (uint64_t)hc->scratchpad_array_phys;
    }

    slots_enabled = hc->nslots;
    op_w32(hc, XHCI_CONFIG, slots_enabled);

    op_w32(hc, XHCI_DCBAAP, (uint32_t)hc->dcbaa_phys);
    op_w32(hc, XHCI_DCBAAP + 4, phys_hi(hc->dcbaa_phys));

    op_w32(hc, XHCI_CRCR, (uint32_t)trb_addr(hc->cmd_ring) | CRCR_RCS);
    op_w32(hc, XHCI_CRCR + 4, phys_hi(trb_addr(hc->cmd_ring)));

    hc->erst[0] = (uint32_t)trb_addr(hc->event_ring);
    hc->erst[1] = phys_hi(trb_addr(hc->event_ring));
    hc->erst[2] = XHCI_RING_TRBS;
    hc->erst[3] = 0;
    w32(hc, hc->caps.rtsoff + XHCI_IR0 + IR_ERSTSZ, 1);
    w32(hc, hc->caps.rtsoff + XHCI_IR0 + IR_ERDP, (uint32_t)trb_addr(hc->event_ring));
    w32(hc, hc->caps.rtsoff + XHCI_IR0 + IR_ERDP + 4, phys_hi(trb_addr(hc->event_ring)));
    w32(hc, hc->caps.rtsoff + XHCI_IR0 + IR_ERSTBA, (uint32_t)virt_to_phys(hc->erst));
    w32(hc, hc->caps.rtsoff + XHCI_IR0 + IR_ERSTBA + 4, phys_hi(virt_to_phys(hc->erst)));

    xhci_barrier(); /* every table is written before the controller runs */
    op_w32(hc, XHCI_USBCMD, op_r32(hc, XHCI_USBCMD) | USBCMD_RS);
    for (polls = 0; polls < XHCI_HALT_POLLS; polls++) {
        if (!(op_r32(hc, XHCI_USBSTS) & USBSTS_HCH)) {
            break;
        }
        hc->io->udelay(XHCI_POLL_US);
    }
    if (op_r32(hc, XHCI_USBSTS) & USBSTS_HCH) {
        hc->err = "the controller would not start";
        return -1;
    }

    /* A port without power reports no device, whatever is plugged in. */
    for (i = 0; i < hc->caps.max_ports; i++) {
        if (!(r32(hc, portsc_offset(hc, (int)i)) & PORTSC_PP)) {
            portsc_write(hc, (int)i, PORTSC_PP);
        }
    }

    hc->running = 1;
    hc->err = "none";
    return 0;
}

void xhci_release(struct xhci_ctrl *hc)
{
    if (!hc->legacy_taken) {
        return;
    }
    w32(hc, hc->legacy_offset + LEGCTLSTS, hc->legacy_saved_ctl);
    w32(hc, hc->legacy_offset, r32(hc, hc->legacy_offset) & ~LEGSUP_OS_OWNED);
    hc->legacy_taken = 0;
    klog(KLOG_INFO, "usb", "handoff: the controller was given back to the firmware");
}

/** `xhci_stop`, with the controller's lock held. */
static void stop(struct xhci_ctrl *hc)
{
    uint32_t polls;

    if (!hc->running) {
        xhci_release(hc);
        return;
    }
    hc->running = 0;
    op_w32(hc, XHCI_USBCMD, op_r32(hc, XHCI_USBCMD) & ~(USBCMD_RS | USBCMD_INTE));
    for (polls = 0; polls < XHCI_HALT_POLLS; polls++) {
        if (op_r32(hc, XHCI_USBSTS) & USBSTS_HCH) {
            break;
        }
        hc->io->udelay(XHCI_POLL_US);
    }
    if (!(op_r32(hc, XHCI_USBSTS) & USBSTS_HCH)) {
        klog(KLOG_WARN, "usb", "stop: the controller would not halt");
        return;
    }
    klog(KLOG_INFO, "usb", "stop: the controller is halted");
}

/** A context entry, whose size the controller decides. */
static uint32_t *context_entry(struct xhci_ctrl *hc, void *base, uint32_t index)
{
    return (uint32_t *)base + index * (hc->caps.context_size / sizeof(uint32_t));
}

/** Zero a context entry, whatever size the controller uses. */
static void context_clear(struct xhci_ctrl *hc, uint8_t *base, uint32_t index)
{
    uint32_t *entry = context_entry(hc, base, index);
    uint32_t i;

    for (i = 0; i < hc->caps.context_size / 4u; i++) {
        entry[i] = 0;
    }
}

/**
 * The largest packet endpoint zero takes, by the device's speed.
 *
 * Low and high speed have one answer each. A full-speed device may take 8, 16,
 * 32 or 64 bytes and does not say which until it has been read, so 8 is
 * assumed and corrected once its descriptor arrives, which is what the
 * Evaluate Context command is for.
 */
static uint32_t default_packet_size(int speed)
{
    switch (speed) {
    case USB_SPEED_LOW:
        return 8;
    case USB_SPEED_HIGH:
        return 64;
    case USB_SPEED_SUPER:
        return 512;
    default:
        return 8;
    }
}

/**
 * The interval field the controller schedules from, derived from the interval
 * the device's endpoint descriptor gives.
 *
 * The two are not the same number and not even the same unit. A controller
 * counts in 125 microsecond units of two to the power of this field. A
 * low or full-speed device counts whole milliseconds, so its number is scaled
 * by eight and turned into a power; a high-speed device already gives a power,
 * one greater than the controller's.
 */
static uint32_t interval_for(int speed, int b_interval)
{
    uint32_t value = 0;

    if (b_interval <= 0) {
        b_interval = 1;
    }
    if (speed == USB_SPEED_HIGH || speed == USB_SPEED_SUPER) {
        value = (uint32_t)b_interval - 1u;
    } else {
        uint32_t frames = (uint32_t)b_interval;
        uint32_t power = 0;

        while ((1u << (power + 1)) <= frames) {
            power++;
        }
        value = power + 3u;
    }
    if (value > 15u) {
        value = 15u;
    }
    return value;
}

/**
 * The location is checked before the command, since a slot context with a
 * wrong route or translator would have the controller send the device's
 * packets to some other port. Which slot the controller will give is not
 * known until the command completes, so the location and speed are kept
 * against the command rather than a slot; `event_dispatch` records them in
 * the slot.
 */
static int device_open(struct xhci_ctrl *hc, const struct usb_location *where, int speed)
{
    if (where == 0 || where->root_port < 0 || (uint32_t)where->root_port >= hc->caps.max_ports) {
        return -1;
    }
    if (where->depth < 0 || where->depth > USB_TREE_TIERS) {
        return -1;
    }
    if ((where->route >> (4 * where->depth)) != 0) {
        return -1;
    }
    if (where->tt_device < 0 || where->tt_device > (int)hc->nslots || where->tt_port < 0 ||
        where->tt_port > 255) {
        return -1;
    }
    hc->pending_port = where->root_port;
    hc->pending_speed = speed;
    hc->pending_where = *where;
    return command_issue(hc, TRB_TYPE_ENABLE_SLOT, 0, 0);
}

/**
 * The three words of a slot context that say where a device is and what it
 * is, written the same way by every command whose input has a slot context.
 *
 * Word 0: the route string in bits 0 to 19, the speed in 20 to 23, the
 * multi-TT bit 25, the hub bit 26, and the index of the last endpoint
 * context in 27 to 31. Word 1: the root port in bits 16 to 23 and a hub's
 * port count in 24 to 31. Word 2: for a low or full-speed device below a
 * high-speed hub, the translating hub's slot in bits 0 to 7 and its port in
 * 8 to 15; for a high-speed hub, its think time in bits 16 and 17. The
 * multi-TT bit is set on a hub that translates per port, and on a device
 * below such a hub.
 */
static void slot_words(const struct xhci_slot *s, uint32_t *slot, uint32_t last_ctx)
{
    uint32_t multi = (s->hub_multi_tt || s->where.tt_multi) ? 1u : 0u;

    slot[0] = (last_ctx << 27) | ((uint32_t)s->speed << 20) | (multi << 25) |
              ((s->hub_ports != 0 ? 1u : 0u) << 26) | (s->where.route & 0xFFFFFu);
    slot[1] = ((uint32_t)(s->port + 1) << 16) | ((uint32_t)s->hub_ports << 24);
    slot[2] = ((uint32_t)s->where.tt_device & 0xFFu) | (((uint32_t)s->where.tt_port & 0xFFu) << 8) |
              (((uint32_t)s->hub_think_time & 3u) << 16);
}

/** `xhci_device_hub`, with the controller's lock held. */
static int device_hub(struct xhci_ctrl *hc, int device, int ports, int multi_tt, int think_time)
{
    uint32_t *control;
    uint32_t *slot;
    struct xhci_slot *s;
    uint32_t i;

    if (device <= 0 || device > (int)hc->nslots || !hc->slots[device].used || command_busy(hc)) {
        return -1;
    }
    if (ports < 1 || ports > 255 || think_time < 0 || think_time > 3) {
        return -1;
    }
    s = &hc->slots[device];
    s->hub_ports = ports;
    s->hub_multi_tt = multi_tt ? 1 : 0;
    s->hub_think_time = think_time;
    for (i = 0; i <= XHCI_MAX_DCI; i++) {
        context_clear(hc, hc->input_ctx, i);
    }
    control = context_entry(hc, hc->input_ctx, 0);
    control[1] = 0x1u; /* the slot context alone */
    slot = context_entry(hc, hc->input_ctx, 1);
    slot_words(s, slot, 1u);
    xhci_barrier();
    return command_issue(hc, TRB_TYPE_EVALUATE_CTX, (uint64_t)virt_to_phys(hc->input_ctx),
                         (uint32_t)device);
}

/** The pages of `dci`'s ring. */
static uint32_t ring_segs(const struct xhci_slot *s, uint32_t dci)
{
    return s->segs[dci] ? s->segs[dci] : 1u;
}

/** Page `n` of `dci`'s ring, as this kernel reaches it. */
static uint32_t *seg_virt(const struct xhci_slot *s, uint32_t dci, uint32_t n)
{
    return n == 0 ? s->ring[dci] : s->more[dci]->seg[n];
}

/** Page `n` of `dci`'s ring, as the controller reaches it. */
static uintptr_t seg_phys(const struct xhci_slot *s, uint32_t dci, uint32_t n)
{
    return n == 0 ? s->ring_phys[dci] : s->more[dci]->phys[n];
}

/*
 * A ring index names page `index / XHCI_EP_RING_TRBS`, block `index %
 * XHCI_EP_RING_TRBS`; the last block of each page is the Link to the next
 * page, the last page's back to the first, toggling the cycle.
 */

/** The block at ring index `at` of `dci`. */
static uint32_t *ring_block(const struct xhci_slot *s, uint32_t dci, uint32_t at)
{
    return trb_at(seg_virt(s, dci, at / XHCI_EP_RING_TRBS), at % XHCI_EP_RING_TRBS);
}

/** The controller's address of the block at ring index `at` of `dci`. */
static uint64_t ring_addr(const struct xhci_slot *s, uint32_t dci, uint32_t at)
{
    return (uint64_t)seg_phys(s, dci, at / XHCI_EP_RING_TRBS) +
           (uint64_t)(at % XHCI_EP_RING_TRBS) * TRB_WORDS * 4u;
}

/** The ring index after `at` of `dci`, past a Link. */
static uint32_t ring_next(const struct xhci_slot *s, uint32_t dci, uint32_t at)
{
    at++;
    if (at % XHCI_EP_RING_TRBS == XHCI_EP_RING_TRBS - 1) {
        at = (at / XHCI_EP_RING_TRBS + 1) % ring_segs(s, dci) * XHCI_EP_RING_TRBS;
    }
    return at;
}

/** The ring index of the block the controller names by `addr` on `dci`'s
 * ring, in `*at`: 0, or -1 when no page of the ring holds it. */
static int ring_index_of(const struct xhci_slot *s, uint32_t dci, uint64_t addr, uint32_t *at)
{
    uint32_t n;

    for (n = 0; n < ring_segs(s, dci); n++) {
        uint64_t off = addr - (uint64_t)seg_phys(s, dci, n);

        if (off < (uint64_t)(XHCI_EP_RING_TRBS - 1) * TRB_WORDS * 4u) {
            *at = n * XHCI_EP_RING_TRBS + (uint32_t)off / (TRB_WORDS * 4u);
            return 0;
        }
    }
    return -1;
}

/** Zero every page of `dci`'s ring and start it again at index 0, cycle 1,
 * with no transfer's end left on it. */
static void ring_clear(struct xhci_slot *s, uint32_t dci)
{
    uint32_t n, i;

    for (n = 0; n < ring_segs(s, dci); n++) {
        uint32_t *page = seg_virt(s, dci, n);

        for (i = 0; i < XHCI_EP_RING_TRBS * TRB_WORDS; i++) {
            page[i] = 0;
        }
    }
    s->enqueue[dci] = 0;
    s->cycle[dci] = TRB_CYCLE;
    s->tail[dci] = 0;
}

/** How many records endpoint `dci` has, or would have once taken. */
static int td_count(const struct xhci_slot *s, uint32_t dci)
{
    return dci < XHCI_TD_DCI && s->tds[dci] ? s->tds[dci] : XHCI_TD_RECORDS;
}

/** Give back what `r` holds, and empty it. */
static void res_free(struct xhci_ctrl *hc, struct xhci_ep_res *r)
{
    uint32_t n;

    if (r->ring) {
        dma_page_free(hc, r->ring);
    }
    if (r->more) {
        for (n = 1; n < XHCI_ISO_RING_SEGS; n++) {
            if (r->more->seg[n]) {
                dma_page_free(hc, r->more->seg[n]);
            }
        }
        kfree(r->more);
    }
    if (r->td) {
        late_drop(hc, r->td, r->tds);
        td_bounce_free(r->td, (int)r->tds);
        kfree(r->td);
    }
    k_memset(r, 0, sizeof(*r));
}

/**
 * Take a ring and records for an endpoint into `r`: an isochronous one's
 * ring of XHCI_ISO_RING_SEGS pages and USB_ISO_IN_FLIGHT records, or one page
 * and XHCI_TD_RECORDS. The pages are not cleared. Returns 0, or -1 with
 * nothing taken.
 */
static int res_alloc(struct xhci_ctrl *hc, struct xhci_ep_res *r, int iso)
{
    uint32_t n;
    int ok;

    k_memset(r, 0, sizeof(*r));
    r->segs = iso ? XHCI_ISO_RING_SEGS : 1u;
    r->tds = iso ? USB_ISO_IN_FLIGHT : XHCI_TD_RECORDS;
    r->ring = (uint32_t *)dma_page(hc, &r->ring_phys);
    ok = r->ring != 0;
    if (ok && r->segs > 1) {
        r->more = (struct xhci_ring_more *)kzalloc(sizeof(*r->more));
        ok = r->more != 0;
        for (n = 1; ok && n < r->segs; n++) {
            r->more->seg[n] = (uint32_t *)dma_page(hc, &r->more->phys[n]);
            ok = r->more->seg[n] != 0;
        }
    }
    if (ok) {
        r->td = (struct xhci_td *)kzalloc(sizeof(struct xhci_td) * r->tds);
        ok = r->td != 0;
    }
    if (!ok) {
        res_free(hc, r);
        return -1;
    }
    return 0;
}

/** Move endpoint `dci`'s ring and records out of the slot into `r`. */
static void res_take(struct xhci_slot *s, uint32_t dci, struct xhci_ep_res *r)
{
    r->ring = s->ring[dci];
    r->ring_phys = s->ring_phys[dci];
    r->more = s->more[dci];
    r->segs = ring_segs(s, dci);
    r->td = s->td[dci];
    r->tds = (uint32_t)td_count(s, dci);
    s->ring[dci] = 0;
    s->ring_phys[dci] = 0;
    s->more[dci] = 0;
    s->segs[dci] = 0;
    s->td[dci] = 0;
    s->tds[dci] = 0;
}

/** Give endpoint `dci` the ring and records in `r`, which the slot then
 * owns; it had none. */
static void res_put(struct xhci_slot *s, uint32_t dci, struct xhci_ep_res *r)
{
    s->ring[dci] = r->ring;
    s->ring_phys[dci] = r->ring_phys;
    s->more[dci] = r->more;
    s->segs[dci] = (uint8_t)r->segs;
    s->td[dci] = r->td;
    s->tds[dci] = (uint8_t)r->tds;
    k_memset(r, 0, sizeof(*r));
}

/**
 * Take what a slot needs of memory: its device context and the ring of
 * endpoint zero, one page each, read by the controller at their physical
 * addresses, and that endpoint's transfer records, so that no request to the
 * device asks for them. What the slot has already is kept.
 *
 * @return 0, or -ENOMEM, with what was had kept for the next try.
 */
static int slot_pages(struct xhci_ctrl *hc, struct xhci_slot *s)
{
    if (!s->ctx) {
        s->ctx = (uint8_t *)dma_page(hc, &s->ctx_phys);
        if (!s->ctx) {
            return -ENOMEM;
        }
        k_memset(s->ctx, 0, 4096);
    }
    if (!s->ring[1]) {
        s->ring[1] = (uint32_t *)dma_page(hc, &s->ring_phys[1]);
        if (!s->ring[1]) {
            return -ENOMEM;
        }
    }
    if (!s->td[1]) {
        s->td[1] = kzalloc(sizeof(struct xhci_td) * XHCI_TD_RECORDS);
        if (!s->td[1]) {
            return -ENOMEM;
        }
    }
    return 0;
}

/**
 * Give back every page of a slot, and its transfer records. The controller
 * has finished with the slot by the time this runs, so nothing of its is left
 * pointing at them.
 */
static void slot_pages_free(struct xhci_ctrl *hc, struct xhci_slot *s)
{
    uint32_t i;

    for (i = 0; i < XHCI_MAX_DCI; i++) {
        struct xhci_ep_res r;

        res_take(s, i, &r);
        res_free(hc, &r);
        s->kind[i].iso = 0;
    }
    if (s->ctx) {
        dma_page_free(hc, s->ctx);
        s->ctx = 0;
        s->ctx_phys = 0;
    }
    for (i = 0; i < XHCI_TD_DCI; i++) {
        if (s->td[i]) {
            late_drop(hc, s->td[i], (uint32_t)td_count(s, i));
            td_bounce_free(s->td[i], td_count(s, i));
            kfree(s->td[i]);
            s->td[i] = 0;
        }
        s->tds[i] = 0;
    }
}

/**
 * The input context is one, shared by every command that takes one, so
 * nothing is written into it while a command is in flight: filling it and
 * then finding the command ring busy would rewrite what that command had
 * given the controller. The ring of endpoint zero and the device context are
 * cleared before the controller is given them, since a slot reused for a
 * second device would otherwise hand it the first device's blocks, which have
 * the cycle value the controller looks for and addresses that are no longer
 * anybody's. Endpoint zero begins as `ep_start` begins any other: running,
 * not being stopped and with its records free, whatever the slot's last
 * device left. A halt that device never had reset, or a stop it went before,
 * would otherwise refuse this one's first request.
 */
static int device_address(struct xhci_ctrl *hc, int device)
{
    uint32_t *control;
    uint32_t *slot;
    uint32_t *ep0;
    struct xhci_slot *s;
    uint32_t i;
    int k;

    if (device <= 0 || device > (int)hc->nslots || !hc->slots[device].used) {
        return -1;
    }
    if (command_busy(hc)) {
        return -1;
    }
    s = &hc->slots[device];
    if (slot_pages(hc, s) != 0) {
        return -ENOMEM;
    }

    for (i = 0; i <= XHCI_MAX_DCI; i++) {
        context_clear(hc, hc->input_ctx, i);
    }
    control = context_entry(hc, hc->input_ctx, 0);
    control[1] = 0x3u; /* the slot context and endpoint zero */

    slot = context_entry(hc, hc->input_ctx, 1);
    slot_words(s, slot, 1u);

    ep0 = context_entry(hc, hc->input_ctx, 2);
    ep0[1] = (4u << 3) | (3u << 1) | (default_packet_size(s->speed) << 16);
    s->max_packet[1] = default_packet_size(s->speed);
    ep0[2] = (uint32_t)s->ring_phys[1] | TRB_CYCLE;
    ep0[3] = phys_hi(s->ring_phys[1]);
    ep0[4] = 8;

    ring_clear(s, 1);
    for (i = 0; i < XHCI_MAX_DCI; i++) {
        context_clear(hc, s->ctx, i);
    }
    s->open[1] = 1;
    s->ep_state[1] = XHCI_EP_RUNNING;
    s->quiescing[1] = 0;
    for (k = 0; s->td[1] && k < td_count(s, 1); k++) {
        s->td[1][k].used = 0;
    }

    hc->dcbaa[device] = (uint64_t)s->ctx_phys;
    xhci_barrier();
    return command_issue(hc, TRB_TYPE_ADDRESS_DEVICE, (uint64_t)virt_to_phys(hc->input_ctx),
                         (uint32_t)device);
}

/** `xhci_device_packet_size`, with the controller's lock held. */
static int device_packet_size(struct xhci_ctrl *hc, int device, int max_packet)
{
    uint32_t *control;
    uint32_t *ep0;
    uint32_t i;

    if (device <= 0 || device > (int)hc->nslots || !hc->slots[device].used || command_busy(hc)) {
        return -1;
    }
    for (i = 0; i <= XHCI_MAX_DCI; i++) {
        context_clear(hc, hc->input_ctx, i);
    }
    control = context_entry(hc, hc->input_ctx, 0);
    control[1] = 0x2u; /* endpoint zero alone */
    ep0 = context_entry(hc, hc->input_ctx, 2);
    ep0[1] = (4u << 3) | (3u << 1) | ((uint32_t)max_packet << 16);
    if (max_packet > 0) {
        hc->slots[device].max_packet[1] = (uint32_t)max_packet;
    }
    xhci_barrier();
    return command_issue(hc, TRB_TYPE_EVALUATE_CTX, (uint64_t)virt_to_phys(hc->input_ctx),
                         (uint32_t)device);
}

/** `xhci_device_close`, with the controller's lock held. */
static int device_close(struct xhci_ctrl *hc, int device)
{
    uint32_t i;

    if (device <= 0 || device > (int)hc->nslots || !hc->slots[device].used) {
        return -1;
    }
    for (i = 0; i < XHCI_MAX_DCI; i++) {
        hc->slots[device].open[i] = 0;
    }
    return command_issue(hc, TRB_TYPE_DISABLE_SLOT, 0, (uint32_t)device);
}

/** `xhci_device_closed`, with the controller's lock held. */
static void device_closed(struct xhci_ctrl *hc, int device)
{
    uint32_t dci;

    if (device <= 0 || device > (int)hc->nslots) {
        return;
    }
    for (dci = 2; dci < XHCI_MAX_DCI; dci++) {
        if (hc->slots[device].used && hc->slots[device].kind[dci].iso) {
            iso_retire(hc, device, dci);
        }
    }
    hc->slots[device].used = 0;
    hc->dcbaa[device] = 0;
    slot_pages_free(hc, &hc->slots[device]);
}

/** `xhci_command_busy`, with the controller's lock held. */
static int command_busy(struct xhci_ctrl *hc)
{
    return hc->command_running || hc->command_aborting;
}

/** The device context index of an endpoint, or zero when it is out of reach. */
static uint32_t dci_of(const struct usb_endpoint *ep)
{
    uint32_t dci;

    if (ep->number < 0 || ep->number > 15) {
        return 0;
    }
    if (ep->number == 0) {
        return 1;
    }
    dci = (uint32_t)ep->number * 2u + (ep->direction == USB_DIR_IN ? 1u : 0u);
    return dci < XHCI_MAX_DCI ? dci : 0;
}

/**
 * The Interval of an isochronous endpoint's context: `bInterval` is the
 * exponent of its period, 1 to 16, in microframes at high speed and above
 * and in frames, eight microframes each, below it (USB 2.0, 9.6.6).
 */
static uint32_t iso_interval(int speed, int b_interval)
{
    uint32_t value;

    if (b_interval < 1) {
        b_interval = 1;
    }
    if (b_interval > 16) {
        b_interval = 16;
    }
    value = (uint32_t)b_interval - 1u;
    if (speed != USB_SPEED_HIGH && speed != USB_SPEED_SUPER) {
        value += 3u;
    }
    return value;
}

/**
 * Fill endpoint context `entry` for `ep` on slot `s`, its ring at
 * `ring_phys`, and in `kind` what the driver keeps of it.
 *
 * A bulk or interrupt endpoint retries a failed transaction three times; an
 * isochronous one never does (CErr 0), and its context carries its bandwidth:
 * at SuperSpeed the companion's bursts and Mult, at high speed the extra
 * transactions of `wMaxPacketSize` as Max Burst Size, and Max ESIT Payload,
 * which is also its Average TRB Length (xHCI 1.2, 6.2.3, 4.14.2).
 */
static void ep_fill(const struct xhci_slot *s, uint32_t *entry, const struct usb_endpoint *ep,
                    uintptr_t ring_phys, struct xhci_ep_kind *kind)
{
    uint32_t mp = (uint32_t)ep->max_packet & 0x7FFu;
    int in = ep->direction == USB_DIR_IN;

    k_memset(kind, 0, sizeof(*kind));
    if (ep->type == USB_EP_ISOCHRONOUS) {
        uint32_t burst = 0, mult = 0, esit;

        if (s->speed == USB_SPEED_SUPER) {
            burst = (uint32_t)ep->max_burst & 0xFu;
            mult = (uint32_t)ep->mult & 0x3u;
        } else if (s->speed == USB_SPEED_HIGH) {
            burst = (uint32_t)ep->mult & 0x3u;
        }
        esit = ep->max_esit_payload > 0 ? (uint32_t)ep->max_esit_payload
                                        : mp * (burst + 1u) * (mult + 1u);
        kind->iso = 1;
        kind->max_packet = mp;
        kind->interval = (uint8_t)iso_interval(s->speed, ep->interval);
        kind->burst = (uint8_t)burst;
        entry[0] = (mult << 8) | ((uint32_t)kind->interval << 16) | ((esit >> 16) << 24);
        entry[1] = ((in ? 5u : 1u) << 3) | (burst << 8) | (mp << 16);
        entry[4] = (esit & 0xFFFFu) | ((esit & 0xFFFFu) << 16);
    } else {
        uint32_t type = (ep->type == USB_EP_INTERRUPT) ? (in ? 7u : 3u) : (in ? 6u : 2u);

        kind->max_packet = ep->max_packet ? (uint32_t)ep->max_packet : 512u;
        kind->interval = (uint8_t)interval_for(s->speed, ep->interval);
        entry[0] = (uint32_t)kind->interval << 16;
        /* wMaxPacketSize bits 0-10 are the size; bits 11-12 are not used. */
        entry[1] = (type << 3) | (3u << 1) | (mp << 16);
        /* Average TRB Length, and Max ESIT Payload, the bandwidth. */
        entry[4] = (uint32_t)ep->max_packet | ((uint32_t)ep->max_packet << 16);
    }
    entry[2] = (uint32_t)ring_phys | TRB_CYCLE;
    entry[3] = phys_hi(ring_phys);
}

/** Whether endpoint `dci` of `s` already has the ring and records an
 * endpoint of its kind takes. */
static int res_fits(const struct xhci_slot *s, uint32_t dci, int iso)
{
    return s->ring[dci] && s->td[dci] && (ring_segs(s, dci) > 1) == (iso != 0) &&
           td_count(s, dci) == (iso ? USB_ISO_IN_FLIGHT : XHCI_TD_RECORDS);
}

/** Start endpoint `dci` of `s` afresh, as `kind` describes it: its ring
 * empty, its records free, running and with nothing skipped. */
static void ep_start(struct xhci_slot *s, uint32_t dci, const struct xhci_ep_kind *kind)
{
    int i;

    ring_clear(s, dci);
    s->open[dci] = 1;
    s->kind[dci] = *kind;
    s->max_packet[dci] = kind->max_packet;
    s->ep_state[dci] = XHCI_EP_RUNNING;
    s->quiescing[dci] = 0;
    s->skip[dci] = 0;
    s->order[dci] = 0;
    for (i = 0; i < td_count(s, dci); i++) {
        s->td[dci][i].used = 0;
    }
}

/**
 * The slot context's Context Entries is the highest index of any open
 * endpoint, this one included, since the controller takes no endpoint
 * context above it as valid. An endpoint reopened as another kind, bulk
 * where it was isochronous or the reverse, is given a new ring and records.
 */
static int endpoint_open(struct xhci_ctrl *hc, int device, const struct usb_endpoint *ep)
{
    uint32_t dci = dci_of(ep);
    uint32_t last_ctx = dci;
    uint32_t *control;
    uint32_t *slot;
    uint32_t i;
    struct xhci_slot *s;
    struct xhci_ep_kind kind;
    int iso = ep->type == USB_EP_ISOCHRONOUS;

    if (device <= 0 || device > (int)hc->nslots || !hc->slots[device].used || dci == 0 ||
        command_busy(hc)) {
        return -1;
    }
    s = &hc->slots[device];
    if (!res_fits(s, dci, iso)) {
        struct xhci_ep_res old, fresh;

        if (res_alloc(hc, &fresh, iso) != 0) {
            return -ENOMEM;
        }
        res_take(s, dci, &old);
        res_free(hc, &old);
        res_put(s, dci, &fresh);
    }

    for (i = 0; i <= XHCI_MAX_DCI; i++) {
        context_clear(hc, hc->input_ctx, i);
    }
    control = context_entry(hc, hc->input_ctx, 0);
    control[1] = 0x1u | (1u << dci); /* the slot context and this endpoint */

    for (i = dci + 1u; i < XHCI_MAX_DCI; i++) {
        if (s->open[i]) {
            last_ctx = i;
        }
    }
    slot = context_entry(hc, hc->input_ctx, 1);
    slot_words(s, slot, last_ctx);
    ep_fill(s, context_entry(hc, hc->input_ctx, dci + 1u), ep, s->ring_phys[dci], &kind);
    ep_start(s, dci, &kind);
    xhci_barrier();
    return command_issue(hc, TRB_TYPE_CONFIG_EP, (uint64_t)virt_to_phys(hc->input_ctx),
                         (uint32_t)device);
}

/** `xhci_endpoint_reset`, with the controller's lock held. */
static int endpoint_reset(struct xhci_ctrl *hc, int device, int endpoint)
{
    if (device <= 0 || device > (int)hc->nslots || endpoint <= 0 || endpoint >= XHCI_MAX_DCI) {
        return -1;
    }
    if (!hc->slots[device].used) {
        return -1;
    }
    return command_issue(hc, TRB_TYPE_RESET_EP, 0, (uint32_t)device | ((uint32_t)endpoint << 16));
}

/**
 * Put one block on an endpoint's ring, crossing a Link block to the next
 * page, and return the block written.
 *
 * `chain` puts the chain bit on a Link written here, so a transfer that goes
 * on past a page's end stays one transfer. `hold` writes the block with the
 * wrong cycle bit, to be published by its caller: the controller stops at it
 * until the caller flips the bit, which is how a transfer of several blocks
 * appears whole or not at all.
 */
static uint32_t *ring_put(struct xhci_ctrl *hc, int device, uint32_t dci, uint32_t w0, uint32_t w1,
                          uint32_t w2, uint32_t w3, int chain, int hold)
{
    struct xhci_slot *s = &hc->slots[device];
    uint32_t *trb = ring_block(s, dci, s->enqueue[dci]);

    trb[0] = w0;
    trb[1] = w1;
    trb[2] = w2;
    trb[3] = w3 | (hold ? (s->cycle[dci] ^ TRB_CYCLE) : s->cycle[dci]);
    s->enqueue[dci]++;
    if (s->enqueue[dci] % XHCI_EP_RING_TRBS == XHCI_EP_RING_TRBS - 1) {
        uint32_t *link = ring_block(s, dci, s->enqueue[dci]);
        uint32_t next = ring_next(s, dci, s->enqueue[dci] - 1u);
        int wraps = next == 0;
        uint64_t to = ring_addr(s, dci, next);

        /* The Link has the page's physical address, not the kernel's. */
        link[0] = (uint32_t)to;
        link[1] = (uint32_t)(to >> 32);
        link[2] = 0;
        link[3] = (TRB_TYPE_LINK << TRB_TYPE_SHIFT) | (wraps ? TRB_TOGGLE : 0u) |
                  (chain ? TRB_CHAIN : 0u) | s->cycle[dci];
        s->enqueue[dci] = next;
        if (wraps) {
            s->cycle[dci] ^= TRB_CYCLE;
        }
    }
    return trb;
}

/** The records of endpoint `dci`, or NULL for an endpoint that has none. */
static struct xhci_td *td_records(struct xhci_slot *s, uint32_t dci)
{
    if (dci >= XHCI_TD_DCI || !s->td[dci]) {
        return 0;
    }
    return s->td[dci];
}

/** Whether `t` is a transfer the controller may still reach. */
static int td_outstanding(const struct xhci_td *t)
{
    return t->used && !t->retired;
}

/** Give back the pages the `count` records `r` of one endpoint moved
 * pieces through, and their lists. */
static void td_bounce_free(struct xhci_td *r, int count)
{
    int i;
    uint32_t n;

    for (i = 0; i < count; i++) {
        if (!r[i].bounce) {
            continue;
        }
        for (n = 0; n < XHCI_TD_TRBS; n++) {
            if (r[i].bounce->page[n]) {
                free_kernel_frame(r[i].bounce->page[n]);
            }
        }
        kfree(r[i].bounce);
        r[i].bounce = 0;
    }
}

/* A transfer's pieces, one for each page-bounded part of its buffer: each
 * one's physical address and bytes. */
struct td_pieces {
    uintptr_t phys[XHCI_TD_TRBS];
    uint32_t len[XHCI_TD_TRBS];
    uint32_t n;
};

/* Where a walk of a record's pieces is: the bytes before the next piece in
 * its run, and the packet of the last piece walked. */
struct piece_walk {
    uint32_t within;
    uint32_t pkt;
};

/**
 * Step walk `w`, zeroed before the first piece, to piece `i` of record `t`,
 * of `len` bytes, and return the piece's place in its run: a transfer's
 * pieces lie one after another, an isochronous transfer's in its packets,
 * each packet a run of its own.
 */
static uint32_t piece_step(const struct xhci_td *t, struct piece_walk *w, uint32_t i, uint32_t len)
{
    uint32_t at;

    if (t->iso && (i == 0 || t->pkt[i] != w->pkt)) {
        w->within = 0;
    }
    w->pkt = t->iso ? t->pkt[i] : 0u;
    at = w->within;
    w->within += len;
    return at;
}

/** The kernel's address of the piece `piece_step` put at `at` in its run:
 * from `base`, or in its packet of an isochronous record. */
static uint8_t *piece_va(const struct xhci_td *t, const struct piece_walk *w, uint8_t *base,
                         uint32_t at)
{
    return t->iso ? t->iso->buffer + t->iso->packets[w->pkt].offset + at : base + at;
}

/**
 * Move the pieces `p` of record `t` that a controller taking only 32-bit
 * addresses cannot reach, those that end above 4 GiB, through its pages of
 * the DMA pool: a piece's `phys` becomes the page's address, an OUT piece is
 * copied in, and an IN piece's place is kept for `td_unbounce`. `base` is a
 * transfer's buffer, NULL for an IN transfer into page frames, whose pieces
 * are the frames; an isochronous record finds its pieces through its
 * packets. Returns 0, or -1 when a page could not be had, with nothing
 * given to the controller.
 */
static int td_bounce(struct xhci_ctrl *hc, struct xhci_td *t, uint8_t *base, int in,
                     struct td_pieces *p)
{
    struct xhci_bounce *b;
    uintptr_t *phys = p->phys;
    const uint32_t *len = p->len;
    uint32_t pieces = p->n;
    struct piece_walk w;
    uint32_t i, j;
    int need = 0;

    for (i = 0; !hc->dma64 && i < pieces; i++) {
        need |= (uint64_t)phys[i] + len[i] > XHCI_FOUR_GIB;
    }
    if (t->bounce) {
        t->bounce->pieces = 0;
    }
    if (!need) {
        return 0;
    }
    if (!t->bounce && !(t->bounce = kzalloc(sizeof(*t->bounce)))) {
        return -1;
    }
    b = t->bounce;
    w.within = 0;
    w.pkt = 0;
    for (i = 0; i < pieces; i++) {
        uint32_t off = piece_step(t, &w, i, len[i]);
        uint8_t *at = base ? piece_va(t, &w, base, off) : 0;

        b->to[i] = 0;
        b->frame[i] = 0;
        b->len[i] = len[i];
        if ((uint64_t)phys[i] + len[i] <= XHCI_FOUR_GIB) {
            continue;
        }
        if (!b->page[i] && !(b->page[i] = (uint8_t *)alloc_kernel_frame())) {
            return -1;
        }
        if (!at) {
            b->frame[i] = phys[i];
        } else if (in) {
            b->to[i] = at;
        } else {
            for (j = 0; j < len[i]; j++) {
                b->page[i][j] = at[j];
            }
        }
        phys[i] = (uintptr_t)virt_to_phys(b->page[i]);
    }
    b->pieces = pieces;
    return 0;
}

/** Copy the bytes an IN transfer moved into record `t`'s pages back to
 * where they belong, before its completion is posted: up to what moved, or
 * for an isochronous transfer up to what each packet moved. */
static void td_unbounce(struct xhci_td *t)
{
    struct xhci_bounce *b = t->bounce;
    struct piece_walk w;
    uint32_t i, j;

    w.within = 0;
    w.pkt = 0;
    for (i = 0; b && i < b->pieces; i++) {
        uint32_t at = piece_step(t, &w, i, b->len[i]);
        uint32_t limit = t->iso ? t->iso->packets[w.pkt].actual : t->moved, flags = 0;
        uint8_t *to = b->frame[i] ? kmap_cpu(b->frame[i], &flags) : b->to[i];

        for (j = 0; to && j < b->len[i] && at + j < limit; j++) {
            to[j] = b->page[i][j];
        }
        if (b->frame[i]) {
            kunmap_cpu(to, flags);
        }
    }
}

/** A free record of `dci`: unused, or retired and not held by its caller, and
 * not one whose completion waits in it (`completion_post`). */
static struct xhci_td *td_take(struct xhci_slot *s, uint32_t dci)
{
    struct xhci_td *r = td_records(s, dci);
    int i;

    if (!r) {
        return 0;
    }
    for (i = 0; i < td_count(s, dci); i++) {
        if (!r[i].late &&
            (!r[i].used || (r[i].retired && !r[i].held && (!r[i].iso || r[i].delivered)))) {
            return &r[i];
        }
    }
    return 0;
}

/** The outstanding transfer of `dci` with a block at ring index `at`, and
 * that block's place in it through `*k`. */
static struct xhci_td *td_at(struct xhci_slot *s, uint32_t dci, uint32_t at, uint32_t *k)
{
    struct xhci_td *r = td_records(s, dci);
    int i;
    uint32_t n;

    if (!r) {
        return 0;
    }
    for (i = 0; i < td_count(s, dci); i++) {
        if (!td_outstanding(&r[i])) {
            continue;
        }
        for (n = 0; n < r[i].count; n++) {
            if (r[i].idx[n] == at) {
                *k = n;
                return &r[i];
            }
        }
    }
    return 0;
}

/** The outstanding transfer of `dci` with the block transfer event `trb`
 * names, and that block's place in it through `*k`; NULL for none. */
static struct xhci_td *td_of_event(struct xhci_slot *s, uint32_t dci, const uint32_t *trb,
                                   uint32_t *k)
{
    uint32_t at;

    if (ring_index_of(s, dci, (uint64_t)trb[0] | ((uint64_t)trb[1] << 32), &at) != 0) {
        return 0;
    }
    return td_at(s, dci, at, k);
}

/**
 * A short packet in block `k` of `t`, not its last, has retired the transfer:
 * keep its blocks from `k` on from a new transfer (`ring_room`) until the
 * controller is past them, which the last one's event says, or any event for
 * a later transfer, or a stop with its dequeue. The controller still reads
 * them to find the transfer's end, and would stop at one written over, whose
 * cycle bit is the next lap's; and the last one's event names a block no
 * other transfer has. One tail an endpoint is enough, since the event that
 * begins one is past the tail before it.
 */
static void tail_begin(struct xhci_slot *s, uint32_t dci, const struct xhci_td *t, uint32_t k)
{
    s->tail[dci] = (uint16_t)(t->idx[k] + 1u);
    s->tail_last[dci] = (uint16_t)t->idx[t->count - 1u];
}

/** Whether transfer event `trb` of `dci` is the one for the last block of the
 * transfer a short packet retired, which ends its tail and says nothing
 * more. */
static int tail_ends(struct xhci_slot *s, uint32_t dci, const uint32_t *trb)
{
    uint32_t at;

    if (!s->tail[dci] ||
        ring_index_of(s, dci, (uint64_t)trb[0] | ((uint64_t)trb[1] << 32), &at) != 0 ||
        at != s->tail_last[dci]) {
        return 0;
    }
    s->tail[dci] = 0;
    return 1;
}

/** Whether ring index `at` of `dci` belongs to an outstanding transfer or
 * begins the tail of a retired one, which a walk forward from the enqueue
 * pointer meets before the rest of it. */
static int td_holds(struct xhci_slot *s, uint32_t dci, uint32_t at)
{
    uint32_t k;

    return s->tail[dci] == at + 1u || td_at(s, dci, at, &k) != 0;
}

/** Whether `dci`'s ring has room from where the next block goes for
 * `blocks` blocks and the Link after them, none of them a block of a
 * transfer still outstanding or of a retired one's tail. */
static int ring_room(struct xhci_slot *s, uint32_t dci, uint32_t blocks)
{
    uint32_t at = s->enqueue[dci];
    uint32_t i;

    if (blocks + 1 > ring_segs(s, dci) * (XHCI_EP_RING_TRBS - 1)) {
        return 0;
    }
    for (i = 0; i < blocks + 1; i++) {
        if (td_holds(s, dci, at)) {
            return 0;
        }
        at = ring_next(s, dci, at);
    }
    return 1;
}

/**
 * The physical address of `va`, for a controller that reads memory by its
 * physical address: i686's identity window's addresses as they are, any
 * other through the kernel directory; 0 for one that has no frame.
 */
static uintptr_t td_phys(uintptr_t va)
{
    if (va < HARD_MEMORY_LIMIT) {
        return va;
    }
    return paging_virt_to_phys(va);
}

/**
 * Set `*p` to the pieces of `transfer`: the page-bounded parts of its buffer,
 * or, with `frames` not NULL, a piece in each of those page frames from its
 * start, the last one's what is left. Returns 0, or -1 for more pieces than a
 * record holds, or a page of the buffer without a frame.
 */
static int pieces_of(const struct usb_transfer *transfer, const uintptr_t *frames,
                     struct td_pieces *p)
{
    uint32_t most = transfer->setup != 0 ? XHCI_TD_TRBS - 2 : XHCI_TD_TRBS;
    uint32_t off, chunk;

    p->n = 0;
    for (off = 0; off < transfer->length; off += chunk) {
        uintptr_t va = frames ? 0 : (uintptr_t)transfer->buffer + off;

        chunk = PAGE_SIZE - (uint32_t)(va & (PAGE_SIZE - 1));
        if (chunk > transfer->length - off) {
            chunk = transfer->length - off;
        }
        if (p->n == most) {
            return -1;
        }
        p->phys[p->n] = frames ? frames[p->n] : td_phys(va);
        if (p->phys[p->n] == 0) {
            return -1;
        }
        p->len[p->n] = chunk;
        p->n++;
    }
    return 0;
}

/**
 * The TD size field of a block: the packets of the transfer left after it,
 * counted in the endpoint's packet size, at most 31, and 0 on the last
 * block (xHCI 1.2, 4.11.2.4).
 */
static uint32_t td_size(uint32_t total, uint32_t through, uint32_t max_packet, int last)
{
    uint32_t packets, sent, left;

    if (last || max_packet == 0) {
        return 0;
    }
    packets = (total + max_packet - 1) / max_packet;
    sent = through / max_packet;
    left = packets > sent ? packets - sent : 0;
    return left > 31 ? 31 : left;
}

/**
 * Write the pieces `p` of `transfer` on endpoint `dci` of `device` as record
 * `t`'s blocks, and return the first: a bulk or interrupt transfer's Normal
 * blocks, the first written with its cycle bit wrong, or a control
 * transfer's data stage, a Data Stage block and a Normal block chained to it
 * for each further piece (4.11.2.2). Each block but the last has the chain
 * bit and, going IN, an event on a short packet; the last has an event;
 * each has the packets left after it, except a control transfer's lone data
 * block (4.10.1.1.2, 4.11.7).
 */
static uint32_t *put_pieces(struct xhci_ctrl *hc, int device, uint32_t dci, struct xhci_td *t,
                            const struct usb_transfer *transfer, const struct td_pieces *p)
{
    struct xhci_slot *s = &hc->slots[device];
    int control = transfer->setup != 0;
    int in = transfer->direction == USB_DIR_IN;
    uint32_t i, through = 0;
    uint32_t *first = 0, *trb;

    for (i = 0; i < p->n; i++) {
        int last = i + 1 == p->n;
        uint32_t type = control && i == 0 ? TRB_TYPE_DATA : TRB_TYPE_NORMAL;
        uint32_t flags = (type << TRB_TYPE_SHIFT) | (control && i == 0 && in ? TRB_DIR_IN : 0u) |
                         (last ? TRB_IOC : (TRB_CHAIN | (in ? TRB_ISP : 0u)));
        uint32_t words = p->len[i]; /* the length and, above it, the packets left */

        through += p->len[i];
        if (!control || p->n > 1) {
            words |= td_size(transfer->length, through, s->max_packet[dci], last)
                     << TRB_TD_SIZE_SHIFT;
        }
        t->idx[t->count] = s->enqueue[dci];
        t->len[t->count] = p->len[i];
        t->count++;
        trb =
            ring_put(hc, device, dci, (uint32_t)p->phys[i], (uint32_t)((uint64_t)p->phys[i] >> 32),
                     words, flags, !last, !control && i == 0);
        if (i == 0) {
            first = trb;
        }
    }
    return first;
}

/**
 * A control transfer is a setup block, a data stage when there is data and
 * a status block, one record over them all, with an event on the data
 * stage's last block, which is the one that says how much came, and on the
 * status block, which is the transfer's last. A bulk or interrupt transfer
 * is a chain of Normal blocks. Both are written by `put_pieces`, a block
 * for each page-bounded piece of the buffer.
 *
 * The record and every translation are taken before a block is written, so
 * a transfer that cannot be described whole leaves the ring untouched: one
 * of more pieces than a record holds, and one whose blocks and Link would
 * wrap over their own start or reach a block still outstanding. The first
 * block is written with its cycle bit wrong, then the rest and a Link the
 * controller may cross after them, and the first block's cycle bit last, so
 * a running endpoint cannot fetch part of a transfer (4.11.7.1); the
 * doorbell follows. Endpoint zero is opened by `xhci_device_address` and not
 * by `xhci_endpoint_open`, so its records are taken here. `frames` is
 * `xhci_submit_frames`', and NULL for a transfer with a buffer.
 */
static int submit(struct xhci_ctrl *hc, int device, int endpoint,
                  const struct usb_transfer *transfer, const uintptr_t *frames)
{
    struct xhci_slot *s;
    struct xhci_td *t;
    uint32_t dci = (uint32_t)endpoint;
    struct td_pieces p;
    uint32_t blocks;
    uint32_t *first = 0;

    if (device <= 0 || device > (int)hc->nslots || dci == 0 || dci >= XHCI_MAX_DCI) {
        return -1;
    }
    s = &hc->slots[device];
    if (!s->used || !s->open[dci] || s->quiescing[dci] || s->kind[dci].iso) {
        return -1;
    }
    if (s->ep_state[dci] == XHCI_EP_HALTED || s->ep_state[dci] == XHCI_EP_ERROR) {
        return -1; /* nothing runs until the endpoint is reset or moved on */
    }
    if (pieces_of(transfer, frames, &p) != 0 || (transfer->setup == 0 && p.n == 0)) {
        return -1;
    }
    blocks = transfer->setup != 0 ? 2 + p.n : p.n;

    t = td_take(s, dci);
    if (!t) {
        return -1;
    }
    t->iso = 0;
    if (!ring_room(s, dci, blocks)) {
        return -1;
    }
    if (td_bounce(hc, t, frames ? 0 : transfer->buffer, transfer->direction == USB_DIR_IN, &p) !=
        0) {
        return -ENOMEM;
    }

    t->used = 1;
    t->retired = 0;
    t->held = 0;
    t->delivered = 0;
    t->control = transfer->setup != 0;
    t->outcome = -1;
    t->code = 0;
    t->generation = transfer->generation;
    t->total = transfer->length;
    t->moved = 0;
    t->count = 0;
    s->ep_state[dci] = XHCI_EP_RUNNING;

    if (transfer->setup != 0) {
        uint32_t setup_lo;
        uint32_t setup_hi;
        uint32_t trt = TRB_TRT_NO_DATA;

        setup_lo = (uint32_t)transfer->setup[0] | ((uint32_t)transfer->setup[1] << 8) |
                   ((uint32_t)transfer->setup[2] << 16) | ((uint32_t)transfer->setup[3] << 24);
        setup_hi = (uint32_t)transfer->setup[4] | ((uint32_t)transfer->setup[5] << 8) |
                   ((uint32_t)transfer->setup[6] << 16) | ((uint32_t)transfer->setup[7] << 24);
        if (transfer->length != 0) {
            trt = (transfer->direction == USB_DIR_IN) ? TRB_TRT_IN : TRB_TRT_OUT;
        }
        t->idx[t->count] = s->enqueue[dci];
        t->len[t->count] = 0;
        t->count++;
        first = ring_put(hc, device, dci, setup_lo, setup_hi, 8,
                         (TRB_TYPE_SETUP << TRB_TYPE_SHIFT) | TRB_IDT | trt, 0, 1);
        if (p.n > 0) {
            put_pieces(hc, device, dci, t, transfer, &p);
        }
        /* The status stage is IN unless the data stage is IN. */
        t->idx[t->count] = s->enqueue[dci];
        t->len[t->count] = 0;
        t->count++;
        ring_put(
            hc, device, dci, 0, 0, 0,
            (TRB_TYPE_STATUS << TRB_TYPE_SHIFT) | TRB_IOC |
                ((transfer->length != 0 && transfer->direction == USB_DIR_IN) ? 0u : TRB_DIR_IN),
            0, 0);
    } else {
        first = put_pieces(hc, device, dci, t, transfer, &p);
    }

    xhci_barrier();
    first[3] ^= TRB_CYCLE;
    doorbell_ring(hc, (uint32_t)device, dci);
    return 0;
}

/** Fill `c` with the completion of the transfer of record `t`, of `dci` of
 * `device`, as its events left it. */
static void completion_fill(struct xhci_ctrl *hc, int device, uint32_t dci, const struct xhci_td *t,
                            struct usb_completion *c)
{
    c->hc = hc;
    c->device = device;
    c->endpoint = (int)dci;
    c->status = t->outcome;
    c->code = t->code;
    c->length = t->total;
    c->residual = t->total > t->moved ? t->total - t->moved : 0;
    c->generation = t->generation;
    c->iso = t->iso;
}

/**
 * Report the transfer of record `t`, of `dci` of `device`, once: queue its
 * completion for `xhci_poll`, or, when the queue is full or older completions
 * wait behind it already, put the record itself at the end of the late list,
 * so that completions are taken in the order they were posted. It needs no
 * memory, as Linux puts the request itself on its list
 * (`usb_hcd_giveback_urb`, drivers/usb/core/hcd.c), so none is lost.
 */
static void completion_post(struct xhci_ctrl *hc, int device, uint32_t dci, struct xhci_td *t)
{
    t->delivered = 1;
    if (!hc->late_head && hc->completion_head - hc->completion_tail < XHCI_COMPLETIONS) {
        completion_fill(hc, device, dci, t,
                        &hc->completions[hc->completion_head % XHCI_COMPLETIONS]);
        hc->completion_head++;
        return;
    }
    t->late = 1;
    t->late_next = 0;
    t->device = device;
    t->dci = dci;
    if (hc->late_tail) {
        hc->late_tail->late_next = t;
    } else {
        hc->late_head = t;
    }
    hc->late_tail = t;
}

/** Take the records `r`, `count` of them, off the late list before they are
 * freed. The endpoint is closed, and whoever closed it answers for a transfer
 * that was not reported. */
static void late_drop(struct xhci_ctrl *hc, struct xhci_td *r, uint32_t count)
{
    struct xhci_td **at = &hc->late_head;

    hc->late_tail = 0;
    while (*at) {
        struct xhci_td *t = *at;

        if (t >= r && t < r + count) {
            t->late = 0;
            *at = t->late_next;
        } else {
            hc->late_tail = t;
            at = &t->late_next;
        }
    }
}

/** Empty the late list, as a restart empties the queue. */
static void late_empty(struct xhci_ctrl *hc)
{
    struct xhci_td *t;

    for (t = hc->late_head; t; t = t->late_next) {
        t->late = 0;
    }
    hc->late_head = 0;
    hc->late_tail = 0;
}

/** The packets of an isochronous transfer of `count`, as a mask. */
static uint32_t iso_all(int count)
{
    return count >= 32 ? 0xFFFFFFFFu : (1u << count) - 1u;
}

/**
 * The oldest record of endpoint `dci` that the controller may still reach,
 * or with `undelivered` the oldest not yet reported; NULL when there is
 * none. Only an isochronous endpoint's records are ordered; another's all
 * have order 0.
 */
static struct xhci_td *td_oldest(struct xhci_slot *s, uint32_t dci, int undelivered)
{
    struct xhci_td *r = td_records(s, dci);
    struct xhci_td *best = 0;
    int i;

    for (i = 0; r && i < td_count(s, dci); i++) {
        if (!r[i].used || (undelivered ? r[i].delivered : r[i].retired)) {
            continue;
        }
        if (!best || (int32_t)(r[i].order - best->order) < 0) {
            best = &r[i];
        }
    }
    return best;
}

/** Mark the packets of `mask` in record `t` whose outcome is not in as
 * missed: failed, with no bytes. */
static void iso_miss(struct xhci_td *t, uint32_t mask)
{
    int k;

    for (k = 0; k < t->iso->count; k++) {
        if ((mask & ~t->done) & (1u << k)) {
            t->iso->packets[k].actual = 0;
            t->iso->packets[k].status = USB_XFER_FAILED;
        }
    }
    t->done |= mask;
}

/** Report isochronous record `t` of `dci` once: its bytes copied back from
 * the DMA pool, its length and residual summed from its packets. */
static void iso_deliver(struct xhci_ctrl *hc, int device, uint32_t dci, struct xhci_td *t)
{
    uint32_t moved = 0;
    int k;

    if (t->delivered) {
        return;
    }
    for (k = 0; k < t->iso->count; k++) {
        moved += t->iso->packets[k].actual;
    }
    t->moved = moved;
    td_unbounce(t);
    completion_post(hc, device, dci, t);
}

/**
 * The controller is past every block of `dci` before packet `p` of record
 * `upto`, or with `upto` NULL past every block given: each older record is
 * retired, its packets with no outcome missed, and reported, oldest first,
 * and the packets of `upto` before `p` with no outcome are missed.
 *
 * Every isochronous TD asks for an event on its last block, and a controller
 * posts its events in ring order, so a packet with no outcome behind the
 * block an event names was skipped: a Missed Service Error names no TD, or
 * not reliably the one it skipped (Linux, xhci-ring.c, `skip_isoc_td`).
 */
static void iso_pass(struct xhci_ctrl *hc, int device, uint32_t dci, struct xhci_td *upto,
                     uint32_t p)
{
    struct xhci_slot *s = &hc->slots[device];
    struct xhci_td *r;

    while ((r = td_oldest(s, dci, 0)) != 0 && r != upto) {
        iso_miss(r, iso_all(r->iso->count));
        r->retired = 1;
        iso_deliver(hc, device, dci, r);
    }
    if (upto) {
        iso_miss(upto, (1u << p) - 1u);
    }
}

/** Whether the block a transfer event `trb` of `dci` names is the last of
 * a retired record still kept, as the second event of a short last packet
 * names it. */
static int iso_spent(struct xhci_slot *s, uint32_t dci, const uint32_t *trb)
{
    struct xhci_td *r = td_records(s, dci);
    uint32_t at;
    int i;

    if (!r || ring_index_of(s, dci, (uint64_t)trb[0] | ((uint64_t)trb[1] << 32), &at) != 0) {
        return 0;
    }
    for (i = 0; i < td_count(s, dci); i++) {
        if (r[i].used && r[i].retired && r[i].count > 0 && r[i].idx[r[i].count - 1] == at) {
            return 1;
        }
    }
    return 0;
}

/** Take an event of `dci` that names no outstanding record: a Stopped event
 * marks the endpoint stopped, the second event of a short last packet is
 * passed over, and any other is counted dropped. */
static void iso_unmatched(struct xhci_slot *s, uint32_t dci, const uint32_t *trb, int stopped)
{
    if (stopped) {
        s->ep_state[dci] = XHCI_EP_STOPPED;
    } else if (!iso_spent(s, dci, trb)) {
        s->dropped_events++;
    }
}

/** Whether the event for block `k` of record `t`, with completion `code`,
 * leaves the controller past the record: its last block, or a short packet
 * in its last packet. */
static int iso_ends(const struct xhci_td *t, uint32_t k, uint32_t code)
{
    return k + 1 == t->count || (code == TRB_COMPLETION_SHORT && t->pkt[k] == t->pkt[t->count - 1]);
}

/**
 * Take one transfer event of isochronous endpoint `dci`.
 *
 * A Ring Underrun or Overrun says the controller found the ring empty, which
 * leaves it running: the next doorbell goes on. After a Missed Service Error it
 * also says the packets given before the ring went empty were passed: those
 * before the block it names, where a controller of version 1.1 or later found
 * the ring empty, and every one when it names none, as an older controller does
 * (Linux, xhci-ring.c, `handle_tx_event`). Without one it ends nothing. A
 * Missed Service Error marks the endpoint `skip`, and the next event that names
 * a block settles which packets were skipped. An event for a block records its
 * packet's outcome once: the bytes that moved through the block, less the
 * residual, with a short packet's own count; a failure moves none, and a stall
 * or babble halts the endpoint and a block the controller could not run puts it
 * in the Error state. A real controller posts a second event for a short TD's
 * last block, and QEMU does not, so only the first counts. The event for a
 * record's last block retires it, and so does a short packet in its last
 * packet, after which the controller goes on to the next TD (xHCI 1.2,
 * 4.10.1.1); without that, a record whose last packet ends short before its
 * last block would never be free again under QEMU. A real controller's second
 * event then names a retired record's last block and is passed over, as Linux
 * passes over such a spurious event, or, once the record has been given again
 * at new blocks, names none and is counted dropped; it never names a later
 * transfer's, since the ring is longer than its records can fill. The record is
 * reported once each of its packets has an outcome. The Stopped event of a Stop
 * Endpoint marks the endpoint stopped and records nothing more.
 */
static void iso_event(struct xhci_ctrl *hc, int device, uint32_t dci, const uint32_t *trb)
{
    struct xhci_slot *s = &hc->slots[device];
    uint32_t code = (trb[2] >> TRB_COMPLETION_SHIFT) & 0xFFu;
    uint32_t residual = trb[2] & 0xFFFFFFu;
    int stopped = code_stopped(code);
    struct usb_iso_packet *pk;
    uint32_t k = 0, n, p, within = 0;
    struct xhci_td *t = td_of_event(s, dci, trb, &k);

    if (code == TRB_COMPLETION_UNDERRUN || code == TRB_COMPLETION_OVERRUN) {
        if (s->skip[dci]) {
            iso_pass(hc, device, dci, t, t ? t->pkt[k] : 0u);
            s->skip[dci] = 0;
        }
        return;
    }
    if (code == TRB_COMPLETION_MISSED) {
        s->skip[dci] = 1;
        return;
    }
    if (!t) {
        iso_unmatched(s, dci, trb, stopped);
        return;
    }
    p = t->pkt[k];
    iso_pass(hc, device, dci, t, p);
    s->skip[dci] = 0;
    if (stopped) {
        s->ep_state[dci] = XHCI_EP_STOPPED;
        return;
    }
    pk = &t->iso->packets[p];
    if (!(t->done & (1u << p))) {
        for (n = 0; n <= k; n++) {
            within += t->pkt[n] == p ? t->len[n] : 0u;
        }
        pk->actual = 0;
        if (code == TRB_COMPLETION_SUCCESS || code == TRB_COMPLETION_SHORT) {
            pk->actual = residual <= within ? within - residual : 0;
            pk->status = code == TRB_COMPLETION_SHORT ? USB_XFER_SHORT : USB_XFER_OK;
        } else {
            pk->status = code == TRB_COMPLETION_STALL ? USB_XFER_STALLED : USB_XFER_FAILED;
            if (code == TRB_COMPLETION_STALL || code == TRB_COMPLETION_BABBLE) {
                s->ep_state[dci] = XHCI_EP_HALTED;
            } else if (code == TRB_COMPLETION_TRB_ERROR) {
                s->ep_state[dci] = XHCI_EP_ERROR;
            }
        }
        t->done |= 1u << p;
    }
    if (iso_ends(t, k, code)) {
        t->retired = 1;
    }
    if (t->done == iso_all(t->iso->count)) {
        iso_deliver(hc, device, dci, t);
    }
}

/**
 * Retire every transfer of isochronous endpoint `dci` and report, oldest
 * first, each not yet reported: failed, its packets with no outcome failed
 * with no bytes. For a stop, a reset with its dequeue, and a closed slot.
 */
static void iso_retire(struct xhci_ctrl *hc, int device, uint32_t dci)
{
    struct xhci_slot *s = &hc->slots[device];
    struct xhci_td *r;
    int i;

    while ((r = td_oldest(s, dci, 1)) != 0) {
        iso_miss(r, iso_all(r->iso->count));
        r->outcome = USB_XFER_FAILED;
        r->retired = 1;
        iso_deliver(hc, device, dci, r);
    }
    r = td_records(s, dci);
    for (i = 0; r && i < td_count(s, dci); i++) {
        if (r[i].used) {
            r[i].retired = 1;
        }
    }
    s->skip[dci] = 0;
}

/**
 * The bits of an Isoch block's last word that say when and how its TD goes:
 * the TD's bursts and the packets of its last burst, each less one, from its
 * packets of the endpoint's size (xHCI 1.2, 4.11.2.3, as Linux's
 * `xhci_get_burst_count` and `xhci_get_last_burst_packet_count`), on a
 * controller of version 1.0 or later; and the frame of packet `k`, the
 * transfer's start frame and the service intervals before it, or Start
 * Isoch ASAP when the transfer asks for it or the controller takes no Frame
 * ID (`cfc`).
 */
static uint32_t iso_head(struct xhci_ctrl *hc, const struct xhci_slot *s, uint32_t dci,
                         const struct usb_iso_transfer *xfer, uint32_t k)
{
    uint32_t mp = s->kind[dci].max_packet;
    uint32_t burst = s->kind[dci].burst;
    uint32_t packets = mp ? (xfer->packets[k].length + mp - 1u) / mp : 1u;
    uint32_t tbc = 0, tlbpc = 0, interval = s->kind[dci].interval;

    if (packets == 0) {
        packets = 1;
    }
    if (hc->caps.hciversion >= 0x100u) {
        if (s->speed == USB_SPEED_SUPER) {
            tbc = (packets + burst) / (burst + 1u) - 1u;
            tlbpc = packets % (burst + 1u) == 0 ? burst : packets % (burst + 1u) - 1u;
        } else {
            tlbpc = packets - 1u;
        }
    }
    if (interval > 15u) {
        interval = 15u;
    }
    return ((tbc & 0x3u) << TRB_TBC_SHIFT) | ((tlbpc & 0xFu) << TRB_TLBPC_SHIFT) |
           ((xfer->asap || !hc->cfc)
                ? TRB_SIA
                : ((xfer->frame + ((k << interval) >> 3)) & 0x7FFu) << TRB_FRAME_SHIFT);
}

/**
 * Lay transfer `xfer` out in pieces, one for each page-bounded part of each
 * packet and one for a packet of no bytes, into `p`, with each piece's
 * packet in `t->pkt`. Returns 0; -EINVAL for a packet outside the buffer or
 * more pieces than a record holds; -EFAULT for a page with no frame.
 */
static int iso_pieces(const struct usb_iso_transfer *xfer, struct xhci_td *t, struct td_pieces *p)
{
    int k;

    p->n = 0;
    for (k = 0; k < xfer->count; k++) {
        const struct usb_iso_packet *pk = &xfer->packets[k];
        uint32_t off = 0;

        if (pk->offset > xfer->length || pk->length > xfer->length - pk->offset) {
            return -EINVAL;
        }
        do {
            uintptr_t va = (uintptr_t)(xfer->buffer + pk->offset + off);
            uint32_t chunk = PAGE_SIZE - (uint32_t)(va & (PAGE_SIZE - 1));

            if (chunk > pk->length - off) {
                chunk = pk->length - off;
            }
            if (p->n == XHCI_TD_TRBS) {
                return -EINVAL;
            }
            p->phys[p->n] = td_phys(va);
            if (p->phys[p->n] == 0 && chunk != 0) {
                return -EFAULT;
            }
            p->len[p->n] = chunk;
            t->pkt[p->n] = (uint8_t)k;
            p->n++;
            off += chunk;
        } while (off < pk->length);
    }
    return 0;
}

/** Whether isochronous endpoint `dci`'s ring has room for `blocks` more
 * blocks behind its oldest outstanding transfer, whose records retire in
 * the order they were given, keeping one entry free. */
static int iso_room(struct xhci_slot *s, uint32_t dci, uint32_t blocks)
{
    struct xhci_td *oldest = td_oldest(s, dci, 0);
    uint32_t cap = ring_segs(s, dci) * (XHCI_EP_RING_TRBS - 1);
    uint32_t used = 0;

    if (oldest) {
        uint32_t from = oldest->idx[0], to = s->enqueue[dci];
        uint32_t a = from / XHCI_EP_RING_TRBS * (XHCI_EP_RING_TRBS - 1) + from % XHCI_EP_RING_TRBS;
        uint32_t b = to / XHCI_EP_RING_TRBS * (XHCI_EP_RING_TRBS - 1) + to % XHCI_EP_RING_TRBS;

        used = (b + cap - a) % cap;
    }
    return blocks + 1u <= cap - used;
}

/**
 * Write the pieces `p` of transfer `xfer` on isochronous endpoint `dci` as
 * record `t`'s blocks, and return the first, written with its cycle bit
 * wrong: for each packet an Isoch block and a Normal block chained to it for
 * each further piece, every block going IN asking for an event on a short
 * packet, and the packet's last asking for its event, blocked from raising
 * an interrupt but on the transfer's last packet (xHCI 1.2, 4.11.2.3,
 * 4.17.5).
 */
static uint32_t *iso_put(struct xhci_ctrl *hc, int device, uint32_t dci, struct xhci_td *t,
                         const struct usb_iso_transfer *xfer, const struct td_pieces *p)
{
    struct xhci_slot *s = &hc->slots[device];
    uint32_t in = dci & 1u;
    uint32_t i, through = 0;
    uint32_t *first = 0;

    for (i = 0; i < p->n; i++) {
        uint32_t k = t->pkt[i];
        int head = i == 0 || t->pkt[i - 1] != k;
        int tail = i + 1 == p->n || t->pkt[i + 1] != k;
        uint32_t w2, w3 = in ? TRB_ISP : 0u;
        uint32_t *trb;

        through = head ? p->len[i] : through + p->len[i];
        w2 = p->len[i] | (td_size(xfer->packets[k].length, through, s->kind[dci].max_packet, tail)
                          << TRB_TD_SIZE_SHIFT);
        w3 |= head ? (TRB_TYPE_ISOCH << TRB_TYPE_SHIFT) | iso_head(hc, s, dci, xfer, k)
                   : TRB_TYPE_NORMAL << TRB_TYPE_SHIFT;
        if (!tail) {
            w3 |= TRB_CHAIN;
        } else {
            w3 |= TRB_IOC;
            if ((int)k + 1 < xfer->count && hc->caps.hciversion >= 0x100u) {
                w3 |= TRB_BEI;
            }
        }
        t->idx[t->count] = s->enqueue[dci];
        t->len[t->count] = p->len[i];
        t->count++;
        trb = ring_put(hc, device, dci, (uint32_t)p->phys[i],
                       (uint32_t)((uint64_t)p->phys[i] >> 32), w2, w3, !tail, i == 0);
        if (i == 0) {
            first = trb;
        }
    }
    return first;
}

/**
 * The record, the pieces and every translation are taken before a block is
 * written, as for `xhci_submit`, and the first block's cycle bit is written
 * last, so the controller sees the transfer whole or not at all.
 */
static int iso_submit(struct xhci_ctrl *hc, int device, int endpoint,
                      const struct usb_iso_transfer *xfer)
{
    struct xhci_slot *s;
    struct xhci_td *t;
    uint32_t dci = (uint32_t)endpoint;
    struct td_pieces p;
    uint32_t *first;
    int k, rc;

    if (device <= 0 || device > (int)hc->nslots || endpoint < 2 || endpoint >= XHCI_MAX_DCI ||
        !xfer) {
        return -EINVAL;
    }
    s = &hc->slots[device];
    if (!s->used || !s->open[dci] || !s->kind[dci].iso) {
        return -EINVAL;
    }
    if (s->quiescing[dci] || s->ep_state[dci] == XHCI_EP_HALTED ||
        s->ep_state[dci] == XHCI_EP_ERROR) {
        return -EBUSY;
    }
    if (xfer->count < 1 || xfer->count > USB_ISO_MAX_PACKETS || !xfer->packets) {
        return -EINVAL;
    }
    t = td_take(s, dci);
    if (!t) {
        return -EBUSY;
    }
    t->iso = xfer;
    rc = iso_pieces(xfer, t, &p);
    if (rc != 0) {
        return rc;
    }
    if (!iso_room(s, dci, p.n)) {
        return -EBUSY;
    }
    if (td_bounce(hc, t, xfer->buffer, (int)(dci & 1u), &p) != 0) {
        return -ENOMEM;
    }

    t->used = 1;
    t->retired = 0;
    t->held = 0;
    t->delivered = 0;
    t->control = 0;
    t->outcome = USB_XFER_OK;
    t->code = 0;
    t->generation = xfer->generation;
    t->total = 0;
    t->moved = 0;
    t->count = 0;
    t->done = 0;
    t->order = s->order[dci]++;
    for (k = 0; k < xfer->count; k++) {
        xfer->packets[k].actual = 0;
        xfer->packets[k].status = USB_XFER_FAILED;
        t->total += xfer->packets[k].length;
    }
    s->ep_state[dci] = XHCI_EP_RUNNING;
    first = iso_put(hc, device, dci, t, xfer, &p);

    xhci_barrier();
    first[3] ^= TRB_CYCLE;
    doorbell_ring(hc, (uint32_t)device, dci);
    return 0;
}

/**
 * Settle the reconfiguration in flight once its command has answered. On
 * success each dropped endpoint gives back its ring and records and each
 * added one takes those made for it and starts; otherwise, and when the
 * slot has gone meanwhile, what was made is given back and the slot is as it
 * was.
 */
static void reconf_end(struct xhci_ctrl *hc, int success)
{
    uint32_t i;

    hc->reconf.active = 0;
    for (i = 2; i < XHCI_MAX_DCI; i++) {
        uint32_t bit = 1u << i;
        struct xhci_slot *s;
        struct xhci_ep_res old;

        if (!success || !hc->slots[hc->reconf.device].used) {
            if (hc->reconf.add & bit) {
                res_free(hc, &hc->reconf.res[i]);
            }
            continue;
        }
        s = &hc->slots[hc->reconf.device];
        if ((hc->reconf.drop | hc->reconf.add) & bit) {
            res_take(s, i, &old);
            res_free(hc, &old);
            s->open[i] = 0;
            s->kind[i].iso = 0;
        }
        if (hc->reconf.add & bit) {
            res_put(s, i, &hc->reconf.res[i]);
            ep_start(s, i, &hc->reconf.kind[i]);
        }
    }
}

/**
 * The masks of the endpoints `drop` and `add` name, by device context index,
 * into the reconfiguration's `drop` and `add`. Returns 0; -EINVAL for a dropped
 * handle outside 2 to 31 or not open, an added endpoint out of reach or of
 * control type, or one added twice; -EBUSY for a dropped endpoint with a
 * transfer the controller may still reach, whose ring would be given back under
 * the controller.
 */
static int reconf_masks(struct xhci_ctrl *hc, struct xhci_slot *s, const int *drop, int drops,
                        const struct usb_endpoint *add, int adds)
{
    uint32_t *dropmask = &hc->reconf.drop;
    uint32_t *addmask = &hc->reconf.add;
    uint32_t i;
    int n;

    *dropmask = 0;
    *addmask = 0;
    for (n = 0; n < drops; n++) {
        if (drop[n] < 2 || drop[n] >= XHCI_MAX_DCI || !s->open[drop[n]]) {
            return -EINVAL;
        }
        *dropmask |= 1u << drop[n];
    }
    for (n = 0; n < adds; n++) {
        uint32_t dci = dci_of(&add[n]);

        if (dci < 2 || add[n].type == USB_EP_CONTROL || (*addmask & (1u << dci))) {
            return -EINVAL;
        }
        *addmask |= 1u << dci;
    }
    for (i = 2; i < XHCI_MAX_DCI; i++) {
        if ((*dropmask & (1u << i)) && td_oldest(s, i, 0)) {
            return -EBUSY;
        }
    }
    return 0;
}

/** Make the rings and records of the endpoints `add` names, kept apart
 * from the slot and cleared. Returns 0, or -ENOMEM with none kept. */
static int reconf_take(struct xhci_ctrl *hc, const struct usb_endpoint *add, int adds)
{
    int n;
    uint32_t j;

    for (n = 0; n < adds; n++) {
        struct xhci_ep_res *r = &hc->reconf.res[dci_of(&add[n])];

        if (res_alloc(hc, r, add[n].type == USB_EP_ISOCHRONOUS) != 0) {
            while (n-- > 0) {
                res_free(hc, &hc->reconf.res[dci_of(&add[n])]);
            }
            return -ENOMEM;
        }
        k_memset(r->ring, 0, PAGE_SIZE);
        for (j = 1; j < r->segs; j++) {
            k_memset(r->more->seg[j], 0, PAGE_SIZE);
        }
    }
    return 0;
}

/** Fill the input context of a Configure Endpoint that drops the
 * reconfiguration's `drop` and adds the endpoints `add` names, whose rings
 * `reconf_take` made. */
static void reconf_input(struct xhci_ctrl *hc, const struct xhci_slot *s,
                         const struct usb_endpoint *add, int adds)
{
    uint32_t dropmask = hc->reconf.drop;
    uint32_t addmask = hc->reconf.add;
    uint32_t *control;
    uint32_t i, last = 1;
    int n;

    for (i = 0; i <= XHCI_MAX_DCI; i++) {
        context_clear(hc, hc->input_ctx, i);
    }
    control = context_entry(hc, hc->input_ctx, 0);
    control[0] = dropmask;
    control[1] = 0x1u | addmask;
    for (i = 2; i < XHCI_MAX_DCI; i++) {
        if ((s->open[i] && !(dropmask & (1u << i))) || (addmask & (1u << i))) {
            last = i;
        }
    }
    slot_words(s, context_entry(hc, hc->input_ctx, 1), last);
    for (n = 0; n < adds; n++) {
        uint32_t dci = dci_of(&add[n]);

        ep_fill(s, context_entry(hc, hc->input_ctx, dci + 1u), &add[n],
                hc->reconf.res[dci].ring_phys, &hc->reconf.kind[dci]);
    }
}

/**
 * The input context drops and adds in one command, and the slot context's
 * Context Entries is the highest index open once it has. The added
 * endpoints' rings and records are made first and kept apart from the slot,
 * since a dropped endpoint added again must keep its own until the
 * controller has agreed; `reconf_end` settles them when the command
 * answers.
 */
static int endpoints_reconfigure(struct xhci_ctrl *hc, int device, const int *drop, int drops,
                                 const struct usb_endpoint *add, int adds)
{
    struct xhci_slot *s;
    int rc;

    if (device <= 0 || device > (int)hc->nslots || !hc->slots[device].used || drops < 0 ||
        adds < 0 || drops + adds == 0 || (drops > 0 && !drop) || (adds > 0 && !add)) {
        return -EINVAL;
    }
    if (command_busy(hc) || hc->reconf.active) {
        return -EBUSY;
    }
    s = &hc->slots[device];
    rc = reconf_masks(hc, s, drop, drops, add, adds);
    if (rc == 0) {
        rc = reconf_take(hc, add, adds);
    }
    if (rc != 0) {
        return rc;
    }
    reconf_input(hc, s, add, adds);
    hc->reconf.active = 1;
    hc->reconf.device = device;
    xhci_barrier();
    if (command_issue(hc, TRB_TYPE_CONFIG_EP, (uint64_t)virt_to_phys(hc->input_ctx),
                      (uint32_t)device) != 0) {
        reconf_end(hc, 0);
        return -EBUSY;
    }
    return 0;
}

/** Completions are taken from the queue, then from the late list, which
 * holds only completions newer than any in the queue. */
static int completion_take(struct xhci_ctrl *hc, struct usb_completion *out)
{
    if (hc->completion_head != hc->completion_tail) {
        *out = hc->completions[hc->completion_tail % XHCI_COMPLETIONS];
        hc->completion_tail++;
        return 1;
    }
    if (hc->late_head) {
        struct xhci_td *t = hc->late_head;

        completion_fill(hc, t->device, t->dci, t, out);
        hc->late_head = t->late_next;
        if (!hc->late_head) {
            hc->late_tail = 0;
        }
        t->late = 0;
        return 1;
    }
    return 0;
}

/** The record of the transfer submitted under `generation` on `device`, or
 * NULL when the driver has none. */
static struct xhci_td *td_by_generation(struct xhci_ctrl *hc, int device, uint32_t generation)
{
    struct xhci_slot *s;
    uint32_t dci;
    int i;

    if (device <= 0 || device > (int)hc->nslots || !hc->slots[device].used) {
        return 0;
    }
    s = &hc->slots[device];
    for (dci = 1; dci < XHCI_TD_DCI; dci++) {
        struct xhci_td *r = s->td[dci];

        if (!r) {
            continue;
        }
        for (i = 0; i < td_count(s, dci); i++) {
            if (r[i].used && r[i].generation == generation) {
                return &r[i];
            }
        }
    }
    return 0;
}

/** `xhci_td_retired`, with the controller's lock held. */
static int td_retired(struct xhci_ctrl *hc, int device, uint32_t generation)
{
    struct xhci_td *t = td_by_generation(hc, device, generation);

    if (!t) {
        return -1;
    }
    return t->retired ? 1 : 0;
}

/** `xhci_td_hold`, with the controller's lock held. */
static int td_hold(struct xhci_ctrl *hc, int device, uint32_t generation)
{
    struct xhci_td *t = td_by_generation(hc, device, generation);

    if (!t) {
        return -1;
    }
    t->held = 1;
    return 0;
}

/** `xhci_td_release`, with the controller's lock held. */
static void td_release(struct xhci_ctrl *hc, int device, uint32_t generation)
{
    struct xhci_td *t = td_by_generation(hc, device, generation);

    if (t) {
        t->held = 0;
        if (t->retired) {
            t->used = 0; /* nothing answers for this generation again */
        }
    }
}

/* The EP State field, the low bits of an endpoint context's first word,
 * which the controller writes at each change of the endpoint's state (xHCI
 * 1.2, 6.2.3); 0 is Disabled, which a context this driver zeroed also reads. */
#define EP_CTX_STATE_MASK    7u
#define EP_CTX_STATE_RUNNING 1u
#define EP_CTX_STATE_HALTED  2u
#define EP_CTX_STATE_STOPPED 3u
#define EP_CTX_STATE_ERROR   4u

/**
 * `xhci_endpoint_state`, with the controller's lock held: the state in the
 * endpoint's output context, which decides the commands the controller
 * takes, or this driver's own record when the context gives none. A failed
 * transfer's completion code does not say on every controller whether the
 * endpoint halted, so the context is read, as Linux's
 * xhci_requires_manual_halt_cleanup does.
 */
static int endpoint_state(struct xhci_ctrl *hc, int device, int endpoint)
{
    struct xhci_slot *s;

    if (device <= 0 || device > (int)hc->nslots || endpoint <= 0 || endpoint >= XHCI_MAX_DCI ||
        !hc->slots[device].used) {
        return -1;
    }
    s = &hc->slots[device];
    if (s->ctx && s->open[endpoint]) {
        switch (*(volatile uint32_t *)context_entry(hc, s->ctx, (uint32_t)endpoint) &
                EP_CTX_STATE_MASK) {
        case EP_CTX_STATE_RUNNING:
            return XHCI_EP_RUNNING;
        case EP_CTX_STATE_HALTED:
            return XHCI_EP_HALTED;
        case EP_CTX_STATE_STOPPED:
            return XHCI_EP_STOPPED;
        case EP_CTX_STATE_ERROR:
            return XHCI_EP_ERROR;
        default:
            break;
        }
    }
    return s->ep_state[endpoint];
}

/** `xhci_endpoint_quiescing`, with the controller's lock held. */
static void endpoint_quiescing(struct xhci_ctrl *hc, int device, int endpoint, int on)
{
    if (device <= 0 || device > (int)hc->nslots || endpoint <= 0 || endpoint >= XHCI_MAX_DCI) {
        return;
    }
    hc->slots[device].quiescing[endpoint] = on ? 1 : 0;
}

/** `xhci_endpoint_stop`, with the controller's lock held. */
static int endpoint_stop(struct xhci_ctrl *hc, int device, int endpoint)
{
    if (device <= 0 || device > (int)hc->nslots || endpoint <= 0 || endpoint >= XHCI_MAX_DCI ||
        !hc->slots[device].used) {
        return -1;
    }
    return command_issue(hc, TRB_TYPE_STOP_EP, 0, (uint32_t)device | ((uint32_t)endpoint << 16));
}

/**
 * The entry this driver writes next still has the cycle bit opposite to the
 * driver's, so the controller pointed there finds nothing to fetch until the
 * driver writes it; the driver's own enqueue and cycle stay as they are.
 */
static int endpoint_dequeue_here(struct xhci_ctrl *hc, int device, int endpoint)
{
    struct xhci_slot *s;
    uint64_t where;

    if (device <= 0 || device > (int)hc->nslots || endpoint <= 0 || endpoint >= XHCI_MAX_DCI ||
        !hc->slots[device].used || !hc->slots[device].ring[endpoint]) {
        return -1;
    }
    s = &hc->slots[device];
    where = ring_addr(s, (uint32_t)endpoint, s->enqueue[endpoint]) | (uint64_t)s->cycle[endpoint];
    return command_issue(hc, TRB_TYPE_SET_TR_DEQUEUE, where,
                         (uint32_t)device | ((uint32_t)endpoint << 16));
}

/**
 * The input context drops the endpoint and adds it with the context that the
 * controller has of it, but for the state and the place on the ring, which are
 * the controller's and the driver's own, as Linux's `xhci_endpoint_reset` does
 * (drivers/usb/host/xhci.c, `xhci_endpoint_copy`). An isochronous endpoint has
 * no toggle, and the control endpoint begins each transfer with its own.
 */
static int endpoint_toggle_reset(struct xhci_ctrl *hc, int device, int endpoint)
{
    struct xhci_slot *s;
    const volatile uint32_t *was;
    uint32_t *control, *entry;
    uint32_t dci = (uint32_t)endpoint, i, last = 1;
    uint64_t where;

    if (device <= 0 || device > (int)hc->nslots || endpoint < 2 || endpoint >= XHCI_MAX_DCI ||
        !hc->slots[device].used || command_busy(hc)) {
        return -1;
    }
    s = &hc->slots[device];
    if (!s->ctx || !s->open[dci] || s->kind[dci].iso || td_oldest(s, dci, 0)) {
        return -1;
    }
    for (i = 0; i <= XHCI_MAX_DCI; i++) {
        context_clear(hc, hc->input_ctx, i);
    }
    control = context_entry(hc, hc->input_ctx, 0);
    control[0] = 1u << dci;
    control[1] = 0x1u | (1u << dci);
    for (i = 2; i < XHCI_MAX_DCI; i++) {
        if (s->open[i]) {
            last = i;
        }
    }
    slot_words(s, context_entry(hc, hc->input_ctx, 1), last);
    was = context_entry(hc, s->ctx, dci);
    entry = context_entry(hc, hc->input_ctx, dci + 1u);
    where = ring_addr(s, dci, s->enqueue[dci]) | (uint64_t)s->cycle[dci];
    entry[0] = was[0] & ~EP_CTX_STATE_MASK;
    entry[1] = was[1];
    entry[2] = (uint32_t)where;
    entry[3] = (uint32_t)(where >> 32);
    entry[4] = was[4];
    s->ep_state[dci] = XHCI_EP_RUNNING;
    xhci_barrier();
    return command_issue(hc, TRB_TYPE_CONFIG_EP, (uint64_t)virt_to_phys(hc->input_ctx),
                         (uint32_t)device);
}

/** `xhci_endpoint_retire_all`, with the controller's lock held. */
static void endpoint_retire_all(struct xhci_ctrl *hc, int device, int endpoint)
{
    struct xhci_td *r;
    int i;

    if (device <= 0 || device > (int)hc->nslots || endpoint <= 0 || endpoint >= XHCI_MAX_DCI ||
        !hc->slots[device].used) {
        return;
    }
    if (hc->slots[device].kind[endpoint].iso) {
        iso_retire(hc, device, (uint32_t)endpoint);
        hc->slots[device].ep_state[endpoint] = XHCI_EP_STOPPED;
        return;
    }
    r = td_records(&hc->slots[device], (uint32_t)endpoint);
    if (!r) {
        return;
    }
    for (i = 0; i < td_count(&hc->slots[device], (uint32_t)endpoint); i++) {
        if (r[i].used) {
            r[i].retired = 1;
        }
    }
    hc->slots[device].tail[endpoint] = 0;
    hc->slots[device].ep_state[endpoint] = XHCI_EP_STOPPED;
}

/** `xhci_dropped_events`, with the controller's lock held. */
static uint32_t dropped_events(struct xhci_ctrl *hc, int device)
{
    if (device <= 0 || device > (int)hc->nslots) {
        return 0;
    }
    return hc->slots[device].dropped_events;
}

/*
 * The calls of xhci.h after bring-up. Each takes the controller's lock with
 * interrupts off around the driver's own function of the same name, so that
 * no two meet inside the rings, the slots or the completion queue. The lock
 * is not held across calls: what a caller learns from one, such as whether a
 * command is busy, holds until its next call only because the passes alone,
 * one at a time, issue commands and drain the events that end them.
 */

int xhci_port_status(struct xhci_ctrl *hc, int port, struct usb_port_status *out)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = port_status(hc, port, out);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

int xhci_port_connected(struct xhci_ctrl *hc, int port)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = port_connected(hc, port);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

uint32_t xhci_port_connects(struct xhci_ctrl *hc, int port)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    uint32_t n = 0;

    if (port >= 0 && (uint32_t)port < hc->caps.max_ports) {
        n = hc->port_connects[port];
        if (r32(hc, portsc_offset(hc, port)) & PORTSC_CSC) {
            n++; /* the next scan counts it */
        }
    }
    spin_unlock_irqrestore(&hc->lock, flags);
    return n;
}

int xhci_port_settled(struct xhci_ctrl *hc, int port)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = port_settled(hc, port);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

int xhci_port_reset_begin(struct xhci_ctrl *hc, int port)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = port_reset_begin(hc, port);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

int xhci_port_reset_done(struct xhci_ctrl *hc, int port)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = port_reset_done(hc, port);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

void xhci_advance(struct xhci_ctrl *hc, uint32_t milliseconds)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);

    advance(hc, milliseconds);
    spin_unlock_irqrestore(&hc->lock, flags);
}

int xhci_command_issue(struct xhci_ctrl *hc, uint32_t type, uint64_t parameter, uint32_t slot)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = command_issue(hc, type, parameter, slot);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

int xhci_command_done(struct xhci_ctrl *hc, struct usb_command_result *out)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = command_done(hc, out);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

int xhci_command_free(struct xhci_ctrl *hc)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = command_free(hc);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

int xhci_command_busy(struct xhci_ctrl *hc)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = command_busy(hc);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

void xhci_state_record(struct xhci_ctrl *hc)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);

    state_record(hc);
    spin_unlock_irqrestore(&hc->lock, flags);
}

int xhci_interrupts_enable(struct xhci_ctrl *hc, uint8_t vector)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = interrupts_enable(hc, vector);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

int xhci_interrupts_enable_line(struct xhci_ctrl *hc)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = interrupts_enable_line(hc);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

void xhci_interrupts_disable(struct xhci_ctrl *hc)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);

    interrupts_disable(hc);
    spin_unlock_irqrestore(&hc->lock, flags);
}

int xhci_interrupts_on(struct xhci_ctrl *hc)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = interrupts_on(hc);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

uint32_t xhci_activity(struct xhci_ctrl *hc)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    uint32_t count = hc->activity;

    spin_unlock_irqrestore(&hc->lock, flags);
    return count;
}

void xhci_interrupt_ack(struct xhci_ctrl *hc)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);

    interrupt_ack(hc);
    spin_unlock_irqrestore(&hc->lock, flags);
}

void xhci_stop(struct xhci_ctrl *hc)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);

    stop(hc);
    spin_unlock_irqrestore(&hc->lock, flags);
}

int xhci_device_open(struct xhci_ctrl *hc, const struct usb_location *where, int speed)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = device_open(hc, where, speed);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

int xhci_device_address(struct xhci_ctrl *hc, int device)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = device_address(hc, device);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

int xhci_device_hub(struct xhci_ctrl *hc, int device, int ports, int multi_tt, int think_time)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = device_hub(hc, device, ports, multi_tt, think_time);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

int xhci_device_packet_size(struct xhci_ctrl *hc, int device, int max_packet)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = device_packet_size(hc, device, max_packet);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

int xhci_device_close(struct xhci_ctrl *hc, int device)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = device_close(hc, device);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

void xhci_device_closed(struct xhci_ctrl *hc, int device)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);

    device_closed(hc, device);
    spin_unlock_irqrestore(&hc->lock, flags);
}

int xhci_endpoint_open(struct xhci_ctrl *hc, int device, const struct usb_endpoint *endpoint)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = endpoint_open(hc, device, endpoint);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

int xhci_endpoint_reset(struct xhci_ctrl *hc, int device, int endpoint)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = endpoint_reset(hc, device, endpoint);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

int xhci_submit(struct xhci_ctrl *hc, int device, int endpoint, const struct usb_transfer *transfer)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = submit(hc, device, endpoint, transfer, 0);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

int xhci_submit_frames(struct xhci_ctrl *hc, int device, int endpoint,
                       const struct usb_transfer *transfer, const uintptr_t *frames)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = submit(hc, device, endpoint, transfer, frames);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

int xhci_iso_submit(struct xhci_ctrl *hc, int device, int endpoint,
                    const struct usb_iso_transfer *xfer)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = iso_submit(hc, device, endpoint, xfer);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

int xhci_endpoints_reconfigure(struct xhci_ctrl *hc, int device, const int *drop, int drops,
                               const struct usb_endpoint *add, int adds)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = endpoints_reconfigure(hc, device, drop, drops, add, adds);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

int xhci_poll(struct xhci_ctrl *hc, struct usb_completion *out)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = completion_take(hc, out);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

int xhci_td_retired(struct xhci_ctrl *hc, int device, uint32_t generation)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = td_retired(hc, device, generation);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

int xhci_td_hold(struct xhci_ctrl *hc, int device, uint32_t generation)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = td_hold(hc, device, generation);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

void xhci_td_release(struct xhci_ctrl *hc, int device, uint32_t generation)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);

    td_release(hc, device, generation);
    spin_unlock_irqrestore(&hc->lock, flags);
}

int xhci_endpoint_state(struct xhci_ctrl *hc, int device, int endpoint)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = endpoint_state(hc, device, endpoint);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

void xhci_endpoint_quiescing(struct xhci_ctrl *hc, int device, int endpoint, int on)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);

    endpoint_quiescing(hc, device, endpoint, on);
    spin_unlock_irqrestore(&hc->lock, flags);
}

int xhci_endpoint_stop(struct xhci_ctrl *hc, int device, int endpoint)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = endpoint_stop(hc, device, endpoint);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

int xhci_endpoint_dequeue_here(struct xhci_ctrl *hc, int device, int endpoint)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = endpoint_dequeue_here(hc, device, endpoint);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

int xhci_endpoint_toggle_reset(struct xhci_ctrl *hc, int device, int endpoint)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    int rc = endpoint_toggle_reset(hc, device, endpoint);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}

void xhci_endpoint_retire_all(struct xhci_ctrl *hc, int device, int endpoint)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);

    endpoint_retire_all(hc, device, endpoint);
    spin_unlock_irqrestore(&hc->lock, flags);
}

uint32_t xhci_dropped_events(struct xhci_ctrl *hc, int device)
{
    uint32_t flags = spin_lock_irqsave(&hc->lock);
    uint32_t rc = dropped_events(hc, device);

    spin_unlock_irqrestore(&hc->lock, flags);
    return rc;
}
