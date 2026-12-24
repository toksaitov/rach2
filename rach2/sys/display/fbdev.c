/*
 * fbdev.c: the /fb device's operations: the display's owner, the writes of
 * pixels at byte offsets, and the requests that change the mode.
 */

#include "fb.h"
#include "blank.h"
#include "../kio.h"
#include "../kd.h"
#include "../io/poll.h"
#include "../proc/mutex.h"
#include "../proc/wait_queue.h"
#include "../fs/fd.h"
#include "../fs/file.h"
#include "../proc/process.h"
#include "../mm/kheap.h"
#include "../mm/usercopy.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"

/* The bytes a write copies from the caller at a time, into the kernel's
 * memory, before it stores them with the console's lock held. */
#define FB_CHUNK 4096u

/* The lines of mode 13h's picture, and those drawn in one hold of the
 * console's lock, which keeps interrupts off. */
#define FB_PICTURE_LINES 200u
#define FB_LINES         10u

/* The changes of owner and of mode, one at a time: the stack of owners stays
 * as it is while this is held, across the console's lock and the keyboard's
 * settings, which follow a change without that lock (`fb_handed_back`), as
 * Linux holds `fb_info->lock` over an open, a release and an ioctl
 * (`lock_fb_info`). Taken before the terminal's locks and the console's, and
 * never with a description's lock wanted, since a write holds that while it
 * waits for the screen.
 *
 * What a call finds in a record or a handle, and `fb_top`, `fb_epoch` and
 * `fb_held`, also change under the console's lock alone, which is what a
 * read, a write, a poll and a DRM master take; `keyboard` is this lock's. */
static struct mutex fb_lock = MUTEX_INIT_NAMED("fb_lock");

struct fb_owner {
    struct fb_owner *previous;
    uint32_t pid;             /* thread group id, not a reusable process pointer */
    unsigned int references;  /* open descriptions, not dup/fork descriptors */
    int linked;               /* still on the ownership stack */
    struct kd_state keyboard; /* this owner's settings while suspended */
    gfx_mode_t mode;
    uint8_t palette[768];
    uint64_t pending;        /* alternating LOST, REGAINED events not read */
    unsigned int next_event; /* the first pending event's type */
};

/* One per open description; dup and fork share this indirection, including
 * when FB_MODE_13H takes an unowned screen again through a stale handle. */
struct fb_handle {
    struct fb_owner *owner;
};

volatile uint32_t fb_owner_pid;
static struct fb_owner *fb_top;
static struct kd_state fb_console;
/* A released handle may take the screen again while another thread polls
 * it. Keep the queue alive independently of the replaced owner record. */
static wait_queue_t fb_wq;
static uint32_t fb_epoch; /* changes at every transfer or change of mode */
static int fb_held;       /* a DRM master has the screen: writes wait */

/** The owner attached to `e`, or NULL before its open has taken the screen.
 * The caller holds the console lock or `fb_lock`. */
static struct fb_owner *fb_client(const fd_entry_t *e)
{
    struct fb_handle *h = (struct fb_handle *)e->priv;

    return h ? h->owner : NULL;
}

/** Whether the description and calling process own the display now. The
 * caller holds the console lock or `fb_lock`. */
static int fb_owned(const fd_entry_t *e)
{
    return fb_top && fb_client(e) == fb_top && current_proc && fb_top->pid == current_proc->tgid;
}

/** Whether the caller descends from the owner, through any number of forks.
 * The walk is bounded by the process limit even for a damaged parent chain. */
static int fb_descendant(uint32_t owner)
{
    const process_t *p = current_proc;
    unsigned int n;
    int found = 0;

    rcu_read_lock();
    for (n = 0; p && !found && n < PROC_COUNT_POLICY; n++) {
        found = p->tgid == owner;
        p = p->parent_pid && p->parent_pid != p->pid ? get_process(p->parent_pid) : NULL;
    }
    rcu_read_unlock();
    return found;
}

/** Append the next alternating ownership event and wake readers and pollers.
 * A counter keeps every transition without allocating in the release path.
 * The caller holds the console lock. */
static void fb_event(struct fb_owner *o)
{
    o->pending++;
    wq_wake(&fb_wq, WQ_DATA | WQ_ROOM);
}

/** Remove `o` from the stack, giving the screen to the next owner or to the
 * console when it was on top. The caller holds `fb_lock` and the console
 * lock; this does not sleep. Returns 1 when the screen went to another, which
 * the caller finishes once it has let the console lock go (`fb_handed_back`),
 * else 0. */
static int fb_unlink(struct fb_owner *o)
{
    struct fb_owner **at = &fb_top;
    int top = o == fb_top;

    while (*at && *at != o) {
        at = &(*at)->previous;
    }
    if (!*at) {
        return 0;
    }
    *at = o->previous;
    o->linked = 0;
    o->previous = NULL;
    wq_wake_all(&fb_wq);
    if (!top) {
        return 0;
    }
    fb_epoch++;
    fb_owner_pid = fb_top ? fb_top->pid : 0;
    if (fb_top) {
        if (fb_top->mode == GFX_MODE_NATIVE) {
            fb_enter_native();
        } else {
            fb_enter();
        }
        fb_set_palette(fb_top->palette);
    } else {
        fb_exit();
    }
    return 1;
}

/**
 * Finish what `fb_unlink` began when it returned 1: give the keyboard and
 * the console's terminal the settings of the owner now on top, or the
 * console's own, and then tell that owner. Without the console lock, since
 * the settings take the terminal's lock, under which a drain of COM1 takes
 * the console's. The caller has held `fb_lock` since before `fb_unlink`, so
 * the owners have not changed.
 */
static void fb_handed_back(void)
{
    uint32_t flags;

    kd_state_restore(fb_top ? &fb_top->keyboard : &fb_console);
    flags = console_lock();
    /* Under a DRM master the screen comes back at `fb_unhold`. */
    if (fb_top && !fb_held) {
        fb_event(fb_top);
    }
    console_unlock(flags);
}

/** Drop one description's reference to `o`. The caller holds `fb_lock` and
 * the console lock. A last close releases even when a forked child closes it
 * last.
 * Returns what `fb_unlink` returned, 0 when the owner stays. */
static int fb_drop(struct fb_owner *o)
{
    int handed = 0;

    if (!o || --o->references != 0) {
        return 0;
    }
    if (o->linked) {
        handed = fb_unlink(o);
    }
    kfree(o);
    return handed;
}

/** A record for the calling process as the display's owner, not on the stack
 * yet, with the console's sixteen colors as its palette; NULL without
 * memory. */
static struct fb_owner *fb_owner_new(void)
{
    struct fb_owner *o = (struct fb_owner *)kmalloc(sizeof(*o));
    unsigned int i;

    if (!o) {
        return NULL;
    }
    k_memset(o, 0, sizeof(*o));
    o->pid = current_proc->tgid;
    o->next_event = FB_EVENT_LOST;
    for (i = 0; i < 16; i++) {
        unsigned int bright = (i & 8u) ? 85u : 0u;

        o->palette[i * 3] = (uint8_t)((i & 4u ? 170u : 0u) + bright);
        o->palette[i * 3 + 1] = (uint8_t)((i & 2u ? 170u : 0u) + bright);
        o->palette[i * 3 + 2] = (uint8_t)((i & 1u ? 170u : 0u) + bright);
    }
    o->palette[6 * 3 + 1] = 85; /* CGA's dark yellow is brown. */
    return o;
}

/** Put `o`, a new record, on top of the stack, with the screen in mode 13h:
 * the owner or the console below keeps `keyboard`, its settings until now.
 * The caller holds `fb_lock` and the console lock. */
static void fb_link(struct fb_owner *o, const struct kd_state *keyboard)
{
    if (fb_top) {
        fb_top->keyboard = *keyboard;
        fb_top->mode = gfx_current.mode;
        fb_event(fb_top);
    } else {
        fb_console = *keyboard;
    }
    o->previous = fb_top;
    o->linked = 1;
    fb_top = o;
    fb_owner_pid = o->pid;
    fb_epoch++;
    fb_enter();
    fb_set_palette(o->palette);
}

/** `fb_take`, with `fb_lock` held. Allocations precede any change of
 * ownership, and the keyboard's state is read before the console's lock is
 * taken, since that takes the terminal's lock, which goes first
 * (`fb_handed_back`). A DRM master takes the screen under the console's lock
 * alone, so whether one has it is asked there. */
static int32_t fb_take_locked(fd_entry_t *e)
{
    struct fb_handle *h = (struct fb_handle *)e->priv, *handle = h;
    struct fb_owner *o = fb_top, *fresh = NULL;
    struct kd_state keyboard;
    uint32_t flags;

    if (fb_top && !fb_descendant(fb_top->pid)) {
        return -EBUSY;
    }
    if (!h) {
        handle = (struct fb_handle *)kmalloc(sizeof(*handle));
        if (!handle) {
            return -ENOMEM;
        }
        handle->owner = NULL;
    }
    if (!o || o->pid != current_proc->tgid) {
        o = fresh = fb_owner_new();
        if (!o) {
            if (!h) {
                kfree(handle);
            }
            return -ENOMEM;
        }
    }
    console_unblank_now();
    kd_state_save(&keyboard);
    flags = console_lock();
    if (fresh && fb_held) {
        console_unlock(flags);
        kfree(fresh);
        if (!h) {
            kfree(handle);
        }
        return -EBUSY;
    }
    if (fresh) {
        fb_link(fresh, &keyboard);
    }
    o->references++;
    (void)fb_drop(handle->owner); /* never the owner on top, which `o` is */
    handle->owner = o;
    e->priv = handle;
    console_unlock(flags);
    return 0;
}

int32_t fb_take(fd_entry_t *e)
{
    int32_t rc;

    mutex_lock(&fb_lock);
    rc = fb_take_locked(e);
    mutex_unlock(&fb_lock);
    return rc;
}

int fb_taken(void)
{
    return fb_top != NULL;
}

/** Remove an ending thread group, even when a descendant has the screen.
 * The descriptions keep the detached record alive until their last close. */
void fb_release_if_owner(uint32_t pid)
{
    struct fb_owner *o;
    uint32_t flags;
    int handed = 0;

    mutex_lock(&fb_lock);
    flags = console_lock();
    for (o = fb_top; o; o = o->previous) {
        if (o->pid == pid) {
            handed = fb_unlink(o);
            break;
        }
    }
    console_unlock(flags);
    if (handed) {
        fb_handed_back();
    }
    mutex_unlock(&fb_lock);
}

/** Take the next event for `e` into `*event`: 1, or 0 when the owner has
 * left the stack and every event is read, -EAGAIN when none waits, or -EBUSY
 * for a description of another process. */
static int32_t fb_event_take(fd_entry_t *e, struct fb_event *event)
{
    uint32_t flags = console_lock();
    struct fb_owner *o = fb_client(e);
    int32_t rc;

    if (!o || o->pid != current_proc->tgid) {
        rc = -EBUSY;
    } else if (o->pending) {
        event->type = o->next_event;
        o->next_event = event->type == FB_EVENT_LOST ? FB_EVENT_REGAINED : FB_EVENT_LOST;
        o->pending--;
        rc = 1;
    } else {
        rc = o->linked ? -EAGAIN : 0;
    }
    console_unlock(flags);
    return rc;
}

/** Whether a read has an answer: an event, or that none will come. */
static int fb_readable(void *arg)
{
    uint32_t flags = console_lock();
    const struct fb_owner *o = fb_client((fd_entry_t *)arg);
    int ready = !o || o->pid != current_proc->tgid || o->pending != 0 || !o->linked;

    console_unlock(flags);
    return ready;
}

/** Read one whole event, waiting interruptibly unless O_NONBLOCK is set.
 * Returns sizeof(struct fb_event), 0 after release, or -errno. As eventfd
 * does, it consumes before the user copy, so -EFAULT loses that event. */
static int32_t fb_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    struct fb_event event;
    int32_t rc;

    if (count == 0) {
        return 0;
    }
    if (count < sizeof(event)) {
        return -EINVAL;
    }
    while ((rc = fb_event_take(e, &event)) == -EAGAIN) {
        if (e->ofd && (e->ofd->status_flags & OFD_NONBLOCK)) {
            return -EAGAIN;
        }
        if (wq_wait_event(&fb_wq, fb_readable, e) < 0) {
            return -EINTR;
        }
    }
    if (rc <= 0) {
        return rc;
    }
    if (copy_to_user((void __user *)buf, &event, sizeof(event)) != 0) {
        return -EFAULT;
    }
    return (int32_t)sizeof(event);
}

/** Report queued events as POLLIN, release as POLLHUP, and writes as
 * POLLOUT only for the active owner. Inherited handles report POLLERR. */
static short fb_poll(fd_entry_t *e, short events, struct wait_queue **wq)
{
    const struct fb_owner *o;
    short mask = 0;
    uint32_t flags;

    if (wq) {
        *wq = &fb_wq;
    }
    flags = console_lock();
    o = fb_client(e);
    if (!o || o->pid != current_proc->tgid) {
        mask = POLLERR;
    } else {
        if (o->pending) {
            mask |= POLLIN;
        }
        if (fb_owned(e) && !fb_held) {
            mask |= POLLOUT;
        }
        mask &= events;
        if (!o->linked) {
            mask |= POLLHUP;
        }
    }
    console_unlock(flags);
    return mask;
}

/** Draw the mode of the owner on top again on a screen the console was just
 * given: its pixels where they are now, its palette and its picture. The
 * caller holds the console lock. */
static void fb_redraw_top(void)
{
    if (!fb_top) {
        return;
    }
    fb_redraw();
    fb_set_palette(fb_top->palette);
    fb_present();
}

void fb_hold(void)
{
    if (fb_held) {
        return;
    }
    fb_held = 1;
    fb_epoch++;
    if (fb_top) {
        fb_event(fb_top);
    }
}

void fb_unhold(void)
{
    if (!fb_held) {
        return;
    }
    fb_held = 0;
    fb_epoch++;
    fb_redraw_top();
    if (fb_top) {
        fb_event(fb_top);
    }
    wq_wake_all(&fb_wq);
}

int fb_is_held(void)
{
    return fb_held;
}

void fb_screen_moved(void)
{
    if (fb_held || !fb_top) {
        return;
    }
    fb_epoch++;
    fb_redraw_top();
    if (gfx_current.mode == GFX_MODE_NATIVE) {
        fb_event(fb_top);
        fb_event(fb_top);
    }
}

/** Whether `e` owns the screen and a DRM master has it now, so that a write
 * waits. */
static int fb_screen_away(const fd_entry_t *e)
{
    uint32_t flags = console_lock();
    int away = fb_held && fb_owned(e);

    console_unlock(flags);
    return away;
}

/** Whether a write may go on: no DRM master has the screen, or `arg`'s
 * description has lost it, which the write then reports. */
static int fb_writable(void *arg)
{
    return !fb_screen_away((const fd_entry_t *)arg);
}

/** The byte extent of the active mode, for seeks and bounded writes. */
uint32_t fb_size(void)
{
    return *(volatile uint32_t *)&gfx_current.size;
}

/**
 * Wait while a DRM master has the screen and `e` owns it. 0 when the write
 * may go on, -EAGAIN at once on a nonblocking description, or -EINTR when
 * a signal ends the wait. Process context.
 */
static int32_t fb_wait_screen(fd_entry_t *e)
{
    while (fb_screen_away(e)) {
        if (e->ofd && (e->ofd->status_flags & OFD_NONBLOCK)) {
            return -EAGAIN;
        }
        if (wq_wait_event(&fb_wq, fb_writable, e) < 0) {
            return -EINTR;
        }
    }
    return 0;
}

/* What a write found when it began: the mode in force, its size in bytes,
 * the byte offset it writes at, and `fb_epoch`. */
struct fb_shot {
    gfx_mode_t mode;
    uint32_t size;
    uint32_t at;
    uint32_t epoch;
};

/** Whether `e` still owns the screen as `shot` found it. The caller holds the
 * console lock. */
static int fb_same(const fd_entry_t *e, const struct fb_shot *shot)
{
    return fb_owned(e) && gfx_current.mode == shot->mode && gfx_current.size == shot->size &&
           fb_epoch == shot->epoch;
}

/**
 * Copy `count` bytes of `buf` to the pixels at `shot->at` in pieces of
 * FB_CHUNK through `chunk`, each stored under the console's lock while `e`
 * still owns the screen as `shot` found it. Returns the bytes stored, fewer
 * when the copy from the caller faults or the screen changes.
 */
static uint32_t fb_store(fd_entry_t *e, const char __user *buf, uint32_t count, uint8_t *chunk,
                         const struct fb_shot *shot)
{
    uint32_t done = 0;

    while (done < count) {
        uint32_t n = count - done < FB_CHUNK ? count - done : FB_CHUNK;
        uint32_t flags;
        int same;

        if (copy_from_user(chunk, (const void __user *)(buf + done), n) != 0) {
            break;
        }
        flags = console_lock();
        same = fb_same(e, shot);
        if (same) {
            k_memcpy(gfx_current.framebuffer + shot->at + done, chunk, n);
            if (shot->mode == GFX_MODE_NATIVE) {
                fb_native_damage(shot->at + done, n);
            }
        }
        console_unlock(flags);
        if (!same) {
            break;
        }
        done += n;
    }
    return done;
}

/** Show the picture a write stored, FB_LINES of its lines at a time, each
 * under the console's lock while `e` still owns the screen as `shot` found
 * it: a picture drawn after that would land on the next owner's screen, or on
 * a buffer the console has given back. */
static void fb_show(const fd_entry_t *e, const struct fb_shot *shot)
{
    uint32_t line, flags;
    int same = 1;

    for (line = 0; same && line < FB_PICTURE_LINES; line += FB_LINES) {
        flags = console_lock();
        same = fb_same(e, shot);
        if (same) {
            fb_present_lines(line, FB_LINES);
        }
        console_unlock(flags);
    }
}

/** What a write that stored nothing answers: 0 when a DRM master took the
 * screen from `e`, for the caller to wait and start again, -EFAULT when `e`
 * has it as `shot` found it, and otherwise -EBUSY. */
static int32_t fb_nothing_stored(const fd_entry_t *e, const struct fb_shot *shot)
{
    uint32_t flags = console_lock();
    int32_t rc = !fb_owned(e) ? -EBUSY : fb_held ? 0 : fb_epoch == shot->epoch ? -EFAULT : -EBUSY;

    console_unlock(flags);
    return rc;
}

/**
 * One pass of `fb_write` in the mode in force: the bytes written, or
 * -errno; 0 when a DRM master took the screen before the first byte, for
 * the caller to wait and start again.
 */
static int32_t fb_write_pass(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    uint64_t at = e->ofd ? e->ofd->offset : 0;
    struct fb_shot shot;
    uint32_t done, flags;
    uint8_t *chunk;
    int owned;

    flags = console_lock();
    owned = fb_owned(e);
    shot.mode = gfx_current.mode;
    shot.size = gfx_current.size;
    shot.epoch = fb_epoch;
    console_unlock(flags);
    if (!owned || shot.mode == GFX_MODE_NONE) {
        return -EBUSY;
    }
    if (at > shot.size) {
        return -EFBIG;
    }
    shot.at = (uint32_t)at;
    if (count > shot.size - shot.at) {
        count = shot.size - shot.at;
    }
    if (count == 0) {
        return -ENOSPC;
    }
    chunk = (uint8_t *)kmalloc(FB_CHUNK);
    if (chunk == NULL) {
        return -ENOMEM;
    }
    done = fb_store(e, buf, count, chunk, &shot);
    kfree(chunk);
    if (done == 0) {
        return fb_nothing_stored(e, &shot);
    }
    if (shot.mode == GFX_MODE_NATIVE && e->ofd) {
        e->ofd->offset = at + done;
    }
    if (shot.mode == GFX_MODE_VGA_13H) {
        fb_show(e, &shot);
    }
    return (int32_t)done;
}

/**
 * write(2) and pwrite(2) on /fb: copy `count` bytes of `buf` to the pixels
 * of the mode in force, at the byte the description's offset names, counted
 * from the top left pixel in rows of `pitch` bytes. Returns the bytes
 * written, or a negative errno: -EBUSY for a caller that is not the owner,
 * among them a child that inherited the descriptor; -EFBIG for an offset
 * past the mode's end and -ENOSPC for one at it; -EFAULT when no byte could
 * be read from `buf`; -ENOMEM.
 *
 * A write that would pass the end stops there, as Linux's fbdev writes. At
 * the native mode the offset moves past what was written, as on a file, so
 * lseek(2) and write(2) place rows as pwrite(2) does; pwrite(2) works on a
 * copy of the description (`pio_view` in syscall_fs.c) and leaves it alone.
 * In mode 13h the offset stays, so that each write(2) from 0 is a whole
 * frame, as Doom writes them, and the picture is shown after the copy
 * (`fb_present`).
 *
 * The bytes come in through a buffer of the kernel's, since a fault on the
 * caller's memory may sleep, and go to the pixels with the console's lock
 * held, under which the mode and the owner are checked again: a mode left
 * meanwhile by another thread of the owner ends the write, so that no pixel
 * lands on the console's text.
 *
 * While a DRM master has the screen (`fb_hold`) a write waits until the
 * console has it back, interruptibly, or answers -EAGAIN on a nonblocking
 * description; one that a master's arrival stops before its first byte
 * waits and starts again.
 */
static int32_t fb_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    int32_t r;

    for (;;) {
        if ((r = fb_wait_screen(e)) != 0) {
            return r;
        }
        if ((r = fb_write_pass(e, buf, count)) != 0) {
            return r;
        }
    }
}

/** Put the description's offset back at the first pixel, as a change of
 * mode does, so that the writes after it start at the new mode's first. */
static void fb_rewind(fd_entry_t *e)
{
    if (e->ofd) {
        fd_ofd_lock(e->ofd);
        e->ofd->offset = 0;
        fd_ofd_unlock(e->ofd);
    }
}

/** FB_SETPALETTE: load mode 13h's 768 bytes at `arg` as the palette of the
 * owner `e`: 0, -EFAULT, or -EBUSY for a caller that is not the owner or
 * whose screen changed while the bytes came in. */
static int32_t fb_set_colors(const fd_entry_t *e, uintptr_t arg)
{
    uint8_t palette[768];
    uint32_t flags, epoch;
    int32_t rc = 0;

    flags = console_lock();
    epoch = fb_epoch;
    if (!fb_owned(e)) {
        rc = -EBUSY;
    }
    console_unlock(flags);
    if (rc != 0) {
        return rc;
    }
    if (!arg || copy_from_user(palette, (const void __user *)arg, sizeof(palette)) != 0) {
        return -EFAULT;
    }
    flags = console_lock();
    if (!fb_owned(e) || fb_epoch != epoch) {
        rc = -EBUSY;
    } else {
        k_memcpy(fb_top->palette, palette, sizeof(palette));
        fb_set_palette(palette);
    }
    console_unlock(flags);
    return rc;
}

/** FB_GETINFO: the framebuffer into the struct fb_screen at `arg`, for the
 * owner `e`: 0, -EBUSY for another caller, -ENODEV on the VGA's text mode, or
 * -EFAULT. */
static int32_t fb_get_info(const fd_entry_t *e, uintptr_t arg)
{
    struct fb_screen screen;
    uint32_t flags = console_lock();
    int32_t rc = !fb_owned(e) ? -EBUSY : fb_screen(&screen) != 0 ? -ENODEV : 0;

    console_unlock(flags);
    if (rc != 0) {
        return rc;
    }
    if (!arg || copy_to_user((void __user *)arg, &screen, sizeof(screen)) != 0) {
        return -EFAULT;
    }
    return 0;
}

/** Put the screen of the owner on top in `mode`, mode 13h or the native one,
 * unless it is in it: 1 when it changed, 0, or -ENODEV for a native mode the
 * screen cannot have. The caller holds `fb_lock`. */
static int32_t fb_change_mode(gfx_mode_t mode)
{
    int32_t rc = 1;
    uint32_t flags;

    if (gfx_current.mode == mode) {
        return 0;
    }
    if (mode == GFX_MODE_VGA_13H) {
        console_unblank_now();
    }
    flags = console_lock();
    if (mode == GFX_MODE_VGA_13H) {
        fb_enter();
        fb_set_palette(fb_top->palette);
    } else if (fb_enter_native() == NULL) {
        rc = -ENODEV;
    }
    if (rc == 1) {
        fb_epoch++;
    }
    console_unlock(flags);
    return rc;
}

/** The mode requests of `fb_ioctl`: 1 when the description's offset goes back
 * to 0, or what `fb_ioctl` returns. The caller holds `fb_lock`. */
static int32_t fb_mode_request(fd_entry_t *e, uint32_t request)
{
    uint32_t flags;
    int32_t rc;

    if (!fb_owned(e)) {
        if (fb_top != NULL || request != FB_MODE_13H) {
            return -EBUSY;
        }
        rc = fb_take_locked(e);
        return rc == 0 ? 1 : rc;
    }
    if (request != FB_MODE_TEXT) {
        return fb_change_mode(request == FB_MODE_13H ? GFX_MODE_VGA_13H : GFX_MODE_NATIVE);
    }
    flags = console_lock();
    rc = fb_unlink(fb_top);
    console_unlock(flags);
    if (rc) {
        fb_handed_back();
    }
    return 0;
}

/**
 * ioctl(2) on /fb, the requests of <rach2/fb.h>: FB_MODE_13H, FB_MODE_TEXT,
 * FB_SETPALETTE, FB_GETINFO and FB_MODE_NATIVE. Returns 0 or a negative
 * errno: -ENOTTY for any other request; -EBUSY for a caller that is not the
 * owner, a descriptor inherited by fork or kept after the display was
 * released, except for FB_MODE_13H on a display nobody owns, which takes
 * it; -EFAULT for an argument outside the caller's memory; -ENODEV for
 * FB_GETINFO on the VGA's text mode and for FB_MODE_NATIVE there and on a
 * framebuffer that is not RGB at 15, 16, 24 or 32 bits a pixel.
 *
 * A mode request from the mode it names changes nothing; one that changes the
 * mode, or takes the screen back, puts the description's offset at 0.
 * FB_MODE_TEXT gives the display up to the previous owner or, last, the
 * console. FB_SETPALETTE reads mode 13h's 768 bytes, 256 colors of 8-bit red,
 * green and blue, in either mode. FB_GETINFO reports the framebuffer whatever
 * the mode, in a struct fb_screen.
 */
static int32_t fb_ioctl(fd_entry_t *e, uint32_t request, uintptr_t arg)
{
    int32_t rc;

    if (request == FB_SETPALETTE) {
        return fb_set_colors(e, arg);
    }
    if (request == FB_GETINFO) {
        return fb_get_info(e, arg);
    }
    if (request != FB_MODE_13H && request != FB_MODE_TEXT && request != FB_MODE_NATIVE) {
        return -ENOTTY;
    }
    mutex_lock(&fb_lock);
    rc = fb_mode_request(e, request);
    mutex_unlock(&fb_lock);
    if (rc == 1) {
        fb_rewind(e); /* past the lock: a write that waits for the screen holds the offset's */
        rc = 0;
    }
    return rc;
}

/** Release the description's owner reference, wherever the caller sits in
 * the process tree. Fork and dup count in the open description itself, so
 * the file layer calls this only for its last descriptor. */
static void fb_close(fd_entry_t *e)
{
    struct fb_handle *h = (struct fb_handle *)e->priv;
    uint32_t flags;
    int handed;

    if (!h) {
        return;
    }
    mutex_lock(&fb_lock);
    flags = console_lock();
    handed = fb_drop(h->owner);
    console_unlock(flags);
    if (handed) {
        fb_handed_back();
    }
    mutex_unlock(&fb_lock);
    kfree(h);
    e->priv = NULL;
}

const struct file_ops fb_file_ops = {fb_read,
                                     fb_write,
                                     fb_poll,
                                     fb_ioctl,
                                     fb_close,
                                     NULL,
                                     NULL,
                                     FILE_OPS_UNLOCKED | FILE_OPS_POLL_UNLOCKED |
                                         FILE_OPS_READS_UNLOCKED | FILE_OPS_WRITES_UNLOCKED |
                                         FILE_OPS_ENDS_UNLOCKED};
