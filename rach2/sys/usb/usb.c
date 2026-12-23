/*
 * usb.c: the USB stack's entry points: the inventory of USB controllers, the
 * bring-up of every xHCI, the thread that drains them and steps the devices,
 * which their interrupts wake and the timer looks after, and the stop.
 *
 * The inventory reads PCI configuration space alone, before any driver runs,
 * and writes nothing, so it cannot disturb a controller the firmware is still
 * driving: on a machine booted through the compatibility support module,
 * system management mode may be emulating a PS/2 keyboard from a USB one at
 * that time. On an Intel chipset with a companion EHCI the firmware decides
 * which of the two controllers owns each USB 2 pin, and the inventory logs
 * that routing as the firmware left it.
 */

#include "usb.h"

#include "../cmdline.h"
#include "../idle_timer.h"
#include "../input.h"
#include "../irq.h"
#include "../klog.h"
#include "../lib/kirq.h"
#include "../lib/spinlock.h"
#include "../pci.h"
#include "../proc/mutex.h"
#include "../proc/sched.h"
#include "../proc/wait_queue.h"
#include "../timer.h"
#include "../rtc.h"
#include "../udelay.h"
#include "../block/usbdisk.h"
#include "../proc/smp.h"
#include "core.h"
#include "hcd.h"
#include "msc.h"
#include "xhci.h"
#ifndef RACH2_HOSTTEST
#include "../arch/arch.h"
#include "../fs/debugfs.h"
#include "../proc/process.h"
#include "../proc/suspend.h"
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
 * Each millisecond of the wait steps every device once, and a device takes a
 * dozen steps and 50 ms of reset recovery, one device at a time, so this is
 * enough for several devices; the wait ends as soon as none is left, and the
 * USB thread finishes a device still being enumerated after it, and a hub's
 * scan or a stick's units still coming up. */
#define USB_ENUMERATE_MS 1000u

/*
 * Whether the stack is up. The timer calls `usb_poll` from the first tick of
 * the boot, and there is nothing to look at until a controller has been found
 * and started.
 */
static volatile int usb_up;

static void usb_interrupts_start(void);

/* Each controller's interrupt source: its message vector or its line's IRQ,
 * -1 for the one it does not use, and both -1 when it is polled. */
static struct {
    int msi_vector;
    int line_irq;
} interrupt_sources[XHCI_MAX_CONTROLLERS];
static int interrupt_source_count;

/* Interrupts handled, passes that took events with no interrupt pending, and
 * the interrupt count at which `rach2.msidrop` silences the controllers, 0
 * when it is not set. */
static uint32_t usb_messages;
static uint32_t usb_fallback;
static uint32_t msi_drop_after;

/* What is asked of the next pass (`usb_ask`): `usb_work`, that there be one;
 * `work_interrupt`, that an interrupt asked; and the handler's entry for the
 * oldest interrupt that waits, in microseconds of `timer_now_us`
 * (`work_entry`). `usb_lock` keeps them and `usb_messages`, and nothing is
 * taken inside it. */
static struct spinlock usb_lock = SPINLOCK_INIT_NAMED("usb");
static volatile int usb_work;
static int work_interrupt;
static uint32_t work_entry;

/* Held for a pass over the stack (`usb_pass`), by the USB thread or by the
 * context that serves the stack where no thread runs. */
static struct mutex usb_pass_mutex = {0,
                                      -1,
                                      0,
                                      {0}
#ifdef RACH2_LOCKDEP
                                      ,
                                      LOCKDEP_MAP_STATIC("usb_pass")
#endif
};

/* Where the USB thread sleeps. */
static wait_queue_t usb_wq;

/* The monotonic milliseconds up to which the controllers' clocks and the
 * core's have been advanced (`usb_passed`). `usb_lock` keeps them. */
static uint32_t bus_clock;
static uint32_t core_clock;

/* The most a clock is advanced at once, in milliseconds: what lies between
 * two looks of the timer at rest. More has passed only where nobody served
 * the stack, as between `usb_init` and the USB thread's start, and that time
 * is not charged to a device whose answer was waiting on the ring. */
#define USB_PASSED_MAX_MS 100u

/* Set after any interrupt source is enabled, including one later silenced. */
static int interrupts_started;

/* The passes' figures for debugfs's usb/pump, in microseconds of
 * `timer_now_us`, the longest times of which a write there sets back to zero:
 * the passes; the longest step of the devices; the longest hold of the big
 * lock by one of a pass's calls that take it (`usb_call_begin`) and the
 * longest wait for it before one; the longest from an interrupt handler's
 * entry to the end of the pass that served it; and when the call under way
 * got the lock. They change under `usb_pass_mutex`. */
static uint32_t pump_passes;
static uint32_t pump_step_max;
static uint32_t pump_hold_max;
static uint32_t pump_wait_max;
static uint32_t pump_delay_max;
static uint32_t pump_call_at;

/** Let time pass at boot, serving the stack each millisecond, since no
 * thread does so before init's first exec. */
static void usb_wait(uint32_t milliseconds)
{
    uint32_t ms;

    for (ms = 0; ms < milliseconds; ms++) {
        k_udelay(1000);
        usb_serve_idle();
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

/* Whether kusbd serves the stack: set once init's first exec has started it
 * (`usb_thread_start`) and cleared when it is parked for the shutdown
 * (`usb_thread_park`), under `usb_pass_mutex`. */
static volatile int usb_threaded;

/* How long nothing has moved in the stack (`usb_activity`) once it is at
 * rest, in microseconds: a second, longer than any wait of the core or of a
 * class driver that ends by its clock alone, such as a port's debounce, a
 * reset's recovery or the time a hub's power takes. */
#define USB_REST_US 1000000u

/* What had moved by the last pass (`usb_activity`), when that last changed,
 * by `timer_now_us`, and whether it has stood for USB_REST_US. They change
 * under `usb_pass_mutex`. */
static uint32_t rest_activity;
static uint32_t rest_since;
static int rest_reached;

/* Whether an interrupt or a request announces all that can happen next in
 * the stack, by the last pass (`usb_announced`), and the LEDs that pass
 * showed on the keyboards. While `usb_quiet` is set the thread sleeps with no
 * deadline and the timer looks (`usb_poll`); it is cleared as a pass
 * begins. */
static volatile int usb_quiet;
static volatile uint32_t rest_leds;

/* Set when a pass found events at rest that no interrupt had announced, and
 * cleared by the next interrupt. */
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

/** Note at the end of a pass what has moved. */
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

/**
 * Whether an interrupt or a request (`usb_kick`) announces all that can
 * happen next in the stack, at the end of a pass: the stack is at rest, no
 * device or stick has work under way, every controller's interrupts are on
 * and wake the USB thread, and the last event was announced.
 */
static int usb_announced(void)
{
    int n;

    if (!usb_threaded || usb_missed || !rest_reached || usb_core_waiting() || msc_waiting()) {
        return 0;
    }
    for (n = 0; n < xhci_controllers(); n++) {
        if (!xhci_interrupts_on(xhci_controller(n))) {
            return 0;
        }
    }
    return 1;
}

/**
 * The milliseconds since `*clock`, one of `bus_clock` and `core_clock`, which
 * moves on to now, and at most USB_PASSED_MAX_MS. The timer's look and the
 * passes both advance the controllers' clocks, each by the time since the
 * other's last, so that a deadline a pass sets after a rest starts from the
 * present. A caller whose reading another processor's has overtaken gets 0.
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
    return passed > USB_PASSED_MAX_MS ? USB_PASSED_MAX_MS : passed;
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
 * Ask for a pass over the stack and wake the USB thread for it, from any
 * context: with `interrupt` set, for the controllers' interrupt, whose
 * handler was entered at `now` in microseconds of `timer_now_us`.
 */
static void usb_ask(int interrupt, uint32_t now)
{
    uint32_t flags = spin_lock_irqsave(&usb_lock);

    if (interrupt) {
        usb_messages++;
        if (!work_interrupt) {
            work_interrupt = 1;
            work_entry = now;
        }
    }
    usb_work = 1;
    spin_unlock_irqrestore(&usb_lock, flags);
    if (usb_threaded) {
        wq_wake_all(&usb_wq);
    }
}

void usb_kick(void)
{
    if (usb_up) {
        usb_ask(0, 0);
    }
}

/**
 * The controllers' interrupt, as a message or on its line, which runs
 * without the big lock (ISR_UNLOCKED): acknowledge each controller's, which
 * leaves its drain to the next pass (`xhci_interrupt_note`), and ask for
 * that pass.
 *
 * The acknowledgements come before the pass is asked for, so that the pass
 * also finds each acknowledgement it is for; a pass already under way is
 * followed by another. Nothing of the stack is served here, as Linux's
 * handler leaves the transfers it completes to its bottom half and the hubs
 * to a work queue (`usb_hcd_giveback_urb`, drivers/usb/core/hcd.c;
 * `kick_hub_wq`, hub.c).
 *
 * With `rach2.msidrop=N` the Nth interrupt silences every controller, and
 * the thread's own polls and the timer's looks are all that is left: it is
 * how they are seen to work on a machine whose interrupts stop.
 *
 * The router ends a message at the local APIC, and a line through the 8259
 * at the 8259, before this runs, and a line the I/O APIC routes at the
 * local APIC after this returns.
 */
static void usb_msi_handler(isr_params_t *params)
{
    uint32_t now = timer_now_us();
    int n;

    (void)params;
    usb_missed = 0;
    for (n = 0; n < xhci_controllers(); n++) {
        (void)xhci_interrupt_note(xhci_controller(n));
    }
    usb_ask(1, now);
    if (msi_drop_after != 0 && usb_messages >= msi_drop_after) {
        for (n = 0; n < xhci_controllers(); n++) {
            xhci_interrupts_disable(xhci_controller(n));
        }
        klog(KLOG_WARN, "usb", "msidrop: %d messages taken; the controllers were silenced",
             (int)usb_messages);
    }
}

/** Raise `*longest` to `us`, when that is longer. */
static void pump_longest(uint32_t *longest, uint32_t us)
{
    if (us > *longest) {
        *longest = us;
    }
}

void usb_call_begin(void)
{
    uint32_t asked = timer_now_us();

    bkl_enter();
    pump_call_at = timer_now_us();
    pump_longest(&pump_wait_max, pump_call_at - asked);
}

void usb_call_end(void)
{
    pump_longest(&pump_hold_max, timer_now_us() - pump_call_at);
    bkl_exit();
}

/**
 * One pass over the stack: take what was asked for since the last (`usb_ask`),
 * advance every controller's clock and drain its event ring, and step the
 * devices, which hands the completions the drains queued to the core and its
 * class drivers. The caller holds `usb_pass_mutex`, holds no other lock and
 * has interrupts on, and they stay on: a spinlock's hold, or a report on its
 * way into the input layer, alone turns them off.
 *
 * A pass takes the big lock only for a call into the input layer or a class
 * driver of `usb_class_drivers` (`usb_call_begin`), so a stick or a hub is
 * served however long another processor holds it.
 *
 * A pass that took events no interrupt was raised for counts as a fallback:
 * none asked for the pass, no acknowledgement waited for its drains, and none
 * was pending at the interrupt controller (`interrupt_pending`), and not at
 * the xHCI, whose own pending bit is set whether or not an interrupt was
 * raised. That is read after the drain, because the controller answers a
 * doorbell inside the write that rings it, so an event and its message can
 * appear in the middle of a pass, and again after the step: the event and
 * its message are two transactions, and the message may still be on its way
 * when the event is in memory. An interrupt taken meanwhile has asked for
 * the next pass. Without these a race would count as a lost interrupt.
 */
static void usb_pass(void)
{
    uint32_t flags, entry, drained, end, passed;
    int interrupt, announced;
    int taken = 0;
    int n;

    flags = spin_lock_irqsave(&usb_lock);
    interrupt = work_interrupt;
    entry = work_entry;
    work_interrupt = 0;
    usb_quiet = 0;
    usb_work = 0;
    spin_unlock_irqrestore(&usb_lock, flags);

    announced = interrupt;
    passed = usb_passed(&bus_clock);
    for (n = 0; n < xhci_controllers(); n++) {
        struct xhci_ctrl *hc = xhci_controller(n);
        int took, noted = 0;

        xhci_advance(hc, passed);
        took = xhci_drain(hc, &noted);
        if (took > 0) {
            taken += took;
        }
        announced |= noted;
    }
    if (taken > 0 && !announced) {
        announced = work_interrupt || interrupt_pending();
    }
    drained = timer_now_us();
    usb_stamp_pump(interrupt ? entry : 0, taken > 0 ? drained : 0, interrupt, taken > 0);
    usb_core_step(usb_passed(&core_clock));
    if (taken > 0 && !announced && interrupts_started && !work_interrupt && !interrupt_pending()) {
        usb_fallback++;
        if (rest_reached) {
            usb_missed = 1;
        }
    }
    rest_note();
    rest_leds = rest_activity & 7u;
    usb_quiet = usb_announced();
    end = timer_now_us();
    pump_passes++;
    pump_longest(&pump_step_max, end - drained);
    if (interrupt) {
        pump_longest(&pump_delay_max, end - entry);
    }
}

int usb_busy(void)
{
    int busy;

    mutex_lock(&usb_pass_mutex);
    busy = usb_core_busy();
    mutex_unlock(&usb_pass_mutex);
    return busy;
}

void usb_serve_idle(void)
{
    if (!usb_up || (usb_threaded && sched_is_enabled()) || !mutex_trylock(&usb_pass_mutex)) {
        return;
    }
    usb_pass();
    mutex_unlock(&usb_pass_mutex);
}

#ifndef RACH2_HOSTTEST
/* The USB thread, kusbd; NULL until init's first exec starts it. */
static process_t *usb_thread;

/* The thread's priority under SCHED_FIFO: that of Linux's interrupt
 * threads (`sched_set_fifo`, kernel/sched/syscalls.c). */
#define USB_THREAD_PRIORITY 50

/* The time between two passes nothing asks for, while the stack is not
 * quiet, in nanoseconds: the millisecond in which the core's and the class
 * drivers' waits are counted. */
#define USB_POLL_NS 1000000

/** The condition the thread sleeps on: a pass was asked for, or the time in
 * `*arg` for one nothing asks for has come, 0 for none; and with such a time
 * set, that the thread was parked, so that it sleeps again without one. */
static int usb_pass_due(void *arg)
{
    int64_t at = *(const int64_t *)arg;

    if (at != 0 && (!usb_threaded || rtc_monotonic_ns() >= at)) {
        return 1;
    }
    return usb_threaded && usb_work;
}

/**
 * The USB thread, kusbd: a pass (`usb_pass`) whenever an interrupt, a request
 * or the timer's look asks for one, and one a millisecond after the last
 * while the stack is not quiet, since a wait of its clocks may end with no
 * interrupt. As Linux's `hub_event` runs on a work queue, it registers the
 * devices that come and takes leave of those that go, which no interrupt and
 * no program's call does. The thread gives up the big lock it starts with and
 * takes it only for the calls that need it (`usb_call_begin`). As a kernel
 * thread it takes the switch the tick asked for at the service point after
 * each pass (`sched_service_point`).
 *
 * The tick beside the time to wake at is the wait's own rule: a sleeper with
 * no tick is on no timer list (`proc_wait_set`).
 */
static void usb_thread_main(void)
{
    int64_t at = 0;

    bkl_exit();
    arch_irq_enable();
    for (;;) {
        (void)proc_wait_set(at ? tick_count() + 2u : 0, at, 0, 0);
        (void)wq_wait_event_idle(&usb_wq, usb_pass_due, &at);
        (void)proc_wait_set(0, 0, 0, 0);
        mutex_lock(&usb_pass_mutex);
        if (usb_threaded) {
            usb_pass();
        }
        at = usb_threaded && !usb_quiet ? rtc_monotonic_ns() + USB_POLL_NS : 0;
        mutex_unlock(&usb_pass_mutex);
        sched_service_point();
    }
}

/** Make the thread's record and stack and set it going; -1 when there is no
 * memory for them. */
static int usb_thread_make(void)
{
    process_t *p;
    uintptr_t base;
    uint32_t flags = kirq_save();

    base = kstack_alloc();
    p = base ? alloc_process() : NULL;
    if (!p) {
        if (base) {
            kstack_free(base + KERNEL_STACK_SIZE);
        }
        kirq_restore(flags);
        return -1;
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
    suspend_keep(p);
    sched_make_ready(p);
    kirq_restore(flags);
    klog(KLOG_DEBUG, "usb", "thread: kusbd is pid %d", (int)p->pid);
    return 0;
}

void usb_thread_start(void)
{
    if (!usb_up || usb_thread) {
        return;
    }
    usbdisk_thread_start();
    if (usb_thread_make() != 0) {
        klog(KLOG_ERR, "usb", "thread: refused: no record or stack for it");
        return;
    }
    usb_threaded = 1;
    usb_kick();
}

void usb_thread_park(void)
{
    if (usb_threaded) {
        mutex_lock(&usb_pass_mutex);
        usb_threaded = 0;
        mutex_unlock(&usb_pass_mutex);
    }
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
    uint32_t at = 0;

    (void)data;
    at = put_figure(buf, cap, at, "interrupts", usb_messages);
    at = put_figure(buf, cap, at, "passes", pump_passes);
    at = put_figure(buf, cap, at, "step_max_us", pump_step_max);
    at = put_figure(buf, cap, at, "hold_max_us", pump_hold_max);
    at = put_figure(buf, cap, at, "wait_max_us", pump_wait_max);
    at = put_figure(buf, cap, at, "delay_max_us", pump_delay_max);
    return (int32_t)at;
}

/** A write of anything to usb/pump sets the longest times back to zero, so
 * that a run reads its own. */
static int32_t pump_store(void *data, const char __user *buf, uint32_t len)
{
    (void)data;
    (void)buf;
    mutex_lock(&usb_pass_mutex);
    pump_step_max = 0;
    pump_hold_max = 0;
    pump_wait_max = 0;
    pump_delay_max = 0;
    mutex_unlock(&usb_pass_mutex);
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
 * From the stack's start this serves the controllers and steps the devices
 * itself, each millisecond, while it waits: for the ports to settle, then for
 * what is plugged in to be enumerated, so a machine that boots with a keyboard
 * has one before the first process runs, and for the tables of the sticks
 * among it, which are disks from then on (`usbdisk_service`). The
 * controllers' own interrupts come last,
 * since an interrupt raised while the rings were being built would have found
 * a stack that was not ready for it; a controller whose interrupts cannot be
 * enabled is polled. debugfs's usb/pump follows them.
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
            usb_wait(1);
        }
    }
    klog(KLOG_INFO, "usb", "devices: %d configured", usb_core_count());
    (void)usbdisk_service();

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
 * to be polled.
 *
 * Messages need the local APIC, which is off under `rach2.nomsi` and on a
 * processor without a usable one, a free vector, and an MSI capability the
 * controller can enable. Without them the controller raises its interrupts on
 * the PCI line the firmware routed for it, through the I/O APIC when one is in
 * use and the 8259 otherwise, as under `rach2.nomsi`; a stick moves data many
 * times faster that way than by polling, which finds each completion a
 * millisecond late. A controller with no line is polled.
 * `rach2.msidrop=N` silences the controllers after N interrupts, which is how a
 * machine that loses its interrupts is staged.
 *
 * Each controller gets a vector of its own. The handler acknowledges them all
 * and a pass drains them all, so which vector a message arrived on does not
 * matter, but two controllers sharing a vector could not both be told to stop.
 * A controller whose messages will not enable gives its vector back, handler
 * and all, before it tries the line. On the line path the handler is
 * registered before the line is enabled, since a level line the firmware left
 * asserted would otherwise reach no handler. The latency record is set up here
 * too, on when `rach2.usblatency` is on the boot line.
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
        klog(KLOG_INFO, "usb", "interrupts: xhci%d: none; the controller is polled", n);
    }
}

/* The number of the last tenth of a second, IDLE_LOOK_TICKS of the tick count,
 * in which the timer looked at the controllers. `usb_poll` alone writes it. */
static volatile uint32_t look_turn;

/**
 * While the stack rests, a look at each controller, which reads its event
 * ring in memory and four times a second its root ports (`xhci_look`), finds
 * what a lost interrupt left; anything else is the thread's, which polls for
 * itself while something moves. The looks fall on the tick counts that
 * IDLE_LOOK_TICKS divides, as `bkl_timer_look`'s do, so that an idle processor
 * wakes once for the looks at all its devices.
 */
void usb_poll(void)
{
    uint32_t now = (uint32_t)tick_count(), passed;
    int found = 0, n;

    if (!usb_up || !usb_threaded || usb_work || !usb_quiet) {
        return;
    }
    if ((input_leds() & 7u) != rest_leds) {
        usb_ask(0, 0);
        return;
    }
    if (now / IDLE_LOOK_TICKS == look_turn) {
        return;
    }
    look_turn = now / IDLE_LOOK_TICKS;
    passed = usb_passed(&bus_clock);
    for (n = 0; n < xhci_controllers(); n++) {
        found |= xhci_look(xhci_controller(n), passed);
    }
    if (found) {
        usb_ask(0, 0);
    }
}

uint32_t usb_fallback_count(void)
{
    return usb_fallback;
}

/** A pass under way on another processor ends first; it is waited for with
 * the scheduler off, so by looks, a tenth of a second at most. */
void usb_stop(void)
{
    int n, held = 0;

    usb_up = 0;
    for (n = 0; n < 100 && !(held = mutex_trylock(&usb_pass_mutex)); n++) {
        k_udelay(1000);
    }
    for (n = 0; n < xhci_controllers(); n++) {
        xhci_interrupts_disable(xhci_controller(n));
        xhci_stop(xhci_controller(n));
    }
    if (held) {
        mutex_unlock(&usb_pass_mutex);
    }
}

/**
 * The ticks until the timer's next look, and one where no thread runs, so that
 * the kernel's shell wakes to serve the stack. The time counts from the last
 * look and not from this question, which each idle entry asks: a processor that
 * wakes more often than it looks would otherwise put the look off for ever.
 * While the thread polls or has work, which it does without the timer, the
 * answer is IDLE_LOOK_TICKS. A keyboard's LEDs that differ from those shown,
 * which no interrupt announces, ask for a look at once.
 */
uint32_t usb_idle_ticks(void)
{
    uint32_t now = (uint32_t)tick_count();

    if (!usb_up) {
        return TICK_HZ;
    }
    if (!usb_threaded || !sched_is_enabled()) {
        return 1;
    }
    if (!usb_quiet || usb_work) {
        return IDLE_LOOK_TICKS;
    }
    if ((input_leds() & 7u) != rest_leds || now / IDLE_LOOK_TICKS != look_turn) {
        return 1;
    }
    return IDLE_LOOK_TICKS - now % IDLE_LOOK_TICKS;
}
