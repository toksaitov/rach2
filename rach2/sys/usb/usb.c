/*
 * usb.c: the USB stack's entry points: the inventory of USB controllers, the
 * bring-up of every xHCI, the pump that drains them from the timer and from
 * the USB thread their interrupts wake, and the stop.
 *
 * The inventory reads PCI configuration space alone, before any driver runs,
 * and writes nothing, so it cannot disturb a controller the firmware is still
 * driving: on a machine booted through the compatibility support module,
 * system management mode may be emulating a PS/2 keyboard from a USB one at
 * that time. On an Intel chipset with a companion EHCI the firmware decides
 * which of the two controllers owns each USB 2 pin, and the inventory logs
 * that routing as the firmware left it.
 */

#include "../idle_timer.h"
#include "usb.h"

#include "../cmdline.h"
#include "../irq.h"
#include "../klog.h"
#include "../lib/kirq.h"
#include "../lib/spinlock.h"
#include "../pci.h"
#include "../timer.h"
#include "../rtc.h"
#include "../udelay.h"
#include "../block/usbdisk.h"
#include "core.h"
#include "hcd.h"
#include "msc.h"
#include "xhci.h"
#ifndef RACH2_HOSTTEST
#include "../arch/arch.h"
#include "../fs/debugfs.h"
#include "../input.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../proc/smp.h"
#include "../proc/wait_queue.h"
#endif

/* The interface byte of a USB controller says which register interface it
 * presents. These are the four the standard defines for a host controller. */
#define USB_IF_UHCI 0x00
#define USB_IF_OHCI 0x10
#define USB_IF_EHCI 0x20
#define USB_IF_XHCI 0x30

/* Intel routes the USB2 and USB3 pins between the xHCI and its companion EHCI
 * through four registers in the xHCI's own configuration space. The mask
 * registers say which pins may be routed at all; the other two say where each
 * routable pin currently goes. 8 Series PCH datasheet, xHCI configuration
 * registers. */
#define INTEL_XUSB2PR   0xD0
#define INTEL_XUSB2PRM  0xD4
#define INTEL_USB3PSSEN 0xD8
#define INTEL_USB3PRM   0xDC

#define PCI_VENDOR_INTEL 0x8086

const char *usb_interface_name(uint8_t prog_if)
{
    switch (prog_if) {
    case USB_IF_UHCI:
        return "uhci";
    case USB_IF_OHCI:
        return "ohci";
    case USB_IF_EHCI:
        return "ehci";
    case USB_IF_XHCI:
        return "xhci";
    default:
        return "other";
    }
}

/**
 * Log one controller, with its interface byte beside the interface's name so
 * an unknown one is still identified, and its port routing when it is an
 * Intel xHCI.
 */
static void report_one(const pci_device_t *dev)
{
    klog(KLOG_INFO, "usb", "controller: %x:%x.%d %s interface 0x%x %x:%x bar0 0x%X", (int)dev->bus,
         (int)dev->device, (int)dev->function, usb_interface_name(dev->prog_if), (int)dev->prog_if,
         (int)dev->vendor_id, (int)dev->device_id, dev->bar[0]);

    if (dev->vendor_id == PCI_VENDOR_INTEL && dev->prog_if == USB_IF_XHCI) {
        uint32_t pr, prm, ss, ssm;

        pr = pci_read_config32(dev->bus, dev->device, dev->function, INTEL_XUSB2PR);
        prm = pci_read_config32(dev->bus, dev->device, dev->function, INTEL_XUSB2PRM);
        ss = pci_read_config32(dev->bus, dev->device, dev->function, INTEL_USB3PSSEN);
        ssm = pci_read_config32(dev->bus, dev->device, dev->function, INTEL_USB3PRM);
        klog(KLOG_INFO, "usb",
             "routing: usb2 0x%X of 0x%X, usb3 0x%X of 0x%X, as the firmware left it", pr, prm, ss,
             ssm);
    }
}

void usb_report_controllers(void)
{
    pci_device_t dev, prev;
    int have_prev = 0;
    int found = 0;

    while (pci_find_device_skip(PCI_CLASS_SERIAL_BUS, PCI_SUBCLASS_USB, have_prev ? &prev : NULL,
                                &dev)) {
        report_one(&dev);
        prev = dev;
        have_prev = 1;
        found++;
    }

    if (found == 0) {
        klog(KLOG_DEBUG, "usb", "controller: none");
    }
}

/* bringing the stack up */

/*
 * How long the ports are given to settle before they are read. The USB
 * specification requires a hundred milliseconds between a connect and a
 * reset, and a machine that has just started has every device already
 * connected.
 */
#define USB_SETTLE_MS 100u

/* How long the boot waits for what is already plugged in to be enumerated.
 * The timer steps each device once a tick, every millisecond, and a device
 * takes a dozen steps and 50 ms of reset recovery, one device at a time, so
 * this is enough for several devices; the wait ends as soon as none is left,
 * and the timer finishes a device still being enumerated after it, and a
 * hub's scan or a stick's units still coming up. */
#define USB_ENUMERATE_MS 1000u

/*
 * Whether the stack is up. The timer calls `usb_poll` from the first tick of
 * the boot, and there is nothing to poll until a controller has been found and
 * started.
 */
static volatile int usb_up;

static void usb_interrupts_start(void);

/* Each controller's interrupt source: its message vector or its line's IRQ,
 * -1 for the one it does not use, and both -1 when the timer alone pumps it. */
static struct {
    int msi_vector;
    int line_irq;
} interrupt_sources[XHCI_MAX_CONTROLLERS];
static int interrupt_source_count;

/* Interrupts handled, timer drains that took events with no interrupt
 * pending, and the interrupt count at which `rach2.msidrop` silences the
 * controllers, 0 when it is not set. */
static uint32_t usb_messages;
static uint32_t usb_fallback;
static uint32_t msi_drop_after;

/* What the interrupt handler, which runs without the big lock on any
 * processor, leaves for the USB thread: `usb_messages`, whether an
 * interrupt waits for the thread's pass (`usb_work`), and the handler's
 * entry for the oldest that waits, in microseconds of `timer_now_us`
 * (`work_entry`). `usb_lock` keeps them. */
static struct spinlock usb_lock = SPINLOCK_INIT_NAMED("usb");
static int usb_work;
static uint32_t work_entry;

/* The monotonic milliseconds up to which the controllers' clocks and the
 * core's have been advanced (`usb_passed`). `usb_lock` keeps them. */
static uint32_t bus_clock;
static uint32_t core_clock;

/* Set after any interrupt source is enabled, including one later silenced. */
static int interrupts_started;

static int interrupt_pending(void);

/* Whether the controller had an interrupt raised for what the last pump
 * drained. The pump sets it; `usb_poll` reads it. */
static int pump_saw_pending;

/* Whether a pump was found to have enabled interrupts, so the record is
 * printed once and not every tick. */
static int pump_enabled_interrupts;

/* The pump's figures for debugfs's usb/pump, in microseconds of
 * `timer_now_us`, which a write there sets back to zero: the passes of the
 * pump; the longest hold of the big lock by one, which is the whole of a
 * timer's pass and the step of the thread's; the longest the thread waited
 * for the big lock after its drain; and the longest from an interrupt
 * handler's entry to the end of the thread's pass that served it. They
 * change under the big lock. */
static uint32_t pump_passes;
static uint32_t pump_hold_max;
static uint32_t pump_wait_max;
static uint32_t pump_delay_max;

/**
 * Let time pass at boot, which is the one place in this stack where that is
 * allowed.
 *
 * It waits and nothing more. The timer is already draining the controller and
 * stepping the devices, and a second party doing the same from here would be
 * two drains of one ring, one of them inside an interrupt of the other.
 */
static void usb_wait(uint32_t milliseconds)
{
    uint32_t ms;

    for (ms = 0; ms < milliseconds; ms++) {
        k_udelay(1000);
    }
}

/**
 * Record what is on each root port.
 *
 * A USB 2 port's speed field is valid only once the port is enabled, which
 * is after its reset; before that a low-speed device is told by its own
 * pull-up and a full- and a high-speed one read alike. The record says so,
 * and the device's own line later gives the speed the reset settled. The
 * lines are debug records, one per occupied port, since the lines that
 * follow name the devices themselves.
 */
static void report_ports(void)
{
    int found = 0;
    int n;

    for (n = 0; n < xhci_controllers(); n++) {
        struct xhci_ctrl *hc = xhci_controller(n);
        struct usb_port_status status;
        int ports = xhci_ports(hc);
        int port;

        for (port = 0; port < ports; port++) {
            if (xhci_port_status(hc, port, &status) != 0) {
                continue;
            }
            if (status.connected) {
                if (status.speed == USB_SPEED_LOW) {
                    klog(KLOG_DEBUG, "usb", "port: xhci%d.%d: a low-speed device", n, port + 1);
                } else {
                    klog(KLOG_DEBUG, "usb",
                         "port: xhci%d.%d: a device; its reset tells full from high speed", n,
                         port + 1);
                }
                found++;
            }
        }
    }
    if (found == 0) {
        klog(KLOG_INFO, "usb", "port: nothing connected");
    }
}

/** Whether interrupts are on, for the pump's check that it did not enable
 * them. */
static int usb_irq_on(void)
{
    return kirq_enabled();
}

/** Note a pass of the pump that held the big lock for `held` microseconds,
 * under the big lock. */
static void pump_note(uint32_t held)
{
    pump_passes++;
    if (held > pump_hold_max) {
        pump_hold_max = held;
    }
}

#ifndef RACH2_HOSTTEST
/* The USB thread, kusbd, and the queue it sleeps on until an interrupt
 * leaves it work; NULL until init's first exec starts it. */
static process_t *usb_thread;
static wait_queue_t usb_wq;

/* The thread's priority under SCHED_FIFO: that of Linux's interrupt
 * threads (`sched_set_fifo`, kernel/sched/syscalls.c). */
#define USB_THREAD_PRIORITY 50
#endif

#ifndef RACH2_HOSTTEST
/* How long nothing has moved in the stack (`usb_activity`) once it is at
 * rest, in microseconds: a second, longer than any wait of the core or of a
 * class driver that ends by its clock alone, such as a port's debounce, a
 * reset's recovery or the time a hub's power takes. */
#define USB_REST_US 1000000u

/* What had moved by the pump's last pass (`usb_activity`), when that last
 * changed, by `timer_now_us`, and whether it has stood for USB_REST_US. They
 * change under the big lock. */
static uint32_t rest_activity;
static uint32_t rest_since;
static int rest_reached;

/* Set when the timer's pump found events at rest that no interrupt had
 * announced, and cleared by the next interrupt. */
static volatile int usb_missed;

/** A value that changes whenever something moves on a controller after which
 * the stack may wait by the clock (`xhci_activity`), and with the LEDs the
 * keyboards are to show, in the low three bits, which the step sends. */
static uint32_t usb_activity(void)
{
    uint32_t count = 0;
    int n;

    for (n = 0; n < xhci_controllers(); n++) {
        count += xhci_activity(xhci_controller(n));
    }
    return (count << 3) | (input_leds() & 7u);
}

/** Note at the end of a pump's pass what has moved, under the big lock. */
static void rest_note(void)
{
    uint32_t now = timer_now_us(), activity = usb_activity();

    if (activity != rest_activity) {
        rest_activity = activity;
        rest_since = now;
        rest_reached = 0;
    } else if (now - rest_since >= USB_REST_US) {
        rest_reached = 1;
    }
}

/** Whether nothing has moved in the stack for USB_REST_US. The big lock is
 * held. */
static int usb_resting(void)
{
    return rest_reached && usb_activity() == rest_activity;
}

/**
 * Whether an interrupt announces all that can happen next in the stack: it
 * is at rest, no thread has left it a request, every controller's interrupts
 * are on and wake the USB thread, and the last event was announced. The big
 * lock is held.
 */
static int usb_announced(void)
{
    int n;

    if (!usb_thread || usb_work || usb_missed || !usb_resting() || usb_core_waiting() ||
        msc_waiting()) {
        return 0;
    }
    for (n = 0; n < xhci_controllers(); n++) {
        if (!xhci_interrupts_on(xhci_controller(n))) {
            return 0;
        }
    }
    return 1;
}
#endif

/**
 * The milliseconds since `*clock`, one of `bus_clock` and `core_clock`, which
 * moves on to now. The timer's pump and the USB thread both advance the
 * clocks, each by the time since the other's last pass, so that a deadline
 * the thread sets after a rest starts from the present. A caller whose
 * reading another processor's has overtaken gets 0.
 */
static uint32_t usb_passed(uint32_t *clock)
{
    uint32_t now = (uint32_t)tick_div64((uint64_t)rtc_monotonic_ns(), 1000000u, NULL);
    uint32_t flags = spin_lock_irqsave(&usb_lock);
    uint32_t passed = now - *clock;

    if ((int32_t)passed > 0) {
        *clock = now;
    } else {
        passed = 0;
    }
    spin_unlock_irqrestore(&usb_lock, flags);
    return passed;
}

/* How long the timer's pump leaves the drain an interrupt noted to the USB
 * thread, in microseconds: above the thread's slowest wake seen, 1.5 ms on
 * a path QEMU had not yet translated, and below a delay a user notices. */
#define USB_NOTE_GRACE_US 10000u

/** The grace the timer's pump gives the USB thread for a drain an interrupt
 * noted (`xhci_drain_timer`): `USB_NOTE_GRACE_US` once the thread runs, and
 * none before init's first exec starts it, or in the host test, which has
 * none. */
static uint32_t thread_grace(void)
{
#ifndef RACH2_HOSTTEST
    return usb_thread ? USB_NOTE_GRACE_US : 0;
#else
    return 0;
#endif
}

int usb_running(void)
{
    return usb_up;
}

int usb_thread_runs(void)
{
#ifndef RACH2_HOSTTEST
    return usb_thread != NULL && sched_is_enabled();
#else
    return 0;
#endif
}

/** Ask the USB thread for a pass when a stick waits for its farewell, which
 * the tick that found it gone may not make (`usbdisk_farewell`). */
static void ask_farewell(void)
{
#ifndef RACH2_HOSTTEST
    uint32_t flags;

    if (!usb_thread || !usbdisk_leaving()) {
        return;
    }
    flags = spin_lock_irqsave(&usb_lock);
    if (!usb_work) {
        work_entry = timer_now_us();
    }
    usb_work = 1;
    spin_unlock_irqrestore(&usb_lock, flags);
    wq_wake_all(&usb_wq);
#endif
}

/**
 * The timer's pump: advance every controller's clock, drain its event ring
 * and step the devices, under the big lock, which the boot processor's tick
 * holds.
 *
 * The pump saves the interrupt flag and puts it back rather than enabling
 * interrupts on its way out, as the USB thread's pass does: the block
 * layer's requests rely on the step's running with interrupts off when they
 * sleep on a completion. A pump that finds interrupts on before it restores
 * the flag says so once, since one that does it does it every tick.
 *
 * Every controller is advanced and drained in each pass, so a machine with
 * two keeps both moving. While the USB thread runs, the pump leaves it the
 * drain an interrupt's acknowledgement waits for, for a grace
 * (`xhci_drain_timer`), so that the pass the interrupt asked for delivers
 * its events: a pump that took them first left that pass to find nothing
 * between a keystroke's delivery and its reader's dispatch. Past the grace,
 * and before the thread starts, the pump takes that drain itself, since the
 * thread does not run under the debug shell, with the scheduler off, or
 * while a suspend to idle holds it, when a key must still wake the machine.
 *
 * After a drain that took events, `pump_saw_pending` records whether an
 * interrupt for this stack was raised for them: one acknowledged whose
 * drain this was, or one pending at the interrupt controller
 * (`interrupt_pending`), and not at the xHCI, whose own pending bit is set
 * whether or not an interrupt was raised; one raised while the tick held
 * interrupts off waits in a request register. It is read after the drain,
 * because the controller answers a doorbell the step writes inside that
 * same write, so an event and its message can appear mid-pump, and read
 * again at the end: the event and its message are two transactions, and the
 * message may still be on its way when the event is in memory. Without that
 * a race would count as a lost edge.
 *
 * Returns the number of events taken.
 */
static int usb_pump(void)
{
    uint32_t flags;
    uint32_t start;
    uint32_t passed;
    int taken = 0;
    int noted = 0;
    int n;

    flags = kirq_save();
    start = timer_now_us();
    passed = usb_passed(&bus_clock);
    for (n = 0; n < xhci_controllers(); n++) {
        struct xhci_ctrl *hc = xhci_controller(n);
        int took, one;

        xhci_advance(hc, passed);
        one = 0;
        took = xhci_drain_timer(hc, start, thread_grace(), &one);
        if (took > 0) {
            taken += took;
        }
        noted |= one;
    }
    usb_stamp_pump(0, taken > 0 ? timer_now_us() : 0, 0, taken > 0);
    if (taken > 0) {
        pump_saw_pending = noted || interrupt_pending();
    }
    usb_core_step(usb_passed(&core_clock));
    ask_farewell();
    if (taken > 0 && !pump_saw_pending) {
        pump_saw_pending = interrupt_pending();
    }
    if (usb_irq_on() && !pump_enabled_interrupts) {
        pump_enabled_interrupts = 1;
        klog(KLOG_ERR, "usb", "pump: interrupts were enabled inside it");
    }
#ifndef RACH2_HOSTTEST
    rest_note();
#endif
    pump_note(timer_now_us() - start);
    kirq_restore(flags);
    return taken;
}

/**
 * Whether any controller's interrupt has been raised and not yet taken.
 *
 * A controller's message vector is checked on every online processor,
 * including an entry running its handler. Its PCI line is checked there and
 * at the I/O APIC when it routes the lines, or at the 8259 otherwise
 * (`isr_line_pending`).
 */
static int interrupt_pending(void)
{
    int n;

    for (n = 0; n < interrupt_source_count; n++) {
        int irq = interrupt_sources[n].line_irq;
        int vector = interrupt_sources[n].msi_vector;

        if ((irq >= 0 && isr_line_pending(irq)) || (vector >= 0 && isr_vector_pending(vector))) {
            return 1;
        }
    }
    return 0;
}

/**
 * The controllers' interrupt, as a message or on its line, which runs
 * without the big lock (ISR_UNLOCKED): acknowledge each controller's, which
 * leaves its drain to the next (`xhci_interrupt_note`), note the work for
 * the USB thread and wake it.
 *
 * The acknowledgements come before the work is noted, so that a pass of the
 * thread that finds the work also finds each acknowledgement it was for;
 * a pass already under way when the work is noted is followed by another.
 * Until the thread runs, from init's first exec, the timer's pump drains
 * what an interrupt was raised for.
 *
 * With `rach2.msidrop=N` the Nth interrupt silences every controller, and the
 * timer's pump is all that is left: it is how the fallback is seen to work on
 * a machine whose interrupts stop.
 *
 * The router ends a message at the local APIC, and a line through the 8259
 * at the 8259, before this runs, and a line the I/O APIC routes at the
 * local APIC after this returns.
 */
static void usb_msi_handler(isr_params_t *params)
{
    uint32_t now = timer_now_us();
    uint32_t flags, count;
    int n;

    (void)params;
#ifndef RACH2_HOSTTEST
    usb_missed = 0;
#endif
    for (n = 0; n < xhci_controllers(); n++) {
        (void)xhci_interrupt_note(xhci_controller(n), now);
    }
    flags = spin_lock_irqsave(&usb_lock);
    count = ++usb_messages;
    if (!usb_work) {
        work_entry = now;
    }
    usb_work = 1;
    spin_unlock_irqrestore(&usb_lock, flags);
    if (msi_drop_after != 0 && count >= msi_drop_after) {
        for (n = 0; n < xhci_controllers(); n++) {
            xhci_interrupts_disable(xhci_controller(n));
        }
        klog(KLOG_WARN, "usb", "msidrop: %d messages taken; the controllers were silenced",
             (int)count);
    }
#ifndef RACH2_HOSTTEST
    if (usb_thread) {
        wq_wake_all(&usb_wq);
    }
#endif
}

#ifndef RACH2_HOSTTEST
/** Whether an interrupt has left the thread work since it last took it. */
static int usb_work_waiting(void *arg)
{
    (void)arg;
    return usb_work != 0;
}

/**
 * One pass of the USB thread for the interrupts handled since its last,
 * the oldest of them entered at `entry`: drain every controller's event
 * ring without the big lock, then take the big lock and step the devices,
 * which hands the completions the drains queued to the core and its class
 * drivers.
 *
 * The drain needs only each controller's lock, so it runs at once however
 * long another processor holds the big lock; what it takes waits in the
 * controller's completion queue (`xhci_poll`) for the step. The step runs
 * with interrupts off, as the timer's pump does, and both run under the big
 * lock, which keeps the core's state, so they never run at once. Each
 * controller's clock is advanced before its drain and the core's by the step
 * (`usb_passed`), since the timer's pump may not have run for the length of
 * a rest: the debounce of the connection this pass finds starts now.
 *
 * Interrupts go off before the drain, which runs with them off under each
 * controller's lock anyway: a tick that fell due during the drain would
 * otherwise run at the lock's release, and its pump would step what this
 * drain queued and deliver a keystroke under its own figures. The pass
 * returns with them off, so that the thread goes to sleep and a reader the
 * step woke is switched in before an interrupt that fell due meanwhile,
 * such as the timer's, runs, as the switch at an interrupt's exit came
 * first when the interrupt made the step.
 */
static void usb_serve(uint32_t entry)
{
    uint32_t drained, got, end, passed;
    int taken = 0;
    int n;

    arch_irq_disable();
    passed = usb_passed(&bus_clock);
    for (n = 0; n < xhci_controllers(); n++) {
        int took;

        xhci_advance(xhci_controller(n), passed);
        took = xhci_drain(xhci_controller(n), NULL);

        if (took > 0) {
            taken += took;
        }
    }
    drained = timer_now_us();
    bkl_enter();
    got = timer_now_us();
    usb_stamp_pump(entry, taken > 0 ? drained : 0, 1, taken > 0);
    usb_core_step(usb_passed(&core_clock));
    if (usb_irq_on() && !pump_enabled_interrupts) {
        pump_enabled_interrupts = 1;
        klog(KLOG_ERR, "usb", "pump: interrupts were enabled inside it");
    }
    end = timer_now_us();
    pump_note(end - got);
    if (got - drained > pump_wait_max) {
        pump_wait_max = got - drained;
    }
    if (end - entry > pump_delay_max) {
        pump_delay_max = end - entry;
    }
    bkl_exit();
}

/** Make the farewell to the sticks the step found gone, with interrupts on,
 * since it may sleep, and return with them off as `usb_serve` does. While it
 * sleeps, the timer's pump serves the controllers. */
static void usb_farewell(void)
{
    if (!usbdisk_waiting) {
        return;
    }
    arch_irq_enable();
    bkl_enter();
    usbdisk_farewell();
    bkl_exit();
    arch_irq_disable();
}

/**
 * The USB thread, kusbd: sleep until an interrupt leaves work, then take it
 * and make a pass (`usb_serve`), as Linux completes a host controller's
 * transfers in its bottom half and not in the interrupt
 * (`usb_hcd_giveback_urb`, drivers/usb/core/hcd.c). The thread gives up the
 * big lock it starts with and takes it only for each pass's step. As a
 * kernel thread it takes the switch the tick asked for at the service point
 * after each pass (`sched_service_point`).
 *
 * From a pass's drain to the switch of its sleep interrupts stay off
 * (`usb_serve`), but for a farewell to a stick (`usb_farewell`); the wait
 * files the thread and switches with them off, and they go on again when it
 * returns.
 */
static void usb_thread_main(void)
{
    bkl_exit();
    arch_irq_enable();
    for (;;) {
        uint32_t flags, entry;

        (void)wq_wait_event_idle(&usb_wq, usb_work_waiting, NULL);
        arch_irq_enable();
        flags = spin_lock_irqsave(&usb_lock);
        entry = work_entry;
        usb_work = 0;
        spin_unlock_irqrestore(&usb_lock, flags);
        usb_serve(entry);
        usb_farewell();
        sched_service_point();
    }
}

void usb_thread_start(void)
{
    process_t *p;
    uintptr_t base;
    uint32_t flags;

    if (usb_thread || !usb_up) {
        return;
    }
    flags = kirq_save();
    base = kstack_alloc();
    p = base ? alloc_process() : NULL;
    if (!p) {
        if (base) {
            kstack_free(base + KERNEL_STACK_SIZE);
        }
        kirq_restore(flags);
        klog(KLOG_ERR, "usb", "thread: refused: no record or stack for it");
        return;
    }
    p->kernel_stack = base + KERNEL_STACK_SIZE;
    p->space_root = 0;
    p->page_dir = NULL;
    p->parent_pid = 0;
    p->sched_policy = SCHED_FIFO;
    p->rt_priority = USB_THREAD_PRIORITY;
    proc_set_comm(p, "kusbd");
    setup_process_stack(p, usb_thread_main);
    usb_thread = p;
    sched_make_ready(p);
    kirq_restore(flags);
    klog(KLOG_DEBUG, "usb", "thread: kusbd is pid %d", (int)p->pid);
}
#endif

/**
 * Which controller `rach2.hcfail=N` makes fail its bring-up, or -1.
 *
 * A controller that is present and will not start is the case the bring-up
 * loop exists for, and no QEMU machine has one. This makes the Nth controller
 * that would have come up fail instead, so what happens to the others can be
 * seen on a machine whose controllers all work.
 */
static int hcfail_at(void)
{
    char value[8];
    int n = 0;
    int i;

    if (!kcmdline_value("rach2.hcfail", value, (unsigned int)sizeof(value))) {
        return -1;
    }
    for (i = 0; value[i] >= '0' && value[i] <= '9'; i++) {
        n = n * 10 + (value[i] - '0');
    }
    return i > 0 && value[i] == '\0' ? n : -1;
}

#ifndef RACH2_HOSTTEST
/** Put byte `c` at offset `at` of `buf` when it is below `cap`; return the
 * offset after it, which counts a byte that did not fit. */
static uint32_t put_byte(char *buf, uint32_t cap, uint32_t at, char c)
{
    if (at < cap) {
        buf[at] = c;
    }
    return at + 1u;
}

/** Append `name`, a space, `value` in decimal and a newline to `buf` of
 * `cap` bytes at `at`, as far as they fit; return the new end, counting what
 * did not fit, since debugfs sizes the text by a call with no buffer. */
static uint32_t put_figure(char *buf, uint32_t cap, uint32_t at, const char *name, uint32_t value)
{
    char digits[12];
    int n = 0;

    while (*name) {
        at = put_byte(buf, cap, at, *name++);
    }
    at = put_byte(buf, cap, at, ' ');
    do {
        digits[n++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value != 0);
    while (n > 0) {
        at = put_byte(buf, cap, at, digits[--n]);
    }
    return put_byte(buf, cap, at, '\n');
}

/** debugfs's usb/pump: the interrupts handled and the pump's figures. */
static int32_t pump_show(void *data, char *buf, uint32_t cap)
{
    uint32_t flags = kirq_save();
    uint32_t at = 0;

    (void)data;
    at = put_figure(buf, cap, at, "interrupts", usb_messages);
    at = put_figure(buf, cap, at, "passes", pump_passes);
    at = put_figure(buf, cap, at, "hold_max_us", pump_hold_max);
    at = put_figure(buf, cap, at, "wait_max_us", pump_wait_max);
    at = put_figure(buf, cap, at, "delay_max_us", pump_delay_max);
    kirq_restore(flags);
    return (int32_t)at;
}

/** A write of anything to usb/pump sets the longest times back to zero, so
 * that a run reads its own. */
static int32_t pump_store(void *data, const char __user *buf, uint32_t len)
{
    uint32_t flags = kirq_save();

    (void)data;
    (void)buf;
    pump_hold_max = 0;
    pump_wait_max = 0;
    pump_delay_max = 0;
    kirq_restore(flags);
    return (int32_t)len;
}

static const struct debugfs_text_ops pump_ops = {pump_show, pump_store};
#endif

/**
 * Each controller is brought up on its own. One whose bring-up fails is given
 * back to its firmware, which keeps whatever it was doing with it, and is
 * taken out of the table, so nothing reads its ports; the ones after it move
 * up, so the walk steps back onto the one that took its place. The others
 * still come up: a machine whose second controller is broken keeps the
 * sockets on its first. `rach2.hcfail=N` counts controllers in the order they
 * are tried, since a controller left out changes the index of every one
 * after it.
 *
 * From the stack's start the timer drains the controllers and steps the
 * devices, and this only waits: for the ports to settle, then for what is
 * plugged in to be enumerated, so a machine that boots with a keyboard has one
 * before the first process runs. The controllers' own interrupts come last,
 * since an interrupt raised while the rings were being built would have found
 * a stack that was not ready for it; a controller whose interrupts cannot be
 * enabled stays on the timer. debugfs's usb/pump follows them.
 */
int usb_init(void)
{
    int up = 0;
    int n;
    int seen = 0;

    xhci_dma32 = kcmdline_has("rach2.dma32");
    if (xhci_discover() != 0) {
        klog(KLOG_INFO, "usb", "absent: %s", xhci_error(0));
        return -1;
    }
    for (n = 0; n < xhci_controllers(); n++) {
        struct xhci_ctrl *hc = xhci_controller(n);
        const struct xhci_caps *caps;
        int refuse = (seen++ == hcfail_at());

        if (refuse || xhci_read_caps(hc) != 0 || xhci_own(hc) != 0 || xhci_halt_reset(hc) != 0 ||
            xhci_scratchpads(hc) != 0 || xhci_start(hc) != 0) {
            if (refuse) {
                klog(KLOG_WARN, "usb", "refused: xhci%d: rach2.hcfail=%d", n, seen - 1);
            } else {
                klog(KLOG_WARN, "usb", "refused: xhci%d: %s", n, xhci_error(hc));
            }
            xhci_release(hc);
            xhci_forget(hc);
            n--;
            continue;
        }
        caps = xhci_capabilities(hc);
        klog(KLOG_INFO, "usb", "ready: xhci%d: version %x, %d ports, %d slots, %d-byte contexts", n,
             (int)caps->hciversion, (int)caps->max_ports, (int)caps->max_slots,
             (int)caps->context_size);
        up++;
    }
    if (up == 0) {
        return -1;
    }

    usb_core_reset();
    (void)usb_passed(&bus_clock);
    (void)usb_passed(&core_clock);
    usb_up = 1;

    usb_wait(USB_SETTLE_MS);
    report_ports();
    {
        uint32_t turn;

        for (turn = 0; turn < USB_ENUMERATE_MS && usb_core_busy() != 0; turn++) {
            k_udelay(1000);
        }
    }
    klog(KLOG_INFO, "usb", "devices: %d configured", usb_core_count());

    usb_interrupts_start();
#ifndef RACH2_HOSTTEST
    if (debugfs_create_text("usb/pump", 0644u, &pump_ops, NULL) != 0) {
        klog(KLOG_WARN, "usb", "debugfs: usb/pump not registered");
    }
#endif
    return 0;
}

/**
 * Take each controller's interrupts as messages, or on its line, or leave it
 * to the timer.
 *
 * Messages need the local APIC, which is off under `rach2.nomsi` and on a
 * processor without a usable one, a free vector, and an MSI capability the
 * controller can enable. Without them the controller raises its interrupts on
 * the PCI line the firmware routed for it, through the I/O APIC when one is in
 * use and the 8259 otherwise, as under `rach2.nomsi`; a stick moves data many
 * times faster that way than on the timer's pump alone, which finds each
 * completion at the next tick. A controller with no line is left to the timer.
 * `rach2.msidrop=N` silences the controllers after N interrupts, which is how a
 * machine that loses its interrupts is staged.
 *
 * Each controller gets a vector of its own. The handler is the one pump and
 * drains them all, so which vector a message arrived on does not matter, but
 * two controllers sharing a vector could not both be told to stop. A
 * controller whose messages will not enable gives its vector back, handler
 * and all, before it tries the line. On the line path the handler is
 * registered before the line is enabled, since a level line the firmware left
 * asserted would otherwise reach no handler. The latency record is set up
 * here too, on when `rach2.usblatency` is on the boot line.
 */
static void usb_interrupts_start(void)
{
    char value[16];
    int irq;
    int n;

    interrupt_source_count = xhci_controllers();
    for (n = 0; n < interrupt_source_count; n++) {
        interrupt_sources[n].msi_vector = -1;
        interrupt_sources[n].line_irq = -1;
    }
    usb_stamp_init(kcmdline_has("rach2.usblatency"));
    if (kcmdline_value("rach2.msidrop", value, (unsigned int)sizeof(value))) {
        uint32_t after = 0;
        int i;

        for (i = 0; i < 6 && value[i] >= '0' && value[i] <= '9'; i++) {
            after = after * 10u + (uint32_t)(value[i] - '0');
        }
        msi_drop_after = after;
    }
    for (n = 0; n < xhci_controllers(); n++) {
        struct xhci_ctrl *hc = xhci_controller(n);
        int vector;

        if (isr_msi_ready() && (vector = isr_alloc_vector()) >= 0) {
            register_isr_handler((uint8_t)vector, usb_msi_handler, "xhci");
            isr_register_flags((uint8_t)vector, usb_msi_handler, ISR_UNLOCKED);
            if (xhci_interrupts_enable(hc, (uint8_t)vector) == 0) {
                interrupts_started = 1;
                interrupt_sources[n].msi_vector = vector;
                klog(KLOG_INFO, "usb", "interrupts: xhci%d: messages on vector %d", n, vector);
                continue;
            }
            isr_free_vector(vector);
        }
        irq = xhci_line_irq(hc);
        if (irq > 0) {
            register_isr_handler((uint8_t)IRQ_VECTOR(irq), usb_msi_handler, "xhci");
            isr_register_flags((uint8_t)IRQ_VECTOR(irq), usb_msi_handler, ISR_UNLOCKED);
            if (xhci_interrupts_enable_line(hc) == irq) {
                interrupts_started = 1;
                interrupt_sources[n].line_irq = irq;
                klog(KLOG_INFO, "usb", "interrupts: xhci%d: the line, irq %d on vector %d", n, irq,
                     IRQ_VECTOR(irq));
                continue;
            }
        }
        klog(KLOG_INFO, "usb", "interrupts: xhci%d: the timer pumps this controller", n);
    }
}

void usb_poll(void)
{
#ifndef RACH2_HOSTTEST
    int resting;
#endif

    if (!usb_up) {
        return;
    }
#ifndef RACH2_HOSTTEST
    resting = usb_resting();
#endif
    pump_saw_pending = 0;
    if (usb_pump() > 0 && interrupts_started && !pump_saw_pending) {
        usb_fallback++;
#ifndef RACH2_HOSTTEST
        if (resting) {
            usb_missed = 1;
        }
#endif
    }
}

uint32_t usb_fallback_count(void)
{
    return usb_fallback;
}

void usb_stop(void)
{
    int n;

    usb_up = 0;
    for (n = 0; n < xhci_controllers(); n++) {
        xhci_interrupts_disable(xhci_controller(n));
        xhci_stop(xhci_controller(n));
    }
}

/**
 * The ticks until the pump's next pass: a poll a millisecond away while
 * something moves in the stack or waits for the pump, and IDLE_LOOK_TICKS
 * once interrupts announce all that can happen (`usb_announced`), when each
 * pass is a look for an event whose interrupt was lost. An event found so
 * brings the poll back until the next interrupt.
 */
uint32_t usb_idle_ticks(void)
{
    if (!usb_up) {
        return TICK_HZ;
    }
#ifndef RACH2_HOSTTEST
    if (usb_announced()) {
        return IDLE_LOOK_TICKS;
    }
#endif
    return 1;
}
