/*
 * session.c: rdp-session, a user's desktop for RDP. rdpd starts it as the
 * user with a listening socket on descriptor 3 and hands it each connection
 * of the user's; the desktop lives on between connections until the user
 * logs out, and a new connection takes it from the one before.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/timerfd.h>

#include "capture.h"
#include "cliptypes.h"
#include "desktop.h"
#include "keymap.h"
#include "memdesk.h"
#include "proto.h"
#include "start.h"

#ifdef RDP_HAVE_ENCODERS
#include "convert.h"
#endif

#define LISTEN_FD     3
/* The desktop's size before a client gives its own. */
#define FIRST_W       1024
#define FIRST_H       768
/* Sound goes in pieces of 20 ms at 48 kHz, two channels of 16 bits. */
#define AUDIO_RATE    48000
#define AUDIO_FRAMES  960
#define AUDIO_BYTES   (AUDIO_FRAMES * 2 * sizeof(int16_t))
#define AUDIO_TONE_HZ 440
/* The vain tries in a row to connect again to a compositor that runs, after
 * which the desktop ends. */
#define RECONNECTIONS 5
/* The silent pieces sent after a sound, which fill the connection's block. */
#define AUDIO_TAIL ((RDP_AUDIO_BLOCK_MS * (AUDIO_RATE / 1000) + AUDIO_FRAMES - 1) / AUDIO_FRAMES)

/** The session's state. */
struct session {
    struct rdp_capture *cap;
    struct memdesk *desk;
    struct rdp_desktop *desktop;
    int conn;          /* the connection's socket, or -1 */
    int conn_audio;    /* the connection plays sound */
    int conn_clip;     /* the connection shares its clipboard */
    int width, height; /* the size of the last frame */
    uint32_t scale;    /* the scale in percent the last client asked */
    uint64_t lent_seq; /* the frame lent to it, or 0 */
    struct rdp_frame lent;
    int lent_stale;    /* the source of that frame is closed */
    int asked;         /* the connection waits for a frame */
    int prepare;       /* the connection asks for an AVC420 view */
#ifdef RDP_HAVE_ENCODERS
    int nv12_fd;       /* of the reusable NV12 view, or -1 */
    uint8_t *nv12;
    size_t nv12_size;
    uint64_t nv12_seq; /* frame sequence converted into the view, or 0 */
    unsigned nv12_width, nv12_height;
#endif
    int dark;          /* the output went off, and no picture came since */
    uint64_t cursor_sent; /* the serial of the pointer image it has, or 0 */
    int audio_timer;
    uint64_t audio_phase; /* samples of the tone played */
    int audio_tail;       /* silent pieces still to send after a sound */
    unsigned char pcm[AUDIO_BYTES];
    size_t pcm_len;

    /* The client's clipboard, of which one kind at a time is asked for. */
    uint32_t clip_wanted;
    uint32_t clip_asked;
    int clip_stale; /* the client copied anew since it was asked */
    struct rdp_msg_buf clip_in;
    uint32_t clip_out; /* the kind of the desktop's that the client waits for */

    struct rdp_files files; /* what shows the client's files */
};

static struct rdp_msg msg;
static const unsigned char silence[AUDIO_BYTES];

/** Take back the frame lent to the connection, whose source may be closed. */
static void take_back(struct session *s, int sent)
{
    if (s->lent_seq && !s->lent_stale)
        s->cap->ops->release(s->cap, &s->lent, sent);
    s->lent_seq = 0;
    s->lent_stale = 0;
}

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
    take_back(s, 0);
    close(s->conn);
    s->conn = -1;
    s->asked = 0;
    s->prepare = 0;
    s->conn_audio = 0;
    s->audio_tail = 0;
    s->conn_clip = 0;
    s->cursor_sent = 0;
    s->clip_wanted = s->clip_asked = s->clip_out = 0;
    s->clip_stale = 0;
    if (s->desktop) {
        s->desktop->ops->clip_left(s->desktop);
        s->desktop->ops->reset_input(s->desktop);
    } else if (s->desk) {
        memdesk_reset_input(s->desk);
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

/** Tell the connection what the desktop's clipboard has. */
static void send_offer(struct session *s)
{
    struct rdp_msg_clip m = {0};
    size_t len;

    if (!s->conn_clip)
        return;
    if (s->desktop)
        m.kind = s->desktop->ops->clipboard(s->desktop);
    else if (memdesk_clipboard(s->desk, &len) && len)
        m.kind = RDP_CLIP_TEXT;
    conn_send(s, RDP_MSG_CLIP_OFFER, &m, sizeof(m), NULL, 0);
}

/** Send one kind of the desktop's clipboard, or nothing of it. */
static void send_clip(struct session *s, uint32_t kind, const char *data, size_t len)
{
    struct rdp_msg_clip m = {kind};
    int err;

    if (s->conn < 0)
        return;
    err = rdp_msg_send_head(s->conn, RDP_MSG_CLIP_DATA, 0, &m, sizeof(m), data, len);
    if (err) {
        fprintf(stderr, "rdp-session: the connection: %s\n", strerror(-err));
        drop_conn(s, 0);
    }
}

/** Ask for the next kind wanted of the client's clipboard. */
static void ask_clip(struct session *s)
{
    struct rdp_msg_clip m;

    if (s->conn < 0 || s->clip_asked || !s->clip_wanted)
        return;
    m.kind = s->clip_wanted & -s->clip_wanted;
    s->clip_wanted &= ~m.kind;
    s->clip_asked = m.kind;
    s->clip_stale = 0;
    conn_send(s, RDP_MSG_CLIP_ASK, &m, sizeof(m), NULL, 0);
}

/**
 * The client copied something. Its text is asked for at once, so that it can
 * be pasted after the client has left; the rest when a program wants it.
 */
static void client_copied(struct session *s, uint32_t kinds)
{
    s->clip_stale = 1;
    s->clip_wanted = kinds & RDP_CLIP_TEXT;
    if (s->desktop)
        s->desktop->ops->clip_offer(s->desktop, kinds);
    ask_clip(s);
}

/** A piece of what the client's clipboard was asked for came. */
static void client_data(struct session *s, const struct rdp_msg *m)
{
    const char *data;
    size_t len = 0;
    int r;

    s->clip_in.max = sizeof(struct rdp_msg_clip) + RDP_CLIP_IMAGE_MAX;
    r = rdp_msg_gather(&s->clip_in, m);
    if (r == 0)
        return;
    data = (const char *)s->clip_in.data + sizeof(struct rdp_msg_clip);
    if (r == 1 && s->clip_in.len > sizeof(struct rdp_msg_clip))
        len = s->clip_in.len - sizeof(struct rdp_msg_clip);
    if (s->clip_asked && !s->clip_stale) {
        if (s->desktop)
            s->desktop->ops->paste(s->desktop, s->clip_asked, len ? data : NULL, len);
        else if (s->clip_asked == RDP_CLIP_TEXT)
            memdesk_paste_source(s->desk, len ? data : "", len);
    }
    rdp_msg_buf_reset(&s->clip_in);
    s->clip_asked = 0;
    ask_clip(s);
}

/** The client wants one kind of the desktop's clipboard. */
static void client_asks(struct session *s, uint32_t kind)
{
    const char *text;
    size_t len;

    if (s->desktop) {
        s->clip_out = kind;
        s->desktop->ops->clip_fetch(s->desktop, kind);
        return;
    }
    text = memdesk_clipboard(s->desk, &len);
    send_clip(s, kind, text, kind == RDP_CLIP_TEXT ? len : 0);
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

#ifdef RDP_HAVE_ENCODERS
/** Free the session's converted picture after the connection gives it back. */
static void free_nv12(struct session *s)
{
    if (s->nv12)
        munmap(s->nv12, s->nv12_size);
    if (s->nv12_fd >= 0)
        close(s->nv12_fd);
    s->nv12 = NULL;
    s->nv12_fd = -1;
    s->nv12_seq = 0;
}

/** Convert a picture before the connection needs it, or let it use RGB. */
static int prepare_nv12(struct session *s, const struct rdp_frame *f)
{
    unsigned width = (f->width + 15) & ~15u, height = (f->height + 15) & ~15u;
    size_t ysize = (size_t)width * height, size = ysize * 3 / 2;
    struct rdp_damage damage = {0};
    struct rdp_nv12 view;
    int i;

    if ((f->width | f->height) & 1)
        return -1;
    if (!s->nv12 || s->nv12_width != width || s->nv12_height != height) {
        void *map;

        free_nv12(s);
        s->nv12_fd = memfd_create("rdp-nv12", MFD_CLOEXEC);
        if (s->nv12_fd < 0 || ftruncate(s->nv12_fd, (off_t)size) < 0 ||
            (map = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, s->nv12_fd, 0)) == MAP_FAILED) {
            free_nv12(s);
            return -1;
        }
        s->nv12 = map;
        s->nv12_size = size;
        s->nv12_width = width;
        s->nv12_height = height;
    }
    view = (struct rdp_nv12){s->nv12, s->nv12 + ysize, width, width};
    if (!s->nv12_seq || f->seq != s->nv12_seq + 1)
        rdp_damage_full(&damage);
    else
        rdp_nv12_damage(&damage, f, width, height);
    if (damage.full)
        rdp_pack_nv12(f, RDP_CODEC_AVC420, width, height, &view, NULL);
    else
        for (i = 0; i < damage.n; i++)
            rdp_pack_nv12_rect(f, RDP_CODEC_AVC420, width, &view, NULL, &damage.rect[i]);
    s->nv12_seq = f->seq;
    return s->nv12_fd;
}
#endif

/** Lend the ready frame to the connection. */
static void send_frame(struct session *s)
{
    struct rdp_msg_frame m;
    const struct rdp_frame *f = &s->lent;
    int fds[RDP_MSG_MAX_FDS], nfds = 0, i;

    if (s->conn < 0 || s->lent_seq || s->cap->ops->acquire(s->cap, &s->lent) < 0)
        return;
    if (s->dark)
        fprintf(stderr, "rdp-session: the output is on again\n");
    s->dark = s->asked = 0;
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
#ifdef RDP_HAVE_ENCODERS
        if (s->prepare) {
            int fd = prepare_nv12(s, f);

            if (fd >= 0)
                fds[nfds++] = fd;
        }
#endif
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

/**
 * Send one piece of sound, AUDIO_BYTES of PCM, to a connection that plays it.
 * A silent piece goes only within AUDIO_TAIL pieces of the last sound, which
 * fill the block the connection holds, so that the sound's end is heard at
 * once and not before the next sound; a desktop at rest sends nothing.
 */
static void send_pcm(struct session *s, const void *pcm)
{
    if (memcmp(pcm, silence, AUDIO_BYTES) != 0)
        s->audio_tail = AUDIO_TAIL;
    else if (s->audio_tail > 0)
        s->audio_tail--;
    else
        return;
    if (s->conn_audio)
        conn_send(s, RDP_MSG_AUDIO, pcm, AUDIO_BYTES, NULL, 0);
}

/**
 * Start or stop the sound's clock as the tone and the connection allow. A
 * stopped tone is followed by its tail of silence at once.
 */
static void update_audio(struct session *s)
{
    struct itimerspec its;
    int on = s->conn >= 0 && s->conn_audio && memdesk_tone(s->desk);

    memset(&its, 0, sizeof(its));
    if (on) {
        its.it_interval.tv_nsec = 1000000000L / (AUDIO_RATE / AUDIO_FRAMES);
        its.it_value = its.it_interval;
    }
    timerfd_settime(s->audio_timer, 0, &its, NULL);
    while (!on && s->audio_tail > 0)
        send_pcm(s, silence);
}

/** Bridge asynchronous Wayland events and complete PCM samples. */
static int desktop_io(struct session *s)
{
    struct rdp_desktop *d = s->desktop;
    int events = d->ops->dispatch(d);

    if (events < 0)
        return events;
    if (events & RDP_DESKTOP_CLIP)
        send_offer(s);
    if ((events & RDP_DESKTOP_FETCHED) && s->clip_out) {
        size_t len;
        char *data = d->ops->clip_data(d, &len);
        uint32_t kind = s->clip_out;

        s->clip_out = 0;
        send_clip(s, kind, data, len);
        free(data);
    }
    if (events & RDP_DESKTOP_WANTED) {
        s->clip_wanted |= d->ops->clip_wanted(d);
        ask_clip(s);
    }
    if (events & RDP_DESKTOP_AUDIO) {
        ssize_t n = d->ops->audio(d, s->pcm + s->pcm_len, sizeof(s->pcm) - s->pcm_len);

        if (n > 0) {
            s->pcm_len += (size_t)n;
            if (s->pcm_len == sizeof(s->pcm)) {
                send_pcm(s, s->pcm);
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
    send_pcm(s, pcm);
}

/** Act on what the desktop reported. Returns 1 when the user logged out. */
static int desk_events(struct session *s)
{
    int e;

    if (s->desktop)
        return 0;
    e = memdesk_events(s->desk);

    if (e & MEMDESK_COPIED)
        send_offer(s);
    if (e & MEMDESK_TONE)
        update_audio(s);
    return (e & MEMDESK_LOGOUT) != 0;
}

/** Take a connection's hello: its size, layout and wishes. */
static void handle_hello(struct session *s, const struct rdp_msg_hello *h)
{
    if (s->desktop) {
        if (s->width != (int)h->width || s->height != (int)h->height || s->scale != h->scale)
            s->desktop->ops->resize(s->desktop, h->width, h->height, h->scale);
        s->desktop->ops->layout(s->desktop, rdp_layout_name(h->layout));
    } else {
        if (h->width && h->height && memdesk_resize(s->desk, h->width, h->height, h->scale) < 0)
            fprintf(stderr, "rdp-session: cannot take the size %ux%u\n", h->width, h->height);
        memdesk_set_layout(s->desk, rdp_layout_name(h->layout));
    }
    s->scale = h->scale;
    s->conn_audio = (h->flags & RDP_HELLO_AUDIO) != 0;
    s->conn_clip = (h->flags & RDP_HELLO_CLIP) != 0;
    send_cursor(s);
    send_offer(s);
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
        if (rdp_msg_fits(m, sizeof(uint32_t))) {
            const struct rdp_msg_request *r = b;

            s->asked = 1;
            s->prepare = rdp_msg_fits(m, sizeof(*r)) && r->prepare;
            s->cap->ops->request(s->cap, (int)r->full);
        }
        break;
    case RDP_MSG_RELEASE:
        if (rdp_msg_fits(m, sizeof(struct rdp_msg_release)) && s->lent_seq &&
            ((const struct rdp_msg_release *)b)->seq == s->lent_seq)
            take_back(s, (int)((const struct rdp_msg_release *)b)->sent);
        break;
    case RDP_MSG_RESIZE:
        if (rdp_msg_fits(m, sizeof(struct rdp_msg_resize))) {
            const struct rdp_msg_resize *r = b;

            s->scale = r->scale;
            if (d) {
                d->ops->resize(d, r->width, r->height, r->scale);
                break;
            }
            take_back(s, 0);
            memdesk_resize(s->desk, r->width, r->height, r->scale);
        }
        break;
    case RDP_MSG_CLIP_OFFER:
        if (rdp_msg_fits(m, sizeof(struct rdp_msg_clip)))
            client_copied(s, ((const struct rdp_msg_clip *)b)->kind);
        break;
    case RDP_MSG_CLIP_ASK:
        if (rdp_msg_fits(m, sizeof(struct rdp_msg_clip)))
            client_asks(s, ((const struct rdp_msg_clip *)b)->kind);
        break;
    case RDP_MSG_CLIP_DATA:
        client_data(s, m);
        break;
    case RDP_MSG_FILES:
        if (m->hdr.nfds == 1) {
            rdp_files_give(&s->files, m->fds[0]);
            msg.fds[0] = -1;
        }
        break;
    case RDP_MSG_MIC:
        if (s->desk)
            memdesk_microphone(s->desk, m->hdr.len);
        break;
    case RDP_MSG_CURSOR_AGAIN:
        s->cursor_sent = 0;
        send_cursor(s);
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

/**
 * Handle one signal and return its RDP_BYE_* reason, or zero to keep serving.
 * SIGUSR1 moves the desktop to its next keyboard layout and SIGCHLD reaps;
 * the others end the session.
 */
static int session_signal(struct session *s, int sfd)
{
    struct signalfd_siginfo sig;

    if (read(sfd, &sig, sizeof(sig)) != sizeof(sig))
        return 0;
    if (sig.ssi_signo == SIGUSR1) {
        /* The panel's mark was clicked: the next keyboard layout. */
        if (s->desktop)
            s->desktop->ops->next_layout(s->desktop);
        return 0;
    }
    if (sig.ssi_signo != SIGCHLD)
        return RDP_BYE_CLOSED;
    rdp_files_reap(&s->files);
    return s->desktop ? s->desktop->ops->children(s->desktop) : 0;
}

/**
 * Learn after a Wayland failure whether the desktop ended. The compositor
 * closes its clients before it exits, and the session bus still has to pass
 * on its status, for which this waits a second. Returns the RDP_BYE_* reason
 * of the end, or 0 when the compositor, and every program with it, runs on.
 */
static int wait_desktop(struct session *s, int sfd)
{
    struct itimerspec limit = {.it_value.tv_sec = 1};
    struct pollfd p[2] = {{.fd = sfd, .events = POLLIN}, {.events = POLLIN}};
    int reason = s->desktop->ops->children(s->desktop);
    int ready;

    if (reason)
        return reason;
    p[1].fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    if (p[1].fd < 0)
        return 0;
    if (timerfd_settime(p[1].fd, 0, &limit, NULL) == 0) {
        for (;;) {
            ready = poll(p, 2, -1);
            if (ready < 0 && errno == EINTR)
                continue;
            if (ready <= 0)
                break;
            if (p[0].revents & POLLIN)
                reason = session_signal(s, sfd);
            if (reason || p[1].revents || !(p[0].revents & POLLIN))
                break;
        }
    }
    close(p[1].fd);
    return reason;
}

/**
 * Go on after the bridge to the compositor, or its capture, failed with
 * `err`. A desktop that still runs holds its user's unsaved work, so it is
 * connected to again, and a frame asked for before is asked of the new
 * capture; one that no try reaches ends, since no user could reach it
 * either. Returns 0, or the RDP_BYE_* reason the desktop ended.
 */
static int recover(struct session *s, int sfd, int err)
{
    int reason, vain = 0;

    while ((reason = wait_desktop(s, sfd)) == 0) {
        fprintf(stderr, "rdp-session: the compositor: %s\n", strerror(-err));
        if (vain++ == RECONNECTIONS)
            return RDP_BYE_ERROR;
        s->lent_stale = s->lent_seq != 0;
        err = s->desktop->ops->reconnect(s->desktop);
        s->cap = s->desktop->capture;
        if (err == 0) {
            fprintf(stderr, "rdp-session: connected to the compositor again\n");
            if (s->asked)
                s->cap->ops->request(s->cap, 1);
            return 0;
        }
    }
    return reason;
}

/**
 * Dispatch capture events. An output that went off, as by a power manager's
 * timer, is turned on again, since a remote desktop has no screen to save.
 * Returns 0, or the RDP_BYE_* reason the session ends.
 */
static int capture_io(struct session *s, int sfd)
{
    int bits = s->cap->ops->dispatch(s->cap);

    if (bits < 0 && s->desktop)
        return recover(s, sfd, bits);
    if (bits < 0) {
        fprintf(stderr, "rdp-session: capture: %s\n", strerror(-bits));
        return RDP_BYE_ERROR;
    }
    if (bits & RDP_CAPTURE_CURSOR)
        send_cursor(s);
    if (bits & RDP_CAPTURE_FRAME)
        send_frame(s);
    if ((bits & RDP_CAPTURE_OFF) && s->desktop) {
        if (!s->dark)
            fprintf(stderr, "rdp-session: the output is off; turning it on\n");
        s->dark = 1;
        s->desktop->ops->wake(s->desktop);
    }
    return 0;
}

/** Serve connections and return the RDP_BYE_* reason the session ends. */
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
        /* A read of the desktop's clipboard is given up in time. */
        if (poll(p, (nfds_t)(s->conn >= 0 ? n : n - 1), s->clip_out ? 1000 : -1) < 0) {
            /* Memory that is short may be had at the next call. */
            if (errno == EINTR || errno == ENOMEM || errno == EAGAIN)
                continue;
            return RDP_BYE_ERROR;
        }
        if (p[3].revents) {
            int reason = session_signal(s, sfd);

            if (reason)
                return reason;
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
                    return RDP_BYE_LOGOUT;
                }
                rdp_msg_close_fds(&msg);
                if (!(poll(&p[5], 1, 0) > 0 && (p[5].revents & POLLIN)))
                    break;
            }
        }
        if (p[1].revents) {
            int reason = capture_io(s, sfd);

            if (reason)
                return reason;
        }
        if (p[2].revents)
            send_audio(s);
        if (p[0].revents) {
            accept_conn(s);
            if (s->desk)
                update_audio(s);
        }
        if (s->desktop) {
            int err = desktop_io(s), reason = err < 0 ? recover(s, sfd, err) : 0;

            if (reason)
                return reason;
        }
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
    int o, sfd, rc, reason;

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
#ifdef RDP_HAVE_ENCODERS
    s.nv12_fd = -1;
#endif
    s.conn = -1;
    rdp_files_init(&s.files);
    s.audio_timer = -1;
    signal(SIGPIPE, SIG_IGN);
    sigemptyset(&mask);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGHUP);
    sigaddset(&mask, SIGCHLD);
    sigaddset(&mask, SIGUSR1);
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
    reason = serve(&s, sfd);
    fprintf(stderr, "rdp-session: the desktop of %s ends\n", pw ? pw->pw_name : "?");
    drop_conn(&s, reason);
#ifdef RDP_HAVE_ENCODERS
    free_nv12(&s);
#endif
    rdp_files_stop(&s.files);
    if (s.desktop) {
        s.desktop->ops->close(s.desktop);
    } else {
        memdesk_free(s.desk);
        s.cap->ops->close(s.cap);
    }
    return reason == RDP_BYE_ERROR;
}
