/*
 * xhci_hosttest.c: the xHCI driver against a model of a controller.
 *
 * QEMU's `qemu-xhci` is a controller that works. It resets when told, it has
 * no firmware holding it, it asks for no scratchpad pages and it puts its
 * registers where a driver expects them. A controller in a laptop may be an
 * Intel one behind firmware that still owns it, and no boot of QEMU or of a
 * machine can produce on demand a reset that never finishes, firmware that
 * never answers, or a request for more scratchpad pages than a kernel has.
 *
 * So the driver is compiled natively and given a model of a controller through
 * the interface it reaches registers by. Each row drives one step of bring-up
 * and checks what that step returned and what it left in the registers, not
 * what it printed.
 *
 * The kernel's `uintptr_t` is 32 bits and this host's pointers are 64, so an
 * address the driver stores for the controller is truncated here. The rows
 * check such an address for being non-zero and page-aligned, and truncation
 * changes neither.
 */

extern int printf(const char *fmt, ...);
extern int strcmp(const char *left, const char *right);

#include "../../rach2/sys/usb/xhci.h"

/* ---- the model ---- */

/* The model's registers, indexed by byte offset. There are enough to hold a
 * register at the far end of the 64 KiB aperture the driver maps, so a row
 * can put a capability list where its next step leaves the window. */
#define REGS 0x10010

static uint32_t reg[REGS];

/* Where this model's controller keeps things. A controller chooses these and
 * a driver must read them; the model puts them where a driver that assumed
 * the usual values would be wrong. */
#define CAPLENGTH 0x20
#define XECP      0x500
#define DBOFF     0x800
#define RTSOFF    0x900

#define OP(off) (CAPLENGTH + (off))

#define R_CAPLENGTH  0x00
#define R_HCSPARAMS1 0x04
#define R_HCSPARAMS2 0x08
#define R_HCCPARAMS1 0x10
#define R_DBOFF      0x14
#define R_RTSOFF     0x18

#define O_USBCMD   0x00
#define O_USBSTS   0x04
#define O_PAGESIZE 0x08

/* The bits this model answers on, named apart from the driver's own names for
 * them: the driver is included further down this file and defines its own. */
#define M_USBCMD_RS    0x1u
#define M_USBCMD_HCRST 0x2u
#define M_USBCMD_INTE  0x00000004u
#define M_USBSTS_HCH   0x1u
#define M_USBSTS_CNR   0x800u
#define M_USBSTS_EINT  0x8u

#define LEGSUP_BIOS_OWNED 0x00010000u
#define LEGSUP_OS_OWNED   0x01000000u
#define LEGCTL            (XECP + 4)
/* Doorbell zero, which is the command ring's. */
#define M_DOORBELL0       DBOFF

/* A port's status and control register, and the bits of it this model answers
 * on. The change bits and the enable bit are write-one-to-clear, so a careless
 * read-modify-write throws away a connect and disables the port. */
#define M_PORTSC(port)   (OP(0x400u) + (port) * 0x10u)
#define M_PORTSC_CCS     0x00000001u
#define M_PORTSC_PED     0x00000002u
#define M_PORTSC_PR      0x00000010u
#define M_PORTSC_PP      0x00000200u
#define M_PORTSC_CHANGES 0x00FE0000u
#define M_PORTSC_CSC     0x00020000u
#define M_PORTSC_PRC     0x00200000u

/* The command ring control register's bits: CS and CA are write-only, and CRR
 * is the controller's own. LEGCTL_EVENTS are the write-one-to-clear event bits
 * of the legacy control register. */
#define M_CRCR_CS     0x2u
#define M_CRCR_CA     0x4u
#define M_CRCR_CRR    0x8u
#define LEGCTL_EVENTS 0xE0000000u

/* What the controller does when doorbell 0 is rung, set after `xhci.c` is
 * included because it reads the driver's own rings. */
static void (*on_doorbell)(uint32_t target);
/* Called when the driver points the command ring somewhere, which is how this
 * model follows it after an abort. */
static void (*on_ring_moved)(void);
/* Called when a slot's endpoint doorbell is rung. */
static void (*on_endpoint_doorbell)(uint32_t slot, uint32_t dci);

/* What this run's controller does, set before each row: whether it halts when
 * told to, the microseconds of `model_udelay` so far, and the delay after
 * which it halts by itself, 0 for never. */
static int halts;
static uint32_t delayed_us;
static uint32_t halt_after_us;
/* Whether a command the driver issues is answered at all. */
static int command_completes;
/* Whether the controller starts when it is told to. */
static int starts;
/* Whether a port reset the driver asks for ever finishes. */
static int port_reset_completes;
/* Whether the controller stops its command ring when the driver sets CA,
 * whether it posts the Command Ring Stopped event then, and the aborts the
 * driver requested. */
static int abort_completes;
static int abort_posts_event;
static unsigned abort_requests;
static void model_command_stop(void);
/* How many waits the firmware takes before it gives the controller up, so a
 * driver that asks once and reads once fails where a driver that waits
 * passes. Then whether a reset finishes, whether CNR clears with it, and
 * whether the firmware answers a request for ownership at all. */
static int handoff_delay;
static int reset_completes;
static int cnr_clears;
static int handoff_answers;

/* Whether the driver read a register between asserting the reset and waiting
 * the millisecond an Intel controller needs. A driver that reads too early
 * gets garbage from hardware that has not finished starting, which no
 * emulator shows. */
static int awaiting_pause;
static int read_too_early;

/* The power state the model's function is in, 0 for D0 and 3 for D3. A
 * function the firmware parked in D3 answers its configuration space and
 * returns all ones from its registers, so reading them before waking it is
 * useless. */
static unsigned pm_state;

/* What the driver asked the bus for, so a row can require it. */
static int memory_space_enabled;
static int bus_master_enabled;
/* The class and subclass it searched for. */
static uint8_t searched_class;
static uint8_t searched_subclass;
/* Whether the controller keeps the OS-owned bit this kernel writes. */
static int accepts_os_claim;
/* How many waits the controller takes to become ready, and whether it ever
   does. */
static int cnr_delay;
static int becomes_ready;

/* How many times the capability list's head was read: a walk that never ends
 * reads it without limit, and one that gives up reads it a few times. */
static unsigned xecp_reads;
/* The reads of any port's PORTSC, which a drain makes only when it scans. */
static unsigned portsc_reads;

/** Read the register at byte offset `off`: all ones in D3, 0 past the model. */
static uint32_t model_r32(struct xhci_ctrl *hc, uint32_t off)
{
    if (awaiting_pause) {
        read_too_early = 1;
    }
    if (off == XECP || off == XECP + 8) {
        xecp_reads++;
    }
    if (off >= M_PORTSC(0) && off < M_PORTSC(16) && ((off - M_PORTSC(0)) % 0x10u) == 0) {
        portsc_reads++;
    }
    if (pm_state != 0) {
        return 0xFFFFFFFFu; /* a function in D3, answering nothing useful */
    }
    if (off >= REGS) {
        return 0;
    }
    return reg[off];
}

/*
 * The interrupter, as a controller works it: an event sets the pending bit and
 * the busy bit, and raises an interrupt only when the busy bit was clear and
 * both enables are set. The busy bit is cleared by the driver writing it back
 * as one, so a driver that writes it as zero hears nothing from its
 * controller after the first event. No machine can be made to show that on
 * demand.
 */
#define IR_BASE    (RTSOFF + 0x20u)
#define M_IMAN     (IR_BASE + 0x00u)
#define M_IMOD     (IR_BASE + 0x04u)
#define M_ERDP     (IR_BASE + 0x18u)
#define M_IMAN_IP  0x1u
#define M_IMAN_IE  0x2u
#define M_ERDP_EHB 0x8u

static int model_busy;    /* the event-handler-busy bit */
static int model_raises;  /* interrupts the controller has raised */
static int msi_vector;    /* the vector its capability was given, or -1 */
static int msi_refuses;   /* the device has no MSI capability */
static int model_irq;     /* the line the firmware routed, in configuration space */
static int intx_enabled;  /* the command register's interrupt disable bit cleared */
static int event_on_iman; /* post an event from inside the acknowledgement */

static void post_event(uint32_t type, uint32_t code, uint32_t slot, uint32_t param0);

/** Set the pending and busy bits for an event written, and count an interrupt
 * raised when the busy bit was clear and the interrupter can raise one. */
static void model_raise(void)
{
    int was_busy = model_busy;

    model_busy = 1;
    reg[M_IMAN] |= M_IMAN_IP;
    reg[OP(O_USBSTS)] |= M_USBSTS_EINT;
    if (was_busy) {
        return; /* the driver has not said it is finished with the last one */
    }
    if (!(reg[M_IMAN] & M_IMAN_IE)) {
        return;
    }
    if (!(reg[OP(O_USBCMD)] & M_USBCMD_INTE)) {
        return;
    }
    if (msi_vector < 0 && !intx_enabled) {
        return;
    }
    model_raises++;
}

/**
 * Write `v` to the register at byte offset `off`, with each register's own
 * rules. IMAN's pending bit and USBSTS's event bit are cleared by writing
 * them as one, and the rest of USBSTS is the controller's to set; ERDP's busy
 * bit written as one says the driver is finished with what it was given.
 * With `event_on_iman` an event is written from inside the acknowledgement,
 * the window that a handler that drained first would lose.
 *
 * HCRST clears itself when the reset has finished, and CNR stays set until
 * the controller says it is ready; a model that cleared both at once would
 * pass a driver that never looked at CNR. The firmware answers a request for
 * ownership by giving up its own claim, and one that never answers leaves its
 * bit set; a controller that drops the claim rather than taking it can clear
 * the firmware's bit and still not be this kernel's. A port whose reset
 * finishes enables itself and sets PRC; one whose reset never finishes keeps
 * PR set.
 *
 * A write to a doorbell past the first is a slot's endpoint doorbell, which
 * publishes a transfer; the slot is the register's distance from the first.
 * CRCR's CA and CS are written by software and read as zero, and CRR is the
 * controller's; a model that stored what was written would let a driver read
 * back its own abort request as an answer. LEGCTL's event bits are
 * write-one-to-clear and its enables ordinary, which lets a row require that
 * the driver both turned the firmware's interrupts off and cleared what they
 * had raised.
 */
static void model_w32(struct xhci_ctrl *hc, uint32_t off, uint32_t v)
{
    if (off >= REGS) {
        return;
    }

    if (off == M_IMAN) {
        uint32_t pending = reg[off] & M_IMAN_IP;

        if (v & M_IMAN_IP) {
            pending = 0; /* the pending bit is cleared by writing it as one */
        }
        reg[off] = pending | (v & M_IMAN_IE);
        if (event_on_iman) {
            /* A Port Status Change event, type 34, written by number. */
            event_on_iman = 0;
            post_event(34u, 1u, 0, 1u << 24);
        }
        return;
    }

    if (off == OP(O_USBSTS)) {
        reg[off] &= ~(v & M_USBSTS_EINT);
        return;
    }

    if (off == M_ERDP) {
        if (v & M_ERDP_EHB) {
            model_busy = 0; /* the driver is finished with what it was given */
        }
        reg[off] = v;
        return;
    }

    if (off == OP(O_USBCMD)) {
        if (v & M_USBCMD_HCRST) {
            awaiting_pause = 1;
            if (reset_completes) {
                v &= ~M_USBCMD_HCRST;
            }
            if (cnr_clears) {
                reg[OP(O_USBSTS)] &= ~M_USBSTS_CNR;
            } else {
                reg[OP(O_USBSTS)] |= M_USBSTS_CNR;
            }
        }
        if (!(v & M_USBCMD_RS) && halts) {
            reg[OP(O_USBSTS)] |= M_USBSTS_HCH;
        }
        if ((v & M_USBCMD_RS) && starts) {
            reg[OP(O_USBSTS)] &= ~M_USBSTS_HCH;
        }
        reg[off] = v;
        return;
    }

    if (off == XECP) {
        if ((v & LEGSUP_OS_OWNED) && handoff_answers && handoff_delay == 0) {
            v &= ~LEGSUP_BIOS_OWNED;
        } else if (v & LEGSUP_OS_OWNED) {
            v |= (reg[off] & LEGSUP_BIOS_OWNED);
        }
        if (!accepts_os_claim) {
            v &= ~LEGSUP_OS_OWNED;
        }
        reg[off] = v;
        return;
    }

    if (off >= M_PORTSC(0) && off < M_PORTSC(16) && ((off - M_PORTSC(0)) % 0x10u) == 0) {
        uint32_t old = reg[off];
        uint32_t kept_changes = old & M_PORTSC_CHANGES & ~(v & M_PORTSC_CHANGES);
        uint32_t kept_enable = (v & M_PORTSC_PED) ? 0u : (old & M_PORTSC_PED);

        reg[off] = (v & ~(M_PORTSC_CHANGES | M_PORTSC_PED)) | kept_changes | kept_enable;
        if ((v & M_PORTSC_PR) && port_reset_completes) {
            reg[off] &= ~M_PORTSC_PR;
            reg[off] |= M_PORTSC_PED | M_PORTSC_PRC;
        }
        return;
    }

    if (off == M_DOORBELL0) {
        reg[off] = v;
        if (on_doorbell) {
            on_doorbell(v);
        }
        return;
    }

    if (off > M_DOORBELL0 && off < M_DOORBELL0 + (XHCI_SLOTS + 1) * 4u &&
        ((off - M_DOORBELL0) % 4u) == 0) {
        reg[off] = v;
        if (on_endpoint_doorbell) {
            on_endpoint_doorbell((off - M_DOORBELL0) / 4u, v);
        }
        return;
    }

    if (off == OP(0x18u)) {
        uint32_t running = reg[off] & M_CRCR_CRR;

        if (v & M_CRCR_CA) {
            abort_requests++;
            if (abort_completes) {
                running = 0;
                if (abort_posts_event) {
                    model_command_stop();
                }
            }
            reg[off] = running;
            return;
        }
        reg[off] = (v & ~(M_CRCR_CA | M_CRCR_CS | M_CRCR_CRR)) | running;
        if (on_ring_moved) {
            on_ring_moved();
        }
        return;
    }

    if (off == LEGCTL) {
        uint32_t events = reg[off] & ~(v & LEGCTL_EVENTS);
        reg[off] = (v & ~LEGCTL_EVENTS) | (events & LEGCTL_EVENTS);
        return;
    }

    reg[off] = v;
}

/**
 * Let `us` microseconds pass: halt the controller after `halt_after_us`, end
 * the pause after a reset at a wait of 1 ms or more, and count down the waits
 * to the controller's ready bit and the firmware's handoff.
 */
static void model_udelay(uint32_t us)
{
    delayed_us += us;
    if (halt_after_us && delayed_us >= halt_after_us) {
        reg[OP(O_USBSTS)] |= M_USBSTS_HCH;
    }
    if (awaiting_pause && us >= 1000u) {
        awaiting_pause = 0;
    }
    if (cnr_delay > 0) {
        cnr_delay--;
        if (cnr_delay == 0 && becomes_ready) {
            reg[OP(O_USBSTS)] &= ~M_USBSTS_CNR;
        }
    }
    if (handoff_delay > 0) {
        handoff_delay--;
        if (handoff_delay == 0 && handoff_answers) {
            reg[XECP] &= ~LEGSUP_BIOS_OWNED;
        }
    }
}

static const struct xhci_io model_io = {model_r32, model_w32, model_udelay};

/* ---- the functions outside xhci.c that it calls ---- */

#include "../../rach2/sys/pci.h"

/* The function's first two BARs. */
static uint32_t model_bar0;
static uint32_t model_bar1;
/* The controller's configuration space, indexed by byte offset, which is
 * where a chipset keeps the routing of its USB pins; the vendor, the
 * programming interface and the command register it reports; a copy the
 * EHCI rows restore; and whether the function is on the bus at all. */
static uint32_t pci_cfg[256];
static uint16_t model_vendor;
static uint8_t model_progif;
static uint16_t model_command;
static uint32_t saved_cfg[256];
static int model_present;

/** Record the class searched for, and find the one function when it is a USB
 * controller, the model is present and no device is to be skipped. */
bool pci_find_device_skip(uint8_t cls, uint8_t sub, pci_device_t *skip, pci_device_t *out)
{
    searched_class = cls;
    searched_subclass = sub;
    if (cls != PCI_CLASS_SERIAL_BUS || sub != PCI_SUBCLASS_USB) {
        return 0; /* this bus has nothing else on it */
    }
    if (skip || !model_present) {
        return 0; /* one controller on this bus */
    }
    out->vendor_id = model_vendor;
    out->device_id = 0x9c31;
    out->bus = 0;
    out->device = 20;
    out->function = 0;
    out->prog_if = model_progif;
    out->bar[0] = model_bar0;
    out->bar[1] = model_bar1;
    out->irq = (uint8_t)model_irq;
    return 1;
}

/** Return whether `bar` is a 64-bit memory BAR, as sys/pci.c does. */
bool pci_bar_is_64bit(uint32_t bar)
{
    return (bar & 0x6u) == 0x4u;
}

/** Return whether `bar` is a memory BAR, as sys/pci.c does. */
bool pci_bar_is_memory(uint32_t bar)
{
    return (bar & 1u) == 0;
}

/** Return the address bits of a memory BAR, as sys/pci.c does. */
uint32_t pci_bar_address(uint32_t bar)
{
    return bar & ~0xFu;
}

/** The whole address of memory BAR `i`, as sys/pci.c reads it. */
uint64_t pci_bar_address64(const pci_device_t *dev, int i)
{
    uint64_t phys;

    if (i < 0 || i > 5 || !pci_bar_is_memory(dev->bar[i])) {
        return 0;
    }
    phys = pci_bar_address(dev->bar[i]);
    if (pci_bar_is_64bit(dev->bar[i])) {
        if (i == 5) {
            return 0;
        }
        phys |= (uint64_t)dev->bar[i + 1] << 32;
    }
    return phys;
}

/** Return 0x70 for the power-management capability, 0 for any other. */
uint8_t pci_find_capability(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t id)
{
    (void)bus;
    (void)dev;
    (void)fn;
    return (uint8_t)(id == 0x01 ? 0x70 : 0);
}

/** Record the vector given, or return -1 when the device has no MSI. */
int pci_msi_enable(const pci_device_t *dev, uint8_t vector)
{
    (void)dev;
    if (msi_refuses) {
        return -1;
    }
    msi_vector = (int)vector;
    return 0;
}

/** Record that the device has no vector. */
void pci_msi_disable(const pci_device_t *dev)
{
    (void)dev;
    msi_vector = -1;
}

/** Record the command register's interrupt disable bit cleared. */
void pci_enable_interrupts(pci_device_t *dev)
{
    (void)dev;
    intx_enabled = 1;
}

/** Return the power state at 0x74, the command register at 4, else 0. */
uint16_t pci_read_config16(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off)
{
    (void)bus;
    (void)dev;
    (void)fn;
    if (off == 0x74) {
        return (uint16_t)pm_state;
    }
    if (off == 0x04) {
        return model_command;
    }
    return 0;
}

/** Take a write of the power state at 0x74; ignore any other. */
void pci_write_config16(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint16_t v)
{
    (void)bus;
    (void)dev;
    (void)fn;
    if (off == 0x74) {
        pm_state = v & 0x3u;
    }
}

/** Return 0: no byte of configuration space is modelled. */
uint8_t pci_read_config8(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off)
{
    (void)bus;
    (void)dev;
    (void)fn;
    (void)off;
    return 0;
}

/** Return the word `pci_cfg` has for `off`. */
uint32_t pci_read_config32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off)
{
    (void)bus;
    (void)dev;
    (void)fn;
    return pci_cfg[off];
}

/** Store `v` as the word for `off` in `pci_cfg`. */
void pci_write_config32(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint32_t v)
{
    (void)bus;
    (void)dev;
    (void)fn;
    pci_cfg[off] = v;
}

/** Record bus mastering enabled. */
void pci_enable_bus_master(pci_device_t *dev)
{
    (void)dev;
    bus_master_enabled = 1;
}

/** Record memory decoding enabled. */
void pci_enable_memory_space(pci_device_t *dev)
{
    (void)dev;
    memory_space_enabled = 1;
}

/* The window the driver would map. The xHCI registers are reached through
 * the model, never through this address; a companion EHCI's are read and
 * written here directly, as `quiesce_ehci` does, so it has room for them.
 * `udelay_calls` counts the waits of `k_udelay`. */
static uint32_t window[64];
static unsigned udelay_calls;

/* The physical address the driver last asked to map. */
static uint64_t mapped_phys;

/** Record the physical address asked for and return `window`. */
uintptr_t map_mmio(uintptr_t phys, size_t size)
{
    (void)size;
    mapped_phys = phys;
    return (uintptr_t)(unsigned long)window;
}

/** Count the wait and return at once. */
void k_udelay(uint32_t us)
{
    (void)us;
    udelay_calls++;
}

#include "../../rach2/sys/lib/spinlock.h"

/* The controller's lock, as the driver takes it around each call of xhci.h:
 * the rows run on one thread, so a lock already held here is a call of
 * xhci.h made with the lock held, which would deadlock in the kernel. */
static int lock_held;
static int lock_nested;

/** Take the lock, noting a second take while it is held. */
uint32_t spin_lock_irqsave(struct spinlock *lock)
{
    (void)lock;
    if (lock_held) {
        lock_nested++;
    }
    lock_held = 1;
    return 0;
}

/** Give the lock back. */
void spin_unlock_irqrestore(struct spinlock *lock, uint32_t flags)
{
    (void)lock;
    (void)flags;
    lock_held = 0;
}

/* The messages that the controller halted at a stop, and that it did not. */
static int stop_halted;
static int stop_timeout;

/** Count the messages of `xhci_stop`; discard the rest. */
void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    if (strcmp(subsystem, "usb") == 0) {
        if (strcmp(format, "stop: the controller is halted") == 0) {
            stop_halted++;
        }
        if (strcmp(format, "stop: the controller would not halt") == 0) {
            stop_timeout++;
        }
    }
}

/*
 * The kernel heap, as this test supplies it: an arena of pages with a map of
 * those taken, and a bump allocator for the plain allocations, with the bytes
 * used and the allocations live. A page here is a page of this program's
 * memory and its physical address is the address itself, which is what the
 * driver programs into the model's registers and what the model reads back.
 */
#define ARENA_PAGES 1024
static uint8_t arena[ARENA_PAGES][4096] __attribute__((aligned(4096)));
static uint8_t arena_taken[ARENA_PAGES];
static uint8_t bump[256 * 1024];
static unsigned bump_used;
static unsigned bump_live;

/* The map from a virtual address to a physical one, or 0 for the identity. A
 * row that puts a buffer's pages out of order sets it. */
static uintptr_t (*virt_map)(uintptr_t va);
/** Return the physical address of `va` through `virt_map`. */
uintptr_t paging_virt_to_phys(uintptr_t va)
{
    return virt_map ? virt_map(va) : va;
}

/** Take one zeroed page of the arena and its address in `phys`, or return 0. */
void *kalloc_pages(uint32_t count, uintptr_t *phys)
{
    unsigned i;

    if (count != 1) {
        return 0; /* this driver takes its pages one at a time */
    }
    for (i = 0; i < ARENA_PAGES; i++) {
        if (!arena_taken[i]) {
            unsigned j;

            arena_taken[i] = 1;
            for (j = 0; j < 4096; j++) {
                arena[i][j] = 0;
            }
            if (phys) {
                *phys = (uintptr_t)&arena[i][0];
            }
            return &arena[i][0];
        }
    }
    return 0;
}

/** Give back a page of the arena. */
void kfree_pages(void *p, uint32_t count)
{
    unsigned i;

    (void)count;
    for (i = 0; i < ARENA_PAGES; i++) {
        if (p == &arena[i][0]) {
            arena_taken[i] = 0;
            return;
        }
    }
}

/* Set to have the bump refuse memory. */
static int bump_refuses;

/** Take `size` zeroed bytes from the bump, in units of 16, or return 0. */
void *kzalloc(size_t size)
{
    unsigned char *p;
    size_t i;

    size = (size + 15u) & ~(size_t)15u;
    if (bump_refuses || bump_used + size > sizeof(bump)) {
        return 0;
    }
    p = &bump[bump_used];
    bump_used += (unsigned)size;
    bump_live++;
    for (i = 0; i < size; i++) {
        p[i] = 0;
    }
    return p;
}

/** Take `size` bytes, as `kzalloc` does. */
void *kmalloc(size_t size)
{
    return kzalloc(size);
}

/** Give back a bump allocation. The driver gives every one back before it
 * takes them again, so the bump starts over once nothing is out. */
void kfree(void *p)
{
    if (p && bump_live > 0 && --bump_live == 0) {
        bump_used = 0;
    }
}

/* The DMA pool, which a controller whose AC64 is clear has its pages from:
 * an arena of its own, with `pool_out` the pages taken. */
#define POOL_PAGES 16
static uint8_t pool[POOL_PAGES][4096] __attribute__((aligned(4096)));
static uint8_t pool_taken[POOL_PAGES];
static unsigned pool_out;

/** Take a page of the DMA pool, or return 0 when all are taken. */
void *alloc_kernel_frame(void)
{
    unsigned i;

    for (i = 0; i < POOL_PAGES; i++) {
        if (!pool_taken[i]) {
            pool_taken[i] = 1;
            pool_out++;
            return pool[i];
        }
    }
    return 0;
}

/** Give back a page of the DMA pool. */
void free_kernel_frame(void *frame)
{
    unsigned i;

    for (i = 0; i < POOL_PAGES; i++) {
        if (frame == pool[i] && pool_taken[i]) {
            pool_taken[i] = 0;
            pool_out--;
        }
    }
}

/** Return 1 when `p` is the start of a page of the DMA pool. */
static int in_pool(const void *p)
{
    unsigned i;

    for (i = 0; i < POOL_PAGES; i++) {
        if ((const uint8_t *)p == pool[i]) {
            return 1;
        }
    }
    return 0;
}

/** Fill `n` bytes at `ptr` with `c`, as the kernel's `k_memset`. */
void *k_memset(void *ptr, int c, size_t n)
{
    unsigned char *p = (unsigned char *)ptr;

    while (n-- > 0) {
        *p++ = (unsigned char)c;
    }
    return ptr;
}

/** Name a USB controller's programming interface, as usb/usb.c does. */
const char *usb_interface_name(uint8_t prog_if)
{
    switch (prog_if) {
    case 0x00:
        return "uhci";
    case 0x10:
        return "ohci";
    case 0x20:
        return "ehci";
    case 0x30:
        return "xhci";
    default:
        return "other";
    }
}

/* The driver's barrier, watched: a row that checks how a transfer of several
 * blocks is published looks at the ring at the first barrier of a submission,
 * when every block but the first must be visible and the first not. */
static int watch_publish;
static uint32_t watch_first; /* the ring index of the first block */
static uint32_t watch_cycle; /* the producer's cycle bit at submission */
static const uint32_t *watch_ring;
static int watch_result;      /* -1 not looked, 1 first invalid and the rest valid, 0 otherwise */
static unsigned watch_blocks; /* how many blocks the watched transfer has */
static void model_barrier(void);
#define xhci_barrier() model_barrier()
/* The host build has no identity-mapped window: a buffer's address is
 * wherever the loader put it, so every one must go through the map. The
 * driver takes an address below HARD_MEMORY_LIMIT as its own physical
 * address, so the limit is 0 here. */
#include "../../rach2/sys/mm/paging.h"
#undef HARD_MEMORY_LIMIT
#define HARD_MEMORY_LIMIT 0u
#include "../../rach2/sys/usb/xhci.c"

/**
 * At the first barrier of a watched submission, set `watch_result` to 1 when
 * the first block is not yet valid and every block after it is, the Link
 * included, with the cycle the producer has on each side of the Link.
 */
static void model_barrier(void)
{
    if (watch_publish && watch_result < 0) {
        uint32_t pos = watch_first;
        uint32_t cycle = watch_cycle;
        unsigned i;
        int ok = 1;

        for (i = 0; i < watch_blocks; i++) {
            uint32_t c;

            if (pos == XHCI_EP_RING_TRBS - 1) {
                c = watch_ring[pos * TRB_WORDS + 3] & TRB_CYCLE;
                ok = ok && c == cycle;
                pos = 0;
                cycle ^= TRB_CYCLE;
            }
            c = watch_ring[pos * TRB_WORDS + 3] & TRB_CYCLE;
            ok = ok && (i == 0 ? c != cycle : c == cycle);
            pos++;
        }
        watch_result = ok;
    }
}

/*
 * The controller under test. Discovery fills the driver's table; every call
 * after it names the one controller this model presents.
 */
static struct xhci_ctrl *hc;

/** Run `xhci_discover` and set `hc` to the controller it found. */
static int discover(void)
{
    int rc = xhci_discover();

    hc = xhci_controller(0);
    return rc;
}

/* ---- what the controller does with what the driver gave it ---- */

/* Where the model writes its next event, and with which cycle value. It writes
 * into the driver's own event ring, which is the memory the driver handed the
 * controller, reached here by name rather than through the truncated address
 * the driver wrote into `ERSTBA`. */
static uint32_t model_event_write;
static uint32_t model_event_cycle;

/** Write an event of `type` with completion `code` for `slot`, its first word
 * `param0`, into the event ring, and raise it. */
static void post_event(uint32_t type, uint32_t code, uint32_t slot, uint32_t param0)
{
    uint32_t *t = &hc->event_ring[model_event_write * TRB_WORDS];

    t[0] = param0;
    t[1] = 0;
    t[2] = code << TRB_COMPLETION_SHIFT;
    t[3] = (type << TRB_TYPE_SHIFT) | (slot << TRB_SLOT_SHIFT) | model_event_cycle;
    model_event_write++;
    if (model_event_write == XHCI_RING_TRBS) {
        model_event_write = 0;
        model_event_cycle ^= TRB_CYCLE;
    }
    model_raise();
}

/* The command the driver last wrote and its slot, so a row can require the
 * right one was issued rather than merely that something was, and the count
 * of commands. */
static uint32_t last_command_type;
static uint32_t last_command_slot;
static uint32_t commands_seen;

/* Where the controller has read up to on the command ring, and the cycle value
 * it expects there. The model follows the ring rather than guessing which
 * block the driver just wrote, so the wrap rows mean something: a model that
 * took the block before the enqueue pointer would read the link block as a
 * command every time the ring wrapped. */
static uint32_t model_cmd_dequeue;
static uint32_t model_cmd_cycle;
/* The next slot this controller will give out. A controller chooses, and says
 * which in the completion; a model that answered zero would let a driver that
 * ignored the answer pass. */
static uint32_t model_next_slot;

/* Where the controller has read up to on each endpoint ring, and its cycle. */
static uint32_t model_ep_dequeue[XHCI_SLOTS + 1][XHCI_MAX_DCI];
static uint32_t model_ep_cycle[XHCI_SLOTS + 1][XHCI_MAX_DCI];
/* What a bulk transfer moves, and what the controller does to one: the
 * medium the blocks read from or write to and the next byte of it, the
 * direction of each endpoint, the state a failure or a stop leaves the
 * endpoint in, the block's position in its transfer, a short packet at block N
 * of a transfer with the bytes it leaves, whether the last block's event
 * follows a short as the specification says or not as QEMU does, a failure
 * at block N with its code and residual, the Stopped events posted, and a
 * completion code to answer the next command with. The first 64 blocks
 * fetched are kept so a row can require which were executed. */
static uint8_t medium[1024 * 1024];
static uint32_t medium_at;
static int model_ep_in[XHCI_SLOTS + 1][XHCI_MAX_DCI];
static int model_ep_halted[XHCI_SLOTS + 1][XHCI_MAX_DCI];
static int model_ep_error[XHCI_SLOTS + 1]
                         [XHCI_MAX_DCI]; /* the Error state: a block it could not run */
static int model_td_pos;
static int short_at;
static uint32_t short_left;
static int terminal_after_short;
static int fail_at;
static uint32_t fail_code;
static uint32_t fail_left;
static uint32_t stop_events;
static int command_answer_code;
static const uint32_t *model_fetched[64];
static unsigned model_fetched_n;

/**
 * Write a Transfer Event with `code` and `residual` for block `t` of `slot`'s
 * `dci` ring, without raising it. The event names the block by the physical
 * address the driver recorded for the ring, the only one a controller has: a
 * ring from the DMA pool has a physical address that is not its host address
 * here.
 */
static void post_transfer(uint32_t code, uint32_t residual, uint32_t slot, uint32_t dci,
                          const uint32_t *t)
{
    uint32_t *event = &hc->event_ring[model_event_write * TRB_WORDS];
    uint64_t at = (uint64_t)(uintptr_t)t;

    if (slot >= 1 && slot <= XHCI_SLOTS && dci < XHCI_MAX_DCI && hc->slots[slot].ring[dci] &&
        t >= hc->slots[slot].ring[dci] &&
        t < hc->slots[slot].ring[dci] + XHCI_EP_RING_TRBS * TRB_WORDS) {
        at = (uint64_t)hc->slots[slot].ring_phys[dci] +
             (uint64_t)((const uint8_t *)t - (const uint8_t *)hc->slots[slot].ring[dci]);
    }
    event[0] = (uint32_t)at;
    event[1] = (uint32_t)(at >> 32);
    event[2] = residual | (code << TRB_COMPLETION_SHIFT);
    event[3] = (TRB_TYPE_TRANSFER_EVENT << TRB_TYPE_SHIFT) | (slot << TRB_SLOT_SHIFT) |
               (dci << 16) | model_event_cycle;
    model_event_write++;
    if (model_event_write == XHCI_RING_TRBS) {
        model_event_write = 0;
        model_event_cycle ^= TRB_CYCLE;
    }
}

/* ---- the isochronous controller ---- */

/*
 * An isochronous endpoint of device one is run by the row, not by its
 * doorbell: `iso_run` services as many TDs as the row says, one a service
 * interval, so a row can leave transfers in flight, skip some, or find the
 * ring empty. Where the model has read to on each ring is a ring index of
 * the driver's, and Links are followed by the address they carry. The TDs
 * serviced are counted from the row's start, from one, and the masks below
 * are of those counts less one. An IN packet's byte j of TD n is
 * `iso_pattern(n, j)`.
 */
static uint32_t iso_deq[XHCI_MAX_DCI];
static uint32_t iso_cyc[XHCI_MAX_DCI];
static unsigned iso_tds;           /* TDs serviced or skipped */
static uint32_t iso_short_mask;    /* TDs that come up short */
static uint32_t iso_short_left;    /* the bytes a short TD's first block leaves */
static int iso_short_twice;        /* a second event for a short TD's last block */
static unsigned iso_miss_from;     /* the first TD skipped, 0 for none */
static unsigned iso_miss_n;        /* how many are skipped */
static unsigned iso_babble_at;     /* the TD that babbles and halts, 0 for none */
static unsigned iso_doorbells;     /* rings of an isochronous endpoint's doorbell */
static int iso_empty_null;         /* a Ring Underrun or Overrun names no block */
static uint32_t iso_last_frame[3]; /* the first three TDs' Frame ID, SIA, TBC, TLBPC */

/** Put the isochronous controller back at the start of every ring, with
 * no fault scripted. */
static void iso_model_reset(void)
{
    unsigned i;

    for (i = 0; i < XHCI_MAX_DCI; i++) {
        iso_deq[i] = 0;
        iso_cyc[i] = TRB_CYCLE;
    }
    iso_tds = 0;
    iso_short_mask = 0;
    iso_short_left = 0;
    iso_short_twice = 0;
    iso_miss_from = 0;
    iso_miss_n = 0;
    iso_babble_at = 0;
    iso_doorbells = 0;
    iso_empty_null = 0;
}

/** The byte `j` of TD `n` an IN packet carries. */
static uint8_t iso_pattern(unsigned n, uint32_t j)
{
    return (uint8_t)(n * 7u + j + (j >> 8));
}

/** Whether TD `n` comes up short. */
static int iso_short(unsigned n)
{
    return n >= 1 && n <= 32 && ((iso_short_mask >> (n - 1)) & 1u);
}

/** The valid block at the model's place on device one's `dci` ring, Links
 * followed, or NULL when the ring is empty there. */
static uint32_t *iso_fetch(uint32_t dci)
{
    struct xhci_slot *s = &hc->slots[1];

    for (;;) {
        uint32_t *t = ring_block(s, dci, iso_deq[dci]);
        uint32_t at;

        if ((t[3] & TRB_CYCLE) != iso_cyc[dci]) {
            return 0;
        }
        if (((t[3] >> TRB_TYPE_SHIFT) & TRB_TYPE_MASK) != TRB_TYPE_LINK) {
            return t;
        }
        if (ring_index_of(s, dci, (uint64_t)t[0] | ((uint64_t)t[1] << 32), &at) != 0) {
            return 0;
        }
        if (t[3] & TRB_TOGGLE) {
            iso_cyc[dci] ^= TRB_CYCLE;
        }
        iso_deq[dci] = at;
    }
}

/** The host address a block names: the model's pages are where their
 * addresses say. */
static uint8_t *iso_data(const uint32_t *t)
{
    return (uint8_t *)(uintptr_t)((uint64_t)t[0] | ((uint64_t)t[1] << 32));
}

/** Fill the `nb` blocks `b` of the TD just serviced, going IN, with what
 * it carries: its first block's bytes less `iso_short_left` when it comes
 * up short, and none after. */
static void iso_move(uint32_t **b, unsigned nb, int in)
{
    unsigned i;
    uint32_t j, before = 0;

    for (i = 0; in && i < nb; i++) {
        uint32_t len = b[i][2] & 0x1FFFFu;

        if (iso_short(iso_tds)) {
            len = i == 0 && len > iso_short_left ? len - iso_short_left : 0;
        }
        for (j = 0; j < len; j++) {
            iso_data(b[i])[j] = iso_pattern(iso_tds, before + j);
        }
        before += b[i][2] & 0x1FFFFu;
    }
}

/**
 * Service up to `n` TDs of device one's isochronous `dci`, and return how
 * many. A TD in the skipped range moves nothing and posts nothing, but the
 * first posts a Missed Service Error that names no block. A babbling TD
 * posts its event and halts the endpoint. A short TD moves its first
 * block's bytes less `iso_short_left` and posts the Short Packet event for
 * that block, as QEMU does, and with `iso_short_twice` another for its last
 * block, as the specification has a controller do. Any other TD moves every
 * block and posts Success for the block asking for it. When the ring is
 * empty and `empty` is set, the model posts the Ring Overrun of an IN
 * endpoint or the Ring Underrun of an OUT one, naming where it found the
 * ring empty, as a controller of version 1.1 does, or with `iso_empty_null`
 * no block, as an older one does.
 */
static unsigned iso_run(uint32_t dci, unsigned n, int empty)
{
    unsigned served = 0;
    int in = (int)(dci & 1u);

    while (served < n) {
        uint32_t *b[16];
        unsigned nb = 0;
        uint32_t *t = iso_fetch(dci);

        if (model_ep_halted[1][dci]) {
            break;
        }
        if (!t) {
            if (empty) {
                post_transfer(in ? TRB_COMPLETION_OVERRUN : TRB_COMPLETION_UNDERRUN, 0, 1, dci,
                              iso_empty_null ? 0 : ring_block(&hc->slots[1], dci, iso_deq[dci]));
            }
            break;
        }
        b[nb++] = t;
        while ((t[3] & TRB_CHAIN) && nb < 16) {
            iso_deq[dci]++;
            t = iso_fetch(dci);
            if (!t) {
                break;
            }
            b[nb++] = t;
        }
        iso_deq[dci]++;
        iso_tds++;
        served++;
        if (iso_tds <= 3) {
            iso_last_frame[iso_tds - 1] = b[0][3];
        }
        if (iso_miss_from != 0 && iso_tds >= iso_miss_from &&
            iso_tds < iso_miss_from + iso_miss_n) {
            if (iso_tds == iso_miss_from) {
                post_transfer(TRB_COMPLETION_MISSED, 0, 1, dci, 0);
            }
            continue;
        }
        if (iso_tds == iso_babble_at) {
            post_transfer(TRB_COMPLETION_BABBLE, 0, 1, dci, b[nb - 1]);
            model_ep_halted[1][dci] = 1;
            break;
        }
        iso_move(b, nb, in);
        if (iso_short(iso_tds)) {
            post_transfer(TRB_COMPLETION_SHORT, iso_short_left, 1, dci, b[0]);
            if (iso_short_twice) {
                post_transfer(TRB_COMPLETION_SHORT, 0, 1, dci, b[nb - 1]);
            }
            continue;
        }
        if (b[nb - 1][3] & TRB_IOC) {
            post_transfer(TRB_COMPLETION_SUCCESS, 0, 1, dci, b[nb - 1]);
        }
    }
    return served;
}

/**
 * Answer an endpoint command `type` for device one's isochronous `dci`, as
 * the controller does with its own place on the ring: a Stop Endpoint posts
 * the Stopped event for the block it is on, and a Set TR Dequeue Pointer
 * moves it to the block and cycle `t` carries. Returns 0 for any other
 * endpoint, which `doorbell_rung` answers itself.
 */
static int iso_command(uint32_t type, uint32_t slot, uint32_t dci, const uint32_t *t)
{
    uint32_t at;

    if (slot != 1 || dci >= XHCI_MAX_DCI || !hc->slots[1].kind[dci].iso) {
        return 0;
    }
    if (type == TRB_TYPE_STOP_EP) {
        iso_fetch(dci);
        post_transfer(TRB_COMPLETION_STOPPED, 0, 1, dci,
                      ring_block(&hc->slots[1], dci, iso_deq[dci]));
        return 1;
    }
    if (ring_index_of(&hc->slots[1], dci,
                      ((uint64_t)t[0] | ((uint64_t)t[1] << 32)) & ~(uint64_t)0xFu, &at) == 0) {
        iso_deq[dci] = at;
        iso_cyc[dci] = t[0] & TRB_CYCLE;
    }
    return 1;
}

/** After a Configure Endpoint answered `code` for device one, start each
 * endpoint it added at its new ring's first block, with the cycle its
 * context gives, as a controller reads it from the input context. */
static void iso_configured(uint32_t type, uint32_t code, uint32_t slot)
{
    uint32_t added = context_entry(hc, hc->input_ctx, 0)[1];
    uint32_t d;

    if (type != TRB_TYPE_CONFIG_EP || code != TRB_COMPLETION_SUCCESS || slot != 1) {
        return;
    }
    for (d = 2; d < XHCI_MAX_DCI; d++) {
        if (added & (1u << d)) {
            iso_deq[d] = 0;
            iso_cyc[d] = context_entry(hc, hc->input_ctx, d + 1u)[2] & TRB_CYCLE;
        }
    }
}

/**
 * Run the command ring when doorbell 0 is rung: take each valid block from
 * the model's dequeue pointer, Links followed, and answer it unless
 * `command_completes` is clear. Enable Slot is given `model_next_slot`. The
 * endpoint commands keep the preconditions a controller enforces: a halted
 * endpoint is not stopped and a running one is not reset (xHCI 1.2, 4.6.9,
 * 4.6.8). A stop posts the Stopped event for the block the endpoint was on,
 * before its own completion; Set TR Dequeue Pointer moves the controller's
 * pointer to the address and cycle the command carries.
 */
static void doorbell_rung(uint32_t target)
{
    if (target != 0) {
        return;
    }

    for (;;) {
        const uint32_t *t = &hc->cmd_ring[model_cmd_dequeue * TRB_WORDS];
        uint32_t type;

        if ((t[3] & TRB_CYCLE) != model_cmd_cycle) {
            break;
        }
        type = (t[3] >> TRB_TYPE_SHIFT) & TRB_TYPE_MASK;
        if (type == TRB_TYPE_LINK) {
            model_cmd_dequeue = 0;
            if (t[3] & TRB_TOGGLE) {
                model_cmd_cycle ^= TRB_CYCLE;
            }
            continue;
        }

        last_command_type = type;
        last_command_slot = (t[3] >> TRB_SLOT_SHIFT) & 0xFFu;
        commands_seen++;
        reg[OP(0x18u)] |= M_CRCR_CRR;
        if (command_completes) {
            uint32_t answered = last_command_slot;
            uint32_t code = TRB_COMPLETION_SUCCESS;
            uint32_t edci = (t[3] >> 16) & 0x1Fu;

            if (last_command_type == TRB_TYPE_ENABLE_SLOT) {
                answered = model_next_slot;
                model_next_slot++;
            }
            if (last_command_type == TRB_TYPE_STOP_EP && answered <= XHCI_SLOTS &&
                edci < XHCI_MAX_DCI) {
                if (model_ep_halted[answered][edci] || model_ep_error[answered][edci]) {
                    code = TRB_COMPLETION_CTX_STATE;
                } else if (iso_command(TRB_TYPE_STOP_EP, answered, edci, t)) {
                    stop_events++;
                } else if (hc->slots[answered].ring[edci]) {
                    const uint32_t *at =
                        &hc->slots[answered]
                             .ring[edci][model_ep_dequeue[answered][edci] * TRB_WORDS];

                    post_transfer(TRB_COMPLETION_STOPPED, 0, answered, edci, at);
                    stop_events++;
                }
            } else if (last_command_type == TRB_TYPE_RESET_EP && answered <= XHCI_SLOTS &&
                       edci < XHCI_MAX_DCI) {
                if (!model_ep_halted[answered][edci]) {
                    code = TRB_COMPLETION_CTX_STATE;
                } else {
                    model_ep_halted[answered][edci] = 0;
                }
            } else if (last_command_type == TRB_TYPE_SET_TR_DEQUEUE &&
                       iso_command(TRB_TYPE_SET_TR_DEQUEUE, answered, edci, t)) {
                /* the isochronous model's ring, moved */
            } else if (last_command_type == TRB_TYPE_SET_TR_DEQUEUE && answered <= XHCI_SLOTS &&
                       edci < XHCI_MAX_DCI && hc->slots[answered].ring[edci]) {
                uintptr_t ring = (uintptr_t)hc->slots[answered].ring[edci];
                uintptr_t where =
                    (uintptr_t)(((uint64_t)t[0] | ((uint64_t)t[1] << 32)) & ~(uint64_t)0xFu);

                if (where >= ring && where < ring + XHCI_EP_RING_TRBS * TRB_WORDS * 4u) {
                    model_ep_dequeue[answered][edci] =
                        (uint32_t)((where - ring) / (TRB_WORDS * 4u));
                    model_ep_cycle[answered][edci] = t[0] & TRB_CYCLE;
                    model_ep_error[answered][edci] = 0; /* Error to Stopped (4.6.10) */
                }
            }
            if (command_answer_code != 0) {
                code = (uint32_t)command_answer_code;
                command_answer_code = 0;
            }
            iso_configured(last_command_type, code, answered);
            post_event(TRB_TYPE_COMMAND_COMPLETE, code, answered, (uint32_t)(uintptr_t)t);
        }
        model_cmd_dequeue++;
        if (model_cmd_dequeue == XHCI_RING_TRBS) {
            model_cmd_dequeue = 0;
            model_cmd_cycle ^= TRB_CYCLE;
        }
    }
}

/* What the controller answers a transfer with, and whether it answers at all.
 * A transfer is finished by the block that asks for an event; the model finds
 * that block by walking the ring as a controller does, rather than by knowing
 * where the driver put it. */
static int transfer_code;
static uint32_t transfer_residual;
static int transfer_answers;
static int status_code; /* when set, the code the next status stage's event carries */
/** Step the controller past one block of `slot`'s `dci` ring, wrapping with
 * the cycle at the ring's end. */
static void model_ep_advance(uint32_t slot, uint32_t dci)
{
    model_ep_dequeue[slot][dci]++;
    if (model_ep_dequeue[slot][dci] == XHCI_EP_RING_TRBS) {
        model_ep_dequeue[slot][dci] = 0;
        model_ep_cycle[slot][dci] ^= TRB_CYCLE;
    }
}

#define BIG_PAGES 260 /* a 512 KiB transfer's 129 pieces, and more for a refusal */
/* The driver's addresses are 32 bits wide, the kernel's, and a block names
 * a page by the low word of the host address the test gave it; a row that
 * moves data registers its pages here so the model finds them again. A
 * block naming no registered page moves nothing. */
static uint8_t *model_pages[BIG_PAGES + 64];
static unsigned model_pages_n;
/** Register page `p` for `model_page_lookup`. */
static void model_page_register(void *p)
{
    if (model_pages_n < BIG_PAGES + 64) {
        model_pages[model_pages_n++] = (uint8_t *)p;
    }
}
/** Return the byte a block's address `lo` names in a registered page, or 0. */
static uint8_t *model_page_lookup(uint32_t lo)
{
    unsigned i;

    for (i = 0; i < model_pages_n; i++) {
        if ((uint32_t)(uintptr_t)model_pages[i] == (lo & ~0xFFFu)) {
            return model_pages[i] + (lo & 0xFFFu);
        }
    }
    return 0;
}

/** Move `bytes` between block `t`'s page and the medium, as `dci` points. */
static void model_move(uint32_t slot, uint32_t dci, const uint32_t *t, uint32_t bytes)
{
    uint8_t *page = model_page_lookup(t[0]);
    uint32_t i;

    if (!page) {
        medium_at += bytes;
        return;
    }
    for (i = 0; i < bytes && medium_at + i < sizeof(medium); i++) {
        if (model_ep_in[slot][dci]) {
            page[i] = medium[medium_at + i];
        } else {
            medium[medium_at + i] = page[i];
        }
    }
    medium_at += bytes;
}

/** Walk from block `t`, where `slot`'s `dci` ring stands, to the last block of
 * its transfer, Links followed, and return that block. */
static const uint32_t *model_td_end(uint32_t slot, uint32_t dci, const uint32_t *t)
{
    while (t[3] & TRB_CHAIN) {
        model_ep_advance(slot, dci);
        t = &hc->slots[slot].ring[dci][model_ep_dequeue[slot][dci] * TRB_WORDS];
        if (((t[3] >> TRB_TYPE_SHIFT) & TRB_TYPE_MASK) == TRB_TYPE_LINK) {
            model_ep_dequeue[slot][dci] = 0;
            if (t[3] & TRB_TOGGLE) {
                model_ep_cycle[slot][dci] ^= TRB_CYCLE;
            }
            t = &hc->slots[slot].ring[dci][0];
        }
        if (model_fetched_n < 64) {
            model_fetched[model_fetched_n++] = t;
        }
    }
    return t;
}

/**
 * Run `slot`'s `dci` ring when its doorbell is rung, as a controller does:
 * take each valid block, Links followed, until the ring is empty or the
 * endpoint stops. A Normal block moves its bytes. A failure at block
 * `fail_at` posts its event and halts the endpoint, or for a block the
 * controller could not run leaves it in the Error state (xHCI 1.2, 4.8.3).
 * A short packet at block `short_at` skips the rest of the transfer to the
 * block without a chain bit, Links followed, whose event is posted only when
 * `terminal_after_short` is set. A status stage given `status_code` answers
 * on its own, and a stall there halts the endpoint after a data stage that
 * answered well.
 */
static void endpoint_doorbell(uint32_t slot, uint32_t dci)
{
    if (slot == 0 || slot > XHCI_SLOTS || dci == 0 || dci >= XHCI_MAX_DCI ||
        !hc->slots[slot].ring[dci]) {
        return; /* no ring has been given to that endpoint */
    }
    for (;;) {
        uint32_t at = model_ep_dequeue[slot][dci];
        const uint32_t *t = &hc->slots[slot].ring[dci][at * TRB_WORDS];
        uint32_t type;

        if ((t[3] & TRB_CYCLE) != model_ep_cycle[slot][dci]) {
            break;
        }
        type = (t[3] >> TRB_TYPE_SHIFT) & TRB_TYPE_MASK;
        if (type == TRB_TYPE_LINK) {
            model_ep_dequeue[slot][dci] = 0;
            if (t[3] & TRB_TOGGLE) {
                model_ep_cycle[slot][dci] ^= TRB_CYCLE;
            }
            continue;
        }
        if (model_ep_halted[slot][dci] || model_ep_error[slot][dci]) {
            break; /* a halted or errored endpoint fetches nothing until it is moved on */
        }
        if (model_fetched_n < 64) {
            model_fetched[model_fetched_n++] = t;
        }
        model_td_pos = (model_td_pos > 0 && (model_fetched_n > 1) &&
                        (model_fetched[model_fetched_n - 2][3] & TRB_CHAIN))
                           ? model_td_pos + 1
                           : 1;
        if (type == TRB_TYPE_NORMAL) {
            uint32_t bytes = t[2] & 0x1FFFFu;

            if (fail_at == model_td_pos) {
                fail_at = 0;
                post_transfer(fail_code, fail_left, slot, dci, t);
                if (fail_code == TRB_COMPLETION_STALL || fail_code == TRB_COMPLETION_TXN_ERROR ||
                    fail_code == TRB_COMPLETION_BABBLE || fail_code == TRB_COMPLETION_SPLIT_ERROR) {
                    model_ep_halted[slot][dci] = 1;
                } else {
                    model_ep_error[slot][dci] = 1;
                }
                model_ep_advance(slot, dci);
                break;
            }
            if (short_at == model_td_pos) {
                const uint32_t *last;

                short_at = 0;
                model_move(slot, dci, t, bytes > short_left ? bytes - short_left : 0);
                if (t[3] & (TRB_ISP | TRB_IOC)) {
                    post_transfer(TRB_COMPLETION_SHORT, short_left, slot, dci, t);
                }
                last = model_td_end(slot, dci, t);
                if (terminal_after_short && last != t && (last[3] & TRB_IOC)) {
                    post_transfer(TRB_COMPLETION_SHORT, last[2] & 0x1FFFFu, slot, dci, last);
                }
                model_td_pos = 0;
                model_ep_advance(slot, dci);
                continue;
            }
            model_move(slot, dci, t, bytes);
        }
        if (type == TRB_TYPE_STATUS && status_code != 0 && transfer_answers) {
            post_transfer((uint32_t)status_code, 0, slot, dci, t);
            if (status_code == TRB_COMPLETION_STALL) {
                model_ep_halted[slot][dci] = 1;
            }
            status_code = 0;
            model_ep_advance(slot, dci);
            if (model_ep_halted[slot][dci]) {
                break;
            }
            continue;
        }
        if ((t[3] & TRB_IOC) && transfer_answers) {
            post_transfer((uint32_t)transfer_code, transfer_residual, slot, dci, t);
        }
        model_ep_advance(slot, dci);
    }
}

/** Ring `slot`'s `dci` doorbell: an isochronous endpoint's is counted, and
 * the row runs its ring by `iso_run`; any other runs at once. */
static void doorbell_any(uint32_t slot, uint32_t dci)
{
    if (slot == 1 && dci < XHCI_MAX_DCI && hc->slots[1].kind[dci].iso) {
        iso_doorbells++;
        return;
    }
    endpoint_doorbell(slot, dci);
}

/** Follow the command ring to where the driver pointed it after an abort. The
 * address written is truncated on this host, so the model takes the driver's
 * own position rather than decoding it. */
static void ring_moved(void)
{
    model_cmd_dequeue = hc->cmd_enqueue;
    model_cmd_cycle = hc->cmd_cycle;
}

/** Post the Command Ring Stopped event, code 24, which names the controller's
 * next command, not its last one. */
static void model_command_stop(void)
{
    post_event(TRB_TYPE_COMMAND_COMPLETE, 24, 0,
               (uint32_t)(uintptr_t)&hc->cmd_ring[model_cmd_dequeue * TRB_WORDS]);
}

/* ---- the rows ---- */

static int fails;

#define CHECK(what, cond)                 \
    do {                                  \
        if (!(cond)) {                    \
            printf("  FAIL: %s\n", what); \
            fails++;                      \
        }                                 \
    } while (0)

/**
 * Reset the model to a controller that does everything right, before each row
 * changes one thing about it: sixteen slots, one interrupter, four ports,
 * 64-bit addressing, 64-byte contexts, no scratchpads, and a legacy capability
 * the firmware has already released, behind an Intel chipset that routes two
 * of nine USB 2 pins to it, the rest to the companion EHCI, and enables one
 * SuperSpeed pin of four.
 */
static void model_reset(void)
{
    unsigned i;

    for (i = 0; i < REGS; i++) {
        reg[i] = 0;
    }
    reg[R_CAPLENGTH] = CAPLENGTH | (0x0110u << 16);
    reg[R_HCSPARAMS1] = 16u | (1u << 8) | (4u << 24);
    reg[R_HCSPARAMS2] = 0u;
    reg[R_HCCPARAMS1] = 0x1u | 0x4u | ((XECP / 4u) << 16);
    reg[R_DBOFF] = DBOFF;
    reg[R_RTSOFF] = RTSOFF;
    reg[OP(O_PAGESIZE)] = 0x1u;
    reg[OP(O_USBSTS)] = M_USBSTS_HCH;
    reg[XECP] = 1u; /* the legacy capability, ending the list */
    reg[LEGCTL] = 0u;

    halts = 1;
    delayed_us = 0;
    halt_after_us = 0;
    stop_halted = 0;
    stop_timeout = 0;
    starts = 1;
    command_completes = 1;
    port_reset_completes = 1;
    on_doorbell = doorbell_rung;
    on_ring_moved = ring_moved;
    on_endpoint_doorbell = doorbell_any;
    transfer_code = TRB_COMPLETION_SUCCESS;
    transfer_residual = 0;
    transfer_answers = 1;
    {
        unsigned si;
        unsigned di;

        for (si = 0; si <= XHCI_SLOTS; si++) {
            for (di = 0; di < XHCI_MAX_DCI; di++) {
                model_ep_dequeue[si][di] = 0;
                model_ep_cycle[si][di] = TRB_CYCLE;
                model_ep_in[si][di] = 0;
                model_ep_halted[si][di] = 0;
                model_ep_error[si][di] = 0;
            }
        }
    }
    medium_at = 0;
    iso_model_reset();
    model_td_pos = 0;
    short_at = 0;
    short_left = 0;
    terminal_after_short = 1;
    fail_at = 0;
    fail_code = 0;
    fail_left = 0;
    stop_events = 0;
    command_answer_code = 0;
    model_fetched_n = 0;
    virt_map = 0;
    model_pages_n = 0;
    watch_publish = 0;
    watch_result = -1;
    abort_completes = 1;
    abort_posts_event = 1;
    abort_requests = 0;
    model_cmd_dequeue = 0;
    model_cmd_cycle = TRB_CYCLE;
    model_next_slot = 1;
    model_event_write = 0;
    model_event_cycle = TRB_CYCLE;
    last_command_type = 0;
    last_command_slot = 0;
    commands_seen = 0;
    handoff_delay = 0;
    accepts_os_claim = 1;
    cnr_delay = 0;
    becomes_ready = 1;
    memory_space_enabled = 0;
    bus_master_enabled = 0;
    searched_class = 0;
    searched_subclass = 0;
    reset_completes = 1;
    cnr_clears = 1;
    handoff_answers = 1;
    awaiting_pause = 0;
    read_too_early = 0;
    pm_state = 0;
    model_present = 1;
    model_progif = 0x30;
    model_vendor = 0x8086;
    {
        unsigned c;

        for (c = 0; c < 256; c++) {
            pci_cfg[c] = 0;
        }
        pci_cfg[0xD0] = 0x00A;
        pci_cfg[0xD4] = 0x1FF;
        pci_cfg[0xD8] = 0x1;
        pci_cfg[0xDC] = 0xF;
    }
    model_busy = 0;
    model_raises = 0;
    msi_vector = -1;
    msi_refuses = 0;
    model_irq = 7;
    intx_enabled = 0;
    event_on_iman = 0;
    model_bar0 = 0xFEBF0004u; /* a 64-bit memory aperture */
    model_bar1 = 0;
    xhci_set_io(&model_io);
}

/** Return the location of a device on root port `port`, with no hub. */
static struct usb_location root_at(int port)
{
    struct usb_location where;

    where.root_port = port;
    where.depth = 0;
    where.route = 0;
    where.tt_device = 0;
    where.tt_port = 0;
    where.tt_multi = 0;
    return where;
}

/* ---- a device with a bulk pair, and the buffers the transfer rows use ---- */

/* The buffer the driver is given in the transfer rows, whose pages are reached
 * through the map below, and the pages the controller moves data to and from,
 * in the order `perm` chooses. */
static uint8_t big[BIG_PAGES * 4096] __attribute__((aligned(4096)));
static uint8_t shadow[BIG_PAGES * 4096] __attribute__((aligned(4096)));
static unsigned perm[BIG_PAGES];
static int map_fail_at; /* the page whose translation fails, from one; 0 for none */

/** Return the byte of `shadow` that stands for the byte of `big` whose address
 * has low word `lo`, or 0 outside `big` and on the page set to fail. The
 * driver's addresses are the kernel's 32 bits, so the map works on the low
 * word. */
static uint8_t *shadow_of(uint32_t lo)
{
    uint32_t base = (uint32_t)(uintptr_t)big;
    unsigned page;

    if (lo - base >= sizeof(big)) {
        return 0;
    }
    page = (unsigned)((lo - base) / 4096);
    if (map_fail_at != 0 && (int)page + 1 == map_fail_at) {
        return 0;
    }
    return shadow + perm[page] * 4096 + (lo & 0xFFFu);
}

/** Map an address in `big` to its page of `shadow`; leave any other. */
static uintptr_t permuted_map(uintptr_t va)
{
    uint8_t *p = shadow_of((uint32_t)va);

    if ((uint32_t)va - (uint32_t)(uintptr_t)big >= sizeof(big)) {
        return va;
    }
    return (uintptr_t)p;
}

/** Return the controller's address of a byte of `big`, as the map gives it. */
static uint8_t *at_phys(const uint8_t *va)
{
    return shadow_of((uint32_t)(uintptr_t)va);
}

/**
 * Bring up a controller with a high-speed device on root port 0, slot 1, with
 * bulk IN at DCI 3 and bulk OUT at DCI 4; map `big` onto `shadow` in reverse
 * page order and fill the medium with bytes that differ from page to page.
 */
static void bulk_pair_up(void)
{
    struct usb_command_result result;
    struct usb_endpoint ep;
    struct usb_location where = root_at(0);
    unsigned i;

    model_reset();
    xhci_read_caps(hc);
    xhci_halt_reset(hc);
    xhci_start(hc);
    reg[M_PORTSC(0)] |= M_PORTSC_CCS | (3u << 10);
    xhci_device_open(hc, &where, USB_SPEED_HIGH);
    xhci_events(hc);
    xhci_command_done(hc, &result);
    xhci_device_address(hc, 1);
    xhci_events(hc);
    xhci_command_done(hc, &result);
    ep.number = 1;
    ep.direction = USB_DIR_IN;
    ep.type = USB_EP_BULK;
    ep.max_packet = 512;
    ep.interval = 0;
    xhci_endpoint_open(hc, 1, &ep);
    xhci_events(hc);
    xhci_command_done(hc, &result);
    ep.number = 2;
    ep.direction = USB_DIR_OUT;
    xhci_endpoint_open(hc, 1, &ep);
    xhci_events(hc);
    xhci_command_done(hc, &result);
    model_ep_in[1][3] = 1;
    model_ep_in[1][4] = 0;
    for (i = 0; i < BIG_PAGES; i++) {
        perm[i] = BIG_PAGES - 1 - i; /* the pages in the reverse order */
        model_page_register(shadow + i * 4096);
    }
    map_fail_at = 0;
    virt_map = permuted_map;
    for (i = 0; i < sizeof(medium); i++) {
        medium[i] = (uint8_t)((i * 7u + 3u) ^ (i >> 12));
    }
    for (i = 0; i < sizeof(shadow); i++) {
        shadow[i] = 0;
    }
}

/**
 * Leave the ring of `dci` as a driver that filled it up to `upto` in its first
 * lap does: those entries carry the first lap's cycle bit, so that after the
 * Link toggles the cycle they are not valid again. A row that starts a
 * transfer near the ring's end sets this up first.
 */
static void ring_lap_one(uint32_t dci, uint32_t upto)
{
    uint32_t i;

    for (i = 0; i < upto; i++) {
        hc->slots[1].ring[dci][i * TRB_WORDS + 3] = TRB_CYCLE;
    }
    hc->slots[1].enqueue[dci] = upto;
    model_ep_dequeue[1][dci] = upto;
}

/** Return the block at ring index `at` of endpoint `dci` of device one. */
static const uint32_t *block(uint32_t dci, uint32_t at)
{
    return &hc->slots[1].ring[dci][at * TRB_WORDS];
}

/** Return 1 when the bytes the controller moved for the transfer at `buffer`,
 * `length` long, match the medium from `from`, page by page where the map put
 * them. */
static int landed(const uint8_t *buffer, uint32_t length, uint32_t from)
{
    uint32_t i;

    for (i = 0; i < length; i++) {
        if (*at_phys(buffer + i) != medium[from + i]) {
            return 0;
        }
    }
    return 1;
}

/** Return 1 when the medium holds, from `from`, the bytes of the transfer at
 * `buffer` as the map placed them. */
static int arrived(const uint8_t *buffer, uint32_t length, uint32_t from)
{
    uint32_t i;

    for (i = 0; i < length; i++) {
        if (medium[from + i] != *at_phys(buffer + i)) {
            return 0;
        }
    }
    return 1;
}

/** Check that Context Entries keeps the highest endpoint index as endpoints
 * are added in descending order, with 32-byte and 64-byte contexts. */
static void endpoint_order_rows(void)
{
    struct usb_location where = root_at(0);
    struct usb_command_result result;
    struct usb_endpoint ep;
    unsigned context_size;
    unsigned n;
    const int numbers[] = {1, 1, 15, 15};
    const int directions[] = {USB_DIR_IN, USB_DIR_OUT, USB_DIR_IN, USB_DIR_OUT};
    const uint32_t highest[] = {3, 3, 31, 31};

    for (context_size = 32; context_size <= 64; context_size += 32) {
        model_reset();
        if (context_size == 32) {
            reg[R_HCCPARAMS1] &= ~4u;
        }
        CHECK("endpoint order capabilities", xhci_read_caps(hc) == 0);
        CHECK("endpoint order reset", xhci_halt_reset(hc) == 0);
        CHECK("endpoint order start", xhci_start(hc) == 0);
        CHECK("endpoint order slot", xhci_device_open(hc, &where, USB_SPEED_HIGH) == 0);
        xhci_events(hc);
        CHECK("endpoint order enable completed", xhci_command_done(hc, &result) == 1);
        CHECK("endpoint order address", xhci_device_address(hc, 1) == 0);
        xhci_events(hc);
        CHECK("endpoint order address completed", xhci_command_done(hc, &result) == 1);
        for (n = 0; n < 4; n++) {
            ep.number = numbers[n];
            ep.direction = directions[n];
            ep.type = USB_EP_BULK;
            ep.max_packet = 512;
            ep.interval = 0;
            CHECK("endpoint order configure", xhci_endpoint_open(hc, 1, &ep) == 0);
            CHECK("context entries retains highest endpoint index",
                  (context_entry(hc, hc->input_ctx, 1)[0] >> 27) == highest[n]);
            xhci_events(hc);
            CHECK("endpoint order configure completed", xhci_command_done(hc, &result) == 1);
        }
    }
}

/** Check the shutdown result against the halted bit and the poll bound. */
static void stop_rows(void)
{
    int delayed;

    for (delayed = 0; delayed < 2; delayed++) {
        model_reset();
        CHECK("stop capabilities", xhci_read_caps(hc) == 0);
        CHECK("stop ownership", xhci_own(hc) == 0);
        CHECK("stop reset", xhci_halt_reset(hc) == 0);
        CHECK("stop start", xhci_start(hc) == 0);
        halts = 0;
        delayed_us = 0;
        halt_after_us = delayed ? 16000u : 0u;
        xhci_stop(hc);
        CHECK("shutdown polls for at most sixteen milliseconds", delayed_us == 16000u);
        CHECK("shutdown retains operating-system ownership", (reg[XECP] & LEGSUP_OS_OWNED) != 0);
        if (delayed) {
            CHECK("halt at the deadline reports success", stop_halted == 1 && stop_timeout == 0);
        } else {
            CHECK("halt timeout does not report success", stop_halted == 0 && stop_timeout == 1);
        }
    }
}

/** Check that a late Enable Slot result is kept, and its slot closed, when it
 * arrives before, during or after the command ring stops on an abort. */
static void command_deadline_rows(void)
{
    struct usb_location where = root_at(0);
    struct usb_command_result result;
    unsigned timing;
    int slot;

    for (timing = 0; timing < 4; timing++) {
        model_reset();
        CHECK("deadline controller capabilities", xhci_read_caps(hc) == 0);
        CHECK("deadline controller reset", xhci_halt_reset(hc) == 0);
        CHECK("deadline controller started", xhci_start(hc) == 0);
        command_completes = timing == 0 || timing == 3;
        abort_completes = timing != 1;
        abort_posts_event = timing == 3;
        CHECK("deadline enable slot issued", xhci_device_open(hc, &where, USB_SPEED_HIGH) == 0);
        xhci_advance(hc, XHCI_COMMAND_MS);
        CHECK("deadline retains command before event drain", xhci_command_done(hc, &result) == 0);
        CHECK("deadline retains command turn", xhci_command_free(hc) == 0);
        CHECK("deadline blocks a second command",
              xhci_command_issue(hc, TRB_TYPE_NOOP_COMMAND, 0, 0) == -1);
        if (timing == 1 || timing == 2) {
            post_event(TRB_TYPE_COMMAND_COMPLETE, TRB_COMPLETION_SUCCESS, 7, 0xDEADBEEFu);
            xhci_events(hc);
            CHECK("abort ignores another command's completion",
                  xhci_command_done(hc, &result) == 0);
            xhci_advance(hc, 100);
            CHECK("unresolved abort keeps waiting", xhci_command_done(hc, &result) == 0);
            post_event(TRB_TYPE_COMMAND_COMPLETE, TRB_COMPLETION_SUCCESS, 1, hc->command_trb);
        }
        CHECK("abort requested once", abort_requests == 1);
        xhci_events(hc);
        k_memset(&result, 0, sizeof(result));
        CHECK("late enable slot completion survives abort", xhci_command_done(hc, &result) == 1);
        CHECK("late slot is recorded", result.device == 1 && hc->slots[1].used);
        slot = result.device;
        if (timing != 3) {
            CHECK("completion waits for ring stop", xhci_command_free(hc) == 0);
            CHECK("completion cannot restart before stop event",
                  xhci_command_issue(hc, TRB_TYPE_NOOP_COMMAND, 0, 0) == -1);
            reg[OP(0x18u)] &= ~M_CRCR_CRR;
            CHECK("cleared crr still waits for stop event", xhci_command_free(hc) == 0);
            model_command_stop();
            xhci_events(hc);
        }
        CHECK("stop event does not duplicate a consumed result",
              xhci_command_done(hc, &result) == -1);
        command_completes = 1;
        CHECK("resolved abort releases command turn", xhci_command_free(hc) == 1);
        CHECK("late slot disable issued", xhci_device_close(hc, slot) == 0);
        CHECK("late slot disable names returned slot",
              last_command_type == TRB_TYPE_DISABLE_SLOT && last_command_slot == 1);
        xhci_events(hc);
        CHECK("late slot disable completes", xhci_command_done(hc, &result) == 1);
        xhci_device_closed(hc, slot);
        CHECK("late slot released", !hc->slots[1].used);
    }
}

/** Check register ranges at the aperture boundary and near 32-bit wrap. */
static void register_range_rows(void)
{
    const uint32_t slots = 1u | (1u << 8) | (4u << 24);

    model_reset();
    reg[R_HCSPARAMS1] = slots;
    reg[R_DBOFF] = 0xFFFFFFFCu;
    CHECK("wrapping doorbell range is refused", xhci_read_caps(hc) != 0);
    model_reset();
    reg[R_HCSPARAMS1] = slots;
    reg[R_RTSOFF] = 0xFFFFFFE0u;
    CHECK("wrapping runtime range is refused", xhci_read_caps(hc) != 0);
    model_reset();
    reg[R_HCSPARAMS1] = slots;
    reg[R_DBOFF] = 0xFFF8u;
    reg[R_RTSOFF] = 0xFFC0u;
    CHECK("register ranges ending at aperture boundary fit", xhci_read_caps(hc) == 0);
    reg[R_DBOFF] = 0xFFFCu;
    CHECK("last doorbell must fit whole", xhci_read_caps(hc) != 0);
    reg[R_DBOFF] = 0xFFF8u;
    reg[R_RTSOFF] = 0xFFE0u;
    CHECK("first interrupter must fit whole", xhci_read_caps(hc) != 0);
    model_reset();
    reg[R_HCSPARAMS1] = 1u | (4u << 24);
    CHECK("controller without an interrupter is refused", xhci_read_caps(hc) != 0);
}

/**
 * Check that a controller whose AC64 is clear, which takes only 32-bit
 * addresses, has its context array and a slot's context and rings from the
 * DMA pool, below 4 GiB, and gives them back to it.
 */
static void dma32_pool_rows(void)
{
    struct usb_location where = root_at(0);
    struct usb_command_result result;

    model_reset();
    reg[R_HCCPARAMS1] &= ~1u;
    CHECK("a controller without AC64 is read", xhci_read_caps(hc) == 0 && !hc->dma64);
    CHECK("its context array from the DMA pool",
          in_pool(hc->dcbaa) && pool_out == 1 &&
              hc->dcbaa_phys == (uintptr_t)virt_to_phys(hc->dcbaa));
    CHECK("it starts", xhci_halt_reset(hc) == 0 && xhci_start(hc) == 0);
    reg[M_PORTSC(0)] |= M_PORTSC_CCS | (3u << 10);
    xhci_device_open(hc, &where, USB_SPEED_HIGH);
    xhci_events(hc);
    xhci_command_done(hc, &result);
    CHECK("a device on it is addressed", xhci_device_address(hc, 1) == 0);
    CHECK("with its context and control ring from the pool",
          in_pool(hc->slots[1].ctx) && in_pool(hc->slots[1].ring[1]) && pool_out == 3);
    xhci_events(hc);
    xhci_command_done(hc, &result);
    xhci_device_closed(hc, 1);
    CHECK("and given back when it closes", pool_out == 1);
}

/**
 * Check that a transfer's pieces that end above 4 GiB move through pages of
 * the pool kept with the transfer's record, an OUT piece copied in and the
 * table given the page, an IN piece copied back up to the bytes the events
 * counted, and that a piece below 4 GiB, and every piece on a controller with
 * AC64, is given as it is.
 */
static void dma32_bounce_rows(void)
{
    static uint8_t buf[3 * 4096];
    struct xhci_td r[XHCI_TD_RECORDS];
    struct usb_transfer tr;
    static struct td_pieces p;
    uintptr_t *phys = p.phys;
    unsigned i, same;

    k_memset(r, 0, sizeof(r));
    p.len[0] = 4096;
    p.len[1] = 4096;
    p.len[2] = 100;
    p.n = 3;
    for (i = 0; i < sizeof(buf); i++) {
        buf[i] = (uint8_t)(i * 7u + 1u + (i >> 12) * 37u); /* no two pages alike */
    }
    tr.setup = 0;
    tr.buffer = buf;
    tr.length = 8292;
    tr.direction = USB_DIR_OUT;
    tr.generation = 0;
    phys[0] = 0xFFFFF000u;
    phys[1] = (uintptr_t)0x100000000ULL;
    phys[2] = (uintptr_t)0x2FFFFF000ULL;
    CHECK("an OUT transfer is given",
          td_bounce(hc, &r[0], tr.buffer, tr.direction == USB_DIR_IN, &p) == 0);
    CHECK("its piece that ends at 4 GiB as it is", phys[0] == 0xFFFFF000u);
    if (!r[0].bounce || !r[0].bounce->page[1] || !r[0].bounce->page[2]) {
        CHECK("its pieces above 4 GiB have pages", 0);
        return;
    }
    CHECK("the pieces that end above it through pages of the pool",
          in_pool(r[0].bounce->page[1]) && in_pool(r[0].bounce->page[2]) && !r[0].bounce->page[0] &&
              phys[1] == (uintptr_t)virt_to_phys(r[0].bounce->page[1]) &&
              phys[2] == (uintptr_t)virt_to_phys(r[0].bounce->page[2]) && pool_out == 3);
    for (i = 0, same = 1; i < 4096; i++) {
        same &= r[0].bounce->page[1][i] == buf[4096 + i] &&
                (i >= 100 || r[0].bounce->page[2][i] == buf[8192 + i]);
    }
    CHECK("holding its bytes", same);

    tr.direction = USB_DIR_IN;
    phys[0] = 0xFFFFF000u;
    phys[1] = (uintptr_t)0x100000000ULL;
    phys[2] = (uintptr_t)0x2FFFFF000ULL;
    CHECK("an IN transfer is given",
          td_bounce(hc, &r[0], tr.buffer, tr.direction == USB_DIR_IN, &p) == 0 && pool_out == 3);
    for (i = 0; i < 4096; i++) {
        r[0].bounce->page[1][i] = (uint8_t)(i + 9u);
        r[0].bounce->page[2][i] = (uint8_t)(i + 77u);
    }
    for (i = 0; i < sizeof(buf); i++) {
        buf[i] = 0;
    }
    r[0].moved = 4096 + 4096 + 30;
    td_unbounce(&r[0]);
    for (i = 0, same = 1; i < 4096; i++) {
        same &= buf[i] == 0 && buf[4096 + i] == (uint8_t)(i + 9u) &&
                buf[8192 + i] == (i < 30 ? (uint8_t)(i + 77u) : 0);
    }
    CHECK("its bytes come back up to the bytes moved", same);

    hc->dma64 = 1;
    phys[1] = (uintptr_t)0x100000000ULL;
    CHECK("a controller with AC64 is given every piece as it is",
          td_bounce(hc, &r[0], tr.buffer, tr.direction == USB_DIR_IN, &p) == 0 &&
              phys[1] == (uintptr_t)0x100000000ULL && r[0].bounce->pieces == 0);
    td_bounce_free(r, XHCI_TD_RECORDS);
    CHECK("the pages go back with the records", pool_out == 1 && r[0].bounce == 0);
    ctrl_free_tables(hc);
    hc->dma64 = 0;
    ctrl_free_tables(hc);
}

/** Return the controller's address of a byte of `big` past 4 GiB: the map's
 * page with bit 32 set, so that a controller without AC64 takes every piece
 * through the pool whatever host addresses the test runs at. */
static uintptr_t high_map(uintptr_t va)
{
    uintptr_t p = permuted_map(va);

    return p == va ? va : (uintptr_t)((uint64_t)p | 0x100000000ULL);
}

/**
 * Check that a controller without AC64, its rings from the DMA pool, moves
 * the pieces of a transfer that lie past 4 GiB through pages of the pool,
 * submitted and completed as any transfer is: an OUT of 8 KiB from mid-page
 * reaches the medium from the buffer's bytes, and an IN lands in the buffer.
 * The model finds the pool's pages by the addresses the blocks carry, and the
 * buffer's own pages are none it can reach. A transfer for which the pool has
 * no page is ENOMEM, with none of its pages kept.
 */
static void dma32_transfer_rows(void)
{
    struct usb_transfer transfer;
    struct usb_completion completion;
    void *taken[POOL_PAGES];
    uint32_t i;
    unsigned n = 0, out;
    int same;

    xhci_dma32 = 1;
    bulk_pair_up();
    model_pages_n = 0;
    for (i = 0; i < POOL_PAGES; i++) {
        model_page_register(pool[i]);
    }
    virt_map = high_map;
    CHECK("a controller treated as without AC64 is driven so", !hc->dma64);
    for (i = 0; i < 8192; i++) {
        big[2048 + i] = (uint8_t)(i * 13u + 5u + (i >> 12) * 37u);
    }
    medium_at = 0;
    transfer.setup = 0;
    transfer.buffer = big + 2048;
    transfer.length = 8192;
    transfer.direction = USB_DIR_OUT;
    transfer.generation = 0x500;
    CHECK("an OUT transfer of 8 KiB past 4 GiB is queued", xhci_submit(hc, 1, 4, &transfer) == 0);
    xhci_events(hc);
    CHECK("it is reported whole", xhci_poll(hc, &completion) == 1 &&
                                      completion.status == USB_XFER_OK &&
                                      completion.length == 8192);
    for (i = 0, same = 1; i < 8192; i++) {
        same = same && medium[i] == big[2048 + i];
    }
    CHECK("and the medium holds the buffer's bytes, moved through the pool", same);

    for (i = 0; i < 8192; i++) {
        big[2048 + i] = 0;
    }
    transfer.direction = USB_DIR_IN;
    transfer.generation = 0x501;
    out = pool_out;
    while (n < POOL_PAGES && (taken[n] = alloc_kernel_frame()) != 0) {
        n++;
    }
    CHECK("a transfer the empty pool has no page for is ENOMEM",
          xhci_submit(hc, 1, 3, &transfer) == -ENOMEM);
    while (n > 0) {
        free_kernel_frame(taken[--n]);
    }
    CHECK("and keeps none", pool_out == out);
    CHECK("an IN transfer of 8 KiB past 4 GiB is queued", xhci_submit(hc, 1, 3, &transfer) == 0);
    xhci_events(hc);
    CHECK("it is reported whole", xhci_poll(hc, &completion) == 1 &&
                                      completion.status == USB_XFER_OK &&
                                      completion.length == 8192);
    for (i = 0, same = 1; i < 8192; i++) {
        same = same && big[2048 + i] == medium[8192 + i];
    }
    CHECK("and the medium's bytes land in the buffer, back from the pool", same);
    virt_map = 0;
    xhci_dma32 = 0;
}

/* The frame that the driver has mapped last, and how many it has mapped and
 * not yet let go of. */
static uint8_t *frame_page;
static int frames_mapped;

/** The page of `shadow` that the frame `phys` of `frames_rows` is: its address,
 * with bit 32 set there when it is to lie past 4 GiB; 0 for none. */
static uint8_t *page_of_frame(uintptr_t phys)
{
    int i;

    for (i = 0; i < 5; i++) {
        uintptr_t page = (uintptr_t)shadow + (unsigned)i * 4096u;

        if (phys == page || phys == (uintptr_t)((uint64_t)page | 0x100000000ULL)) {
            return shadow + i * 4096;
        }
    }
    return 0;
}

/** Map a frame of `frames_rows`. */
void *kmap_cpu(uintptr_t phys, uint32_t *flags)
{
    *flags = 0;
    frames_mapped++;
    frame_page = page_of_frame(phys);
    return frame_page;
}

/** Let go of what `kmap_cpu` mapped last. */
void kunmap_cpu(void *va, uint32_t flags)
{
    (void)flags;
    frames_mapped -= va == frame_page;
}

/** Whether the `length` bytes in the pages of `frames`, each 4096 bytes from
 * its start, are the medium's from `at` on. */
static int frames_have(const uintptr_t *frames, uint32_t length, uint32_t at)
{
    uint32_t i;

    for (i = 0; i < length; i++) {
        const uint8_t *page = page_of_frame(frames[i / 4096]);

        if (!page || page[i % 4096] != medium[at + i]) {
            return 0;
        }
    }
    return 1;
}

/**
 * Check an IN transfer into page frames (`xhci_submit_frames`), 10 KiB into
 * three frames that do not follow one another: a block for each frame at its
 * own address, the last one's length what is left, and the bytes in the frames
 * and no further. On a controller without AC64, whose frames `high` puts past
 * 4 GiB, the bytes come through pages of the pool, each frame mapped for its
 * copy alone.
 */
static void frames_rows(int high)
{
    uintptr_t up = high ? (uintptr_t)0x100000000ULL : 0; /* bit 32 */
    struct usb_transfer transfer;
    struct usb_completion completion;
    uintptr_t frames[3];
    uint32_t first, i, at = 0, right = 0;

    xhci_dma32 = high;
    bulk_pair_up();
    model_pages_n = 0;
    for (i = 0; i < POOL_PAGES; i++) {
        model_page_register(pool[i]);
    }
    for (i = 0; i < 3; i++) {
        uint8_t *page = shadow + (4 - 2 * i) * 4096;

        k_memset(page, 0x5A, 4096);
        model_page_register(page);
        frames[i] = (uintptr_t)page | up;
    }
    medium_at = 0;
    transfer.setup = 0;
    transfer.buffer = 0;
    transfer.length = 10240;
    transfer.direction = USB_DIR_IN;
    transfer.generation = 0x510;
    first = hc->slots[1].enqueue[3];
    transfer_answers = 1;
    CHECK("an IN transfer of 10 KiB into frames is queued",
          xhci_submit_frames(hc, 1, 3, &transfer, frames) == 0);
    for (i = 0; i < 3; i++) {
        const uint32_t *t = block(3, first + i);
        uint64_t to = (uint64_t)t[0] | ((uint64_t)t[1] << 32);

        right +=
            (high ? to < 0x100000000ULL || to != (uint64_t)frames[i] : to == (uint64_t)frames[i]) &&
            (t[2] & 0x1FFFFu) == (i == 2 ? 2048u : 4096u);
        at += t[2] & 0x1FFFFu;
    }
    CHECK("as a block for each frame, the last one's what is left", right == 3 && at == 10240);
    xhci_events(hc);
    CHECK("it is reported whole", xhci_poll(hc, &completion) == 1 &&
                                      completion.status == USB_XFER_OK &&
                                      completion.length == 10240 && completion.residual == 0);
    CHECK("and the bytes are in the frames", frames_have(frames, 10240, 0));
    CHECK("and none past them", shadow[2048] == 0x5A && shadow[4095] == 0x5A);
    CHECK("with no frame left mapped", frames_mapped == 0);
    frames[1] = 0;
    first = hc->slots[1].enqueue[3];
    CHECK("a list with no frame for a page is refused, and nothing is published",
          xhci_submit_frames(hc, 1, 3, &transfer, frames) != 0 && hc->slots[1].enqueue[3] == first);
    xhci_dma32 = 0;
}

/**
 * Check a control transfer whose data stage crosses two pages on device 1's
 * endpoint zero, which the transfer rows have addressed: a Data Stage block
 * of the first page's piece, a Normal block for each further piece chained
 * to it, then the status block, and one completion for the whole.
 */
static void control_pages_rows(void)
{
    static uint8_t span[4 * 4096];
    static uint8_t setup[8] = {0x21, 9, 0, 2, 0, 0, 0x88, 0x13};
    uint8_t *at = (uint8_t *)(((uintptr_t)span + 4095) & ~(uintptr_t)4095) + 4000;
    uint32_t e = hc->slots[1].enqueue[1];
    const uint32_t *r = hc->slots[1].ring[1];
    struct usb_transfer transfer;
    struct usb_completion completion;
    int fits = e + 5 < XHCI_EP_RING_TRBS - 1;

    transfer.setup = setup;
    transfer.buffer = at;
    transfer.length = 5000;
    transfer.direction = USB_DIR_OUT;
    transfer.generation = 0;
    CHECK("a control transfer of 5000 bytes across pages is queued",
          fits && xhci_submit(hc, 1, 1, &transfer) == 0);
    r += e * TRB_WORDS;
    CHECK("its data stage is a Data Stage block of the first page's 96 bytes, chained",
          ((r[TRB_WORDS + 3] >> TRB_TYPE_SHIFT) & TRB_TYPE_MASK) == TRB_TYPE_DATA &&
              (r[TRB_WORDS + 2] & 0x1FFFFu) == 96 && (r[TRB_WORDS + 3] & TRB_CHAIN) &&
              !(r[TRB_WORDS + 3] & TRB_IOC));
    CHECK("then a Normal block of the next page, chained",
          ((r[2 * TRB_WORDS + 3] >> TRB_TYPE_SHIFT) & TRB_TYPE_MASK) == TRB_TYPE_NORMAL &&
              (r[2 * TRB_WORDS + 2] & 0x1FFFFu) == 4096 && (r[2 * TRB_WORDS + 3] & TRB_CHAIN));
    CHECK("then the last 808 bytes, which ask for the event",
          ((r[3 * TRB_WORDS + 3] >> TRB_TYPE_SHIFT) & TRB_TYPE_MASK) == TRB_TYPE_NORMAL &&
              (r[3 * TRB_WORDS + 2] & 0x1FFFFu) == 808 && (r[3 * TRB_WORDS + 3] & TRB_IOC) &&
              !(r[3 * TRB_WORDS + 3] & TRB_CHAIN));
    CHECK("then the status block",
          ((r[4 * TRB_WORDS + 3] >> TRB_TYPE_SHIFT) & TRB_TYPE_MASK) == TRB_TYPE_STATUS);
    xhci_events(hc);
    CHECK("it is reported whole", xhci_poll(hc, &completion) == 1 &&
                                      completion.status == USB_XFER_OK &&
                                      completion.length == 5000 && completion.residual == 0);
}

/** Run the rows of a controller without AC64. */
static void dma32_rows(void)
{
    dma32_pool_rows();
    dma32_bounce_rows();
    dma32_transfer_rows();
    frames_rows(0);
    frames_rows(1);
}

/**
 * Check the companion EHCI rows: one is not taken for an xHCI, one the
 * firmware owns and runs, one already told to stop, and one whose memory
 * window is off. The configuration space the other rows set up is put back
 * after them.
 */
static void ehci_rows(void)
{
    model_reset();
    model_progif = 0x20;
    CHECK("an EHCI is not mistaken for an xHCI", discover() != 0);

    memcpy(saved_cfg, pci_cfg, sizeof(pci_cfg));
    /* CAPLENGTH 0x20; legacy support at 0x68, after a capability at 0x40. */
    model_reset();
    model_progif = 0x20;
    model_command = 0x0002u;
    memset(window, 0, sizeof(window));
    memset(pci_cfg, 0, sizeof(pci_cfg));
    window[0] = 0x20u;
    window[2] = 0x40u << 8;
    pci_cfg[0x40] = 0x0Au | (0x68u << 8);
    pci_cfg[0x68] = 0x01u | 0x00010000u;
    pci_cfg[0x6C] = 0xE000003Fu;
    window[8] = 0x1u;
    window[10] = 0x3Fu;
    window[24] = 0x1u;
    udelay_calls = 0;
    discover();
    CHECK("an EHCI's legacy support is found past another capability",
          (pci_cfg[0x68] & 0x01000000u) != 0);
    CHECK("and a firmware that keeps it has its semaphore cleared",
          (pci_cfg[0x68] & 0x00010000u) == 0);
    CHECK("and its system-management interrupts are turned off", pci_cfg[0x6C] == 0);
    CHECK("and the controller is told to stop", (window[8] & 0x1u) == 0);
    CHECK("and its interrupts are masked", window[10] == 0);
    CHECK("and its configure flag is cleared", window[24] == 0);

    /* One the firmware has stopped but which has not halted yet. */
    model_reset();
    model_progif = 0x20;
    model_command = 0x0002u;
    memset(window, 0, sizeof(window));
    memset(pci_cfg, 0, sizeof(pci_cfg));
    window[0] = 0x20u;
    window[24] = 0x1u;
    udelay_calls = 0;
    discover();
    CHECK("an EHCI already told to stop is waited for until it halts", udelay_calls >= 16u);
    CHECK("and its configure flag is kept when the firmware did not own it", window[24] == 1u);

    /* One whose memory window the firmware never enabled. */
    model_reset();
    model_progif = 0x20;
    model_command = 0;
    memset(window, 0, sizeof(window));
    window[0] = 0x20u;
    window[8] = 0x1u;
    discover();
    CHECK("an EHCI with its memory window off is not touched", window[8] == 0x1u);
    model_command = 0;
    memcpy(pci_cfg, saved_cfg, sizeof(pci_cfg));
}

/** 0: no row maps a window of a BAR (pci_bar_map). */
uintptr_t mmio_map(uint64_t phys, size_t size, pte_t cache)
{
    (void)phys;
    (void)size;
    (void)cache;
    return 0;
}

/** Nothing: no row maps a window of a BAR. */
void mmio_unmap(uintptr_t va, size_t size)
{
    (void)va;
    (void)size;
}

/** Check the count of the connection changes of root port 0, on which a device
 * is put: a reset adds none, and another device put in between two scans, which
 * leaves the change bit alone to tell of it, adds one at once, not two. */
static void check_port_connects(void)
{
    uint32_t n = xhci_port_connects(hc, 0);

    reg[M_PORTSC(0)] |= M_PORTSC_CCS | M_PORTSC_CSC;
    post_event(TRB_TYPE_PORT_CHANGE, TRB_COMPLETION_SUCCESS, 0, 1u << 24);
    xhci_events(hc);
    CHECK("a device put in is one connection change", xhci_port_connects(hc, 0) == n + 1);
    n++;
    reg[M_PORTSC(0)] |= M_PORTSC_PED | M_PORTSC_PRC;
    post_event(TRB_TYPE_PORT_CHANGE, TRB_COMPLETION_SUCCESS, 0, 1u << 24);
    xhci_events(hc);
    CHECK("a port's reset is no connection change", xhci_port_connects(hc, 0) == n);
    reg[M_PORTSC(0)] |= M_PORTSC_CSC;
    CHECK("another device is counted before the scan", xhci_port_connects(hc, 0) == n + 1);
    post_event(TRB_TYPE_PORT_CHANGE, TRB_COMPLETION_SUCCESS, 0, 1u << 24);
    xhci_events(hc);
    CHECK("and is the same one after it", xhci_port_connects(hc, 0) == n + 1);
    CHECK("a port that is not there has none", xhci_port_connects(hc, 1000) == 0);
}

/**
 * Check the debounce of a connect, and when a drain reads the root ports:
 * after a port change event, while a connect settles and every
 * PORT_POLL_MS, and at no other drain; that a reading clears the connect's
 * change bit, leaves the reset's on a port with a reset under way and clears
 * it on any other; that a reset's start clears a reset change bit an
 * abandoned reset left; and that `xhci_port_connected` gives the last
 * reading.
 */
static void check_port_scan(void)
{
    /* A contact bounces, so a connect is not acted on the moment it appears. */
    model_reset();
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    reg[M_PORTSC(0)] |= M_PORTSC_CCS;
    xhci_events(hc);
    CHECK("a connect is not settled the moment it appears", xhci_port_settled(hc, 0) == 0);
    xhci_advance(hc, 50);
    CHECK("nor half way through the interval", xhci_port_settled(hc, 0) == 0);
    xhci_advance(hc, 60);
    CHECK("and is settled once the interval has passed", xhci_port_settled(hc, 0) == 1);
    reg[M_PORTSC(0)] &= ~M_PORTSC_CCS;
    xhci_events(hc);
    CHECK("a port with nothing on it is never settled", xhci_port_settled(hc, 0) == 0);
    check_port_connects();

    /* The ports are read after a port change event, while a connect settles
     * and every PORT_POLL_MS; any other drain reads none. */
    model_reset();
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    portsc_reads = 0;
    xhci_events(hc);
    CHECK("the first drain after the start reads the ports", portsc_reads != 0);
    xhci_advance(hc, 1);
    portsc_reads = 0;
    xhci_events(hc);
    CHECK("a drain with no port change event reads no port", portsc_reads == 0);
    /* The model keeps the reset bit as written, so the reset's end is set by
     * hand. */
    port_reset_completes = 0;
    reg[M_PORTSC(1)] |= M_PORTSC_CCS;
    CHECK("a reset is begun on a port", xhci_port_reset_begin(hc, 1) == 0);
    reg[M_PORTSC(1)] &= ~M_PORTSC_PR;
    reg[M_PORTSC(1)] |= M_PORTSC_PED | M_PORTSC_CSC | M_PORTSC_PRC;
    portsc_reads = 0;
    post_event(TRB_TYPE_PORT_CHANGE, TRB_COMPLETION_SUCCESS, 0, 2u << 24);
    xhci_events(hc);
    CHECK("a port change event has the drain read the ports", portsc_reads != 0);
    CHECK("which records the connect", xhci_port_connected(hc, 1) == 1);
    CHECK("and clears the connect's change bit", (reg[M_PORTSC(1)] & M_PORTSC_CSC) == 0);
    CHECK("but not the reset's while the reset is under way",
          (reg[M_PORTSC(1)] & M_PORTSC_PRC) != 0);
    CHECK("which the reset then reads as its end", xhci_port_reset_done(hc, 1) == 1);
    port_reset_completes = 1;
    xhci_advance(hc, 10);
    portsc_reads = 0;
    xhci_events(hc);
    CHECK("a drain reads the ports while the connect settles", portsc_reads != 0);
    xhci_advance(hc, PORT_DEBOUNCE_MS);
    xhci_events(hc);
    CHECK("until it has settled", xhci_port_settled(hc, 1) == 1);
    reg[M_PORTSC(1)] &= ~M_PORTSC_CCS;
    xhci_advance(hc, 1);
    portsc_reads = 0;
    xhci_events(hc);
    CHECK("then a drain with no event reads no port", portsc_reads == 0);
    CHECK("and the connect stands as last read", xhci_port_connected(hc, 1) == 1);
    xhci_advance(hc, PORT_POLL_MS);
    xhci_events(hc);
    CHECK("a quarter second on, the ports are read again", portsc_reads != 0);
    CHECK("and the device's leaving is seen", xhci_port_connected(hc, 1) == 0);
    /* The model keeps the reset bit as written: a write without it reads
     * back clear, where a controller would keep the reset going. */
    port_reset_completes = 0;
    reg[M_PORTSC(2)] |= M_PORTSC_CCS | M_PORTSC_PR | M_PORTSC_CSC;
    post_event(TRB_TYPE_PORT_CHANGE, TRB_COMPLETION_SUCCESS, 0, 3u << 24);
    xhci_events(hc);
    CHECK("a scan clears a resetting port's connect change",
          (reg[M_PORTSC(2)] & M_PORTSC_CSC) == 0);
    CHECK("without writing its reset bit again", (reg[M_PORTSC(2)] & M_PORTSC_PR) == 0);

    /* A reset abandoned by the device's leaving: the scan that sees the
     * port empty ends it, and clears the reset change bit that comes after,
     * which would hold back the port's later events. */
    reg[M_PORTSC(3)] |= M_PORTSC_CCS;
    CHECK("a reset is begun on another port", xhci_port_reset_begin(hc, 3) == 0);
    reg[M_PORTSC(3)] &= ~(M_PORTSC_CCS | M_PORTSC_PR);
    reg[M_PORTSC(3)] |= M_PORTSC_CSC;
    post_event(TRB_TYPE_PORT_CHANGE, TRB_COMPLETION_SUCCESS, 0, 4u << 24);
    xhci_events(hc);
    CHECK("the device's leaving is seen", xhci_port_connected(hc, 3) == 0);
    reg[M_PORTSC(3)] |= M_PORTSC_PRC;
    post_event(TRB_TYPE_PORT_CHANGE, TRB_COMPLETION_SUCCESS, 0, 4u << 24);
    xhci_events(hc);
    CHECK("and the reset change bit that follows is cleared by the scan",
          (reg[M_PORTSC(3)] & M_PORTSC_PRC) == 0);

    /* A stale reset change bit left where no scan has read it yet is
     * cleared by the write that starts the next reset. */
    reg[M_PORTSC(3)] |= M_PORTSC_CCS | M_PORTSC_PRC;
    CHECK("a new reset is begun", xhci_port_reset_begin(hc, 3) == 0);
    CHECK("which clears the stale reset change bit", (reg[M_PORTSC(3)] & M_PORTSC_PRC) == 0);
    CHECK("so it is not taken for this reset's end", xhci_port_reset_done(hc, 3) == 0);
    port_reset_completes = 1;
    CHECK("a port the controller does not have is not connected", xhci_port_connected(hc, 99) == 0);
}

/**
 * Run the rows and print the result; return 1 when a row failed.
 *
 * Bring-up. The scratchpad count is five bits in each half of one word, the
 * low five at the top, so a driver that read either half alone would ask for
 * the wrong number of pages. What was taken from the firmware is given back
 * whether the driver is finished with it or could not use it at all, since a
 * firmware that emulates a PS/2 keyboard out of a USB one would otherwise
 * lose that keyboard to a kernel that had given up. A controller that was
 * started is halted on the way out and its claim is not given back:
 * restoring the firmware's interrupt sources wakes its system-management
 * handler, which on a laptop can take twenty seconds in the middle of a
 * reboot. A bring-up that failed does give the controller back.
 *
 * The extended capability list is the controller's, so the driver checks it.
 * A head outside the mapped window is the one malformed value a single entry
 * can produce, since a next pointer is a byte and no one hop can leave a 64
 * KiB aperture; the check is made on every step, not only on the head, and a
 * walk survives a circle. A controller that is not ready may have nothing
 * but its own status written, so the driver waits for CNR before it touches
 * the command register.
 *
 * Commands. An abort is a request that the controller answers by stopping
 * the ring, after which the driver may use the ring again. A command nobody
 * waits for is aborted at its deadline alone, so the ring is not held for
 * every device after the one given up on. A completion naming a block the
 * driver is not waiting on belongs to a command already abandoned and does
 * not answer the one in flight. The command ring wraps through the link block
 * at its end with both sides changing cycle there, and the driver follows the
 * event ring through its wrap rather than stopping at the end.
 *
 * Ports and devices. Half of PORTSC's bits are cleared by writing them as
 * one. A slot context says where a device is with the route string, the root
 * port, a hub's own words, and the translator's for a device below a
 * high-speed hub, as the specification gives them. A hub's slot context
 * gains the hub bit and its port count through the evaluate command, and a
 * high-speed hub with one translator per port gains the multi-TT bit and its
 * think time. A low-speed device below that hub has the hub's slot and port
 * in its third word and the multi-TT bit, without the think time, which is
 * the hub's alone; a full-speed device two tiers down has the high-speed hub
 * as its translator. A halted endpoint is reset and its ring pointed at the
 * block the driver will write next, since an endpoint left alone stays
 * unusable for the rest of the boot. Slots are numbered from one, so the last
 * the controller may give out is its own count. The chipset's routing moves
 * to this controller every pin its mask allows: this kernel has no driver for
 * the companion EHCI, so a pin left there is a socket nothing can reach, and
 * a pin the mask does not allow stays out of the record.
 *
 * Transfers. A control transfer is three blocks and one event, asked for on
 * the block that says how much arrived. A halted endpoint takes nothing until
 * it is reset and moved on, and a status stage that stalls fails the transfer
 * whatever its data stage said, the bytes being the data stage's. The
 * endpoint context's interval is derived from the descriptor's, in another
 * unit and scale, so a driver that copied it would poll a keyboard sixty-four
 * times too often or too seldom. A bulk endpoint's context type is 2 outward
 * and 6 inward, against the interrupt endpoint's 3 and 7, and its packet size
 * is the descriptor's: 64 at full speed, 512 at high speed, 1024 at
 * SuperSpeed. A transfer carries a number of the caller's, which its
 * completion gives back, so a caller that gave up on one tells its answer
 * from the answer it waits for now.
 *
 * Completions. More transfer events than the completion queue holds stop the
 * drain at the queue's end and wait on the event ring for the next pass; a
 * drain that dropped the ninth would leave its transfer outstanding forever,
 * which for a hub's change endpoint is a hub that never reports again. A
 * completion for a closed device is dropped, since its slot may be the next
 * device's; a stick pulled mid-transfer is a device closed after the
 * controller wrote its event. A slot handle past the slots the controller
 * said it had is rejected by everything that takes one, rather than written
 * past the tables.
 *
 * Interrupts. With MSI on, the interrupter moderates nothing, both enables
 * are set, and the device's capability has the vector it was given. A device
 * with no MSI leaves the controller as it was, since an interrupter on with
 * nothing to send loses its events. On the PCI line the firmware routed, the
 * command register's interrupt disable bit is cleared, both enables are set,
 * and an event asserts the line through USBSTS's event bit, which the
 * acknowledgement clears with IMAN's pending bit; a level line left with
 * either set is taken forever. The acknowledgement writes the pending bit as
 * one and keeps the enable beside it, since a bare write of the pending bit
 * clears the enable. The drain writes ERDP's busy bit as one, and only then
 * does the controller raise another interrupt; written as zero, the bit stays
 * set and no interrupt follows. A drain that finds nothing still writes it,
 * since the timer's pump can take the event before the handler's message is
 * delivered and leave the handler an empty ring with the bit set; the model is
 * put straight into that state, which its own sequence cannot reach. An event
 * written between the acknowledgement and the drain is taken by that drain.
 *
 * Bulk transfers over the map. An IN transfer starting mid-page is nine
 * blocks over nine pages, each at the page the map gives, with the packets
 * left after it, the chain bit on all but the last, the short-packet event on
 * the intermediate IN blocks and the event on the last, and the bytes landing
 * where the blocks said; the same OUT asks for no short-packet events. A 512
 * KiB transfer is one descriptor of 129 blocks, 2048 bytes of the first page,
 * whole pages between and 2048 of the last, and one piece more than a record
 * holds is refused before publication. A transfer started three blocks
 * before the ring's end crosses a Link that has the chain bit. A short packet
 * on the third block gives one completion, short by the bytes not moved, and
 * retires the transfer, with an event for its last block or, as QEMU does,
 * without; that event ends no other transfer, the blocks after the short one
 * are not written over while the controller may read them, and a control
 * transfer waits for its status stage instead. A failure on the second
 * block counts the bytes through the block before plus the failing block's
 * own, halts the endpoint, and keeps the transfer until the reset and the
 * dequeue are answered. A failed translation and a third transfer with no
 * record free leave the ring and its pointer untouched. A stop sets the
 * dequeue to the enqueue pointer with the producer's cycle, and no old block
 * runs again. With two transfers outstanding, an event for the first has its
 * generation, not the latest submission's, and an event for no transfer is
 * dropped and counted. A block the controller could not run leaves the
 * endpoint in the Error state, which a Set TR Dequeue alone moves on. A held
 * record outlives the next submission on its endpoint. At the first barrier
 * of a submission every block but the first is visible and the first is not.
 */
/* ---- isochronous transfers ---- */

/* The transfers the isochronous rows give, each of up to 32 packets of 3072
 * bytes, three transactions of 1024 in a microframe. */
#define ISO_PACKET 3072u
static uint8_t iso_buf[9][32 * ISO_PACKET] __attribute__((aligned(4096)));
static struct usb_iso_packet iso_pk[9][32];
static struct usb_iso_transfer iso_x[9];

/** Return an isochronous endpoint of device one: number `number` going
 * `direction`, `max_packet` bytes and `mult` extra transactions a
 * microframe, every microframe. */
static struct usb_endpoint iso_ep(int number, int direction, int max_packet, int mult)
{
    struct usb_endpoint ep;

    ep.number = number;
    ep.direction = direction;
    ep.type = USB_EP_ISOCHRONOUS;
    ep.max_packet = max_packet;
    ep.interval = 1;
    ep.mult = mult;
    ep.max_burst = 0;
    ep.max_esit_payload = 0;
    return ep;
}

/**
 * Bring up a controller with a high-speed device on root port 0, slot 1,
 * with an isochronous IN endpoint at DCI 3 of 1024 bytes and three
 * transactions a microframe, and with `out` an isochronous OUT endpoint at
 * DCI 4 of 1024 bytes. Returns 1 when each command succeeded.
 */
static int iso_up(int out)
{
    struct usb_command_result result;
    struct usb_location where = root_at(0);
    struct usb_endpoint ep;
    int ok = 1;

    model_reset();
    xhci_read_caps(hc);
    xhci_halt_reset(hc);
    xhci_start(hc);
    reg[M_PORTSC(0)] |= M_PORTSC_CCS | (3u << 10);
    xhci_device_open(hc, &where, USB_SPEED_HIGH);
    xhci_events(hc);
    ok &= xhci_command_done(hc, &result) == 1;
    xhci_device_address(hc, 1);
    xhci_events(hc);
    ok &= xhci_command_done(hc, &result) == 1;
    ep = iso_ep(1, USB_DIR_IN, 1024, 2);
    ok &= xhci_endpoint_open(hc, 1, &ep) == 0;
    xhci_events(hc);
    ok &= xhci_command_done(hc, &result) == 1;
    if (out) {
        ep = iso_ep(2, USB_DIR_OUT, 1024, 0);
        ok &= xhci_endpoint_open(hc, 1, &ep) == 0;
        xhci_events(hc);
        ok &= xhci_command_done(hc, &result) == 1;
    }
    return ok;
}

/** Make transfer `n`: `count` packets of `length` bytes, laid one after
 * another, as soon as possible or from frame `frame`. */
static struct usb_iso_transfer *iso_make(int n, int count, uint32_t length, int asap,
                                         uint32_t frame)
{
    int k;

    for (k = 0; k < count; k++) {
        iso_pk[n][k].offset = (uint32_t)k * length;
        iso_pk[n][k].length = length;
        iso_pk[n][k].actual = 0xDEAD;
        iso_pk[n][k].status = -1;
    }
    for (k = 0; k < (int)sizeof(iso_buf[n]); k++) {
        iso_buf[n][k] = 0;
    }
    iso_x[n].buffer = iso_buf[n];
    iso_x[n].length = (uint32_t)count * length;
    iso_x[n].packets = iso_pk[n];
    iso_x[n].count = count;
    iso_x[n].generation = 0x500u + (uint32_t)n;
    iso_x[n].asap = asap;
    iso_x[n].frame = frame;
    return &iso_x[n];
}

/** Return 1 when each packet of `x` that moved bytes holds what TD
 * `first_td` plus its index carried, up to its `actual`, and nothing past
 * it. */
static int iso_landed(const struct usb_iso_transfer *x, unsigned first_td)
{
    int k;
    uint32_t j;

    for (k = 0; k < x->count; k++) {
        const struct usb_iso_packet *pk = &x->packets[k];

        for (j = 0; j < pk->length; j++) {
            uint8_t want = j < pk->actual ? iso_pattern(first_td + (unsigned)k, j) : 0;

            if (x->buffer[pk->offset + j] != want) {
                return 0;
            }
        }
    }
    return 1;
}

/** Take the next completion: 1 when there is one and it reports `x`. */
static int iso_reported(const struct usb_iso_transfer *x, struct usb_completion *c)
{
    return xhci_poll(hc, c) == 1 && c->iso == x && c->generation == x->generation &&
           c->endpoint >= 2;
}

/** Return 1 when packets `from` to `to` of `x` have `status` and `actual`. */
static int iso_packets(const struct usb_iso_transfer *x, int from, int to, int status,
                       uint32_t actual)
{
    int k;

    for (k = from; k <= to; k++) {
        if (x->packets[k].status != status || x->packets[k].actual != actual) {
            return 0;
        }
    }
    return 1;
}

/** Stop isochronous `dci` of device one as the core does: Stop Endpoint,
 * Set TR Dequeue, retire. Returns 1 when both commands succeeded. */
static int iso_quiesce(uint32_t dci, int reset)
{
    struct usb_command_result result;
    int ok = 1;

    xhci_endpoint_quiescing(hc, 1, (int)dci, 1);
    ok &= (reset ? xhci_endpoint_reset(hc, 1, (int)dci) : xhci_endpoint_stop(hc, 1, (int)dci)) == 0;
    xhci_events(hc);
    ok &= xhci_command_done(hc, &result) == 1;
    ok &= xhci_endpoint_dequeue_here(hc, 1, (int)dci) == 0;
    xhci_events(hc);
    ok &= xhci_command_done(hc, &result) == 1;
    xhci_endpoint_retire_all(hc, 1, (int)dci);
    xhci_endpoint_quiescing(hc, 1, (int)dci, 0);
    return ok;
}

/** Frame IDs on a controller that takes them: packet k of a transfer from
 * frame 2046 goes out in frame 2046 + k/8, wrapping at 2048. */
static void iso_frames_rows(void)
{
    struct usb_completion c;
    struct usb_iso_transfer *x;
    uint32_t k;
    int ok;

    CHECK("iso: the device comes up again", iso_up(0));
    hc->cfc = 1;
    x = iso_make(0, 32, ISO_PACKET, 0, 2046);
    CHECK("iso: a transfer from a given frame is queued", xhci_iso_submit(hc, 1, 3, x) == 0);
    iso_run(3, 32, 0);
    CHECK("iso: its TDs carry the frame, eight to a frame, wrapping at 2048",
          !(iso_last_frame[0] & TRB_SIA) &&
              ((iso_last_frame[0] >> TRB_FRAME_SHIFT) & 0x7FFu) == 2046u);
    for (k = 0, ok = 1; k < hc->slots[1].td[3][0].count; k++) {
        const uint32_t *h = ring_block(&hc->slots[1], 3, hc->slots[1].td[3][0].idx[k]);
        uint32_t pk = hc->slots[1].td[3][0].pkt[k];

        if (((h[3] >> TRB_TYPE_SHIFT) & TRB_TYPE_MASK) == TRB_TYPE_ISOCH) {
            ok &= ((h[3] >> TRB_FRAME_SHIFT) & 0x7FFu) == ((2046u + pk / 8u) & 0x7FFu);
        }
    }
    CHECK("iso: packet k in frame 2046 + k/8", ok);
    xhci_events(hc);
    CHECK("iso: and it is reported whole", iso_reported(x, &c) && c.status == USB_XFER_OK);
}

/**
 * A transfer of 32 packets on a multi-page ring: the endpoint context, the
 * blocks of each TD, the completion reported once with every packet's bytes,
 * eight transfers in flight and a ninth refused, and Frame IDs on a
 * controller that takes them.
 */
static void iso_packets32_row(void)
{
    struct usb_completion c;
    struct usb_iso_transfer *x;
    const uint32_t *entry;
    const uint32_t *b;
    uint32_t at, k, bei = 0, ioc = 0, chain = 0;
    int n, ok;

    CHECK("iso: a device with an isochronous IN endpoint comes up", iso_up(0));
    entry = context_entry(hc, hc->input_ctx, 4);
    CHECK("iso: its context is Isoch IN, with no retries",
          ((entry[1] >> 3) & 7u) == 5u && ((entry[1] >> 1) & 3u) == 0);
    CHECK("iso: 1024 bytes a packet, three a microframe as Max Burst Size 2, Mult 0",
          (entry[1] >> 16) == 1024u && ((entry[1] >> 8) & 0xFFu) == 2u &&
              ((entry[0] >> 8) & 3u) == 0);
    CHECK("iso: every microframe, and 3072 bytes in each",
          ((entry[0] >> 16) & 0xFFu) == 0 && (entry[4] >> 16) == ISO_PACKET &&
              (entry[4] & 0xFFFFu) == ISO_PACKET && (entry[0] >> 24) == 0);
    CHECK("iso: its ring is five pages",
          ring_segs(&hc->slots[1], 3) == XHCI_ISO_RING_SEGS && td_count(&hc->slots[1], 3) == 8);

    x = iso_make(0, 32, ISO_PACKET, 1, 0);
    at = hc->slots[1].enqueue[3];
    CHECK("iso: a transfer of 32 packets is queued", xhci_iso_submit(hc, 1, 3, x) == 0);
    CHECK("iso: and its doorbell rung", iso_doorbells == 1);
    b = ring_block(&hc->slots[1], 3, at);
    CHECK("iso: the first block is an Isoch block, as soon as possible, of three packets",
          ((b[3] >> TRB_TYPE_SHIFT) & TRB_TYPE_MASK) == TRB_TYPE_ISOCH && (b[3] & TRB_SIA) &&
              ((b[3] >> TRB_TBC_SHIFT) & 3u) == 0 && ((b[3] >> TRB_TLBPC_SHIFT) & 0xFu) == 2u &&
              (b[3] & TRB_ISP));
    for (k = 0; k < hc->slots[1].td[3][0].count; k++) {
        b = ring_block(&hc->slots[1], 3, hc->slots[1].td[3][0].idx[k]);
        ioc += (b[3] & TRB_IOC) != 0;
        bei += (b[3] & TRB_BEI) != 0;
        chain += (b[3] & TRB_CHAIN) != 0;
    }
    CHECK("iso: each TD asks for its event, all but the last without an interrupt",
          ioc == 32 && bei == 31 && (b[3] & TRB_IOC) && !(b[3] & TRB_BEI));
    CHECK("iso: a packet across a page is two blocks, chained",
          chain == hc->slots[1].td[3][0].count - 32 && chain > 0);
    CHECK("iso: the controller services 32 TDs", iso_run(3, 64, 0) == 32);
    xhci_events(hc);
    CHECK("iso: the transfer is reported once its last packet ends", iso_reported(x, &c));
    CHECK("iso: whole", c.status == USB_XFER_OK && c.length == 32 * ISO_PACKET && c.residual == 0);
    CHECK("iso: every packet whole", iso_packets(x, 0, 31, USB_XFER_OK, ISO_PACKET));
    CHECK("iso: with the bytes each packet carried", iso_landed(x, 1));
    CHECK("iso: and only once", xhci_poll(hc, &c) == 0);

    for (n = 0, ok = 1; n < 8; n++) {
        ok &= xhci_iso_submit(hc, 1, 3, iso_make(n, 32, ISO_PACKET, 1, 0)) == 0;
    }
    CHECK("iso: eight transfers are in flight at once, past the first page", ok);
    CHECK("iso: and a ninth is refused",
          xhci_iso_submit(hc, 1, 3, iso_make(8, 32, ISO_PACKET, 1, 0)) == -EBUSY);
    CHECK("iso: the controller services them all", iso_run(3, 300, 0) == 256);
    xhci_events(hc);
    for (n = 0, ok = 1; n < 8; n++) {
        ok &= iso_reported(&iso_x[n], &c) && c.status == USB_XFER_OK &&
              iso_packets(&iso_x[n], 0, 31, USB_XFER_OK, ISO_PACKET) &&
              iso_landed(&iso_x[n], 33 + 32 * (unsigned)n);
    }
    CHECK("iso: each is reported in order, whole", ok && xhci_poll(hc, &c) == 0);
    CHECK("iso: and the records are free again",
          xhci_iso_submit(hc, 1, 3, iso_make(8, 32, ISO_PACKET, 1, 0)) == 0);

    iso_frames_rows();
}

/** Short packets in the middle of a transfer: each with its own count, the
 * packets after at their own places, a second event for a short TD counted
 * once. */
static void iso_short_row(void)
{
    struct usb_completion c;
    struct usb_iso_transfer *x;
    int twice;

    for (twice = 0; twice < 2; twice++) {
        CHECK("iso short: the device comes up", iso_up(0));
        iso_short_mask = (1u << 4) | (1u << 16);
        iso_short_left = 1000;
        iso_short_twice = twice;
        x = iso_make(0, 32, ISO_PACKET, 1, 0);
        CHECK("iso short: a transfer is queued", xhci_iso_submit(hc, 1, 3, x) == 0);
        iso_run(3, 32, 0);
        xhci_events(hc);
        CHECK("iso short: it is reported", iso_reported(x, &c) && c.status == USB_XFER_OK);
        CHECK("iso short: less the bytes the short packets left",
              c.length == 32 * ISO_PACKET && c.residual == 2000);
        CHECK("iso short: the short packets have their own counts",
              iso_packets(x, 4, 4, USB_XFER_SHORT, ISO_PACKET - 1000) &&
                  iso_packets(x, 16, 16, USB_XFER_SHORT, ISO_PACKET - 1000));
        CHECK("iso short: the rest are whole", iso_packets(x, 0, 3, USB_XFER_OK, ISO_PACKET) &&
                                                   iso_packets(x, 5, 15, USB_XFER_OK, ISO_PACKET) &&
                                                   iso_packets(x, 17, 31, USB_XFER_OK, ISO_PACKET));
        CHECK("iso short: every packet's bytes at its own offset", iso_landed(x, 1));
        CHECK("iso short: once", xhci_poll(hc, &c) == 0 && xhci_dropped_events(hc, 1) == 0);
    }
}

/** A short last packet whose event names its first block, with none for its
 * last, as QEMU posts it, retires the record, so that every record takes a
 * transfer again; a second event for the last block, as a real controller
 * posts it, ends nothing more and is not counted dropped. */
static void iso_short_last_row(void)
{
    struct usb_completion c;
    struct usb_iso_transfer *x;
    struct xhci_td *t;
    int twice, n, taken;

    for (twice = 0; twice < 2; twice++) {
        CHECK("iso short last: the device comes up", iso_up(0));
        iso_short_mask = 1u << 30;
        iso_short_left = 1000;
        iso_short_twice = twice;
        /* packet 30 of 31 crosses a page: two blocks */
        x = iso_make(0, 31, ISO_PACKET, 1, 0);
        t = &hc->slots[1].td[3][0];
        CHECK("iso short last: a transfer whose last packet has two blocks is queued",
              xhci_iso_submit(hc, 1, 3, x) == 0 && t->count > 2 && t->pkt[t->count - 1] == 30 &&
                  t->pkt[t->count - 2] == 30);
        iso_run(3, 31, 0);
        xhci_events(hc);
        CHECK("iso short last: it is reported with its last packet short",
              iso_reported(x, &c) && c.status == USB_XFER_OK &&
                  iso_packets(x, 30, 30, USB_XFER_SHORT, 2048 - 1000) &&
                  iso_packets(x, 0, 29, USB_XFER_OK, ISO_PACKET));
        CHECK("iso short last: the record is retired", hc->slots[1].td[3][0].retired);
        for (n = 1, taken = 0; n <= USB_ISO_IN_FLIGHT; n++) {
            taken += xhci_iso_submit(hc, 1, 3, iso_make(n, 31, ISO_PACKET, 1, 0)) == 0;
        }
        CHECK("iso short last: every record takes a transfer again", taken == USB_ISO_IN_FLIGHT);
        CHECK("iso short last: once", xhci_poll(hc, &c) == 0 && xhci_dropped_events(hc, 1) == 0);
    }
}

/** A missed service interval: the TDs the controller skipped are found by
 * the next event, or at the end by the ring's emptiness, and reported
 * failed with no bytes. */
static void iso_missed_row(void)
{
    struct usb_completion c;
    struct usb_iso_transfer *x;
    int n;

    CHECK("iso missed: the device comes up", iso_up(0));
    iso_miss_from = 10;
    iso_miss_n = 3;
    x = iso_make(0, 32, ISO_PACKET, 1, 0);
    CHECK("iso missed: a transfer is queued", xhci_iso_submit(hc, 1, 3, x) == 0);
    iso_run(3, 32, 0);
    xhci_events(hc);
    CHECK("iso missed: it is reported", iso_reported(x, &c) && c.status == USB_XFER_OK);
    CHECK("iso missed: the skipped packets failed with no bytes",
          iso_packets(x, 9, 11, USB_XFER_FAILED, 0) && c.residual == 3 * ISO_PACKET);
    CHECK("iso missed: the others whole", iso_packets(x, 0, 8, USB_XFER_OK, ISO_PACKET) &&
                                              iso_packets(x, 12, 31, USB_XFER_OK, ISO_PACKET) &&
                                              iso_landed(x, 1));

    CHECK("iso missed: the device comes up again", iso_up(0));
    iso_miss_from = 30;
    iso_miss_n = 3;
    x = iso_make(0, 32, ISO_PACKET, 1, 0);
    CHECK("iso missed: a transfer is queued", xhci_iso_submit(hc, 1, 3, x) == 0);
    iso_run(3, 32, 0);
    xhci_events(hc);
    CHECK("iso missed: with its last packets skipped it waits", xhci_poll(hc, &c) == 0);
    iso_run(3, 1, 1);
    xhci_events(hc);
    CHECK("iso missed: until the ring is found empty",
          iso_reported(x, &c) && iso_packets(x, 29, 31, USB_XFER_FAILED, 0) &&
              iso_packets(x, 0, 28, USB_XFER_OK, ISO_PACKET));
    CHECK("iso missed: and its record is free", hc->slots[1].td[3][0].retired == 1);

    for (n = 0; n < 2; n++) {
        CHECK("iso missed: the device comes up a third time", iso_up(0));
        iso_miss_from = 31;
        iso_miss_n = 2;
        iso_empty_null = n;
        x = iso_make(0, 32, ISO_PACKET, 1, 0);
        CHECK("iso missed: a transfer is queued", xhci_iso_submit(hc, 1, 3, x) == 0);
        iso_run(3, 33, 1);
        CHECK("iso missed: one more is queued after the ring was found empty",
              xhci_iso_submit(hc, 1, 3, iso_make(1, 32, ISO_PACKET, 1, 0)) == 0);
        xhci_events(hc);
        CHECK("iso missed: the first is reported with its last two packets skipped",
              iso_reported(x, &c) && iso_packets(x, 30, 31, USB_XFER_FAILED, 0) &&
                  iso_packets(x, 0, 29, USB_XFER_OK, ISO_PACKET));
        if (n == 0) {
            CHECK("iso missed: the second, behind where the ring was empty, is not passed",
                  xhci_poll(hc, &c) == 0 && !hc->slots[1].td[3][1].retired);
            iso_run(3, 32, 0);
            xhci_events(hc);
            CHECK("iso missed: and is serviced whole",
                  iso_reported(&iso_x[1], &c) &&
                      iso_packets(&iso_x[1], 0, 31, USB_XFER_OK, ISO_PACKET));
        } else {
            CHECK("iso missed: from an older controller, naming no block, every one is passed",
                  iso_reported(&iso_x[1], &c) && iso_packets(&iso_x[1], 0, 31, USB_XFER_FAILED, 0));
        }
    }
}

/** The ring found empty: no transfer ends for it, one queued after the
 * event was posted is not taken for passed, and the endpoint runs on. */
static void iso_underrun_row(void)
{
    struct usb_completion c;
    struct usb_iso_transfer *x;
    uint32_t dci;

    for (dci = 3; dci <= 4; dci++) {
        CHECK("iso underrun: the device comes up with IN and OUT", iso_up(1));
        x = iso_make(0, 32, ISO_PACKET / 3, 1, 0);
        CHECK("iso underrun: a transfer is queued", xhci_iso_submit(hc, 1, (int)dci, x) == 0);
        if (dci == 4) {
            const uint32_t *b = ring_block(&hc->slots[1], 4, hc->slots[1].td[4][0].idx[0]);

            CHECK("iso underrun: an OUT block asks for no short packet event", !(b[3] & TRB_ISP));
        }
        iso_run(dci, 32, 0);
        xhci_events(hc);
        CHECK("iso underrun: it is reported whole",
              iso_reported(x, &c) && iso_packets(x, 0, 31, USB_XFER_OK, ISO_PACKET / 3));
        iso_run(dci, 1, 1);
        x = iso_make(1, 32, ISO_PACKET / 3, 1, 0);
        CHECK("iso underrun: one more is queued as the ring is found empty",
              xhci_iso_submit(hc, 1, (int)dci, x) == 0);
        xhci_events(hc);
        CHECK(dci == 3 ? "iso underrun: a Ring Overrun ends no transfer"
                       : "iso underrun: a Ring Underrun ends no transfer",
              xhci_poll(hc, &c) == 0 && xhci_dropped_events(hc, 1) == 0);
        CHECK("iso underrun: the endpoint is still running",
              xhci_endpoint_state(hc, 1, (int)dci) == XHCI_EP_RUNNING);
        iso_run(dci, 32, 0);
        xhci_events(hc);
        CHECK("iso underrun: and the next transfer is serviced whole",
              iso_reported(x, &c) && c.status == USB_XFER_OK &&
                  iso_packets(x, 0, 31, USB_XFER_OK, ISO_PACKET / 3));
    }
}

/** A stop, and a reset after a halt, with transfers in flight: each is
 * retired and reported failed, the packets that ended before it keeping
 * their bytes, and the endpoint takes transfers again. */
static void iso_stop_row(void)
{
    struct usb_completion c;
    int n, ok;

    CHECK("iso stop: the device comes up", iso_up(0));
    for (n = 0, ok = 1; n < 3; n++) {
        ok &= xhci_iso_submit(hc, 1, 3, iso_make(n, 32, ISO_PACKET, 1, 0)) == 0;
    }
    CHECK("iso stop: three transfers are queued", ok);
    iso_run(3, 40, 0);
    xhci_events(hc);
    CHECK("iso stop: the first is reported",
          iso_reported(&iso_x[0], &c) && c.status == USB_XFER_OK);
    CHECK("iso stop: the second waits", xhci_poll(hc, &c) == 0);
    CHECK("iso stop: the endpoint is stopped and moved on", iso_quiesce(3, 0));
    CHECK("iso stop: on its block, which posted the Stopped event", stop_events == 1);
    CHECK("iso stop: the second is reported failed",
          iso_reported(&iso_x[1], &c) && c.status == USB_XFER_FAILED);
    CHECK("iso stop: its first eight packets whole, the rest failed with no bytes",
          iso_packets(&iso_x[1], 0, 7, USB_XFER_OK, ISO_PACKET) &&
              iso_packets(&iso_x[1], 8, 31, USB_XFER_FAILED, 0) && c.residual == 24 * ISO_PACKET &&
              iso_landed(&iso_x[1], 33));
    CHECK("iso stop: the third failed whole",
          iso_reported(&iso_x[2], &c) && c.status == USB_XFER_FAILED &&
              iso_packets(&iso_x[2], 0, 31, USB_XFER_FAILED, 0));
    CHECK("iso stop: and nothing more", xhci_poll(hc, &c) == 0);
    for (n = 0, ok = 1; n < 8; n++) {
        ok &= xhci_iso_submit(hc, 1, 3, iso_make(n, 32, ISO_PACKET, 1, 0)) == 0;
    }
    CHECK("iso stop: every record is free again", ok);
    iso_run(3, 300, 0);
    xhci_events(hc);
    for (n = 0, ok = 1; n < 8; n++) {
        ok &= iso_reported(&iso_x[n], &c) && c.status == USB_XFER_OK;
    }
    CHECK("iso stop: and the endpoint runs them", ok);

    CHECK("iso reset: the device comes up", iso_up(0));
    iso_babble_at = 5;
    CHECK("iso reset: two transfers are queued",
          xhci_iso_submit(hc, 1, 3, iso_make(0, 32, ISO_PACKET, 1, 0)) == 0 &&
              xhci_iso_submit(hc, 1, 3, iso_make(1, 32, ISO_PACKET, 1, 0)) == 0);
    iso_run(3, 32, 0);
    xhci_events(hc);
    CHECK("iso reset: babble halts the endpoint", xhci_endpoint_state(hc, 1, 3) == XHCI_EP_HALTED);
    CHECK("iso reset: which takes no transfer",
          xhci_iso_submit(hc, 1, 3, iso_make(2, 32, ISO_PACKET, 1, 0)) == -EBUSY);
    CHECK("iso reset: the endpoint is reset and moved on", iso_quiesce(3, 1));
    CHECK("iso reset: the first is reported failed, the babbling packet among them",
          iso_reported(&iso_x[0], &c) && c.status == USB_XFER_FAILED &&
              iso_packets(&iso_x[0], 0, 3, USB_XFER_OK, ISO_PACKET) &&
              iso_packets(&iso_x[0], 4, 31, USB_XFER_FAILED, 0));
    CHECK("iso reset: the second too", iso_reported(&iso_x[1], &c) && c.status == USB_XFER_FAILED);
    CHECK("iso reset: a transfer is queued again",
          xhci_iso_submit(hc, 1, 3, iso_make(2, 32, ISO_PACKET, 1, 0)) == 0);
    iso_run(3, 32, 0);
    xhci_events(hc);
    CHECK("iso reset: and serviced whole", iso_reported(&iso_x[2], &c) && c.status == USB_XFER_OK);
}

/** Return the pages of the arena taken. */
static unsigned arena_out(void)
{
    unsigned i, n = 0;

    for (i = 0; i < ARENA_PAGES; i++) {
        n += arena_taken[i];
    }
    return n;
}

/** A reconfiguration the controller accepts: the old endpoint dropped and a
 * new one added at its index in one command, the new one streaming; then
 * one dropped alone and added again; and a drop refused while a transfer
 * is in flight. */
static void iso_reconfigure_row(void)
{
    struct usb_command_result result;
    struct usb_completion c;
    struct usb_endpoint ep = iso_ep(1, USB_DIR_IN, 512, 0);
    struct usb_iso_transfer *x;
    const uint32_t *control, *entry, *b;
    uint32_t *old;
    int drop = 3;

    CHECK("iso reconfigure: the device comes up", iso_up(0));
    old = hc->slots[1].ring[3];
    commands_seen = 0;
    CHECK("iso reconfigure: the exchange is issued",
          xhci_endpoints_reconfigure(hc, 1, &drop, 1, &ep, 1) == 0);
    control = context_entry(hc, hc->input_ctx, 0);
    entry = context_entry(hc, hc->input_ctx, 4);
    CHECK("iso reconfigure: as one Configure Endpoint dropping and adding DCI 3",
          commands_seen == 1 && last_command_type == TRB_TYPE_CONFIG_EP &&
              control[0] == (1u << 3) && control[1] == (1u | (1u << 3)));
    CHECK("iso reconfigure: with the new endpoint's context",
          (entry[1] >> 16) == 512u && ((entry[1] >> 8) & 0xFFu) == 0 && (entry[4] >> 16) == 512u &&
              ((context_entry(hc, hc->input_ctx, 1)[0] >> 27) == 3u));
    CHECK("iso reconfigure: while it runs the old ring is kept", hc->slots[1].ring[3] == old);
    xhci_events(hc);
    CHECK("iso reconfigure: the controller accepts", xhci_command_done(hc, &result) == 1);
    CHECK("iso reconfigure: and the endpoint has its new ring",
          hc->slots[1].ring[3] != 0 && hc->slots[1].ring[3] != old && hc->slots[1].open[3] &&
              hc->slots[1].kind[3].max_packet == 512u);
    x = iso_make(0, 32, 1024, 1, 0);
    CHECK("iso reconfigure: a transfer is queued on it", xhci_iso_submit(hc, 1, 3, x) == 0);
    b = ring_block(&hc->slots[1], 3, hc->slots[1].td[3][0].idx[0]);
    CHECK("iso reconfigure: packets of two transactions of 512",
          ((b[3] >> TRB_TLBPC_SHIFT) & 0xFu) == 1u);
    iso_run(3, 32, 0);
    xhci_events(hc);
    CHECK("iso reconfigure: and serviced whole",
          iso_reported(x, &c) && iso_packets(x, 0, 31, USB_XFER_OK, 1024));

    CHECK("iso reconfigure: a transfer is queued",
          xhci_iso_submit(hc, 1, 3, iso_make(1, 32, 1024, 1, 0)) == 0);
    CHECK("iso reconfigure: the endpoint is not dropped under it",
          xhci_endpoints_reconfigure(hc, 1, &drop, 1, 0, 0) == -EBUSY);
    iso_quiesce(3, 0);
    xhci_poll(hc, &c);
    CHECK("iso reconfigure: once stopped it is dropped alone",
          xhci_endpoints_reconfigure(hc, 1, &drop, 1, 0, 0) == 0);
    xhci_events(hc);
    CHECK("iso reconfigure: the controller accepts the drop",
          xhci_command_done(hc, &result) == 1 && !hc->slots[1].open[3] && !hc->slots[1].ring[3]);
    CHECK("iso reconfigure: and the endpoint takes no transfer",
          xhci_iso_submit(hc, 1, 3, iso_make(2, 32, 1024, 1, 0)) == -EINVAL);
    ep = iso_ep(1, USB_DIR_IN, 1024, 2);
    CHECK("iso reconfigure: it is added back alone",
          xhci_endpoints_reconfigure(hc, 1, 0, 0, &ep, 1) == 0);
    xhci_events(hc);
    CHECK("iso reconfigure: and accepted",
          xhci_command_done(hc, &result) == 1 && hc->slots[1].open[3]);
    x = iso_make(3, 32, ISO_PACKET, 1, 0);
    CHECK("iso reconfigure: it streams again", xhci_iso_submit(hc, 1, 3, x) == 0);
    iso_run(3, 32, 0);
    xhci_events(hc);
    CHECK("iso reconfigure: whole",
          iso_reported(x, &c) && iso_packets(x, 0, 31, USB_XFER_OK, ISO_PACKET));
}

/** A reconfiguration refused for bandwidth: the controller's answer is
 * given, the old endpoint keeps its ring and streams again, and what was
 * taken for the new one is given back. */
static void iso_refused_row(void)
{
    struct usb_command_result result;
    struct usb_completion c;
    struct usb_endpoint ep = iso_ep(1, USB_DIR_IN, 1024, 2);
    struct usb_iso_transfer *x;
    uint32_t *old;
    unsigned pages;
    int drop = 3;

    CHECK("iso refused: the device comes up", iso_up(0));
    x = iso_make(0, 32, ISO_PACKET, 1, 0);
    xhci_iso_submit(hc, 1, 3, x);
    iso_run(3, 16, 0);
    xhci_events(hc);
    CHECK("iso refused: a transfer is stopped part way", iso_quiesce(3, 0));
    CHECK("iso refused: and reported", iso_reported(x, &c) && c.status == USB_XFER_FAILED);
    old = hc->slots[1].ring[3];
    pages = arena_out();
    ep.max_esit_payload = 49152;
    command_answer_code = USB_NO_BANDWIDTH;
    CHECK("iso refused: an exchange for a larger endpoint is issued",
          xhci_endpoints_reconfigure(hc, 1, &drop, 1, &ep, 1) == 0);
    CHECK("iso refused: asking for its bandwidth",
          (context_entry(hc, hc->input_ctx, 4)[4] >> 16) == (49152u & 0xFFFFu) &&
              (context_entry(hc, hc->input_ctx, 4)[0] >> 24) == 0 &&
              (context_entry(hc, hc->input_ctx, 4)[4] & 0xFFFFu) == (49152u & 0xFFFFu));
    CHECK("iso refused: and the new ring was taken", arena_out() == pages + XHCI_ISO_RING_SEGS);
    xhci_events(hc);
    CHECK("iso refused: the controller refuses for bandwidth",
          xhci_command_done(hc, &result) == -1 && result.code == USB_NO_BANDWIDTH);
    CHECK("iso refused: the old endpoint is as it was",
          hc->slots[1].ring[3] == old && hc->slots[1].open[3] && hc->slots[1].kind[3].iso &&
              hc->slots[1].kind[3].max_packet == 1024u && hc->reconf.active == 0);
    CHECK("iso refused: and the new ring given back", arena_out() == pages);
    x = iso_make(1, 32, ISO_PACKET, 1, 0);
    CHECK("iso refused: the old endpoint takes a transfer", xhci_iso_submit(hc, 1, 3, x) == 0);
    iso_run(3, 32, 0);
    xhci_events(hc);
    CHECK("iso refused: and streams it whole", iso_reported(x, &c) &&
                                                   iso_packets(x, 0, 31, USB_XFER_OK, ISO_PACKET) &&
                                                   iso_landed(x, 17));
}

/** Give the endpoint eight transfers and end them all at once with the
 * completion queue full, filled by hand, and no memory to be had. */
static void iso_late_fill(void)
{
    int n;

    CHECK("iso late: the device comes up", iso_up(0));
    for (n = 0; n < USB_ISO_IN_FLIGHT; n++) {
        CHECK("iso late: a transfer is queued",
              xhci_iso_submit(hc, 1, 3, iso_make(n, 1, ISO_PACKET, 1, 0)) == 0);
    }
    k_memset(hc->completions, 0, sizeof(hc->completions));
    hc->completion_head = hc->completion_tail + XHCI_COMPLETIONS;
    bump_refuses = 1;
    xhci_endpoint_retire_all(hc, 1, 3);
    bump_refuses = 0;
}

/** Completions that find the queue full and no memory: each is reported, in
 * order, after those in the queue, and its record takes a transfer again only
 * then; a slot closed takes those of its own off the list. */
static void iso_late_row(void)
{
    struct usb_completion c;
    int n, got = 0;

    iso_late_fill();
    CHECK("iso late: a record that waits takes no transfer",
          xhci_iso_submit(hc, 1, 3, iso_make(8, 1, ISO_PACKET, 1, 0)) == -EBUSY);
    for (n = 0; n < XHCI_COMPLETIONS; n++) {
        got += xhci_poll(hc, &c) == 1 && !c.iso;
    }
    CHECK("iso late: the queue is taken first", got == XHCI_COMPLETIONS);
    for (n = 0, got = 0; n < USB_ISO_IN_FLIGHT; n++) {
        got += iso_reported(&iso_x[n], &c) && c.status == USB_XFER_FAILED && c.device == 1 &&
               c.endpoint == 3 && c.length == ISO_PACKET && c.residual == ISO_PACKET;
    }
    CHECK("iso late: then every transfer in its order", got == USB_ISO_IN_FLIGHT);
    CHECK("iso late: and no more", xhci_poll(hc, &c) == 0 && !hc->late_head && !hc->late_tail);
    CHECK("iso late: the records take transfers again",
          xhci_iso_submit(hc, 1, 3, iso_make(8, 1, ISO_PACKET, 1, 0)) == 0);

    iso_late_fill();
    CHECK("iso late: the slot is closed", xhci_device_close(hc, 1) == 0);
    xhci_device_closed(hc, 1);
    for (n = 0; n < XHCI_COMPLETIONS; n++) {
        xhci_poll(hc, &c);
    }
    CHECK("iso late: and its records are off the list", xhci_poll(hc, &c) == 0 && !hc->late_tail);
}

/* The isochronous rows, each run alone by its name after `--iso=`, or all
 * with `--iso-only`. */
static const struct {
    const char *name;
    void (*run)(void);
} iso_rows[] = {
    {"packets32", iso_packets32_row},
    {"short", iso_short_row},
    {"short-last", iso_short_last_row},
    {"missed", iso_missed_row},
    {"underrun", iso_underrun_row},
    {"stop", iso_stop_row},
    {"reconfigure", iso_reconfigure_row},
    {"refused", iso_refused_row},
    {"late", iso_late_row},
};

/** Run the isochronous row named `name`, or every one for NULL. Returns -1
 * for a name that is no row. */
static int iso_select(const char *name)
{
    unsigned i;
    int found = 0;

    for (i = 0; i < sizeof(iso_rows) / sizeof(iso_rows[0]); i++) {
        if (!name || strcmp(name, iso_rows[i].name) == 0) {
            iso_rows[i].run();
            found = 1;
        }
    }
    return found ? 0 : -1;
}

/** Run `--iso-only`, the isochronous rows alone, or `--iso=NAME`, the one
 * named: 0 when they pass, 1 when one fails, 2 for an argument that names
 * no row. */
static int iso_main(const char *arg)
{
    int named = arg[0] == '-' && arg[1] == '-' && arg[2] == 'i' && arg[3] == 's' && arg[4] == 'o' &&
                arg[5] == '=';

    model_reset();
    discover();
    if ((!named && strcmp(arg, "--iso-only") != 0) || iso_select(named ? arg + 6 : 0) != 0) {
        printf("xhci_hosttest: no row %s\n", arg);
        return 2;
    }
    if (fails == 0) {
        printf("xhci_hosttest: OK\n");
        return 0;
    }
    printf("xhci_hosttest: %d failures\n", fails);
    return 1;
}

/** Describe in `t` a bulk IN transfer of `length` bytes at `buffer` under
 * `generation`, and give it to device one's endpoint 3. */
static int bulk_in(struct usb_transfer *t, uint8_t *buffer, uint32_t length, uint32_t generation)
{
    t->setup = 0;
    t->buffer = buffer;
    t->length = length;
    t->direction = USB_DIR_IN;
    t->generation = generation;
    return xhci_submit(hc, 1, 3, t);
}

/** Whether the next completion is that of `generation`, ended as `status` with
 * `moved` bytes. */
static int bulk_ended(uint32_t generation, int status, uint32_t moved)
{
    struct usb_completion c;

    return xhci_poll(hc, &c) == 1 && c.generation == generation && c.status == status &&
           c.length - c.residual == moved;
}

/** Two transfers in flight, every one short at another of its five blocks, for
 * eight laps of the ring, with an event for each one's last block and without:
 * each is reported in its turn with its own bytes, and leaves its record free
 * for the next, as a camera on a bulk endpoint needs. */
static void short_stream_row(void)
{
    struct usb_completion c;
    struct usb_transfer t;
    int twice;

    for (twice = 0; twice < 2; twice++) {
        uint32_t n, taken = 0, ended = 0, whole = 0;

        bulk_pair_up();
        terminal_after_short = twice;
        for (n = 0; n < 400; n += 2) {
            uint32_t i, moved[2];

            medium_at = 0;
            for (i = 0; i < 2; i++) {
                uint32_t at = (n / 2 + i) % 5;

                short_at = (int)at + 1;
                short_left = 1000;
                moved[i] = (at == 0 ? 2048u : at == 4 ? 16384u : 2048u + at * 4096u) - 1000u;
                taken += bulk_in(&t, big + 2048 + i * 32768, 16384, 0x1000 + n + i) == 0;
            }
            short_at = 0;
            xhci_events(hc);
            for (i = 0; i < 2; i++) {
                ended += (uint32_t)bulk_ended(0x1000 + n + i, USB_XFER_SHORT, moved[i]);
                whole += (uint32_t)landed(big + 2048 + i * 32768, moved[i], i ? moved[0] : 0);
            }
        }
        CHECK("short stream: 400 short transfers are each taken", taken == 400);
        CHECK("short stream: and reported in turn with their own bytes", ended == 400);
        CHECK("short stream: which landed where they belong", whole == 400);
        CHECK("short stream: a last block's event ends nothing more",
              xhci_poll(hc, &c) == 0 && xhci_dropped_events(hc, 1) == 0);
    }
}

/** A transfer of 129 blocks retired by a short packet in its second, with one
 * behind it, and a third that would be written over the first's later blocks:
 * refused until the controller is past them, which the last one's event says,
 * the event of the transfer behind it, or a stop. */
static void short_tail_row(void)
{
    struct usb_completion c;
    struct usb_transfer t;
    int how;

    for (how = 0; how < 3; how++) {
        bulk_pair_up();
        transfer_answers = 0; /* the row posts the events */
        CHECK("short tail: a transfer of 129 blocks is queued, and one behind it",
              bulk_in(&t, big + 2048, 524288, 0x201) == 0 && bulk_in(&t, big, 16384, 0x202) == 0);
        post_transfer(TRB_COMPLETION_SHORT, 96, 1, 3, block(3, 1));
        xhci_events(hc);
        CHECK("short tail: the first is reported short",
              bulk_ended(0x201, USB_XFER_SHORT, 2048 + 4000) && xhci_poll(hc, &c) == 0);
        CHECK("short tail: a third is not written over the blocks after the short one",
              bulk_in(&t, big + 2048, 524288, 0x203) != 0 && hc->slots[1].enqueue[3] == 133);
        if (how == 0) {
            post_transfer(TRB_COMPLETION_SHORT, 2048, 1, 3, block(3, 128));
            xhci_events(hc);
            CHECK("short tail: the last block's event reports nothing", xhci_poll(hc, &c) == 0);
            CHECK("short tail: and is not the next transfer's",
                  xhci_td_retired(hc, 1, 0x202) == 0 && xhci_dropped_events(hc, 1) == 0);
        } else if (how == 1) {
            post_transfer(TRB_COMPLETION_SUCCESS, 0, 1, 3, block(3, 132));
            xhci_events(hc);
            CHECK("short tail: the next transfer is reported whole",
                  bulk_ended(0x202, USB_XFER_OK, 16384));
        } else {
            post_transfer(TRB_COMPLETION_STOPPED_SHORT, 0, 1, 3, block(3, 128));
            xhci_events(hc);
            CHECK("short tail: a stop there reports nothing and drops nothing",
                  xhci_poll(hc, &c) == 0 && xhci_dropped_events(hc, 1) == 0 &&
                      xhci_endpoint_state(hc, 1, 3) == XHCI_EP_STOPPED);
            CHECK("short tail: and leaves the next transfer the controller's",
                  xhci_td_retired(hc, 1, 0x202) == 0);
            xhci_endpoint_retire_all(hc, 1, 3);
        }
        CHECK("short tail: the third is then taken", bulk_in(&t, big + 2048, 524288, 0x203) == 0);
        transfer_answers = 1;
    }
}

/** A short packet with a stall behind it, and one whose last event comes after
 * the device has gone. */
static void short_end_row(void)
{
    struct usb_command_result result;
    struct usb_completion c;
    struct usb_transfer t;
    const uint32_t *last;

    bulk_pair_up();
    terminal_after_short = 0;
    short_at = 2;
    short_left = 96;
    CHECK("short end: a transfer that ends short is queued", bulk_in(&t, big, 16384, 0x211) == 0);
    fail_at = 2;
    fail_code = TRB_COMPLETION_STALL;
    fail_left = 4096;
    CHECK("short end: and one that stalls", bulk_in(&t, big + 32768, 16384, 0x212) == 0);
    xhci_events(hc);
    CHECK("short end: the first is reported short", bulk_ended(0x211, USB_XFER_SHORT, 8096));
    CHECK("short end: the second stalled", bulk_ended(0x212, USB_XFER_STALLED, 4096));
    CHECK("short end: the first is retired and the second is not",
          xhci_td_retired(hc, 1, 0x211) == 1 && xhci_td_retired(hc, 1, 0x212) == 0);
    CHECK("short end: the halted endpoint takes nothing", bulk_in(&t, big, 16384, 0x213) != 0);

    bulk_pair_up();
    transfer_answers = 0;
    CHECK("short end: a transfer is queued", bulk_in(&t, big, 16384, 0x214) == 0);
    last = block(3, 3);
    post_transfer(TRB_COMPLETION_SHORT, 96, 1, 3, block(3, 1));
    post_transfer(TRB_COMPLETION_SHORT, 4096, 1, 3, last);
    CHECK("short end: the device goes with both events waiting", xhci_device_close(hc, 1) == 0);
    xhci_events(hc);
    CHECK("short end: the short is reported once",
          bulk_ended(0x214, USB_XFER_SHORT, 8096) && xhci_poll(hc, &c) == 0);
    CHECK("short end: the slot is given back", xhci_command_done(hc, &result) == 1);
    xhci_device_closed(hc, 1);
    transfer_answers = 1;
}

/** A control transfer whose data stage ends short in the second of its three
 * blocks, with an event for the stage's last block and without: reported by
 * the status stage's event alone, short by what did not come. */
static void short_control_row(void)
{
    static uint8_t setup[8] = {0x80, 6, 0, 2, 0, 0, 0x88, 0x13};
    struct usb_completion c;
    struct usb_transfer t;
    int twice;

    for (twice = 0; twice < 2; twice++) {
        uint32_t e;

        bulk_pair_up();
        transfer_answers = 0;
        e = hc->slots[1].enqueue[1];
        t.setup = setup;
        t.buffer = big + 4000;
        t.length = 5000;
        t.direction = USB_DIR_IN;
        t.generation = 0x221;
        CHECK("short control: a transfer of three data blocks is queued",
              xhci_submit(hc, 1, 1, &t) == 0 && hc->slots[1].enqueue[1] == e + 5);
        post_transfer(TRB_COMPLETION_SHORT, 96, 1, 1, block(1, e + 2));
        if (twice) {
            post_transfer(TRB_COMPLETION_SHORT, 808, 1, 1, block(1, e + 3));
        }
        xhci_events(hc);
        CHECK("short control: it waits for its status stage",
              xhci_poll(hc, &c) == 0 && xhci_td_retired(hc, 1, 0x221) == 0);
        post_transfer(TRB_COMPLETION_SUCCESS, 0, 1, 1, block(1, e + 4));
        xhci_events(hc);
        CHECK("short control: whose event reports it short",
              bulk_ended(0x221, USB_XFER_SHORT, 96 + 4000));
        CHECK("short control: and retires it", xhci_td_retired(hc, 1, 0x221) == 1 &&
                                                   xhci_poll(hc, &c) == 0 &&
                                                   xhci_dropped_events(hc, 1) == 0);
        transfer_answers = 1;
    }
}

/** Check a short packet before a transfer's last block, on a controller that
 * posts an event for that block and on one that does not. */
static void short_rows(void)
{
    struct usb_transfer t;
    struct usb_completion c;
    int twice;

    for (twice = 0; twice < 2; twice++) {
        bulk_pair_up();
        terminal_after_short = twice;
        short_at = 3;
        short_left = 1000;
        CHECK("a transfer is queued", bulk_in(&t, big + 2048, 32768, 0x104) == 0);
        CHECK("and held", xhci_td_hold(hc, 1, 0x104) == 0);
        xhci_events(hc);
        CHECK("the short is reported once, short by the bytes not moved",
              bulk_ended(0x104, USB_XFER_SHORT, 2048 + 4096 + 3096) && xhci_poll(hc, &c) == 0);
        CHECK("and the transfer is retired, whether or not its last block has an event",
              xhci_td_retired(hc, 1, 0x104) == 1 && xhci_dropped_events(hc, 1) == 0);
        xhci_td_release(hc, 1, 0x104);
    }
    short_stream_row();
    short_tail_row();
    short_end_row();
    short_control_row();
}

/**
 * Failures that halt an endpoint, and its recovery by Reset Endpoint and Set
 * TR Dequeue: a transaction error on a transfer's second block, and a Split
 * Transaction Error, xHCI's code 36, after which the state the controller
 * wrote in the endpoint's context decides over the driver's own record,
 * which chooses the commands that recover it.
 */
static void halt_rows(void)
{
    /* A failure on the second block. */
    {
        struct usb_transfer transfer;
        struct usb_completion completion;
        struct usb_command_result result;

        bulk_pair_up();
        transfer.setup = 0;
        transfer.buffer = big + 2048;
        transfer.length = 32768;
        transfer.direction = USB_DIR_IN;
        transfer.generation = 0x107;
        fail_at = 2;
        fail_code = TRB_COMPLETION_TXN_ERROR;
        fail_left = 500;
        CHECK("a transfer is queued", xhci_submit(hc, 1, 3, &transfer) == 0);
        CHECK("and held", xhci_td_hold(hc, 1, 0x107) == 0);
        xhci_events(hc);
        CHECK("the failure is reported once",
              xhci_poll(hc, &completion) == 1 && xhci_poll(hc, &completion) == 0);
        CHECK("with the bytes through the block before and the failing block's own",
              completion.status == USB_XFER_FAILED && completion.residual == 32768 - (2048 + 3596));
        CHECK("the endpoint is halted", xhci_endpoint_state(hc, 1, 3) == 1);
        CHECK("and the transfer is owned", xhci_td_retired(hc, 1, 0x107) == 0);
        CHECK("Reset Endpoint is issued", xhci_endpoint_reset(hc, 1, 3) == 0);
        xhci_events(hc);
        CHECK("and answered", xhci_command_done(hc, &result) == 1 && result.status == USB_XFER_OK);
        CHECK("the transfer is owned between the reset and the dequeue",
              xhci_td_retired(hc, 1, 0x107) == 0);
        CHECK("Set TR Dequeue is issued", xhci_endpoint_dequeue_here(hc, 1, 3) == 0);
        xhci_events(hc);
        CHECK("and answered", xhci_command_done(hc, &result) == 1 && result.status == USB_XFER_OK);
        xhci_endpoint_retire_all(hc, 1, 3);
        CHECK("and retired after", xhci_td_retired(hc, 1, 0x107) == 1);
        xhci_td_release(hc, 1, 0x107);
        transfer.generation = 0x108;
        CHECK("a transfer after the recovery is queued", xhci_submit(hc, 1, 3, &transfer) == 0);
        xhci_events(hc);
        CHECK("and completes whole",
              xhci_poll(hc, &completion) == 1 && completion.status == USB_XFER_OK);
    }

    /* A Split Transaction Error. */
    {
        struct usb_transfer transfer;
        struct usb_completion completion;
        struct usb_command_result result;
        uint32_t *ep;

        bulk_pair_up();
        transfer.setup = 0;
        transfer.buffer = big + 2048;
        transfer.length = 32768;
        transfer.direction = USB_DIR_IN;
        transfer.generation = 0x130;
        fail_at = 2;
        fail_code = 36;
        fail_left = 500;
        CHECK("a transfer is queued", xhci_submit(hc, 1, 3, &transfer) == 0);
        CHECK("and held", xhci_td_hold(hc, 1, 0x130) == 0);
        xhci_events(hc);
        CHECK("a split transaction error is reported",
              xhci_poll(hc, &completion) == 1 && completion.status == USB_XFER_FAILED);
        CHECK("and halts the endpoint", xhci_endpoint_state(hc, 1, 3) == XHCI_EP_HALTED);
        ep = context_entry(hc, hc->slots[1].ctx, 3);
        ep[0] = (ep[0] & ~7u) | 3u;
        CHECK("a context that says Stopped is believed over the record",
              xhci_endpoint_state(hc, 1, 3) == XHCI_EP_STOPPED);
        ep[0] = (ep[0] & ~7u) | 1u;
        CHECK("and one that says Running", xhci_endpoint_state(hc, 1, 3) == XHCI_EP_RUNNING);
        ep[0] = (ep[0] & ~7u) | 4u;
        CHECK("and one that says Error", xhci_endpoint_state(hc, 1, 3) == XHCI_EP_ERROR);
        ep[0] = (ep[0] & ~7u) | 2u;
        CHECK("and one that says Halted", xhci_endpoint_state(hc, 1, 3) == XHCI_EP_HALTED);
        ep[0] &= ~7u;
        CHECK("a context that says nothing leaves the record",
              xhci_endpoint_state(hc, 1, 3) == XHCI_EP_HALTED);
        CHECK("Reset Endpoint is issued", xhci_endpoint_reset(hc, 1, 3) == 0);
        xhci_events(hc);
        CHECK("and answered", xhci_command_done(hc, &result) == 1 && result.status == USB_XFER_OK);
        CHECK("Set TR Dequeue is issued", xhci_endpoint_dequeue_here(hc, 1, 3) == 0);
        xhci_events(hc);
        CHECK("and answered", xhci_command_done(hc, &result) == 1 && result.status == USB_XFER_OK);
        xhci_endpoint_retire_all(hc, 1, 3);
        CHECK("and the transfer is retired", xhci_td_retired(hc, 1, 0x130) == 1);
        xhci_td_release(hc, 1, 0x130);
        transfer.generation = 0x131;
        CHECK("a transfer after the recovery is queued", xhci_submit(hc, 1, 3, &transfer) == 0);
        xhci_events(hc);
        CHECK("and completes whole",
              xhci_poll(hc, &completion) == 1 && completion.status == USB_XFER_OK);
    }
}

/** Queue a bulk IN transfer of 32 KiB under `generation` on the pair's endpoint
 * 3 and take its answer; whether it came whole. */
static int bulk_in_whole(uint32_t generation)
{
    struct usb_transfer transfer;
    struct usb_completion completion;

    transfer.setup = 0;
    transfer.buffer = big + 2048;
    transfer.length = 32768;
    transfer.direction = USB_DIR_IN;
    transfer.generation = generation;
    if (xhci_submit(hc, 1, 3, &transfer) != 0) {
        return 0;
    }
    xhci_events(hc);
    return xhci_poll(hc, &completion) == 1 && completion.status == USB_XFER_OK &&
           completion.residual == 0;
}

/**
 * The data toggle of a stopped endpoint begun again: one Configure Endpoint
 * whose input context drops the endpoint and adds it as the controller has it,
 * from the block that the driver writes next, with the slot's other endpoint
 * left alone. The next transfer is whole. Nothing is issued for an endpoint
 * with a transfer the controller may reach, for one that is not open, or for
 * the control endpoint.
 */
static void toggle_rows(void)
{
    struct usb_command_result result;
    struct usb_transfer transfer;
    const uint32_t *control, *slot, *entry;
    uint32_t *was, before;
    uint64_t next;

    bulk_pair_up();
    CHECK("a transfer comes whole", bulk_in_whole(0x201));
    was = context_entry(hc, hc->slots[1].ctx, 3);
    was[0] = 3u | (4u << 16); /* Stopped, with an interval */
    was[1] = (6u << 3) | (3u << 1) | (15u << 8) | (512u << 16);
    was[2] = 0x12340001u; /* the controller's own place, which is not taken */
    was[4] = 512u;
    before = commands_seen;
    CHECK("the toggle's reset is issued", xhci_endpoint_toggle_reset(hc, 1, 3) == 0);
    CHECK("as one Configure Endpoint",
          commands_seen == before + 1 && last_command_type == TRB_TYPE_CONFIG_EP);
    control = context_entry(hc, hc->input_ctx, 0);
    slot = context_entry(hc, hc->input_ctx, 1);
    entry = context_entry(hc, hc->input_ctx, 4);
    CHECK("that drops the endpoint and adds it", control[0] == 8u && control[1] == 9u);
    CHECK("and keeps the other one within the slot's contexts", slot[0] >> 27 == 4);
    CHECK("as it was, with no state",
          entry[0] == (4u << 16) && entry[1] == was[1] && entry[4] == was[4]);
    next = (uint64_t)entry[2] | ((uint64_t)entry[3] << 32);
    CHECK("from the driver's next block",
          next == (ring_addr(&hc->slots[1], 3, hc->slots[1].enqueue[3]) | hc->slots[1].cycle[3]) &&
              hc->slots[1].enqueue[3] != 0);
    xhci_events(hc);
    CHECK("and it is answered", xhci_command_done(hc, &result) == 1);
    CHECK("and the next transfer comes whole", bulk_in_whole(0x202));

    transfer.setup = 0;
    transfer.buffer = big + 2048;
    transfer.length = 512;
    transfer.direction = USB_DIR_IN;
    transfer.generation = 0x203;
    before = commands_seen;
    CHECK("a transfer is queued", xhci_submit(hc, 1, 3, &transfer) == 0);
    hc->slots[1].td[3][0].used = 1;
    hc->slots[1].td[3][0].retired = 0;
    CHECK("an endpoint with a transfer out is refused", xhci_endpoint_toggle_reset(hc, 1, 3) != 0);
    CHECK("and one that is not open", xhci_endpoint_toggle_reset(hc, 1, 6) != 0);
    CHECK("and the control endpoint", xhci_endpoint_toggle_reset(hc, 1, 1) != 0);
    CHECK("and a slot not in use", xhci_endpoint_toggle_reset(hc, 2, 3) != 0);
    CHECK("with nothing issued", commands_seen == before);
}

/** Give the device of slot one up and take the slot again for the next
 * device on the port, as a controller that gives out its lowest free slot
 * does: 1 when the slot came back addressed. */
static int slot_one_again(void)
{
    struct usb_location where = root_at(0);
    struct usb_command_result result;
    int ok = xhci_device_close(hc, 1) == 0;

    xhci_events(hc);
    ok = ok && xhci_command_done(hc, &result) == 1;
    xhci_device_closed(hc, 1);
    model_next_slot = 1;
    model_ep_dequeue[1][1] = 0;
    model_ep_cycle[1][1] = TRB_CYCLE;
    ok = ok && xhci_device_open(hc, &where, USB_SPEED_HIGH) == 0;
    xhci_events(hc);
    ok = ok && xhci_command_done(hc, &result) == 1 && result.device == 1;
    ok = ok && xhci_device_address(hc, 1) == 0;
    xhci_events(hc);
    return ok && xhci_command_done(hc, &result) == 1;
}

/**
 * A slot given out a second time. The device before refused a request on
 * its control endpoint, which halted, and went before the endpoint was
 * reset; the one after it went while a stop of its control endpoint waited
 * for the command ring. The next device's control endpoint carries its
 * first request each time.
 */
static void slot_again_rows(void)
{
    static const uint8_t setup[8] = {0x80, 6, 0, 1, 0, 0, 8, 0};
    static uint8_t answer[8];
    struct usb_transfer transfer;
    struct usb_completion completion;

    bulk_pair_up();
    virt_map = 0;
    transfer.setup = setup;
    transfer.buffer = answer;
    transfer.length = 8;
    transfer.direction = USB_DIR_IN;
    transfer.generation = 0x201;
    transfer_code = TRB_COMPLETION_STALL;
    CHECK("slot again: a request is queued", xhci_submit(hc, 1, 1, &transfer) == 0);
    xhci_events(hc);
    CHECK("slot again: the device refuses it",
          xhci_poll(hc, &completion) == 1 && completion.status == USB_XFER_STALLED);
    CHECK("slot again: its control endpoint is halted",
          xhci_endpoint_state(hc, 1, 1) == XHCI_EP_HALTED);
    transfer_code = TRB_COMPLETION_SUCCESS;
    CHECK("slot again: the slot is given to the next device", slot_one_again());
    transfer.generation = 0x202;
    CHECK("slot again: whose first request is queued", xhci_submit(hc, 1, 1, &transfer) == 0);
    xhci_events(hc);
    CHECK("slot again: and answered", xhci_poll(hc, &completion) == 1 &&
                                          completion.status == USB_XFER_OK &&
                                          completion.generation == 0x202);
    xhci_endpoint_quiescing(hc, 1, 1, 1);
    CHECK("slot again: a device that went before its stop gives the slot back", slot_one_again());
    transfer.generation = 0x203;
    CHECK("slot again: and the next one's first request is queued",
          xhci_submit(hc, 1, 1, &transfer) == 0);
    xhci_events(hc);
    CHECK("slot again: and answered", xhci_poll(hc, &completion) == 1 &&
                                          completion.status == USB_XFER_OK &&
                                          completion.generation == 0x203);
}

/** Run every row, or with `--iso-only` the isochronous rows alone, or with
 * `--iso=NAME` the one named. */
int main(int argc, char **argv)
{
    struct usb_location root0 = root_at(0);
    const struct xhci_caps *c;
    struct usb_port_status status;
    struct usb_command_result result;
    unsigned i;

    if (argc == 2) {
        return iso_main(argv[1]);
    }

    /* Finding the controller. */
    model_reset();
    CHECK("a controller with a memory aperture is taken", discover() == 0);
    CHECK("found by the class the standard gives USB",
          searched_class == PCI_CLASS_SERIAL_BUS && searched_subclass == PCI_SUBCLASS_USB);
    CHECK("with its registers decoded", memory_space_enabled == 1);
    CHECK("and allowed to reach memory itself", bus_master_enabled == 1);

    model_reset();
    model_present = 0;
    CHECK("a bus with no xHCI is refused", discover() != 0);

    ehci_rows();

    model_reset();
    model_bar0 = 0xFEBF0001u;
    CHECK("an aperture in I/O space is refused", discover() != 0);

    model_reset();
    model_bar1 = 0x1u;
    if (sizeof(uintptr_t) > 4) {
        CHECK("an aperture above 4 GiB is mapped at its whole address",
              discover() == 0 && mapped_phys == (((uint64_t)1 << 32) | (model_bar0 & ~0xFu)));
    } else {
        CHECK("an aperture above 4 GiB, past 32-bit addresses, is refused", discover() != 0);
    }

    model_reset();
    model_bar0 = 0x4u;
    CHECK("an aperture that was never programmed is refused", discover() != 0);

    model_reset();
    pm_state = 3;
    CHECK("a controller parked in D3 is taken", discover() == 0);
    CHECK("and put back in D0, where its registers answer", pm_state == 0);
    CHECK("so its capability registers can be read at all", xhci_read_caps(hc) == 0);

    /* What the controller says about itself. */
    model_reset();
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    c = xhci_capabilities(hc);
    CHECK("the operational registers begin where CAPLENGTH says", c->caplength == CAPLENGTH);
    CHECK("the slot count is read", c->max_slots == 16);
    CHECK("the port count is read", c->max_ports == 4);
    CHECK("the interrupter count is read", c->max_intrs == 1);
    CHECK("64-byte contexts are noticed", c->context_size == 64);
    CHECK("64-bit addressing is noticed", c->ac64 == 1);
    CHECK("the capability list is found", c->xecp == XECP);
    CHECK("the doorbells are found", c->dboff == DBOFF);
    CHECK("the runtime registers are found", c->rtsoff == RTSOFF);
    CHECK("the interface version is read", c->hciversion == 0x0110u);
    CHECK("the event-ring segment table limit is read", c->erst_max == 0);

    model_reset();
    reg[R_HCSPARAMS2] = (4u << 4); /* ERST Max 4 */
    CHECK("a controller with a larger segment table is read", xhci_read_caps(hc) == 0);
    CHECK("and its limit is the field, not a guess", xhci_capabilities(hc)->erst_max == 4);

    model_reset();
    reg[R_HCCPARAMS1] = 0x1u | ((XECP / 4u) << 16); /* CSZ clear */
    CHECK("32-byte contexts are read from the same field", xhci_read_caps(hc) == 0);
    CHECK("and are 32 bytes", xhci_capabilities(hc)->context_size == 32);

    /* The scratchpad count, five bits in each half of one word. */
    model_reset();
    reg[R_HCSPARAMS2] = (1u << 21) | (3u << 27);
    CHECK("a split scratchpad count is read", xhci_read_caps(hc) == 0);
    CHECK("and is both halves", xhci_capabilities(hc)->scratchpads == 35u);

    model_reset();
    reg[OP(O_PAGESIZE)] = 0x2u; /* 8 KiB only */
    CHECK("a controller that does not take 4 KiB pages is refused", xhci_read_caps(hc) != 0);

    model_reset();
    reg[R_HCSPARAMS1] = 16u | (1u << 8) | (255u << 24);
    reg[R_DBOFF] = 0x20000u;
    CHECK("registers outside the mapped aperture are refused", xhci_read_caps(hc) != 0);

    model_reset();
    reg[R_CAPLENGTH] = 0x10u;
    CHECK("a capability register set too short to be one is refused", xhci_read_caps(hc) != 0);

    /* What must fit is the end of each register set, not its first byte. */
    model_reset();
    reg[R_DBOFF] = 0xFFF0u;
    reg[R_HCSPARAMS1] = 64u | (1u << 8) | (4u << 24);
    CHECK("a doorbell array that runs off the end is refused", xhci_read_caps(hc) != 0);

    model_reset();
    reg[R_RTSOFF] = 0xFFE0u;
    reg[R_HCSPARAMS1] = 16u | (8u << 8) | (4u << 24);
    CHECK("interrupters that run off the end are refused", xhci_read_caps(hc) != 0);

    register_range_rows();
    command_deadline_rows();
    endpoint_order_rows();
    stop_rows();

    /* Taking the controller from the firmware. */
    model_reset();
    reg[XECP] = 1u | LEGSUP_BIOS_OWNED;
    reg[LEGCTL] = 0xE000FFFFu;
    CHECK("the capability list is read before it is walked", xhci_read_caps(hc) == 0);
    CHECK("firmware that answers hands the controller over", xhci_own(hc) == 0);
    CHECK("and its ownership bit is clear", (reg[XECP] & LEGSUP_BIOS_OWNED) == 0);
    CHECK("and this kernel's is set", (reg[XECP] & LEGSUP_OS_OWNED) != 0);
    CHECK("the firmware's interrupts are turned off", (reg[LEGCTL] & 0x0000E1FEu) == 0);
    CHECK("and what they had already raised is cleared", (reg[LEGCTL] & 0xE0000000u) == 0);

    model_reset();
    reg[XECP] = 1u | LEGSUP_BIOS_OWNED;
    handoff_delay = 200;
    CHECK("the capability list is read", xhci_read_caps(hc) == 0);
    CHECK("firmware that answers slowly is waited for", xhci_own(hc) == 0);
    CHECK("and hands the controller over in the end", (reg[XECP] & LEGSUP_BIOS_OWNED) == 0);

    model_reset();
    reg[XECP] = 1u | LEGSUP_BIOS_OWNED;
    handoff_answers = 0;
    CHECK("the capability list is read", xhci_read_caps(hc) == 0);
    CHECK("firmware that never answers is refused", xhci_own(hc) != 0);

    model_reset();
    reg[R_HCCPARAMS1] = 0x1u | 0x4u; /* no capability list at all */
    CHECK("a controller with no capability list is read", xhci_read_caps(hc) == 0);
    CHECK("and is already this kernel's", xhci_own(hc) == 0);

    /* What was taken from the firmware is given back. */
    model_reset();
    reg[XECP] = 1u | LEGSUP_BIOS_OWNED;
    reg[LEGCTL] = 0x0000E1FEu;
    CHECK("the capability list is read", xhci_read_caps(hc) == 0);
    CHECK("the controller is taken", xhci_own(hc) == 0);
    CHECK("its interrupts are off", (reg[LEGCTL] & 0x0000E1FEu) == 0);
    xhci_release(hc);
    CHECK("and given back, the firmware's claim restored", (reg[XECP] & LEGSUP_OS_OWNED) == 0);
    CHECK("with its own interrupts as they were", (reg[LEGCTL] & 0x0000E1FEu) == 0x0000E1FEu);
    xhci_release(hc);
    CHECK("giving back twice does nothing the second time", (reg[XECP] & LEGSUP_OS_OWNED) == 0);

    /* A started controller is halted on the way out and its claim kept. */
    model_reset();
    reg[XECP] = 1u | LEGSUP_BIOS_OWNED;
    reg[LEGCTL] = 0x0000E1FEu;
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("the controller is taken", xhci_own(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    xhci_stop(hc);
    CHECK("observed halt reports success", stop_halted == 1 && stop_timeout == 0);
    CHECK("a controller that was started is halted", (reg[OP(O_USBSTS)] & M_USBSTS_HCH) != 0);
    CHECK("and its claim is kept rather than handed back", (reg[XECP] & LEGSUP_OS_OWNED) != 0);
    CHECK("with the firmware's interrupts still off", (reg[LEGCTL] & 0x0000E1FEu) == 0);

    /* One that was never started is never written to on the way out. */
    model_reset();
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    reg[OP(O_USBCMD)] = 0xABCDu;
    xhci_stop(hc);
    CHECK("a controller that never started is not halted", reg[OP(O_USBCMD)] == 0xABCDu);

    model_reset();
    reg[XECP] = 1u | LEGSUP_BIOS_OWNED;
    accepts_os_claim = 0;
    CHECK("the capability list is read", xhci_read_caps(hc) == 0);
    CHECK("a controller that will not take this kernel's claim is refused", xhci_own(hc) != 0);

    /* A capability list whose head is outside the mapped window. */
    model_reset();
    reg[R_HCCPARAMS1] = 0x1u | 0x4u | (0x4000u << 16); /* a head at 64 KiB */
    CHECK("the capability list is read", xhci_read_caps(hc) == 0);
    CHECK("a list whose head is outside the aperture is refused", xhci_own(hc) != 0);

    model_reset();
    reg[XECP] = 3u; /* one entry, not the legacy one, ending the list */
    CHECK("the capability list is read", xhci_read_caps(hc) == 0);
    CHECK("a list with no legacy capability leaves the controller ours", xhci_own(hc) == 0);

    /* A list whose first entry is inside the window and next step is not. */
    model_reset();
    reg[R_HCCPARAMS1] = 0x1u | 0x4u | ((0xFFF8u / 4u) << 16);
    reg[0xFFF8] = 3u | (0x2u << 8);
    CHECK("the capability list is read", xhci_read_caps(hc) == 0);
    CHECK("a list whose next step leaves the aperture is refused", xhci_own(hc) != 0);

    model_reset();
    reg[XECP] = 2u | (2u << 8); /* a supported-protocol capability first */
    reg[XECP + 8] = 1u;         /* then the legacy one */
    reg[LEGCTL + 8] = 0u;
    CHECK("a list is walked to its end", xhci_read_caps(hc) == 0);
    CHECK("and the legacy capability found past another", xhci_own(hc) == 0);
    CHECK("with ownership taken there", (reg[XECP + 8] & LEGSUP_OS_OWNED) != 0);

    /* Halting and resetting. */
    model_reset();
    CHECK("the capability registers are read first", xhci_read_caps(hc) == 0);
    CHECK("a controller that halts and resets is taken", xhci_halt_reset(hc) == 0);
    CHECK("the reset pause is taken before it is read again", read_too_early == 0);
    CHECK("and it is left halted", (reg[OP(O_USBSTS)] & M_USBSTS_HCH) != 0);

    model_reset();
    halts = 0;
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    reg[OP(O_USBSTS)] &= ~M_USBSTS_HCH;
    CHECK("a controller that never halts is refused", xhci_halt_reset(hc) != 0);

    /* The driver waits for CNR before it touches the command register. */
    model_reset();
    reg[OP(O_USBSTS)] |= M_USBSTS_CNR;
    cnr_delay = 5;
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("a controller still starting is waited for", xhci_halt_reset(hc) == 0);

    model_reset();
    reg[OP(O_USBSTS)] |= M_USBSTS_CNR;
    becomes_ready = 0;
    cnr_delay = 5;
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("a controller that is never ready is refused rather than written to",
          xhci_halt_reset(hc) != 0);

    model_reset();
    reset_completes = 0;
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("a reset that never completes is refused", xhci_halt_reset(hc) != 0);

    model_reset();
    cnr_clears = 0;
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("a controller that never becomes ready is refused", xhci_halt_reset(hc) != 0);

    /* The scratchpad pages. */
    model_reset();
    CHECK("a controller that requires no scratchpads is served", xhci_read_caps(hc) == 0);
    CHECK("with nothing to do", xhci_scratchpads(hc) == 0);

    model_reset();
    reg[R_HCSPARAMS2] = (0u << 21) | (3u << 27);
    CHECK("a controller that requires three pages is read", xhci_read_caps(hc) == 0);
    CHECK("and served", xhci_scratchpads(hc) == 0);
    CHECK("with three pages", hc->scratchpad_array[2] != 0 && hc->scratchpad_array[3] == 0);
    for (i = 0; i < 3; i++) {
        CHECK("each page-aligned", (hc->scratchpad_array[i] & 0xFFFu) == 0);
    }

    model_reset();
    reg[R_HCSPARAMS2] = (1u << 21) | (3u << 27); /* 35 pages */
    CHECK("a controller that requires thirty-five pages is read", xhci_read_caps(hc) == 0);
    CHECK("and served, since the pages come from the heap", xhci_scratchpads(hc) == 0);
    CHECK("with thirty-five of them",
          hc->scratchpad_array[34] != 0 && hc->scratchpad_array[35] == 0);

    model_reset();
    reg[R_HCSPARAMS2] = (31u << 21) | (31u << 27); /* 1023 pages */
    CHECK("a controller that requires more pages than the array holds is read",
          xhci_read_caps(hc) == 0);
    CHECK("and refused by name", xhci_scratchpads(hc) != 0);

    /* Starting it: the rings, the slots, and the ports powered. */
    model_reset();
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("the controller is taken", xhci_own(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("given its scratchpads", xhci_scratchpads(hc) == 0);
    CHECK("a controller that starts is started", xhci_start(hc) == 0);
    CHECK("with every slot the controller offers, which is its own number",
          reg[OP(0x38u)] == hc->caps.max_slots);
    CHECK("its context array programmed", reg[OP(0x30u)] != 0);
    CHECK("its command ring programmed, running from the first block",
          (reg[OP(0x18u)] & ~0xFu) != 0 && (reg[OP(0x18u)] & 1u) != 0);
    CHECK("one segment in its event ring table", reg[RTSOFF + 0x20u + 0x08u] == 1);
    CHECK("the table naming the ring it built", hc->erst[0] == (uint32_t)(uintptr_t)hc->event_ring);
    CHECK("with the ring's length", hc->erst[2] == XHCI_RING_TRBS);
    CHECK("the context array's high half its own, and none for the rings in the image",
          hc->erst[1] == 0 && reg[RTSOFF + 0x20u + 0x14u] == 0 &&
              reg[OP(0x34u)] == (uint32_t)((uint64_t)hc->dcbaa_phys >> 32));
    CHECK("that table programmed", reg[RTSOFF + 0x20u + 0x10u] != 0);
    CHECK("and a dequeue pointer to start from", reg[RTSOFF + 0x20u + 0x18u] != 0);
    CHECK("it is running", (reg[OP(O_USBSTS)] & M_USBSTS_HCH) == 0);
    CHECK("and every port has power",
          (reg[M_PORTSC(0)] & M_PORTSC_PP) != 0 && (reg[M_PORTSC(3)] & M_PORTSC_PP) != 0);

    model_reset();
    starts = 0;
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("a controller that will not start is refused", xhci_start(hc) != 0);

    /* Commands. */
    model_reset();
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    CHECK("a command is issued", xhci_command_issue(hc, TRB_TYPE_NOOP_COMMAND, 0, 0) == 0);
    CHECK("and reaches the controller as the command it was",
          commands_seen == 1 && last_command_type == TRB_TYPE_NOOP_COMMAND);
    CHECK("it is not finished until its event has been read", xhci_command_done(hc, &result) == 0);
    CHECK("and no second command may be issued meanwhile",
          xhci_command_issue(hc, TRB_TYPE_NOOP_COMMAND, 0, 0) != 0);
    xhci_events(hc);
    CHECK("once the event is read the command is finished", xhci_command_done(hc, &result) == 1);
    CHECK("and it succeeded", result.status == USB_XFER_OK);
    CHECK("so another may be issued", xhci_command_issue(hc, TRB_TYPE_NOOP_COMMAND, 0, 0) == 0);

    model_reset();
    command_completes = 0;
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    CHECK("a command is issued", xhci_command_issue(hc, TRB_TYPE_NOOP_COMMAND, 0, 0) == 0);
    CHECK("one that is never answered is still running", xhci_command_done(hc, &result) == 0);
    xhci_advance(hc, XHCI_COMMAND_MS + 1000);
    CHECK("abort waits for its event", xhci_command_done(hc, &result) == 0);
    xhci_events(hc);
    CHECK("stop event resolves the unanswered command", xhci_command_done(hc, &result) == -1);
    /* An abort is answered by the controller stopping the ring. */
    command_completes = 1;
    CHECK("and once the controller has stopped the ring it is used again",
          xhci_command_issue(hc, TRB_TYPE_NOOP_COMMAND, 0, 0) == 0);
    xhci_events(hc);
    CHECK("with the next command answered", xhci_command_done(hc, &result) == 1);

    model_reset();
    command_completes = 0;
    abort_completes = 0;
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    CHECK("a command is issued", xhci_command_issue(hc, TRB_TYPE_NOOP_COMMAND, 0, 0) == 0);
    xhci_advance(hc, XHCI_COMMAND_MS + 1000);
    CHECK("an unresolved abort retains the command", xhci_command_done(hc, &result) == 0);
    CHECK("and while the controller still holds the ring nothing is issued on it",
          xhci_command_issue(hc, TRB_TYPE_NOOP_COMMAND, 0, 0) != 0);

    /* A command nobody waits for is aborted at its deadline. */
    model_reset();
    command_completes = 0;
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    CHECK("a command is issued", xhci_command_issue(hc, TRB_TYPE_NOOP_COMMAND, 0, 0) == 0);
    CHECK("and the ring is not free while it runs", xhci_command_free(hc) == 0);
    xhci_advance(hc, XHCI_COMMAND_MS + 100);
    command_completes = 1;
    CHECK("abort retains the ring until events are drained", xhci_command_free(hc) == 0);
    xhci_events(hc);
    CHECK("stop event frees the ring", xhci_command_free(hc) == 1);
    CHECK("and the next command is issued",
          xhci_command_issue(hc, TRB_TYPE_NOOP_COMMAND, 0, 0) == 0);

    /* A completion for a block the driver is not waiting on. */
    model_reset();
    command_completes = 0;
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    CHECK("a command is issued", xhci_command_issue(hc, TRB_TYPE_NOOP_COMMAND, 0, 0) == 0);
    post_event(TRB_TYPE_COMMAND_COMPLETE, TRB_COMPLETION_SUCCESS, 0, 0xDEADBEEFu);
    xhci_events(hc);
    CHECK("a completion for another command does not finish this one",
          xhci_command_done(hc, &result) == 0);

    /* The command ring wraps through the link block at its end. */
    model_reset();
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    for (i = 0; i < XHCI_RING_TRBS - 1; i++) {
        xhci_command_issue(hc, TRB_TYPE_NOOP_COMMAND, 0, 0);
        xhci_events(hc);
        xhci_command_done(hc, &result);
    }
    CHECK("the ring's last block is a link back to its start",
          ((hc->cmd_ring[(XHCI_RING_TRBS - 1) * TRB_WORDS + 3] >> TRB_TYPE_SHIFT) &
           TRB_TYPE_MASK) == TRB_TYPE_LINK);
    CHECK("with the bit that changes the cycle there",
          (hc->cmd_ring[(XHCI_RING_TRBS - 1) * TRB_WORDS + 3] & TRB_TOGGLE) != 0);
    CHECK("and the driver's own cycle changed with it", hc->cmd_cycle == 0);
    CHECK("so the next command goes to the first block", hc->cmd_enqueue == 0);
    CHECK("a command after the wrap is issued",
          xhci_command_issue(hc, TRB_TYPE_NOOP_COMMAND, 0, 0) == 0);
    CHECK("with the new cycle", (hc->cmd_ring[3] & TRB_CYCLE) == 0);

    /* The event ring wraps, and the driver follows the controller. */
    model_reset();
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    for (i = 0; i < XHCI_RING_TRBS + 40; i++) {
        post_event(TRB_TYPE_PORT_CHANGE, TRB_COMPLETION_SUCCESS, 0, 1u << 24);
        if ((i % 64) == 0) {
            xhci_events(hc);
        }
    }
    xhci_events(hc);
    CHECK("every event is taken, wrap and all", hc->event_index == model_event_write);
    CHECK("and the driver's cycle follows the controller's", hc->event_cycle == model_event_cycle);
    CHECK("with the dequeue pointer written back", (reg[RTSOFF + 0x20u + 0x18u] & 0x8u) != 0);
    CHECK("with the dequeue pointer at the block it stopped on",
          (reg[RTSOFF + 0x20u + 0x18u] & ~0xFu) ==
              ((uint32_t)(uintptr_t)&hc->event_ring[hc->event_index * TRB_WORDS] & ~0xFu));

    /* Ports. */
    model_reset();
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    reg[M_PORTSC(0)] |= M_PORTSC_CCS | (3u << 10);
    CHECK("a port with a device says so", xhci_port_status(hc, 0, &status) == 0);
    CHECK("with the speed the controller reports", status.connected == 1 && status.speed == 3);
    CHECK("a port with nothing on it says that", xhci_port_status(hc, 1, &status) == 0);
    CHECK("and is not connected", status.connected == 0);
    CHECK("a port outside the controller's own count is refused",
          xhci_port_status(hc, 99, &status) != 0);

    CHECK("a port with a device is reset", xhci_port_reset_begin(hc, 0) == 0);
    CHECK("and the reset finished", xhci_port_reset_done(hc, 0) == 1);
    CHECK("with its change bit cleared afterwards", (reg[M_PORTSC(0)] & M_PORTSC_PRC) == 0);
    CHECK("a port with nothing on it is not reset", xhci_port_reset_begin(hc, 1) != 0);

    check_port_scan();

    /* A controller with more ports than the machines here have. */
    model_reset();
    reg[R_HCSPARAMS1] = 16u | (1u << 8) | (40u << 24);
    CHECK("a controller with forty ports is read", xhci_read_caps(hc) == 0);
    CHECK("and every one of them is reached", xhci_capabilities(hc)->max_ports == 40);

    model_reset();
    port_reset_completes = 0;
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    reg[M_PORTSC(0)] |= M_PORTSC_CCS;
    CHECK("a reset is begun", xhci_port_reset_begin(hc, 0) == 0);
    CHECK("and is not finished", xhci_port_reset_done(hc, 0) == 0);
    xhci_advance(hc, 1000);
    CHECK("a reset that never finishes is given up on", xhci_port_reset_done(hc, 0) == -1);
    /* The reset ends after all, with the device still on the port: its
     * change bit is a stray one, which the next scan clears, since the core
     * has given up on the reset (Linux's port_event clears C_RESET,
     * drivers/usb/core/hub.c:5811-5813). */
    reg[M_PORTSC(0)] &= ~M_PORTSC_PR;
    reg[M_PORTSC(0)] |= M_PORTSC_PED | M_PORTSC_PRC;
    post_event(TRB_TYPE_PORT_CHANGE, TRB_COMPLETION_SUCCESS, 0, 1u << 24);
    xhci_events(hc);
    CHECK("and the change bit its late end sets is cleared by the scan",
          (reg[M_PORTSC(0)] & M_PORTSC_PRC) == 0);

    /* PORTSC, half of whose bits are cleared by writing them as one. */
    model_reset();
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    port_reset_completes = 0;
    reg[M_PORTSC(0)] |= M_PORTSC_CCS | M_PORTSC_PED | M_PORTSC_CSC;
    CHECK("a reset is begun", xhci_port_reset_begin(hc, 0) == 0);
    CHECK("without throwing away a connect nobody has handled yet",
          (reg[M_PORTSC(0)] & M_PORTSC_CSC) != 0);
    CHECK("and without disabling the port it is resetting", (reg[M_PORTSC(0)] & M_PORTSC_PED) != 0);

    /* Devices, endpoints and the recovery a halted one needs. */
    model_reset();
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    reg[M_PORTSC(0)] |= M_PORTSC_CCS | (3u << 10);
    {
        struct usb_location where;

        where.root_port = 0;
        where.depth = 0;
        where.route = 0;
        where.tt_device = 0;
        where.tt_port = 0;
        where.tt_multi = 0;
        CHECK("a slot is asked for", xhci_device_open(hc, &where, USB_SPEED_HIGH) == 0);
    }
    CHECK("with the command that asks", last_command_type == TRB_TYPE_ENABLE_SLOT);
    xhci_events(hc);
    CHECK("and the controller answers with one", xhci_command_done(hc, &result) == 1);
    CHECK("which is the device handle", result.device == 1);
    CHECK("the device is addressed", xhci_device_address(hc, 1) == 0);
    CHECK("with the command that addresses it", last_command_type == TRB_TYPE_ADDRESS_DEVICE);
    CHECK("naming the slot", last_command_slot == 1);
    CHECK("its context is where the controller will look", hc->dcbaa[1] != 0);
    xhci_events(hc);
    CHECK("the controller answers", xhci_command_done(hc, &result) == 1);

    /* The slot context words that say where a device is. */
    {
        struct usb_location where;
        const uint32_t *slot = (const uint32_t *)(const void *)&hc->input_ctx[64];
        int hub_slot;
        int hs_hub;

        where.root_port = 2;
        where.depth = 1;
        where.route = 0x3;
        where.tt_device = 0;
        where.tt_port = 0;
        where.tt_multi = 0;
        reg[M_PORTSC(2)] |= M_PORTSC_CCS | (3u << 10);
        CHECK("a device on port 3 of a hub on root port 2 is asked for",
              xhci_device_open(hc, &where, USB_SPEED_HIGH) == 0);
        xhci_events(hc);
        CHECK("and given a slot", xhci_command_done(hc, &result) == 1 && result.device == 2);
        CHECK("and addressed", xhci_device_address(hc, 2) == 0);
        CHECK("with the route string 0x3", (slot[0] & 0xFFFFFu) == 0x3u);
        CHECK("and the root port 2 in the second word", ((slot[1] >> 16) & 0xFFu) == 3u);
        CHECK("and no hub, translator or multi-TT bits",
              (slot[0] & ((1u << 25) | (1u << 26))) == 0 && slot[2] == 0);
        xhci_events(hc);
        xhci_command_done(hc, &result);

        where.root_port = 0;
        where.depth = 2;
        where.route = 0x23;
        CHECK("a device two tiers down is asked for",
              xhci_device_open(hc, &where, USB_SPEED_FULL) == 0);
        xhci_events(hc);
        xhci_command_done(hc, &result);
        CHECK("and addressed with both nibbles",
              xhci_device_address(hc, result.device) == 0 && (slot[0] & 0xFFFFFu) == 0x23u);
        xhci_events(hc);
        xhci_command_done(hc, &result);

        where.depth = 5;
        where.route = 0xF3333u;
        CHECK("a device on the fifth tier is accepted",
              xhci_device_open(hc, &where, USB_SPEED_FULL) == 0);
        xhci_events(hc);
        xhci_command_done(hc, &result);
        where.depth = 6;
        where.route = 0x1F3333u;
        CHECK("and one on a sixth tier is refused",
              xhci_device_open(hc, &where, USB_SPEED_FULL) != 0);
        where.depth = 1;
        where.route = 0x13;
        CHECK("as is a route with bits above its depth",
              xhci_device_open(hc, &where, USB_SPEED_FULL) != 0);
        where.depth = 1;
        where.route = 0xF;
        CHECK("port 15 of a hub fits the nibble", xhci_device_open(hc, &where, USB_SPEED_LOW) == 0);
        xhci_events(hc);
        xhci_command_done(hc, &result);
        CHECK("and is written as it is",
              xhci_device_address(hc, result.device) == 0 && (slot[0] & 0xFu) == 0xFu);
        xhci_events(hc);
        xhci_command_done(hc, &result);

        /* A hub's slot context, through the evaluate command. */
        where.depth = 0;
        where.route = 0;
        CHECK("a hub on a root port is asked for",
              xhci_device_open(hc, &where, USB_SPEED_HIGH) == 0);
        xhci_events(hc);
        xhci_command_done(hc, &result);
        hub_slot = result.device;
        CHECK("and addressed", xhci_device_address(hc, hub_slot) == 0);
        xhci_events(hc);
        xhci_command_done(hc, &result);
        CHECK("a full-speed hub is told its four ports",
              xhci_device_hub(hc, hub_slot, 4, 0, 0) == 0);
        CHECK("through the evaluate command", last_command_type == TRB_TYPE_EVALUATE_CTX);
        CHECK("adding the slot context alone",
              ((const uint32_t *)(const void *)&hc->input_ctx[0])[1] == 0x1u);
        CHECK("with the hub bit and the count",
              (slot[0] & (1u << 26)) != 0 && ((slot[1] >> 24) & 0xFFu) == 4u);
        CHECK("and nothing about translators", (slot[0] & (1u << 25)) == 0 && slot[2] == 0);
        xhci_events(hc);
        xhci_command_done(hc, &result);
        CHECK("a high-speed hub with a translator per port is told so",
              xhci_device_hub(hc, hub_slot, 7, 1, 2) == 0);
        CHECK("with the multi-TT bit and its think time in its own third word",
              (slot[0] & (1u << 25)) != 0 && ((slot[2] >> 16) & 3u) == 2u &&
                  ((slot[1] >> 24) & 0xFFu) == 7u);
        CHECK("and a think time above 3 refused", xhci_device_hub(hc, hub_slot, 7, 1, 4) != 0);
        xhci_events(hc);
        xhci_command_done(hc, &result);
        hs_hub = hub_slot;

        /* A low-speed device below that hub. */
        where.depth = 1;
        where.route = 0x2;
        where.tt_device = hs_hub;
        where.tt_port = 2;
        where.tt_multi = 1;
        CHECK("a low-speed device below a high-speed hub is asked for",
              xhci_device_open(hc, &where, USB_SPEED_LOW) == 0);
        xhci_events(hc);
        xhci_command_done(hc, &result);
        CHECK("and addressed with the translator's slot and port",
              xhci_device_address(hc, result.device) == 0 &&
                  (slot[2] & 0xFFu) == (uint32_t)hs_hub && ((slot[2] >> 8) & 0xFFu) == 2u &&
                  ((slot[2] >> 16) & 3u) == 0u);
        CHECK("and the multi-TT bit of the hub it is under", (slot[0] & (1u << 25)) != 0);
        CHECK("and no hub bit of its own", (slot[0] & (1u << 26)) == 0);
        xhci_events(hc);
        xhci_command_done(hc, &result);

        /* A full-speed device below a full-speed hub below that one. */
        where.depth = 2;
        where.route = 0x12; /* port 2 of a full-speed hub on port 1 of the high-speed one */
        where.tt_device = hs_hub;
        where.tt_port = 1; /* the high-speed hub's port, not the device's own */
        where.tt_multi = 1;
        CHECK("a device below a full-speed hub below the high-speed one is asked for",
              xhci_device_open(hc, &where, USB_SPEED_FULL) == 0);
        xhci_events(hc);
        xhci_command_done(hc, &result);
        CHECK("and carries the high-speed hub as its translator, at the hub's port",
              xhci_device_address(hc, result.device) == 0 &&
                  (slot[2] & 0xFFu) == (uint32_t)hs_hub && ((slot[2] >> 8) & 0xFFu) == 1u &&
                  (slot[0] & 0xFFFFFu) == 0x12u);
        xhci_events(hc);
        xhci_command_done(hc, &result);
    }

    /* Devices, endpoints and halt recovery, on a fresh controller. */
    model_reset();
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    reg[M_PORTSC(0)] |= M_PORTSC_CCS | (3u << 10);
    {
        struct usb_location where;

        where.root_port = 0;
        where.depth = 0;
        where.route = 0;
        where.tt_device = 0;
        where.tt_port = 0;
        where.tt_multi = 0;
        CHECK("a slot is asked for", xhci_device_open(hc, &where, USB_SPEED_HIGH) == 0);
        xhci_events(hc);
        xhci_command_done(hc, &result);
        CHECK("the device is addressed", xhci_device_address(hc, 1) == 0);
        xhci_events(hc);
        xhci_command_done(hc, &result);
    }

    {
        struct usb_endpoint ep;

        ep.number = 1;
        ep.direction = USB_DIR_IN;
        ep.type = USB_EP_INTERRUPT;
        ep.max_packet = 8;
        ep.interval = 10;
        CHECK("an endpoint is opened", xhci_endpoint_open(hc, 1, &ep) == 0);
        CHECK("with the command that configures one", last_command_type == TRB_TYPE_CONFIG_EP);
        xhci_events(hc);
        CHECK("the controller answers", xhci_command_done(hc, &result) == 1);
    }

    /* A halted endpoint is reset and its ring moved on. */
    model_ep_halted[1][3] = 1; /* the controller reported the halt */
    CHECK("a halted endpoint is reset", xhci_endpoint_reset(hc, 1, 3) == 0);
    CHECK("with the command that resets one", last_command_type == TRB_TYPE_RESET_EP);
    xhci_events(hc);
    CHECK("the controller answers", xhci_command_done(hc, &result) == 1);
    CHECK("and its ring is pointed at the driver's next block",
          xhci_endpoint_dequeue_here(hc, 1, 3) == 0);
    CHECK("with the command that points it", last_command_type == TRB_TYPE_SET_TR_DEQUEUE);
    xhci_events(hc);
    CHECK("the controller answers", xhci_command_done(hc, &result) == 1);

    CHECK("a full-speed device's control endpoint is corrected once it is known",
          xhci_device_packet_size(hc, 1, 64) == 0);
    CHECK("with the command that changes one field of a context",
          last_command_type == TRB_TYPE_EVALUATE_CTX);
    xhci_events(hc);
    CHECK("the controller answers", xhci_command_done(hc, &result) == 1);

    CHECK("a device the controller never gave out is refused", xhci_device_address(hc, 3) != 0);
    /* The last slot the controller may give out is its own count. */
    CHECK("the last slot the controller may give out is not refused for being last",
          xhci_device_address(hc, (int)hc->nslots) != 0 && hc->slots[hc->nslots].used == 0);
    hc->slots[hc->nslots].used = 1;
    hc->slots[hc->nslots].port = 0;
    hc->slots[hc->nslots].speed = USB_SPEED_HIGH;
    CHECK("and is addressed like any other", xhci_device_address(hc, (int)hc->nslots) == 0);
    xhci_events(hc);
    CHECK("the controller answers", xhci_command_done(hc, &result) == 1);
    CHECK("and so is an endpoint on one", xhci_endpoint_reset(hc, 3, 3) != 0);

    /* Every pin the chipset allows is routed to this controller. */
    model_reset();
    CHECK("a controller with pins on the companion is taken", discover() == 0);
    CHECK("and every pin the chipset allows is moved to it", pci_cfg[0xD0] == 0x1FF);
    CHECK("with the SuperSpeed pins as well", pci_cfg[0xD8] == 0xF);

    /* Only the pins the mask allows. */
    model_reset();
    pci_cfg[0xD0] = 0x001;
    pci_cfg[0xD4] = 0x00F;
    CHECK("a controller with fewer movable pins is taken", discover() == 0);
    CHECK("and takes those and no more", pci_cfg[0xD0] == 0x00F);

    model_reset();
    pci_cfg[0xD0] = 0x1FF;
    CHECK("a controller that already has them all is taken", discover() == 0);
    CHECK("and is left alone", pci_cfg[0xD0] == 0x1FF);

    model_reset();
    model_vendor = 0x1B36;
    CHECK("another maker's controller is taken", discover() == 0);
    CHECK("and its configuration space is not written",
          pci_cfg[0xD0] == 0x00A && pci_cfg[0xD8] == 0x1);

    /* Transfers: a control transfer is three blocks and one event. */
    {
        struct usb_transfer transfer;
        struct usb_completion completion;
        static uint8_t setup[8];
        static uint8_t buffer[64];
        const uint32_t *ring;

        model_reset();
        CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
        CHECK("halted and reset", xhci_halt_reset(hc) == 0);
        CHECK("started", xhci_start(hc) == 0);
        reg[M_PORTSC(0)] |= M_PORTSC_CCS | (3u << 10);
        CHECK("a slot is asked for", xhci_device_open(hc, &root0, USB_SPEED_HIGH) == 0);
        xhci_events(hc);
        CHECK("the controller gives one", xhci_command_done(hc, &result) == 1);
        CHECK("the device is addressed", xhci_device_address(hc, 1) == 0);
        xhci_events(hc);
        CHECK("the controller answers", xhci_command_done(hc, &result) == 1);

        setup[0] = 0x80;
        setup[1] = 6;
        transfer.setup = setup;
        transfer.buffer = buffer;
        transfer.length = 18;
        transfer.direction = USB_DIR_IN;
        CHECK("a control transfer is queued", xhci_submit(hc, 1, 1, &transfer) == 0);
        /* The ring is the one the slot was given when it was addressed. */
        ring = hc->slots[1].ring[1];
        CHECK("as a setup block", ((ring[3] >> TRB_TYPE_SHIFT) & TRB_TYPE_MASK) == TRB_TYPE_SETUP);
        CHECK("carrying the eight bytes itself", (ring[3] & TRB_IDT) != 0);
        CHECK("saying which way the data goes", (ring[3] & (3u << 16)) == TRB_TRT_IN);
        CHECK("then a data block",
              ((ring[TRB_WORDS + 3] >> TRB_TYPE_SHIFT) & TRB_TYPE_MASK) == TRB_TYPE_DATA);
        CHECK("which asks for the event, because it is the one that says how much came",
              (ring[TRB_WORDS + 3] & TRB_IOC) != 0);
        CHECK("and a status block the other way",
              ((ring[2 * TRB_WORDS + 3] >> TRB_TYPE_SHIFT) & TRB_TYPE_MASK) == TRB_TYPE_STATUS);
        xhci_events(hc);
        CHECK("the transfer is reported", xhci_poll(hc, &completion) == 1);
        CHECK("for the device and endpoint it was on",
              completion.device == 1 && completion.endpoint == 1);
        CHECK("as having moved everything", completion.status == USB_XFER_OK);
        CHECK("with the length it asked for", completion.length == 18);
        CHECK("and nothing missing", completion.residual == 0);
        CHECK("and there is nothing else waiting", xhci_poll(hc, &completion) == 0);

        /* A device that answers with less than was asked for. */
        transfer_code = TRB_COMPLETION_SHORT;
        transfer_residual = 6;
        CHECK("a second transfer is queued", xhci_submit(hc, 1, 1, &transfer) == 0);
        xhci_events(hc);
        CHECK("a short answer is reported", xhci_poll(hc, &completion) == 1);
        CHECK("as short", completion.status == USB_XFER_SHORT);
        CHECK("with what did not arrive", completion.residual == 6);
        CHECK("against what was asked for", completion.length == 18);

        /* A halted endpoint. */
        transfer_code = TRB_COMPLETION_STALL;
        transfer_residual = 0;
        CHECK("a third transfer is queued", xhci_submit(hc, 1, 1, &transfer) == 0);
        xhci_events(hc);
        CHECK("a stall is reported", xhci_poll(hc, &completion) == 1);
        CHECK("as a stall, which is the one a caller recovers from",
              completion.status == USB_XFER_STALLED);

        /* The endpoint is halted until it is reset and moved on. */
        transfer_code = TRB_COMPLETION_SUCCESS;
        CHECK("nothing is queued on the halted endpoint", xhci_submit(hc, 1, 1, &transfer) != 0);
        model_ep_halted[1][1] = 1;
        CHECK("Reset Endpoint is issued", xhci_endpoint_reset(hc, 1, 1) == 0);
        xhci_events(hc);
        CHECK("and answered", xhci_command_done(hc, &result) == 1 && result.status == USB_XFER_OK);
        CHECK("Set TR Dequeue is issued", xhci_endpoint_dequeue_here(hc, 1, 1) == 0);
        xhci_events(hc);
        CHECK("and answered", xhci_command_done(hc, &result) == 1 && result.status == USB_XFER_OK);
        xhci_endpoint_retire_all(hc, 1, 1);

        /* A good data stage under a status stage that stalls. */
        status_code = TRB_COMPLETION_STALL;
        CHECK("a transfer whose status stage stalls is queued",
              xhci_submit(hc, 1, 1, &transfer) == 0);
        xhci_events(hc);
        CHECK("it is reported once as a stall", xhci_poll(hc, &completion) == 1 &&
                                                    completion.status == USB_XFER_STALLED &&
                                                    xhci_poll(hc, &completion) == 0);
        CHECK("and the endpoint is halted", xhci_endpoint_state(hc, 1, 1) == XHCI_EP_HALTED);
        CHECK("Reset Endpoint is issued", xhci_endpoint_reset(hc, 1, 1) == 0);
        xhci_events(hc);
        CHECK("and answered", xhci_command_done(hc, &result) == 1 && result.status == USB_XFER_OK);
        CHECK("Set TR Dequeue is issued", xhci_endpoint_dequeue_here(hc, 1, 1) == 0);
        xhci_events(hc);
        CHECK("and answered", xhci_command_done(hc, &result) == 1 && result.status == USB_XFER_OK);
        xhci_endpoint_retire_all(hc, 1, 1);

        /* A short data stage under a stalled status stage. */
        transfer_code = TRB_COMPLETION_SHORT;
        transfer_residual = 6;
        status_code = TRB_COMPLETION_STALL;
        CHECK("a transfer short in its data stage and stalled in its status stage is queued",
              xhci_submit(hc, 1, 1, &transfer) == 0);
        xhci_events(hc);
        CHECK("it is reported as a stall with the data stage's residual",
              xhci_poll(hc, &completion) == 1 && completion.status == USB_XFER_STALLED &&
                  completion.residual == 6);
        transfer_code = TRB_COMPLETION_SUCCESS;
        transfer_residual = 0;
        model_ep_halted[1][1] = 1;
        CHECK("Reset Endpoint is issued", xhci_endpoint_reset(hc, 1, 1) == 0);
        xhci_events(hc);
        CHECK("and answered", xhci_command_done(hc, &result) == 1 && result.status == USB_XFER_OK);
        CHECK("Set TR Dequeue is issued", xhci_endpoint_dequeue_here(hc, 1, 1) == 0);
        xhci_events(hc);
        CHECK("and answered", xhci_command_done(hc, &result) == 1 && result.status == USB_XFER_OK);
        xhci_endpoint_retire_all(hc, 1, 1);

        control_pages_rows();
        /* A transfer the controller never answers. */
        transfer_answers = 0;
        CHECK("a fourth transfer is queued", xhci_submit(hc, 1, 1, &transfer) == 0);
        xhci_events(hc);
        CHECK("and nothing is reported for it", xhci_poll(hc, &completion) == 0);
        transfer_answers = 1;

        /* An interrupt endpoint, which carries one block and no setup. */
        {
            struct usb_endpoint ep;

            ep.number = 1;
            ep.direction = USB_DIR_IN;
            ep.type = USB_EP_INTERRUPT;
            ep.max_packet = 8;
            ep.interval = 10;
            CHECK("an endpoint is opened", xhci_endpoint_open(hc, 1, &ep) == 0);
            xhci_events(hc);
            CHECK("the controller answers", xhci_command_done(hc, &result) == 1);
        }
        transfer.setup = 0;
        transfer.length = 8;
        CHECK("a report is queued on it", xhci_submit(hc, 1, 3, &transfer) == 0);
        CHECK("as one ordinary block",
              ((hc->slots[1].ring[3][3] >> TRB_TYPE_SHIFT) & TRB_TYPE_MASK) == TRB_TYPE_NORMAL);
        xhci_events(hc);
        CHECK("and is reported", xhci_poll(hc, &completion) == 1);
        CHECK("on the endpoint it was queued on", completion.endpoint == 3);

        /* A device that has gone, answering for a transfer nobody waits for. */
        CHECK("a report is queued", xhci_submit(hc, 1, 3, &transfer) == 0);
        hc->slots[1].used = 0;
        xhci_events(hc);
        CHECK("a completion for a slot the controller no longer holds is dropped",
              xhci_poll(hc, &completion) == 0);
    }

    /* The endpoint context's interval, from the descriptor's. */
    CHECK("a full-speed device asking for one millisecond", interval_for(USB_SPEED_FULL, 1) == 3);
    CHECK("a full-speed device asking for ten", interval_for(USB_SPEED_FULL, 10) == 6);
    CHECK("a low-speed device asking for ten", interval_for(USB_SPEED_LOW, 10) == 6);
    CHECK("a high-speed device asking for one", interval_for(USB_SPEED_HIGH, 1) == 0);
    CHECK("a high-speed device asking for eight", interval_for(USB_SPEED_HIGH, 8) == 7);
    CHECK("a device asking for nothing is given the smallest interval",
          interval_for(USB_SPEED_FULL, 0) == 3);
    CHECK("and one asking for more than the field holds is clamped",
          interval_for(USB_SPEED_HIGH, 200) == 15);

    /* The size of a control endpoint before the device has been read. */
    CHECK("a low-speed device's control endpoint", default_packet_size(USB_SPEED_LOW) == 8);
    CHECK("a full-speed device's, until it says otherwise",
          default_packet_size(USB_SPEED_FULL) == 8);
    CHECK("a high-speed device's", default_packet_size(USB_SPEED_HIGH) == 64);
    CHECK("a SuperSpeed device's", default_packet_size(USB_SPEED_SUPER) == 512);

    /* The device context index of an endpoint, which a doorbell names. */
    {
        struct usb_endpoint ep;

        ep.number = 0;
        ep.direction = USB_DIR_IN;
        ep.type = USB_EP_CONTROL;
        ep.max_packet = 8;
        ep.interval = 0;
        CHECK("endpoint zero is index one", dci_of(&ep) == 1);
        ep.number = 1;
        ep.direction = USB_DIR_IN;
        CHECK("an in endpoint is odd", dci_of(&ep) == 3);
        ep.direction = USB_DIR_OUT;
        CHECK("an out endpoint is even", dci_of(&ep) == 2);
        ep.number = 15;
        ep.direction = USB_DIR_IN;
        CHECK("the last endpoint a device may have is index 31", dci_of(&ep) == 31);
        ep.number = 16;
        CHECK("an endpoint number no device may have is refused", dci_of(&ep) == 0);
        ep.number = 8;
        ep.direction = USB_DIR_IN;
        CHECK("an endpoint a stick might pick is reached", dci_of(&ep) == 17);
    }

    /* ---- bulk endpoints, the larger tables, and the generation ---- */

    /* Bulk endpoint contexts: their types and packet sizes. */
    model_reset();
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    reg[M_PORTSC(0)] |= M_PORTSC_CCS | (3u << 10);
    CHECK("a slot is asked for", xhci_device_open(hc, &root0, USB_SPEED_HIGH) == 0);
    xhci_events(hc);
    CHECK("the controller answers with one", xhci_command_done(hc, &result) == 1);
    CHECK("the device is addressed", xhci_device_address(hc, 1) == 0);
    xhci_events(hc);
    CHECK("the controller answers", xhci_command_done(hc, &result) == 1);
    {
        struct usb_endpoint ep;
        uint32_t *entry;

        ep.number = 2;
        ep.direction = USB_DIR_OUT;
        ep.type = USB_EP_BULK;
        ep.max_packet = 512;
        ep.interval = 0;
        CHECK("a bulk out endpoint is opened", xhci_endpoint_open(hc, 1, &ep) == 0);
        entry = (uint32_t *)(void *)&hc->input_ctx[(dci_of(&ep) + 1u) * 64u];
        CHECK("with the context type a bulk out endpoint has", ((entry[1] >> 3) & 7u) == 2u);
        CHECK("and the packet size the descriptor gave", (entry[1] >> 16) == 512u);
        xhci_events(hc);
        CHECK("the controller answers", xhci_command_done(hc, &result) == 1);

        ep.direction = USB_DIR_IN;
        CHECK("a bulk in endpoint is opened", xhci_endpoint_open(hc, 1, &ep) == 0);
        entry = (uint32_t *)(void *)&hc->input_ctx[(dci_of(&ep) + 1u) * 64u];
        CHECK("with the context type a bulk in endpoint has", ((entry[1] >> 3) & 7u) == 6u);
        xhci_events(hc);
        CHECK("the controller answers", xhci_command_done(hc, &result) == 1);

        ep.number = 8;
        ep.max_packet = 64;
        CHECK("an endpoint numbered eight is opened, which a stick may pick",
              xhci_endpoint_open(hc, 1, &ep) == 0);
        entry = (uint32_t *)(void *)&hc->input_ctx[(dci_of(&ep) + 1u) * 64u];
        CHECK("at its own index", dci_of(&ep) == 17);
        CHECK("with the packet size a full-speed endpoint has", (entry[1] >> 16) == 64u);
        xhci_events(hc);
        CHECK("the controller answers", xhci_command_done(hc, &result) == 1);

        ep.number = 1;
        ep.direction = USB_DIR_IN;
        ep.type = USB_EP_INTERRUPT;
        ep.max_packet = 8;
        ep.interval = 10;
        CHECK("an interrupt endpoint beside them is opened", xhci_endpoint_open(hc, 1, &ep) == 0);
        entry = (uint32_t *)(void *)&hc->input_ctx[(dci_of(&ep) + 1u) * 64u];
        CHECK("with the context type an interrupt in endpoint has", ((entry[1] >> 3) & 7u) == 7u);
        xhci_events(hc);
        CHECK("the controller answers", xhci_command_done(hc, &result) == 1);
    }

    /* A transfer's caller number comes back in its completion. */
    {
        struct usb_transfer transfer;
        struct usb_completion completion;
        uint8_t buffer[8];

        transfer.setup = 0;
        transfer.buffer = buffer;
        transfer.length = sizeof(buffer);
        transfer.direction = USB_DIR_IN;
        transfer.generation = 0x51;
        CHECK("a transfer is queued with a generation", xhci_submit(hc, 1, 3, &transfer) == 0);
        xhci_events(hc);
        CHECK("the completion is reported", xhci_poll(hc, &completion) == 1);
        CHECK("and carries the generation the transfer had", completion.generation == 0x51);

        transfer.generation = 0x52;
        CHECK("a second transfer is queued", xhci_submit(hc, 1, 3, &transfer) == 0);
        xhci_events(hc);
        CHECK("its completion is reported", xhci_poll(hc, &completion) == 1);
        CHECK("with the second generation and not the first", completion.generation == 0x52);
    }

    /* More transfer events than the completion queue holds. */
    {
        struct usb_transfer transfer;
        struct usb_completion completion;
        uint8_t buffer[8];
        int got = 0;

        transfer.setup = 0;
        transfer.buffer = buffer;
        transfer.length = sizeof(buffer);
        transfer.direction = USB_DIR_IN;
        transfer.generation = 0x60;
        /* The queue filled by hand, and one more transfer answered. */
        hc->completion_head = hc->completion_tail + XHCI_COMPLETIONS;
        CHECK("a transfer is queued against a full queue", xhci_submit(hc, 1, 3, &transfer) == 0);
        CHECK("a drain over a full queue takes nothing", xhci_events(hc) == 0);
        while (xhci_poll(hc, &completion) == 1) {
            got++;
        }
        CHECK("and every queued completion is polled", got == XHCI_COMPLETIONS);
        CHECK("the event is taken by the next drain", xhci_events(hc) == 1);
        CHECK("and polled then", xhci_poll(hc, &completion) == 1 && completion.generation == 0x60);
    }

    /* A completion for a device that has been closed is dropped. */
    {
        struct usb_transfer transfer;
        struct usb_completion completion;
        uint8_t buffer[8];

        transfer.setup = 0;
        transfer.buffer = buffer;
        transfer.length = sizeof(buffer);
        transfer.direction = USB_DIR_IN;
        transfer.generation = 0x53;
        CHECK("a transfer is queued and answered", xhci_submit(hc, 1, 3, &transfer) == 0);
        /* The event written, then the device closed before the drain. */
        xhci_device_closed(hc, 1);
        xhci_events(hc);
        CHECK("a completion for a device that has gone is dropped",
              xhci_poll(hc, &completion) == 0);
    }

    /* Every slot the controller offers, and one more. */
    model_reset();
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    {
        int slot;

        reg[M_PORTSC(0)] |= M_PORTSC_CCS | (3u << 10);
        for (slot = 1; slot <= (int)hc->nslots; slot++) {
            CHECK("a slot is asked for", xhci_device_open(hc, &root0, USB_SPEED_HIGH) == 0);
            xhci_events(hc);
            CHECK("and given", xhci_command_done(hc, &result) == 1 && result.device == slot);
            CHECK("and it can be addressed", xhci_device_address(hc, result.device) == 0);
            xhci_events(hc);
            CHECK("the controller answers", xhci_command_done(hc, &result) == 1);
        }
        /* A slot handle one past the last the controller has. */
        CHECK("one more slot is asked for", xhci_device_open(hc, &root0, USB_SPEED_HIGH) == 0);
        xhci_events(hc);
        CHECK("and the controller answers with a handle past the tables",
              xhci_command_done(hc, &result) == 1 && result.device == (int)hc->nslots + 1);
        CHECK("which cannot be addressed", xhci_device_address(hc, result.device) != 0);
        {
            struct usb_endpoint ep;

            ep.number = 1;
            ep.direction = USB_DIR_IN;
            ep.type = USB_EP_BULK;
            ep.max_packet = 512;
            ep.interval = 0;
            CHECK("and takes no endpoint", xhci_endpoint_open(hc, result.device, &ep) != 0);
        }
    }

    /* ---- the interrupter ---- */

    /* MSI on: no moderation, both enables set, the vector programmed. */
    model_reset();
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    reg[M_IMOD] = 0x0FA0u;   /* a firmware that left four milliseconds there */
    reg[M_IMAN] = M_IMAN_IP; /* and an interrupt of its own still pending */
    CHECK("the interrupter is turned on", xhci_interrupts_enable(hc, 48) == 0);
    CHECK("and says so", xhci_interrupts_on(hc) == 1);
    CHECK("the moderation interval a firmware left is written to zero", reg[M_IMOD] == 0);
    CHECK("and the pending bit is left where it was, not acknowledged here",
          (reg[M_IMAN] & M_IMAN_IP) != 0);
    CHECK("the interrupter's own enable is set", (reg[M_IMAN] & M_IMAN_IE) != 0);
    CHECK("and the controller's", (reg[OP(O_USBCMD)] & M_USBCMD_INTE) != 0);
    CHECK("the device is told which vector to send", msi_vector == 48);

    /* A device with no MSI capability leaves the controller as it was. */
    model_reset();
    msi_refuses = 1;
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    CHECK("a device that cannot send messages is refused", xhci_interrupts_enable(hc, 48) == -1);
    CHECK("and says so", xhci_interrupts_on(hc) == 0);
    CHECK("with the interrupter's enable left clear", (reg[M_IMAN] & M_IMAN_IE) == 0);
    CHECK("and the controller's", (reg[OP(O_USBCMD)] & M_USBCMD_INTE) == 0);

    /* The PCI interrupt line, for a device without MSI. */
    CHECK("the line is named", xhci_line_irq(hc) == 7);
    CHECK("the controller is put on its line", xhci_interrupts_enable_line(hc) == 7);
    CHECK("and says so", xhci_interrupts_on(hc) == 1);
    CHECK("the interrupt disable bit is cleared", intx_enabled == 1);
    CHECK("the interrupter's enable is set", (reg[M_IMAN] & M_IMAN_IE) != 0);
    CHECK("and the controller's", (reg[OP(O_USBCMD)] & M_USBCMD_INTE) != 0);
    post_event(TRB_TYPE_PORT_CHANGE, TRB_COMPLETION_SUCCESS, 0, 1u << 24);
    CHECK("an event raises an interrupt on the line", model_raises == 1);
    CHECK("and sets the status register's event bit", (reg[OP(O_USBSTS)] & M_USBSTS_EINT) != 0);
    xhci_interrupt_ack(hc);
    CHECK("the acknowledgement clears the pending bit", (reg[M_IMAN] & M_IMAN_IP) == 0);
    CHECK("and the event bit", (reg[OP(O_USBSTS)] & M_USBSTS_EINT) == 0);
    CHECK("and leaves the enable set", (reg[M_IMAN] & M_IMAN_IE) != 0);
    CHECK("the drain takes the event", xhci_events(hc) == 1);
    reg[M_ERDP] = 0;
    CHECK("an empty drain by the timer takes nothing", xhci_events(hc) == 0);
    CHECK("and writes no dequeue pointer", reg[M_ERDP] == 0);
    CHECK("an empty drain by the handler on the line still writes it with the busy bit",
          xhci_interrupt_take(hc) == 0 && (reg[M_ERDP] & M_ERDP_EHB) != 0);
    xhci_interrupts_disable(hc);
    CHECK("stopped, the controller is off its line", xhci_interrupts_on(hc) == 0);
    CHECK("with the interrupter's enable clear", (reg[M_IMAN] & M_IMAN_IE) == 0);

    /* A device that names no line is left to the timer. */
    model_reset();
    msi_refuses = 1;
    model_irq = 0;
    CHECK("the controller is found again", discover() == 0);
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    CHECK("a device with no line names none", xhci_line_irq(hc) == -1);
    CHECK("and is not put on one", xhci_interrupts_enable_line(hc) == -1);
    CHECK("with the interrupter's enable left clear", (reg[M_IMAN] & M_IMAN_IE) == 0);

    /* The acknowledgement keeps IMAN's enable bit. */
    model_reset();
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    CHECK("the interrupter is turned on", xhci_interrupts_enable(hc, 48) == 0);
    post_event(TRB_TYPE_PORT_CHANGE, TRB_COMPLETION_SUCCESS, 0, 1u << 24);
    CHECK("an event raises an interrupt", model_raises == 1);
    CHECK("which the controller records as pending", (reg[M_IMAN] & M_IMAN_IP) != 0);
    xhci_interrupt_ack(hc);
    CHECK("the acknowledgement clears the pending bit", (reg[M_IMAN] & M_IMAN_IP) == 0);
    CHECK("and leaves the enable beside it set", (reg[M_IMAN] & M_IMAN_IE) != 0);

    /* The drain writes ERDP's busy bit as one. */
    CHECK("the drain takes the event", xhci_events(hc) == 1);
    CHECK("and writes the dequeue pointer with the busy bit", (reg[M_ERDP] & M_ERDP_EHB) != 0);
    post_event(TRB_TYPE_PORT_CHANGE, TRB_COMPLETION_SUCCESS, 0, 1u << 24);
    CHECK("so the next event raises an interrupt of its own", model_raises == 2);
    CHECK("and it is taken", xhci_events(hc) == 1);

    /* A drain that finds nothing still writes ERDP's busy bit as one. */
    model_reset();
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    CHECK("the interrupter is turned on", xhci_interrupts_enable(hc, 48) == 0);
    model_busy = 1;
    model_raises = 0;
    CHECK("the handler's drain finds nothing", xhci_interrupt_take(hc) == 0);
    CHECK("and still says the driver is finished with what it was given", model_busy == 0);
    post_event(TRB_TYPE_PORT_CHANGE, TRB_COMPLETION_SUCCESS, 0, 1u << 24);
    CHECK("so the controller raises the next interrupt", model_raises == 1);

    /* An event written between the acknowledgement and the drain. */
    model_reset();
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    CHECK("the interrupter is turned on", xhci_interrupts_enable(hc, 48) == 0);
    event_on_iman = 1;
    CHECK("an event written during the acknowledgement is taken by the drain after it",
          xhci_interrupt_take(hc) == 1);

    /* Turned off, the controller keeps running and says nothing. */
    model_reset();
    CHECK("the capability registers are read", xhci_read_caps(hc) == 0);
    CHECK("halted and reset", xhci_halt_reset(hc) == 0);
    CHECK("started", xhci_start(hc) == 0);
    CHECK("the interrupter is turned on", xhci_interrupts_enable(hc, 48) == 0);
    xhci_interrupts_disable(hc);
    CHECK("turned off, the interrupter's enable is clear", (reg[M_IMAN] & M_IMAN_IE) == 0);
    CHECK("and the controller's", (reg[OP(O_USBCMD)] & M_USBCMD_INTE) == 0);
    CHECK("and the device is told to send nothing", msi_vector == -1);
    CHECK("and it says so", xhci_interrupts_on(hc) == 0);
    model_raises = 0;
    post_event(TRB_TYPE_PORT_CHANGE, TRB_COMPLETION_SUCCESS, 0, 1u << 24);
    CHECK("an event after that raises nothing", model_raises == 0);
    CHECK("and waits for a drain that is not an interrupt's", xhci_events(hc) == 1);

    /* ---- a 32 KiB transfer as one command, its blocks and its bytes ---- */

    /* An IN transfer over nine pages, starting mid-page. */
    {
        struct usb_transfer transfer;
        struct usb_completion completion;
        static const uint32_t sizes[9] = {31, 31, 31, 31, 28, 20, 12, 4, 0};
        static const uint32_t lens[9] = {2048, 4096, 4096, 4096, 4096, 4096, 4096, 4096, 2048};
        uint32_t first, i, off = 0;
        int ok_addr = 1, ok_len = 1, ok_size = 1, ok_chain = 1, ok_isp = 1, ok_ioc = 1;

        bulk_pair_up();
        transfer.setup = 0;
        transfer.buffer = big + 2048;
        transfer.length = 32768;
        transfer.direction = USB_DIR_IN;
        transfer.generation = 0x100;
        first = hc->slots[1].enqueue[3];
        transfer_answers = 1;
        CHECK("a 32 KiB IN transfer is queued", xhci_submit(hc, 1, 3, &transfer) == 0);
        for (i = 0; i < 9; i++) {
            const uint32_t *t = block(3, first + i);

            ok_addr = ok_addr && t[0] == (uint32_t)(uintptr_t)at_phys(big + 2048 + off);
            ok_len = ok_len && (t[2] & 0x1FFFFu) == lens[i];
            ok_size = ok_size && ((t[2] >> TRB_TD_SIZE_SHIFT) & 0x1Fu) == sizes[i];
            ok_chain = ok_chain && ((t[3] & TRB_CHAIN) != 0) == (i < 8);
            ok_isp = ok_isp && ((t[3] & TRB_ISP) != 0) == (i < 8);
            ok_ioc = ok_ioc && ((t[3] & TRB_IOC) != 0) == (i == 8);
            off += lens[i];
        }
        CHECK("as nine blocks at the pages the map gives", ok_addr);
        CHECK("with the pieces' lengths", ok_len);
        CHECK("and the packets left after each, at most 31, none after the last", ok_size);
        CHECK("chained on all but the last", ok_chain);
        CHECK("asking for a short packet's event on the intermediate blocks", ok_isp);
        CHECK("and the event on the last", ok_ioc);
        xhci_events(hc);
        CHECK("it is reported once",
              xhci_poll(hc, &completion) == 1 && xhci_poll(hc, &completion) == 0);
        CHECK("as whole", completion.status == USB_XFER_OK && completion.residual == 0 &&
                              completion.length == 32768 && completion.generation == 0x100);
        CHECK("and the bytes landed page by page where the blocks said",
              landed(big + 2048, 32768, 0));
        CHECK("and the transfer is retired", xhci_td_retired(hc, 1, 0x100) == 1);
    }

    /* The same OUT, with no short-packet events asked for. */
    {
        struct usb_transfer transfer;
        struct usb_completion completion;
        uint32_t first, i;
        int ok_isp = 1;

        bulk_pair_up();
        for (i = 0; i < 32768; i++) {
            /* A pattern that differs from page to page. */
            *at_phys(big + 2048 + i) = (uint8_t)(i * 13u + 5u + (i >> 12) * 37u);
        }
        transfer.setup = 0;
        transfer.buffer = big + 2048;
        transfer.length = 32768;
        transfer.direction = USB_DIR_OUT;
        transfer.generation = 0x101;
        first = hc->slots[1].enqueue[4];
        CHECK("a 32 KiB OUT transfer is queued", xhci_submit(hc, 1, 4, &transfer) == 0);
        for (i = 0; i < 9; i++) {
            ok_isp = ok_isp && (block(4, first + i)[3] & TRB_ISP) == 0;
        }
        CHECK("with no short-packet event asked for", ok_isp);
        xhci_events(hc);
        CHECK("it is reported whole",
              xhci_poll(hc, &completion) == 1 && completion.status == USB_XFER_OK);
        CHECK("and the medium holds the bytes from the pages in the map's order",
              arrived(big + 2048, 32768, 0));
    }

    /* ---- a 512 KiB transfer, and one piece more than a record holds ---- */
    {
        struct usb_transfer transfer;
        struct usb_completion completion;
        uint32_t first, i, chained = 0, ioc_at = 0, total = 0, placed = 0, at = 0;

        bulk_pair_up();
        transfer.setup = 0;
        transfer.buffer = big + 2048;
        transfer.length = 524288;
        transfer.direction = USB_DIR_IN;
        transfer.generation = 0x300;
        first = hc->slots[1].enqueue[3];
        transfer_answers = 1;
        CHECK("a 512 KiB IN transfer is queued", xhci_submit(hc, 1, 3, &transfer) == 0);
        for (i = 0; i < 129; i++) {
            const uint32_t *t = block(3, first + i);

            chained += (t[3] & TRB_CHAIN) != 0;
            if (t[3] & TRB_IOC) {
                ioc_at = i + 1;
            }
            total += t[2] & 0x1FFFFu;
            /* Each block names its piece's page and length. */
            if (((uint64_t)t[0] | ((uint64_t)t[1] << 32)) ==
                    (uint64_t)permuted_map((uintptr_t)(big + 2048 + at)) &&
                (t[2] & 0x1FFFFu) == (i == 0 || i == 128 ? 2048u : 4096u)) {
                placed++;
            }
            at += t[2] & 0x1FFFFu;
        }
        CHECK("as 129 blocks chained on all but the last, the event on the last, the bytes whole",
              chained == 128 && ioc_at == 129 && total == 524288);
        CHECK("each block at its piece's own page with its piece's length", placed == 129);
        xhci_events(hc);
        CHECK("it is reported once as whole",
              xhci_poll(hc, &completion) == 1 && completion.status == USB_XFER_OK &&
                  completion.residual == 0 && completion.length == 524288 &&
                  completion.generation == 0x300 && xhci_poll(hc, &completion) == 0);
        CHECK("and the bytes landed page by page where the blocks said",
              landed(big + 2048, 524288, 0));
        CHECK("and the transfer is retired", xhci_td_retired(hc, 1, 0x300) == 1);

        transfer.length = 130 * 4096; /* 131 pieces from mid-page */
        transfer.generation = 0x301;
        first = hc->slots[1].enqueue[3];
        CHECK("a transfer of one piece more than a record holds is refused",
              xhci_submit(hc, 1, 3, &transfer) != 0);
        CHECK("and nothing of it was published", hc->slots[1].enqueue[3] == first);
    }

    /* A transfer started three blocks before the ring's end. */
    {
        struct usb_transfer transfer;
        struct usb_completion completion;

        bulk_pair_up();
        ring_lap_one(3, XHCI_EP_RING_TRBS - 4);
        transfer.setup = 0;
        transfer.buffer = big;
        transfer.length = 16384;
        transfer.direction = USB_DIR_IN;
        transfer.generation = 0x102;
        CHECK("a transfer is queued across the ring's end", xhci_submit(hc, 1, 3, &transfer) == 0);
        CHECK("the Link carries the chain bit",
              (block(3, XHCI_EP_RING_TRBS - 1)[3] & TRB_CHAIN) != 0);
        CHECK("and the block after it is the transfer's last", (block(3, 0)[3] & TRB_IOC) != 0);
        xhci_events(hc);
        CHECK("it is reported whole", xhci_poll(hc, &completion) == 1 &&
                                          completion.status == USB_XFER_OK &&
                                          completion.residual == 0);
        CHECK("and the bytes crossed the Link", landed(big, 16384, 0));
        transfer.buffer = big + 16384;
        transfer.generation = 0x103;
        CHECK("the next transfer is queued after it", xhci_submit(hc, 1, 3, &transfer) == 0);
        xhci_events(hc);
        CHECK("and reported", xhci_poll(hc, &completion) == 1 && completion.generation == 0x103);
        CHECK("with its bytes after the first's", landed(big + 16384, 16384, 16384));
    }

    short_rows();
    halt_rows();
    toggle_rows();
    slot_again_rows();

    /* A failed translation, and a third transfer with no record free. */
    {
        struct usb_transfer transfer;
        uint32_t before[XHCI_EP_RING_TRBS * TRB_WORDS];
        uint32_t enqueue, i;
        int same = 1;

        bulk_pair_up();
        transfer.setup = 0;
        transfer.buffer = big + 2048;
        transfer.length = 32768;
        transfer.direction = USB_DIR_IN;
        transfer.generation = 0x109;
        map_fail_at = 5;
        enqueue = hc->slots[1].enqueue[3];
        for (i = 0; i < XHCI_EP_RING_TRBS * TRB_WORDS; i++) {
            before[i] = hc->slots[1].ring[3][i];
        }
        CHECK("a transfer whose fifth page has no frame is refused",
              xhci_submit(hc, 1, 3, &transfer) != 0);
        for (i = 0; i < XHCI_EP_RING_TRBS * TRB_WORDS; i++) {
            same = same && before[i] == hc->slots[1].ring[3][i];
        }
        CHECK("with the ring's words as they were", same);
        CHECK("and the pointer as it was", hc->slots[1].enqueue[3] == enqueue);
        map_fail_at = 0;
        transfer_answers = 0;
        transfer.generation = 0x10A;
        CHECK("a transfer is queued and not answered", xhci_submit(hc, 1, 3, &transfer) == 0);
        transfer.generation = 0x10B;
        CHECK("a second is queued beside it", xhci_submit(hc, 1, 3, &transfer) == 0);
        for (i = 0; i < XHCI_EP_RING_TRBS * TRB_WORDS; i++) {
            before[i] = hc->slots[1].ring[3][i];
        }
        enqueue = hc->slots[1].enqueue[3];
        transfer.generation = 0x10C;
        CHECK("a third, with no record free, is refused", xhci_submit(hc, 1, 3, &transfer) != 0);
        same = 1;
        for (i = 0; i < XHCI_EP_RING_TRBS * TRB_WORDS; i++) {
            same = same && before[i] == hc->slots[1].ring[3][i];
        }
        CHECK("with the ring's words and the pointer as they were",
              same && hc->slots[1].enqueue[3] == enqueue);
        transfer_answers = 1;
    }

    /* A stop after a transfer, and the next one across the wrap. */
    {
        struct usb_transfer transfer;
        struct usb_completion completion;
        struct usb_command_result result;
        unsigned n, i;
        int only_new = 1;

        bulk_pair_up();
        ring_lap_one(3, XHCI_EP_RING_TRBS - 6);
        transfer.setup = 0;
        transfer.buffer = big;
        transfer.length = 8192;
        transfer.direction = USB_DIR_IN;
        transfer.generation = 0x10D;
        transfer_answers = 0;
        CHECK("a transfer is queued and not answered", xhci_submit(hc, 1, 3, &transfer) == 0);
        CHECK("Stop Endpoint is issued", xhci_endpoint_stop(hc, 1, 3) == 0);
        xhci_events(hc);
        CHECK("and answered after a Stopped event",
              xhci_command_done(hc, &result) == 1 && stop_events == 1);
        CHECK("Set TR Dequeue is issued", xhci_endpoint_dequeue_here(hc, 1, 3) == 0);
        xhci_events(hc);
        CHECK("and answered", xhci_command_done(hc, &result) == 1);
        CHECK("with the controller's pointer at the driver's",
              model_ep_dequeue[1][3] == hc->slots[1].enqueue[3] &&
                  model_ep_cycle[1][3] == hc->slots[1].cycle[3]);
        xhci_endpoint_retire_all(hc, 1, 3);
        transfer_answers = 1;
        model_fetched_n = 0;
        transfer.buffer = big + 8192;
        transfer.length = 16384;
        transfer.generation = 0x10E;
        n = hc->slots[1].enqueue[3];
        CHECK("the next transfer is queued across the wrap", xhci_submit(hc, 1, 3, &transfer) == 0);
        xhci_events(hc);
        CHECK("and completes", xhci_poll(hc, &completion) == 1 && completion.generation == 0x10E);
        for (i = 0; i < model_fetched_n; i++) {
            uint32_t at = (uint32_t)(model_fetched[i] - hc->slots[1].ring[3]) / TRB_WORDS;
            uint32_t want = (n + i) % (XHCI_EP_RING_TRBS - 1);

            only_new = only_new && at == want;
        }
        CHECK("and the controller fetched only its blocks, from the pointer on",
              only_new && model_fetched_n == 4);
    }

    /* Stopped events retire nothing and deliver nothing. */
    {
        struct usb_transfer transfer;
        struct usb_completion completion;
        uint32_t first;

        bulk_pair_up();
        transfer.setup = 0;
        transfer.buffer = big;
        transfer.length = 8192;
        transfer.direction = USB_DIR_IN;
        transfer.generation = 0x10F;
        transfer_answers = 0;
        first = hc->slots[1].enqueue[3];
        CHECK("a transfer is queued and not answered", xhci_submit(hc, 1, 3, &transfer) == 0);
        CHECK("and held", xhci_td_hold(hc, 1, 0x10F) == 0);
        post_transfer(TRB_COMPLETION_STOPPED, 0, 1, 3, block(3, first));
        post_transfer(TRB_COMPLETION_STOPPED_SHORT, 100, 1, 3, block(3, first + 1));
        post_transfer(TRB_COMPLETION_STOPPED_LEN, 0, 1, 3, block(3, first + 1));
        xhci_events(hc);
        CHECK("Stopped, Stopped Short and Stopped Length Invalid deliver nothing",
              xhci_poll(hc, &completion) == 0);
        CHECK("and retire nothing", xhci_td_retired(hc, 1, 0x10F) == 0);
        CHECK("and the endpoint is stopped", xhci_endpoint_state(hc, 1, 3) == 2);
        transfer_answers = 1;
    }

    /* Two transfers outstanding, and an event for no transfer. */
    {
        struct usb_transfer transfer;
        struct usb_completion completion;
        uint32_t first;

        bulk_pair_up();
        transfer.setup = 0;
        transfer.buffer = big;
        transfer.length = 4096;
        transfer.direction = USB_DIR_IN;
        transfer.generation = 0x110;
        transfer_answers = 0;
        first = hc->slots[1].enqueue[3];
        CHECK("transfer A is queued", xhci_submit(hc, 1, 3, &transfer) == 0);
        transfer.buffer = big + 4096;
        transfer.generation = 0x111;
        CHECK("transfer B is queued after it", xhci_submit(hc, 1, 3, &transfer) == 0);
        post_transfer(TRB_COMPLETION_SUCCESS, 0, 1, 3, block(3, first));
        xhci_events(hc);
        CHECK("the event for A's block reports A",
              xhci_poll(hc, &completion) == 1 && completion.generation == 0x110);
        post_transfer(TRB_COMPLETION_SUCCESS, 0, 1, 3, block(3, first + 10));
        xhci_events(hc);
        CHECK("an event for no transfer is dropped", xhci_poll(hc, &completion) == 0);
        CHECK("and counted", xhci_dropped_events(hc, 1) == 1);
        transfer_answers = 1;
    }

    /* An endpoint numbered past the first few has its records. */
    {
        struct usb_transfer transfer;
        struct usb_completion completion;
        struct usb_command_result result;
        struct usb_endpoint ep;

        bulk_pair_up();
        ep.number = 4;
        ep.direction = USB_DIR_IN;
        ep.type = USB_EP_BULK;
        ep.max_packet = 512;
        ep.interval = 0;
        CHECK("endpoint 4 IN is opened", xhci_endpoint_open(hc, 1, &ep) == 0);
        xhci_events(hc);
        CHECK("and the controller answers", xhci_command_done(hc, &result) == 1);
        model_ep_in[1][9] = 1;
        transfer.setup = 0;
        transfer.buffer = big + 2048;
        transfer.length = 4096;
        transfer.direction = USB_DIR_IN;
        transfer.generation = 0x120;
        CHECK("a transfer on it is queued", xhci_submit(hc, 1, 9, &transfer) == 0);
        xhci_events(hc);
        CHECK("and completes", xhci_poll(hc, &completion) == 1 &&
                                   completion.status == USB_XFER_OK && completion.endpoint == 9);
    }

    /* A block the controller could not run: the Error state. */
    {
        struct usb_transfer transfer;
        struct usb_completion completion;
        struct usb_command_result result;

        bulk_pair_up();
        transfer.setup = 0;
        transfer.buffer = big + 2048;
        transfer.length = 32768;
        transfer.direction = USB_DIR_IN;
        transfer.generation = 0x121;
        fail_at = 2;
        fail_code = 5; /* TRB Error */
        fail_left = 4096;
        CHECK("a transfer is queued", xhci_submit(hc, 1, 3, &transfer) == 0);
        CHECK("and held", xhci_td_hold(hc, 1, 0x121) == 0);
        xhci_events(hc);
        CHECK("a block the controller could not run fails the transfer",
              xhci_poll(hc, &completion) == 1 && completion.status == USB_XFER_FAILED);
        CHECK("and puts the endpoint in the Error state",
              xhci_endpoint_state(hc, 1, 3) == XHCI_EP_ERROR);
        transfer.generation = 0x122;
        CHECK("on which nothing is queued", xhci_submit(hc, 1, 3, &transfer) != 0);
        CHECK("Set TR Dequeue is issued", xhci_endpoint_dequeue_here(hc, 1, 3) == 0);
        xhci_events(hc);
        CHECK("and answered with success",
              xhci_command_done(hc, &result) == 1 && result.status == USB_XFER_OK);
        xhci_endpoint_retire_all(hc, 1, 3);
        CHECK("which retires the transfer", xhci_td_retired(hc, 1, 0x121) == 1);
        xhci_td_release(hc, 1, 0x121);
        CHECK("and the next transfer is queued", xhci_submit(hc, 1, 3, &transfer) == 0);
        xhci_events(hc);
        CHECK("and completes", xhci_poll(hc, &completion) == 1 && completion.status == USB_XFER_OK);
    }

    /* A held record outlives the next submission on its endpoint. */
    {
        struct usb_transfer transfer;
        struct usb_completion completion;

        bulk_pair_up();
        transfer.setup = 0;
        transfer.buffer = big + 2048;
        transfer.length = 32768;
        transfer.direction = USB_DIR_IN;
        transfer.generation = 0x123;
        CHECK("a data transfer is queued", xhci_submit(hc, 1, 3, &transfer) == 0);
        CHECK("and held", xhci_td_hold(hc, 1, 0x123) == 0);
        xhci_events(hc);
        CHECK("and completes whole",
              xhci_poll(hc, &completion) == 1 && completion.status == USB_XFER_OK);
        transfer.buffer = big + 40960;
        transfer.length = 13;
        transfer.generation = 0x124;
        CHECK("its wrapper is queued on the same endpoint", xhci_submit(hc, 1, 3, &transfer) == 0);
        xhci_events(hc);
        CHECK("and completes with its own generation",
              xhci_poll(hc, &completion) == 1 && completion.generation == 0x124);
        CHECK("while the held record still answers retired", xhci_td_retired(hc, 1, 0x123) == 1);
        xhci_td_release(hc, 1, 0x123);
        CHECK("and answers nothing once released", xhci_td_retired(hc, 1, 0x123) == -1);
    }

    /* The blocks of a transfer are published whole or not at all. */
    {
        struct usb_transfer transfer;
        struct usb_completion completion;

        bulk_pair_up();
        transfer.setup = 0;
        transfer.buffer = big + 2048;
        transfer.length = 32768;
        transfer.direction = USB_DIR_IN;
        transfer.generation = 0x112;
        ring_lap_one(3, XHCI_EP_RING_TRBS - 4); /* the transfer crosses the Link */
        watch_ring = hc->slots[1].ring[3];
        watch_first = hc->slots[1].enqueue[3];
        watch_cycle = hc->slots[1].cycle[3];
        watch_blocks = 9;
        watch_result = -1;
        watch_publish = 1;
        CHECK("a transfer is queued under watch", xhci_submit(hc, 1, 3, &transfer) == 0);
        watch_publish = 0;
        CHECK("at its first barrier the first block was not yet valid and the second was",
              watch_result == 1);
        xhci_events(hc);
        CHECK("and it completes",
              xhci_poll(hc, &completion) == 1 && completion.status == USB_XFER_OK);
    }

    dma32_rows();
    iso_select(0);
    CHECK("no call of xhci.h took the controller's lock while it was held", lock_nested == 0);

    if (fails == 0) {
        printf("xhci_hosttest: OK\n");
        return 0;
    }
    printf("xhci_hosttest: %d failures\n", fails);
    return 1;
}
