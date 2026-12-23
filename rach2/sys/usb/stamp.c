/*
 * stamp.c: the keystroke latency record: for the latest keystroke, when its
 * event was drained, when it reached the input layer and when a reader took
 * it, logged once under `rach2.usblatency`.
 */

#include "usb.h"

#include "../klog.h"
#include "../lib/spinlock.h"
#include "../timer.h"

/* Keeps what follows for a pass, a reader and the scheduler, each on a
 * processor of its own. The scheduler takes it under its own lock, and
 * nothing is taken inside it. */
static struct spinlock stamp_lock = SPINLOCK_INIT_NAMED("usb_stamp");

/* Whether the record is on, which only the bring-up changes; while it is off
 * nothing else here is written. The last pump's handler entry and drain, in
 * microseconds, whether an interrupt ran it and whether it took events; the
 * console reader about to wait and whether one is; and whether a keystroke
 * waits for its read. */
static int recording;
static int pump_took;
static uint32_t pump_entry, pump_event;
static int pump_msi;
static uint32_t reader;
static int waiting;
static int pending;

/* One keystroke: its pump's handler entry and drain and its wake, in
 * microseconds of `timer_now_us`; the pumps and the `getrandom` bytes between
 * the wake and the reader's dispatch; whether an interrupt ran the pump;
 * whether a waiting console reader was armed for it; and whether that reader
 * has been dispatched. */
struct usb_stamp {
    uint32_t entry, event, wake;
    uint32_t pumps, work;
    int msi, tracked, dispatched;
};

static struct usb_stamp stamp;

void usb_stamp_init(int enabled)
{
    recording = enabled;
    waiting = pending = pump_took = 0;
}

/** A pump between a tracked keystroke's wake and its reader's dispatch is
 * counted, up to the counter's limit. */
void usb_stamp_pump(uint32_t entry, uint32_t event, int msi, int took)
{
    uint32_t flags;

    if (!recording) {
        return;
    }
    flags = spin_lock_irqsave(&stamp_lock);
    if (pending && stamp.tracked && !stamp.dispatched && stamp.pumps != 0xffffffffu) {
        stamp.pumps++;
    }
    pump_entry = entry;
    pump_event = event;
    pump_msi = msi;
    pump_took = took;
    spin_unlock_irqrestore(&stamp_lock, flags);
}

/** Arming a reader drops any keystroke not yet read. */
void usb_stamp_wait(uint32_t pid)
{
    uint32_t flags = spin_lock_irqsave(&stamp_lock);

    reader = pid;
    waiting = 1;
    pending = 0;
    spin_unlock_irqrestore(&stamp_lock, flags);
}

/** Every switch of the scheduler's comes here, so one that no keystroke
 * concerns takes no lock. */
void usb_stamp_dispatch(uint32_t pid)
{
    uint32_t flags;

    if (!recording || !pending || reader != pid) {
        return;
    }
    flags = spin_lock_irqsave(&stamp_lock);
    if (pending && stamp.tracked && reader == pid) {
        stamp.dispatched = 1;
        waiting = 0;
    }
    spin_unlock_irqrestore(&stamp_lock, flags);
}

/** The count stops at its limit rather than wrapping. */
void usb_stamp_work(uint32_t bytes)
{
    uint32_t flags;

    if (!recording) {
        return;
    }
    flags = spin_lock_irqsave(&stamp_lock);
    if (pending && stamp.tracked && !stamp.dispatched) {
        if (bytes > 0xffffffffu - stamp.work) {
            stamp.work = 0xffffffffu;
        } else {
            stamp.work += bytes;
        }
    }
    spin_unlock_irqrestore(&stamp_lock, flags);
}

/** A code that follows a keystroke whose reader has been dispatched, such as
 * the key's release, is type-ahead and leaves that keystroke's record as it
 * is until the read. */
void usb_stamp_wake(void)
{
    uint32_t now, flags;

    if (!recording) {
        return;
    }
    now = timer_now_us();
    flags = spin_lock_irqsave(&stamp_lock);
    if (!pending || !stamp.dispatched) {
        pending = pump_took;
        if (pump_took) {
            stamp.entry = pump_entry;
            stamp.event = pump_event;
            stamp.wake = now;
            stamp.msi = pump_msi;
            stamp.tracked = waiting;
            stamp.dispatched = 0;
            stamp.pumps = stamp.work = 0;
        }
    }
    spin_unlock_irqrestore(&stamp_lock, flags);
}

/**
 * The controller gives no time of its own, so the times are measured from
 * the drain that took the event: the handler's entry, which came before it,
 * is negative, and a slow read is reported however long it took. The counts
 * stop at the reader's dispatch, before interrupts can delay its return
 * through the terminal. One console reader and one keystroke are followed;
 * type-ahead and concurrent readers are not recorded byte by byte.
 */
void usb_stamp_read(void)
{
    uint32_t read_us, flags;
    struct usb_stamp result;
    int had;

    if (!recording) {
        return;
    }
    read_us = timer_now_us();
    flags = spin_lock_irqsave(&stamp_lock);
    had = pending;
    result = stamp;
    pending = 0;
    if (had) {
        waiting = 0;
    }
    spin_unlock_irqrestore(&stamp_lock, flags);
    if (!had) {
        return;
    }
    klog(KLOG_INFO, "usb",
         "latency: msi %d, entry %d, wake %d, read %d, us from the drain; "
         "tracked %d, dispatch %d, pumps %d, work %d",
         result.msi, result.msi ? (int)(result.entry - result.event) : 0,
         (int)(result.wake - result.event), (int)(read_us - result.event), result.tracked,
         result.dispatched, (int)result.pumps, (int)result.work);
}

int usb_stamp_recording(void)
{
    return recording;
}
