/*
 * blank.c: the console's blanking (blank.h), its countdown on a timer and
 * the requests that blank and unblank it at once.
 *
 * A key or a mouse move only records the tick it came at and asks for an
 * unblank, since it arrives in an interrupt handler and repainting the
 * screen takes milliseconds; a timer does the blank and the unblank, under
 * the console's lock, as a byte written to the screen is. No part of it takes
 * the big lock.
 */

#include "blank.h"

#include "backlight.h"
#include "fb.h"
#include "textcon.h"
#include "../bkltimer.h"
#include "../cmdline.h"
#include "../drm/drm_blank.h"
#include "../kio.h"
#include "../klog.h"
#include "../lib/spinlock.h"
#include "../proc/sched.h"
#include "../proc/smp.h"
#include "../timer.h"
#ifndef RACH2_HOSTTEST
#include "../fs/sysfs.h"
#include "../lib/kerrno.h"
#endif

/* The ticks of a second, and the longest time kept, about 49 days, which
 * the ticks of an unsigned 32-bit count hold. */
#define BLANK_HZ       ((uint32_t)TICK_HZ)
#define BLANK_MAX_SECS (0xFFFFFFFFu / BLANK_HZ)

/* The seconds without input before a blank, 0 for never; the tick of the
 * last poke; whether the console is blank, whether only
 * `console_unblank_now` may unblank it, and whether the blank painted the
 * screen black, which it does not over a program's picture on /fb; whether
 * a poke or the escape asked for an unblank, and the cause it gives; and
 * the blanks and unblanks since boot. A blank and an unblank change them
 * under the console's lock. */
static volatile unsigned int blank_secs = 600;
static volatile uint32_t last_poke;
static volatile int blanked;
static volatile int forced;
static volatile int painted;
static volatile int unblank_asked;
static const char *volatile unblank_why = "by a key or a mouse move";
static unsigned int nblanks;
static unsigned int nunblanks;

/* Held while the backlights and the display are given the state the console
 * has, which is read under it: of a blank and an unblank at once, the last to
 * come here gives them the newest. The backlights' lock and that of the wait
 * queue of the console's DRM client are taken under it, and neither is under
 * the console's lock, which a record made under a driver's lock takes. */
static struct spinlock dark_lock = SPINLOCK_INIT_NAMED("blank_lock");

static void blank_run(void);

/* The end of the countdown, or an unblank asked for. A poke of a screen that
 * is not blank starts nothing: the timer runs at the time the countdown had,
 * and waits for what the pokes since have added. */
static struct bkl_timer blank_timer = OWN_TIMER_INIT(blank_run, BKL_TICK_CONSOLE);

/** The tick is stored before `blanked` is read, with a full barrier between, as
 * `blank_run` stores `blanked` before it reads the tick again: a poke on
 * another processor beside a blank is seen by one of the two. */
void console_poke(void)
{
    last_poke = (uint32_t)kernel_ticks;
    sched_mb();
    if (blanked && !forced) {
        unblank_why = "by a key or a mouse move";
        if (!unblank_asked) { /* a start puts the timer off by half a tick */
            unblank_asked = 1;
            bkl_timer_in(&blank_timer, 1);
        }
    }
}

/** Start the timer for the end of the countdown, if the console is not blank
 * and has one; under the console's lock, as a change of the time is. */
static void blank_count(void)
{
    uint32_t flags = console_lock();
    uint32_t limit = (uint32_t)blank_secs * BLANK_HZ;
    uint32_t passed = (uint32_t)kernel_ticks - last_poke;

    if (!blanked && limit != 0) {
        bkl_timer_in(&blank_timer, passed < limit ? limit - passed : 1u);
    }
    console_unlock(flags);
}

/** Turn every backlight and the console's display off while the console is
 * blank, and on while it is not. Called after each change of `blanked`, with
 * the console's lock given back. */
static void darken(void)
{
    uint32_t flags = spin_lock_irqsave(&dark_lock);

    if (blanked) {
        backlight_console_blank(1);
        drm_client_blank(1);
    } else {
        drm_client_blank(0);
        backlight_console_blank(0);
    }
    spin_unlock_irqrestore(&dark_lock, flags);
}

/**
 * Blank the console, forced or not, and record it with `why`: the screen
 * painted black, every backlight off and the console's display off
 * (`drm_client_blank`), as Linux's fbdev emulation turns its CRTCs off.
 * Nothing when it is blank already or a DRM master holds the screen, as
 * Linux leaves a console in graphics mode alone, but that the countdown starts
 * again under a master. A program's picture on
 * /fb blanks too, as Linux's console in text mode blanks under a program
 * that draws on /dev/fb0, but it is not painted over, since the console
 * cannot draw it again; the backlights and the display going off darken
 * it. Where neither can, with no backlight that goes dark and no native
 * display to turn off, such a picture stays shown and the console stays
 * unblanked, and the countdown starts again. Interrupts may be on or off;
 * the console's lock must not be held by this processor's caller, since
 * the record is written after it is given back.
 */
static void do_blank(int force, const char *why)
{
    uint32_t flags = console_lock();
    unsigned int count = 0;
    int dark = 1;

    if (!blanked && fb_is_held()) {
        last_poke = (uint32_t)kernel_ticks;
    } else if (!blanked) {
        painted = !gfx_is_active();
        dark = painted || backlight_can_darken() || drm_client_can_blank();
        if (painted) {
            textcon_blank(1);
        }
        if (dark) {
            blanked = 1;
            count = ++nblanks;
        } else {
            last_poke = (uint32_t)kernel_ticks;
        }
    }
    if (blanked && force) {
        forced = 1;
    }
    console_unlock(flags);
    if (!dark) {
        klog(KLOG_DEBUG, "console", "blank: refused: nothing darkens the picture on /fb");
    }
    if (count != 0) {
        darken();
        klog(KLOG_INFO, "console", "blanked: %u, %s", count, why);
    }
}

/** Unblank the console, when it is blank, and record it with `why`, under
 * the rules of `do_blank`. */
static void do_unblank(const char *why)
{
    uint32_t flags = console_lock();
    unsigned int count = 0;

    unblank_asked = 0;
    if (blanked) {
        if (painted) {
            textcon_blank(0);
        }
        blanked = 0;
        forced = 0;
        painted = 0;
        count = ++nunblanks;
    }
    console_unlock(flags);
    if (count != 0) {
        darken();
        klog(KLOG_INFO, "console", "unblanked: %u, %s", count, why);
    }
}

void blank_init(void)
{
    char value[16];
    unsigned int v = 0;
    int i, ok = 1;

    if (kcmdline_value("consoleblank", value, sizeof(value))) {
        for (i = 0; value[i] != '\0'; i++) {
            if (value[i] < '0' || value[i] > '9' || v > BLANK_MAX_SECS / 10) {
                ok = 0;
                break;
            }
            v = v * 10 + (unsigned int)(value[i] - '0');
        }
        if (ok && i > 0 && v <= BLANK_MAX_SECS) {
            blank_secs = v;
        } else {
            klog(KLOG_WARN, "console", "consoleblank: refused: %s", value);
        }
    }
    if (blank_secs == 0) {
        klog(KLOG_INFO, "console", "blank: never");
    } else {
        klog(KLOG_INFO, "console", "blank: after %u seconds without input", blank_secs);
    }
    backlight_init();
    blank_count();
}

/** Blank or unblank the console as its countdown and the last poke say: the
 * function of `blank_timer`. A poke that came while the console blanked lights
 * it again (`console_poke`). */
static void blank_run(void)
{
    uint32_t poked = last_poke;

    if (unblank_asked) {
        do_unblank(unblank_why);
    } else if (!blanked && blank_secs != 0 &&
               (uint32_t)kernel_ticks - poked >= (uint32_t)blank_secs * BLANK_HZ) {
        do_blank(0, "after the time without input");
        sched_mb();
        if (blanked && last_poke != poked) {
            do_unblank("by a key or a mouse move");
        }
    }
    blank_count();
}

void console_set_blank_time(unsigned int seconds)
{
    blank_secs = seconds < BLANK_MAX_SECS ? seconds : BLANK_MAX_SECS;
    last_poke = (uint32_t)kernel_ticks;
    if (blanked && !forced) {
        unblank_why = "by the escape";
        unblank_asked = 1;
    }
    bkl_timer_in(&blank_timer, 1); /* which counts by the new time */
}

void console_blank_now(void)
{
    do_blank(1, "on request");
}

void console_unblank_now(void)
{
    last_poke = (uint32_t)kernel_ticks;
    do_unblank("on request");
    blank_count();
}

void console_panic_unblank(void)
{
    textcon_blank(0);
    blanked = 0;
    forced = 0;
    painted = 0;
    unblank_asked = 0;
    backlight_panic_unblank();
}

int console_is_blank(void)
{
    return blanked;
}

#ifndef RACH2_HOSTTEST
/** /sys/module/kernel/parameters/consoleblank: the seconds without input
 * before a blank, 0 for never, as Linux's read-only parameter shows them. */
static int32_t consoleblank_show(void *obj, int arg, char *buf, uint32_t cap)
{
    char digits[12];
    unsigned int v = blank_secs;
    int n = 0, i;

    (void)obj;
    (void)arg;
    do {
        digits[n++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v > 0u);
    for (i = 0; i < n && (uint32_t)i < cap; i++) {
        buf[i] = digits[n - 1 - i];
    }
    if ((uint32_t)n < cap) {
        buf[n] = '\n';
    }
    return n + 1;
}

void blank_params_start(void)
{
    static const struct sysfs_attr attr = {"consoleblank", 0444u | SYSFS_SHOW_FREE,
                                           consoleblank_show, NULL};
    int made, dir = sysfs_module_params("kernel", &made), h = -ENOENT;

    if (dir >= 0) {
        h = sysfs_add_attr(dir, &attr, NULL, 0);
        if (h < 0) {
            sysfs_module_params_undo(made, NULL, 0);
        }
    }
    if (dir < 0 || h < 0) {
        klog(KLOG_WARN, "console", "consoleblank: /sys/module/kernel/parameters not made: %d",
             dir < 0 ? dir : h);
    }
}
#endif
