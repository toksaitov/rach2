/*
 * usb.h: the USB stack's entry points for the rest of the kernel: the
 * controller inventory, bring-up, the USB thread, the timer's look, the
 * stop, and the keystroke latency record.
 */

#ifndef _USB_H_
#define _USB_H_

#include "../lib/kint.h"

/**
 * Log the USB host controllers on the PCI bus.
 *
 * Reads configuration space only: no register aperture is mapped and no
 * controller is touched, so this is safe to call before any driver exists and
 * on a machine whose firmware still owns the hardware. One line per
 * controller function, and for an Intel xHCI the port-routing registers as
 * well, because on that chipset the USB 2 pins may be routed to the companion
 * EHCI, and a controller that sees no port looks the same as a machine with
 * nothing plugged in. Called at boot, before `usb_init`.
 */
void usb_report_controllers(void);

/**
 * Bring up the USB stack.
 *
 * Finds every xHCI and, for each, takes it from the firmware, resets it,
 * gives it its rings and starts it; one whose bring-up fails is given back and
 * left out. Then lets the ports settle, logs what is on them, waits up to
 * 400 ms for what is plugged in to be enumerated, and turns the controllers'
 * interrupts on. Returns 0 when a controller came up, and -1 otherwise. A
 * machine with no xHCI, or one whose firmware keeps it, is not an error: the
 * log says what happened and the kernel goes on without USB.
 *
 * Called once at boot, with interrupts on, and serves the stack itself while
 * it waits. It is the only part of the stack that waits.
 */
int usb_init(void);

/**
 * Start the USB thread, kusbd, which alone serves the stack from then on: the
 * controllers' interrupts wake it to drain their event rings and to step the
 * devices, with interrupts on and without the big lock. It also starts
 * `usb-storage`, which makes disks of the sticks (usbdisk.h). Called once init
 * has its pid, as the other kernel threads are, under the big lock; does
 * nothing when no controller came up or the threads run.
 */
void usb_thread_start(void);

/**
 * Have the USB thread make no more passes, and wait for the end of one under
 * way. Called at shutdown, before the scheduler goes off for good, so that no
 * pass is left half made when the controllers are stopped (`usb_stop`); no
 * stick answers afterwards.
 */
void usb_thread_park(void);

/**
 * Ask the USB thread for a pass, for work an interrupt does not announce: a
 * request handed to a stick or a class driver's request. From any context,
 * with or without the big lock.
 */
void usb_kick(void);

/**
 * How many devices the stack has not finished with, as `usb_core_busy` counts
 * them, between two passes, so that one that moves a device from a count to
 * the next is seen whole or not at all. For `/proc/usb`, in process context:
 * sleeps for a pass under way.
 */
int usb_busy(void);

/**
 * Serve the stack once, where no thread does: before init's first exec, and
 * in the kernel's own shell, where the scheduler is off. For a context that
 * waits for the stack, at each turn of its wait, with interrupts on. Does
 * nothing while the USB thread runs or another context is serving.
 */
void usb_serve_idle(void);

/**
 * Look, while the stack rests, for what a lost interrupt left, and wake the
 * USB thread when there is something. Nothing is drained and no device is
 * stepped.
 *
 * Called from each tick of the boot processor and from its services' timer,
 * with interrupts off and without the big lock, and looks at the controllers
 * once in IDLE_LOOK_TICKS; does nothing before `usb_init` has brought a
 * controller up, after `usb_stop`, or while the thread polls or has work.
 */
void usb_poll(void);

/**
 * Begin and end a call of a pass's that needs the big lock: into a class driver
 * of `usb_class_drivers`, which keeps its state under it, or to add an input
 * device or take one away. The call holds it, and the rest of a pass, a
 * keyboard's report among it, does without it. A pass makes such calls
 * one after another, none inside another, with no spinlock held and
 * interrupts on. usb/pump gives the longest hold, and the longest wait
 * before one.
 */
void usb_call_begin(void);
void usb_call_end(void);

/** Turn off every controller's interrupts and stop it, before the machine
 * halts or restarts; nothing serves the stack afterwards. */
void usb_stop(void);

/**
 * The number of passes that took events with no USB interrupt pending.
 *
 * Counting starts when any USB interrupt source is enabled. A message
 * still in transit can increase this count. `/proc/interrupts` reports it.
 */
uint32_t usb_fallback_count(void);

/**
 * Note that a keystroke from this stack reached the input layer.
 *
 * Called by the HID driver after each code it hands on, inside a pass. It
 * is the third of the four stamps the latency record prints; the fourth is
 * taken where a reader takes the byte. Only the latest keystroke is kept, and
 * one from a pass that took no events clears it, until the reader it woke is
 * dispatched; from then to the read, a later code changes nothing.
 */
void usb_stamp_wake(void);

/**
 * A reader took a byte: log the latest keystroke's times, once.
 *
 * Called by the terminal's read, which is where a reader first has the byte,
 * in process context; it turns interrupts off itself. A read while no
 * keystroke from this stack is pending, or while the record is off, logs
 * nothing.
 */
void usb_stamp_read(void);

/** Turn the latency record on or off and drop any reader or keystroke it
 * held, at USB bring-up. */
void usb_stamp_init(int enabled);

/** Record a pass before it delivers input: `entry` is when the interrupt
 * handler was last entered and `event` when the drain ended, both in
 * microseconds of `timer_now_us`; `msi` is whether the controller's interrupt
 * asked for the pass, and `took` whether the drain took events. */
void usb_stamp_pump(uint32_t entry, uint32_t event, int msi, int took);

/** Record `pid` as the console reader about to wait for input; the next
 * keystroke is followed to that reader's dispatch. */
void usb_stamp_wait(uint32_t pid);

/** The scheduler has selected `pid`, under its lock: when it is the reader a
 * keystroke is followed to, the record's counts stop. */
void usb_stamp_dispatch(uint32_t pid);

/** Count `bytes` that `getrandom` produced while a keystroke's reader waited
 * to be selected, the work that ran ahead of it. Process context. */
void usb_stamp_work(uint32_t bytes);

/** Whether `rach2.usblatency` is on, which is when the record is printed. */
int usb_stamp_recording(void);

/**
 * The name of a USB controller's register interface, from its PCI interface
 * byte: `uhci`, `ohci`, `ehci`, `xhci`, or `other` for a byte this kernel does
 * not know.
 */
const char *usb_interface_name(uint8_t prog_if);

#endif
