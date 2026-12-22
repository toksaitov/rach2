/* The private Wayland desktop and the I/O that accompanies its pictures. */

#ifndef RDP_DESKTOP_H
#define RDP_DESKTOP_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "capture.h"
#include "proto.h"

struct rdp_desktop;

struct rdp_desktop_ops {
    void (*close)(struct rdp_desktop *);
    int (*dispatch)(struct rdp_desktop *);
    /* Service child exits and return the launcher's RDP_BYE_* reason, or zero while it runs. */
    int (*children)(struct rdp_desktop *);
    /* Install the keymap of the system's layouts and the client's xkb layout. */
    void (*layout)(struct rdp_desktop *, const char *);
    /* Go on to the keymap's next layout, as the panel's mark asks. */
    void (*next_layout)(struct rdp_desktop *);
    void (*key)(struct rdp_desktop *, unsigned, int);
    void (*unicode)(struct rdp_desktop *, uint32_t);
    void (*locks)(struct rdp_desktop *, uint32_t);
    void (*pointer)(struct rdp_desktop *, const struct rdp_msg_pointer *, int, int);
    /* Width, height and the scale in percent of RDP_SCALE_NONE. An output
     * that is off is turned on. */
    void (*resize)(struct rdp_desktop *, unsigned, unsigned, unsigned);
    /* Turn the output on, at the size last asked. */
    void (*wake)(struct rdp_desktop *);
    /* A client took the desktop: have a screen saver show what it hides, the
     * lock's prompt or the desktop. It is no input and unlocks nothing. */
    void (*show)(struct rdp_desktop *);
    /* Connect again to a compositor that dropped the session and runs on.
     * The keymap, layout, locks and client's clipboard offer stay. On
     * failure, a negative errno, the capture and Wayland devices are closed.
     * A layout switch or client departure can still update the saved state. */
    int (*reconnect)(struct rdp_desktop *);
    void (*reset_input)(struct rdp_desktop *);
    /* The kinds, RDP_CLIP_*, that the desktop's programs copied. */
    uint32_t (*clipboard)(struct rdp_desktop *);
    /* Read one of them, and report RDP_DESKTOP_FETCHED; clip_data() then gives
     * it to the caller to free, or NULL when there is none. */
    void (*clip_fetch)(struct rdp_desktop *, uint32_t);
    char *(*clip_data)(struct rdp_desktop *, size_t *);
    /* The client copied these kinds, or nothing the desktop can have. */
    void (*clip_offer)(struct rdp_desktop *, uint32_t);
    /* The kinds that programs wait for and were not asked of the client yet. */
    uint32_t (*clip_wanted)(struct rdp_desktop *);
    void (*paste)(struct rdp_desktop *, uint32_t, const char *, size_t);
    /* The client left: only what came from it already can be pasted. */
    void (*clip_left)(struct rdp_desktop *);
    ssize_t (*audio)(struct rdp_desktop *, void *, size_t);
};

struct rdp_desktop {
    const struct rdp_desktop_ops *ops;
    struct rdp_capture *capture;
    int fd; /* Poll for input, clipboard and audio. */
    pid_t launcher;
};

/* What dispatch() reports. */
#define RDP_DESKTOP_CLIP    1 /* the desktop's programs copied something */
#define RDP_DESKTOP_AUDIO   2 /* sound waits */
#define RDP_DESKTOP_FETCHED 4 /* clip_fetch() is done */
#define RDP_DESKTOP_WANTED  8 /* clip_wanted() has something */

/** Start the private session in XDG_RUNTIME_DIR, or return a negative errno. */
int rdp_desktop_start(struct rdp_desktop **out);

#endif
