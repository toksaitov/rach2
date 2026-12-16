/*
 * session.c: rdp-session, a user's desktop for RDP. rdpd starts it as the
 * user with a listening socket on descriptor 3 and hands it each connection
 * of the user's; the desktop lives on between connections until the user
 * logs out, and a new connection takes it from the one before.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>

#include "capture.h"
#include "desktop.h"
#include "keymap.h"
#include "memdesk.h"
#include "proto.h"

#define LISTEN_FD     3
/* The desktop's size before a client gives its own. */
#define FIRST_W       1024
#define FIRST_H       768
/* Sound goes in pieces of 20 ms at 48 kHz, two channels of 16 bits. */
#define AUDIO_RATE    48000
#define AUDIO_FRAMES  960
#define AUDIO_TONE_HZ 440

/** The session's state. */
struct session {
    struct rdp_capture *cap;
    struct memdesk *desk;
    struct rdp_desktop *desktop;
    int conn;          /* the connection's socket, or -1 */
    int conn_audio;    /* the connection plays sound */
    int conn_clip;     /* the connection shares its clipboard */
    int width, height; /* the size of the last frame */
    uint64_t lent_seq; /* the frame lent to it, or 0 */
    struct rdp_frame lent;
    uint64_t cursor_sent; /* the serial of the pointer image it has, or 0 */
    int audio_timer;
    uint64_t audio_phase; /* samples of the tone played */
    unsigned char pcm[AUDIO_FRAMES * 2 * sizeof(int16_t)];
    size_t pcm_len;
    struct rdp_msg_buf clip_in;
};

static struct rdp_msg msg;

/** Send a message to the connection; a failure drops it. */
static void conn_send(struct session *s, uint32_t type, const void *body, size_t len,
                      const int *fds, int nfds);

/** Let the connection go, taking back the frame it held. */
static void drop_conn(struct session *s, uint32_t reason)
{
    if (s->conn < 0)
        return;
    if (reason) {
        struct rdp_msg_bye bye = {reason};

        rdp_msg_send(s->conn, RDP_MSG_BYE, &bye, sizeof(bye), NULL, 0);
    }
    if (s->lent_seq) {
        s->cap->ops->release(s->cap, &s->lent, 0);
        s->lent_seq = 0;
    }
    close(s->conn);
    s->conn = -1;
    s->conn_audio = 0;
    s->conn_clip = 0;
    s->cursor_sent = 0;
    if (s->desktop) {
        s->desktop->ops->paste(s->desktop, NULL, 0);
        s->desktop->ops->reset_input(s->desktop);
    }
    rdp_msg_buf_reset(&s->clip_in);
}

static void conn_send(struct session *s, uint32_t type, const void *body, size_t len,
                      const int *fds, int nfds)
{
    int err;

    if (s->conn < 0)
        return;
    err = rdp_msg_send(s->conn, type, body, len, fds, nfds);
    if (err) {
        fprintf(stderr, "rdp-session: the connection: %s\n", strerror(-err));
        drop_conn(s, 0);
    }
}

/** Send the pointer, with its image when the connection lacks it. */
static void send_cursor(struct session *s)
{
    struct rdp_cursor c;
    struct {
        struct rdp_msg_cursor m;
        uint32_t px[96 * 96];
    } out;
    size_t len = sizeof(out.m);

    if (s->conn < 0 || !s->cap->ops->cursor || s->cap->ops->cursor(s->cap, &c) < 0)
        return;
    memset(&out.m, 0, sizeof(out.m));
    out.m.serial = c.serial;
    out.m.visible = c.visible;
    out.m.x = c.x;
    out.m.y = c.y;
    if (c.argb && c.serial != s->cursor_sent && c.width <= 96 && c.height <= 96) {
        out.m.has_image = 1;
        out.m.width = c.width;
        out.m.height = c.height;
        out.m.hot_x = c.hot_x;
        out.m.hot_y = c.hot_y;
        memcpy(out.px, c.argb, (size_t)c.width * c.height * 4);
        len += (size_t)c.width * c.height * 4;
        s->cursor_sent = c.serial;
    }
    conn_send(s, RDP_MSG_CURSOR, &out, len, NULL, 0);
}

/** Lend the ready frame to the connection. */
static void send_frame(struct session *s)
{
    struct rdp_msg_frame m;
    const struct rdp_frame *f = &s->lent;
    int fds[RDP_MSG_MAX_FDS], nfds = 0, i;

    if (s->conn < 0 || s->lent_seq || s->cap->ops->acquire(s->cap, &s->lent) < 0)
        return;
    memset(&m, 0, sizeof(m));
    m.seq = f->seq;
    m.time_ns = f->time_ns;
    m.width = f->width;
    m.height = f->height;
    s->width = f->width;
    s->height = f->height;
    m.format = f->format;
    m.flags = f->flags;
    m.kind = (uint32_t)f->kind;
    if (f->kind == RDP_FRAME_DMABUF) {
        m.nplanes = (uint32_t)f->nplanes;
        m.modifier = f->modifier;
        for (i = 0; i < f->nplanes; i++) {
            m.offset[i] = f->plane[i].offset;
            m.pitch[i] = f->plane[i].pitch;
            fds[nfds++] = f->plane[i].fd;
        }
        if (f->fence_fd >= 0) {
            m.has_fence = 1;
            fds[nfds++] = f->fence_fd;
        }
    } else {
        m.stride = f->stride;
        m.mem_offset = f->mem_offset;
        m.mem_size = (uint64_t)f->stride * f->height;
        fds[nfds++] = f->memfd;
    }
    m.ndamage = (uint32_t)f->ndamage;
    for (i = 0; i < f->ndamage; i++) {
        m.damage[i][0] = f->damage[i].x;
        m.damage[i][1] = f->damage[i].y;
        m.damage[i][2] = f->damage[i].w;
        m.damage[i][3] = f->damage[i].h;
    }
    s->lent_seq = f->seq;
    conn_send(s, RDP_MSG_FRAME, &m, sizeof(m), fds, nfds);
}

/** Start or stop the sound's clock as the tone and the connection allow. */
static void update_audio(struct session *s)
{
    struct itimerspec its;

    memset(&its, 0, sizeof(its));
    if (s->conn >= 0 && s->conn_audio && memdesk_tone(s->desk)) {
        its.it_interval.tv_nsec = 1000000000L / (AUDIO_RATE / AUDIO_FRAMES);
        its.it_value = its.it_interval;
    }
    timerfd_settime(s->audio_timer, 0, &its, NULL);
}

/** Bridge asynchronous Wayland events and complete PCM samples. */
static int desktop_io(struct session *s)
{
    static const unsigned char silence[sizeof(s->pcm)];
    struct rdp_desktop *d = s->desktop;
    int events = d->ops->dispatch(d);

    if (events < 0)
        return events;
    if ((events & RDP_DESKTOP_CLIP) && s->conn_clip)
        conn_send(s, RDP_MSG_CLIP_OFFER, NULL, 0, NULL, 0);
    if (events & RDP_DESKTOP_AUDIO) {
        ssize_t n = d->ops->audio(d, s->pcm + s->pcm_len, sizeof(s->pcm) - s->pcm_len);

        if (n > 0) {
            s->pcm_len += (size_t)n;
            if (s->pcm_len == sizeof(s->pcm)) {
                if (s->conn_audio && memcmp(s->pcm, silence, sizeof(s->pcm)) != 0)
                    conn_send(s, RDP_MSG_AUDIO, s->pcm, sizeof(s->pcm), NULL, 0);
                s->pcm_len = 0;
            }
        }
    }
    return 0;
}

/** Send 20 ms of the tone. */
static void send_audio(struct session *s)
{
    int16_t pcm[AUDIO_FRAMES * 2];
    uint64_t ticks;
    int i;

    if (read(s->audio_timer, &ticks, sizeof(ticks)) != sizeof(ticks))
        return;
    for (i = 0; i < AUDIO_FRAMES; i++) {
        double t = (double)(s->audio_phase++) / AUDIO_RATE;
        int16_t v = (int16_t)(8000.0 * sin(2.0 * M_PI * AUDIO_TONE_HZ * t));

        pcm[2 * i] = v;
        pcm[2 * i + 1] = v;
    }
    conn_send(s, RDP_MSG_AUDIO, pcm, sizeof(pcm), NULL, 0);
}

/** Act on what the desktop reported. Returns 1 when the user logged out. */
static int desk_events(struct session *s)
{
    int e;

    if (s->desktop)
        return 0;
    e = memdesk_events(s->desk);

    if (e & MEMDESK_COPIED)
        conn_send(s, RDP_MSG_CLIP_OFFER, NULL, 0, NULL, 0);
    if (e & MEMDESK_TONE)
        update_audio(s);
    return (e & MEMDESK_LOGOUT) != 0;
}

/** Borrow the current text from the active desktop. */
static const char *clipboard(struct session *s, size_t *len)
{
    if (s->desktop)
        return s->desktop->ops->clipboard(s->desktop, len);
    return memdesk_clipboard(s->desk, len);
}

/** Take a connection's hello: its size, layout and wishes. */
static void handle_hello(struct session *s, const struct rdp_msg_hello *h)
{
    size_t clip_len;

    if (s->desktop) {
        if (s->width != (int)h->width || s->height != (int)h->height)
            s->desktop->ops->resize(s->desktop, h->width, h->height);
        s->desktop->ops->layout(s->desktop, rdp_layout_name(h->layout));
    } else {
        if (h->width && h->height && memdesk_resize(s->desk, h->width, h->height) < 0)
            fprintf(stderr, "rdp-session: cannot take the size %ux%u\n", h->width, h->height);
        memdesk_set_layout(s->desk, rdp_layout_name(h->layout));
    }
    s->conn_audio = (h->flags & RDP_HELLO_AUDIO) != 0;
    s->conn_clip = (h->flags & RDP_HELLO_CLIP) != 0;
    send_cursor(s);
    clipboard(s, &clip_len);
    if (clip_len && s->conn_clip)
        conn_send(s, RDP_MSG_CLIP_OFFER, NULL, 0, NULL, 0);
    if (s->desk)
        update_audio(s);
}

/** Handle one message of the connection. Returns 1 when the user logged out. */
static int conn_message(struct session *s, const struct rdp_msg *m)
{
    const void *b = m->body;
    struct rdp_desktop *d = s->desktop;

    switch (m->hdr.type) {
    case RDP_MSG_HELLO:
        if (rdp_msg_fits(m, sizeof(struct rdp_msg_hello)))
            handle_hello(s, b);
        break;
    case RDP_MSG_KEY:
        if (rdp_msg_fits(m, sizeof(struct rdp_msg_key))) {
            const struct rdp_msg_key *k = b;
            unsigned key = rdp_scancode_to_key(k->scancode, (k->flags & RDP_KEY_EXTENDED) != 0,
                                               (k->flags & RDP_KEY_EXTENDED1) != 0);

            if (key && d)
                d->ops->key(d, key, !(k->flags & RDP_KEY_UP));
            else if (key)
                memdesk_key(s->desk, key, !(k->flags & RDP_KEY_UP));
        }
        break;
    case RDP_MSG_UNICODE:
        if (rdp_msg_fits(m, sizeof(struct rdp_msg_unicode))) {
            const struct rdp_msg_unicode *u = b;

            if (!(u->flags & RDP_KEY_UP)) {
                if (d)
                    d->ops->unicode(d, u->code);
                else
                    memdesk_char(s->desk, u->code);
            }
        }
        break;
    case RDP_MSG_POINTER:
        if (rdp_msg_fits(m, sizeof(struct rdp_msg_pointer))) {
            const struct rdp_msg_pointer *p = b;

            if (d)
                d->ops->pointer(d, p, s->width, s->height);
            else
                memdesk_pointer(s->desk, p->x, p->y, p->buttons, p->wheel);
        }
        break;
    case RDP_MSG_SYNC:
        if (rdp_msg_fits(m, sizeof(struct rdp_msg_sync))) {
            uint32_t locks = ((const struct rdp_msg_sync *)b)->locks;

            if (d)
                d->ops->locks(d, locks);
            else
                memdesk_locks(s->desk, locks);
        }
        break;
    case RDP_MSG_REQUEST:
        if (rdp_msg_fits(m, sizeof(struct rdp_msg_request)))
            s->cap->ops->request(s->cap, (int)((const struct rdp_msg_request *)b)->full);
        break;
    case RDP_MSG_RELEASE:
        if (rdp_msg_fits(m, sizeof(struct rdp_msg_release)) && s->lent_seq &&
            ((const struct rdp_msg_release *)b)->seq == s->lent_seq) {
            s->cap->ops->release(s->cap, &s->lent, (int)((const struct rdp_msg_release *)b)->sent);
            s->lent_seq = 0;
        }
        break;
    case RDP_MSG_RESIZE:
        if (rdp_msg_fits(m, sizeof(struct rdp_msg_resize))) {
            const struct rdp_msg_resize *r = b;

            if (d) {
                d->ops->resize(d, r->width, r->height);
                break;
            }
            if (s->lent_seq) {
                s->cap->ops->release(s->cap, &s->lent, 0);
                s->lent_seq = 0;
            }
            memdesk_resize(s->desk, r->width, r->height);
        }
        break;
    case RDP_MSG_CLIP_OFFER:
        if (d)
            d->ops->clip_offer(d);
        conn_send(s, RDP_MSG_CLIP_ASK, NULL, 0, NULL, 0);
        break;
    case RDP_MSG_CLIP_ASK: {
        size_t len;
        const char *text = clipboard(s, &len);

        conn_send(s, RDP_MSG_CLIP_TEXT, text, len, NULL, 0);
        break;
    }
    case RDP_MSG_CLIP_TEXT:
        s->clip_in.max = 1 << 20;
        if (rdp_msg_gather(&s->clip_in, m) == 1) {
            if (d)
                d->ops->paste(d, (const char *)s->clip_in.data, s->clip_in.len);
            else
                memdesk_paste_source(s->desk, (const char *)s->clip_in.data, s->clip_in.len);
            rdp_msg_buf_reset(&s->clip_in);
        } else if (!(m->hdr.flags & RDP_MSG_MORE)) {
            rdp_msg_buf_reset(&s->clip_in);
        }
        break;
    case RDP_MSG_MIC:
        if (s->desk)
            memdesk_microphone(s->desk, m->hdr.len);
        break;
    case RDP_MSG_BYE:
        drop_conn(s, 0);
        break;
    default:
        fprintf(stderr, "rdp-session: an unknown message %u\n", m->hdr.type);
        break;
    }
    return desk_events(s);
}

/** Take a new connection, letting the one before go. */
static void accept_conn(struct session *s)
{
    struct timeval tv = {5, 0};
    int fd = accept4(LISTEN_FD, NULL, NULL, SOCK_CLOEXEC);

    if (fd < 0)
        return;
    /* A connection that stops reading is dropped, not waited for. */
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (s->conn >= 0) {
        fprintf(stderr, "rdp-session: a new connection takes the desktop\n");
        drop_conn(s, RDP_BYE_REPLACED);
    }
    s->conn = fd;
    s->cursor_sent = 0;
}

/** The packed Unifont beside the build, or the one the system stages. */
static const char *find_font(void)
{
    static char path[PATH_MAX];
    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);

    if (n > 0) {
        char *slash;

        exe[n] = '\0';
        slash = strrchr(exe, '/');
        if (slash) {
            *slash = '\0';
            if (snprintf(path, sizeof(path), "%s/../unifont/unifont.font", exe) <
                    (int)sizeof(path) &&
                access(path, R_OK) == 0)
                return path;
        }
    }
    return "/usr/share/term/unifont.font";
}

/** Serve connections until the user logs out or a signal ends it. */
static int serve(struct session *s, int sfd)
{
    for (;;) {
        struct pollfd p[6];
        int n = 0, i;

        p[n].fd = LISTEN_FD;
        p[n++].events = POLLIN;
        p[n].fd = s->cap->ops->get_fd(s->cap);
        p[n++].events = POLLIN;
        p[n].fd = s->audio_timer;
        p[n++].events = POLLIN;
        p[n].fd = sfd;
        p[n++].events = POLLIN;
        p[n].fd = s->desktop ? s->desktop->fd : -1;
        p[n++].events = POLLIN;
        p[n].fd = s->conn;
        p[n++].events = POLLIN;
        if (poll(p, (nfds_t)(s->conn >= 0 ? n : n - 1), -1) < 0) {
            if (errno == EINTR)
                continue;
            return 1;
        }
        if (p[3].revents) {
            struct signalfd_siginfo sig;

            if (read(sfd, &sig, sizeof(sig)) == sizeof(sig)) {
                if (sig.ssi_signo != SIGCHLD)
                    return 0;
                if (s->desktop && s->desktop->ops->children(s->desktop))
                    return 0;
            }
        }
        if (s->conn >= 0 && p[5].revents) {
            /* Input first, then frames: the pointer and keys are served at once. */
            for (i = 0; i < 64 && s->conn >= 0; i++) {
                int r = rdp_msg_recv(s->conn, &msg);

                if (r == -EAGAIN)
                    break;
                if (r <= 0) {
                    drop_conn(s, 0);
                    break;
                }
                if (conn_message(s, &msg)) {
                    rdp_msg_close_fds(&msg);
                    drop_conn(s, RDP_BYE_LOGOUT);
                    return 0;
                }
                rdp_msg_close_fds(&msg);
                if (!(poll(&p[5], 1, 0) > 0 && (p[5].revents & POLLIN)))
                    break;
            }
        }
        if (p[1].revents) {
            int bits = s->cap->ops->dispatch(s->cap);

            if (bits < 0) {
                fprintf(stderr, "rdp-session: capture: %s\n", strerror(-bits));
                return 1;
            }
            if (bits & RDP_CAPTURE_CURSOR)
                send_cursor(s);
            if (bits & RDP_CAPTURE_FRAME)
                send_frame(s);
        }
        if (p[2].revents)
            send_audio(s);
        if (p[0].revents) {
            accept_conn(s);
            if (s->desk)
                update_audio(s);
        }
        if (s->desktop && desktop_io(s) < 0)
            return 1;
    }
}

/** rdp-session [-d DESKTOP] */
int main(int argc, char **argv)
{
    struct session s;
    const char *desktop = "memory", *runtime = getenv("XDG_RUNTIME_DIR");
    struct passwd *pw = getpwuid(getuid());
    char size[32];
    sigset_t mask;
    int o, sfd, rc;

    while ((o = getopt(argc, argv, "d:")) != -1) {
        if (o == 'd')
            desktop = optarg;
        else
            return 2;
    }
    if (strcmp(desktop, "memory") != 0 && strcmp(desktop, "xfce") != 0) {
        fprintf(stderr, "rdp-session: %s: no such desktop\n", desktop);
        return 2;
    }
    memset(&s, 0, sizeof(s));
    s.conn = -1;
    s.audio_timer = -1;
    signal(SIGPIPE, SIG_IGN);
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGHUP);
    sigaddset(&mask, SIGCHLD);
    sigprocmask(SIG_BLOCK, &mask, NULL);
    sfd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
    if (sfd < 0)
        return 1;
    if (strcmp(desktop, "xfce") == 0) {
        rc = rdp_desktop_start(&s.desktop);
        if (rc < 0) {
            fprintf(stderr, "rdp-session: cannot start xfce: %s\n", strerror(-rc));
            return 1;
        }
        s.cap = s.desktop->capture;
    } else {
        snprintf(size, sizeof(size), "%dx%d", FIRST_W, FIRST_H);
        if (rdp_capture_memory.open(size, &s.cap) < 0)
            return 1;
        s.desk = memdesk_new(s.cap, find_font(), runtime, pw ? pw->pw_name : NULL);
        s.audio_timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
        if (!s.desk || s.audio_timer < 0)
            return 1;
    }
    fprintf(stderr, "rdp-session: the desktop of %s is up\n", pw ? pw->pw_name : "?");
    rc = serve(&s, sfd);
    fprintf(stderr, "rdp-session: the desktop of %s ends\n", pw ? pw->pw_name : "?");
    drop_conn(&s, rc ? RDP_BYE_ERROR : RDP_BYE_LOGOUT);
    if (s.desktop) {
        s.desktop->ops->close(s.desktop);
    } else {
        memdesk_free(s.desk);
        s.cap->ops->close(s.cap);
    }
    return rc;
}
