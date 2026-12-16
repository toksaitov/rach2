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
    int (*children)(struct rdp_desktop *);
    void (*layout)(struct rdp_desktop *, const char *);
    void (*key)(struct rdp_desktop *, unsigned, int);
    void (*unicode)(struct rdp_desktop *, uint32_t);
    void (*locks)(struct rdp_desktop *, uint32_t);
    void (*pointer)(struct rdp_desktop *, const struct rdp_msg_pointer *, int, int);
    void (*resize)(struct rdp_desktop *, unsigned, unsigned);
    void (*reset_input)(struct rdp_desktop *);
    const char *(*clipboard)(struct rdp_desktop *, size_t *);
    void (*clip_offer)(struct rdp_desktop *);
    void (*paste)(struct rdp_desktop *, const char *, size_t);
    ssize_t (*audio)(struct rdp_desktop *, void *, size_t);
};

struct rdp_desktop {
    const struct rdp_desktop_ops *ops;
    struct rdp_capture *capture;
    int fd; /* Poll for input, clipboard and audio. */
    pid_t launcher;
};

#define RDP_DESKTOP_CLIP  1
#define RDP_DESKTOP_AUDIO 2

/** Start the private session in XDG_RUNTIME_DIR, or return a negative errno. */
int rdp_desktop_start(struct rdp_desktop **out);

#endif
