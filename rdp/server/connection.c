/*
 * connection.c: rdp-connection, the process of one RDP client. rdpd starts
 * it as an unprivileged account with the client's socket and a control
 * socket to rdpd; it speaks the protocol with FreeRDP, forwards the
 * client's NTLMv2 response to rdpd to check, and once the client has logged
 * on carries frames, input, the pointer, sound, the clipboard and the client's
 * files between the client and the user's session.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/prctl.h>
#include <sys/socket.h>

#include <freerdp/channels/channels.h>
#include <freerdp/channels/drdynvc.h>
#include <freerdp/channels/wtsvc.h>
#include <freerdp/crypto/certificate.h>
#include <freerdp/crypto/privatekey.h>
#include <freerdp/pointer.h>
#include <winpr/ssl.h>
#include <winpr/string.h>
#include <winpr/synch.h>

#include "conn.h"
#include "tcp.h"

#define CLIENT_FD 3 /* the client's TCP socket, from rdpd */
#define CTL_FD    4 /* the control socket to rdpd */

/* How long rdpd and the session have to answer. A wrong password's answer
 * comes a second late on purpose. */
#define ANSWER_MS     30000
/* How long a client that announced the graphics pipeline has to open it
 * before it gets bitmaps. */
#define GFX_WAIT_NS   5000000000ULL
/* How long output the client takes nothing of may wait before it goes. */
#define BLOCKED_NS    30000000000ULL

static uint64_t activated_ns;

/** Nanoseconds of the monotonic clock. */
uint64_t conn_now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/** Log a line about this connection to stderr, which rdpd's log takes. */
void conn_log(struct conn *c, const char *fmt, ...)
{
    char line[512];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fprintf(stderr, "rdp-connection: %d%s%s: %s\n", (int)getpid(), c && c->user[0] ? " " : "",
            c ? c->user : "", line);
}

/** Whether `fd` has something to read now. */
static int readable(int fd)
{
    struct pollfd p = {.fd = fd, .events = POLLIN};

    return poll(&p, 1, 0) > 0;
}

/**
 * Receive one message from `fd`, waiting at most `ms`. Returns 1, 0 at the
 * end of the stream, -ETIMEDOUT, or -errno.
 */
int conn_wait_msg(int fd, struct rdp_msg *m, int ms)
{
    struct pollfd p = {.fd = fd, .events = POLLIN};
    int r;

    do
        r = poll(&p, 1, ms);
    while (r < 0 && errno == EINTR);
    if (r < 0)
        return -errno;
    if (r == 0)
        return -ETIMEDOUT;
    return rdp_msg_recv(fd, m);
}

/** Send a message to the session. Returns 0 or -errno. */
int conn_send_session(struct conn *c, uint32_t type, const void *body, size_t len)
{
    if (c->sess < 0)
        return -ENOTCONN;
    return rdp_msg_send(c->sess, type, body, len, NULL, 0);
}

/**
 * Read the setup rdpd sends first: a SETUP and two PEM files, the
 * certificate chain and its key. Returns 0 with both set, or -1.
 */
static int read_setup(struct conn *c, char **cert, char **key)
{
    struct rdp_msg_buf b[2];
    int which = 0, i;

    memset(b, 0, sizeof(b));
    b[0].max = b[1].max = 1 << 20;
    while (which < 2) {
        int r = conn_wait_msg(c->ctl, c->msg, ANSWER_MS);

        if (r <= 0)
            goto fail;
        rdp_msg_close_fds(c->msg);
        if (c->msg->hdr.type == RDP_MSG_SETUP) {
            const struct rdp_msg_setup *s = (const void *)c->msg->body;

            if (c->graphics.fps || !rdp_msg_fits(c->msg, sizeof(*s)) ||
                (s->fps != 30 && s->fps != 60))
                goto fail;
            c->graphics.fps = s->fps;
            c->link.enabled = s->udp != 0;
            c->clip.ways = s->clip & (RDP_CLIP_IN | RDP_CLIP_OUT);
            continue;
        }
        if (c->msg->hdr.type != RDP_MSG_PEM || !c->graphics.fps)
            goto fail;
        r = rdp_msg_gather(&b[which], c->msg);
        if (r < 0)
            goto fail;
        which += r;
    }
    for (i = 0; i < 2; i++) {
        char *s = malloc(b[i].len + 1);

        if (!s)
            goto fail;
        memcpy(s, b[i].data, b[i].len);
        s[b[i].len] = '\0';
        *(i == 0 ? cert : key) = s;
    }
    explicit_bzero(b[1].data, b[1].len);
    rdp_msg_buf_reset(&b[0]);
    rdp_msg_buf_reset(&b[1]);
    return 0;
fail:
    if (b[1].data)
        explicit_bzero(b[1].data, b[1].len);
    rdp_msg_buf_reset(&b[0]);
    rdp_msg_buf_reset(&b[1]);
    return -1;
}

/** A string of an SSPI identity, a name or the password, in UTF-8, into `out`
 * of `size` bytes. */
static int identity_text(const UINT16 *name, ULONG len, ULONG flags, char *out, size_t size)
{
    out[0] = '\0';
    if (!name || len == 0)
        return 0;
    if (flags & SEC_WINNT_AUTH_IDENTITY_ANSI) {
        if (len >= size)
            return -1;
        memcpy(out, name, len);
        out[len] = '\0';
        return 0;
    }
    if (ConvertWCharNToUtf8((const WCHAR *)name, len, out, size) < 0)
        return -1;
    return 0;
}

/**
 * Check the client's NTLMv2 response through rdpd, FreeRDP's
 * SspiNtlmSessionKeyCallback. Only rdpd holds the user's NT hash; it answers
 * with the SessionBaseKey, which the rest of NTLM needs, or a refusal, a
 * second late.
 */
static SECURITY_STATUS on_ntlm_response(void *arg, const SEC_WINNT_AUTH_IDENTITY *id,
                                        const SecBuffer *proof, const BYTE *ntproofstr,
                                        BYTE *basekey)
{
    freerdp_peer *peer = arg;
    struct conn *c = (struct conn *)peer->context;
    struct rdp_msg_check *q;
    struct rdp_msg_checked *a;
    SECURITY_STATUS status = SEC_E_LOGON_DENIED;
    int r;

    if (c->checked || !proof || proof->cbBuffer > sizeof(q->proof))
        return SEC_E_LOGON_DENIED;
    q = calloc(1, sizeof(*q));
    if (!q)
        return SEC_E_INSUFFICIENT_MEMORY;
    if (identity_text(id->User, id->UserLength, id->Flags, q->user, sizeof(q->user)) < 0 ||
        identity_text(id->Domain, id->DomainLength, id->Flags, q->domain, sizeof(q->domain)) < 0)
        goto out;
    memcpy(q->ntproofstr, ntproofstr, sizeof(q->ntproofstr));
    memcpy(q->proof, proof->pvBuffer, proof->cbBuffer);
    q->proof_len = proof->cbBuffer;
    if (rdp_msg_send(c->ctl, RDP_MSG_CHECK, q, sizeof(*q), NULL, 0) < 0)
        goto out;
    r = conn_wait_msg(c->ctl, c->msg, ANSWER_MS);
    if (r <= 0 || c->msg->hdr.type != RDP_MSG_CHECKED || !rdp_msg_fits(c->msg, sizeof(*a))) {
        conn_log(c, "rdpd gave no answer to a logon");
        goto out;
    }
    rdp_msg_close_fds(c->msg);
    a = (struct rdp_msg_checked *)c->msg->body;
    if (a->ok == 1) {
        memcpy(basekey, a->basekey, 16);
        a->user[sizeof(a->user) - 1] = '\0';
        snprintf(c->user, sizeof(c->user), "%s", a->user);
        c->perms = a->perms;
        c->checked = 1;
        status = SEC_E_OK;
    } else {
        conn_log(c, "denied %s", q->user);
    }
    explicit_bzero(a, sizeof(*a));
out:
    explicit_bzero(q, sizeof(*q));
    free(q);
    return status;
}

/** The user part of a name a client typed, without a domain. */
static const char *bare_user(const char *name)
{
    const char *p = strchr(name, '\\');

    return p ? p + 1 : name;
}

/**
 * FreeRDP's Logon, after the network-level authentication: agree only when
 * rdpd accepted the response and the credentials the client delegated name
 * the same user. Their password is kept in `c` for the request for the
 * session, by which a new session opens the login keyring, and wiped where
 * FreeRDP holds it.
 */
static BOOL on_logon(freerdp_peer *peer, const SEC_WINNT_AUTH_IDENTITY *identity, BOOL automatic)
{
    struct conn *c = (struct conn *)peer->context;
    rdpSettings *s = peer->context->settings;
    const char *name = freerdp_settings_get_string(s, FreeRDP_Username);
    const char *pw = freerdp_settings_get_string(s, FreeRDP_Password);
    char user[RDP_NAME_MAX];
    BOOL ok = automatic && c->checked;

    if (identity && identity->Password && identity->PasswordLength) {
        if (ok && identity_text(identity->Password, identity->PasswordLength, identity->Flags,
                                c->password, sizeof(c->password)) < 0)
            explicit_bzero(c->password, sizeof(c->password));
        explicit_bzero(identity->Password, identity->PasswordLength *
                                          (identity->Flags & SEC_WINNT_AUTH_IDENTITY_ANSI
                                               ? 1
                                               : sizeof(WCHAR)));
    }
    if (pw) {
        if (ok && !c->password[0] && strlen(pw) < sizeof(c->password))
            strcpy(c->password, pw);
        explicit_bzero((char *)pw, strlen(pw));
        (void)!freerdp_settings_set_string(s, FreeRDP_Password, NULL);
    }
    if (ok && name && name[0]) {
        char *at;

        snprintf(user, sizeof(user), "%s", bare_user(name));
        at = strchr(user, '@');
        if (at)
            *at = '\0';
        if (strcmp(user, c->user) != 0) {
            conn_log(c, "the delegated credentials name %s", user);
            ok = FALSE;
        }
    }
    if (!ok)
        explicit_bzero(c->password, sizeof(c->password));
    c->logged_on = ok;
    return ok;
}

/** Clamp and round a client dimension to an even desktop size for AVC420. */
static uint32_t desktop_size(uint32_t v)
{
    return v < 200 ? 200 : v > 8192 ? 8192 : v & ~1U;
}

/** Handle the session's pointer: its image, its place and whether it shows. */
static void session_cursor(struct conn *c, const struct rdp_msg *m)
{
    rdpUpdate *update = c->ctx.update;
    const struct rdp_msg_cursor *cur;
    int r = rdp_msg_gather(&c->cursor_buf, m);

    if (r < 0) {
        rdp_msg_buf_reset(&c->cursor_buf);
        return;
    }
    if (r == 0)
        return;
    if (c->cursor_buf.len < sizeof(*cur))
        goto done;
    cur = (const void *)c->cursor_buf.data;
    if (!c->activated)
        goto done;
    if (!cur->visible) {
        POINTER_SYSTEM_UPDATE sys = {.type = SYSPTR_NULL};

        if (c->cursor_visible)
            (void)!update->pointer->PointerSystem(&c->ctx, &sys);
        c->cursor_visible = 0;
        goto done;
    }
    if (cur->has_image && cur->width > 0 && cur->height > 0 && cur->width <= 384 &&
        cur->height <= 384 &&
        c->cursor_buf.len >= sizeof(*cur) + (size_t)cur->width * cur->height * 4) {
        const uint32_t *argb = (const void *)(c->cursor_buf.data + sizeof(*cur));
        uint32_t w = cur->width, h = cur->height, y, x;
        size_t xor_len = (size_t)w * h * 4, and_stride = ((w + 15) / 16) * 2;
        size_t and_len = and_stride * h;
        uint8_t *xor_mask = malloc(xor_len), *and_mask = calloc(1, and_len);

        if (xor_mask && and_mask) {
            /* The masks go from the bottom row up; with 32 bits the alpha
             * of the XOR mask draws, and the AND mask is all zero. */
            for (y = 0; y < h; y++)
                for (x = 0; x < w; x++) {
                    uint32_t p = argb[(h - 1 - y) * w + x];
                    uint8_t *d = xor_mask + ((size_t)y * w + x) * 4;

                    d[0] = (uint8_t)p;
                    d[1] = (uint8_t)(p >> 8);
                    d[2] = (uint8_t)(p >> 16);
                    d[3] = (uint8_t)(p >> 24);
                }
            if (w <= 96 && h <= 96) {
                POINTER_NEW_UPDATE pn;

                memset(&pn, 0, sizeof(pn));
                pn.xorBpp = 32;
                pn.colorPtrAttr.cacheIndex = 0;
                pn.colorPtrAttr.hotSpotX = (UINT16)cur->hot_x;
                pn.colorPtrAttr.hotSpotY = (UINT16)cur->hot_y;
                pn.colorPtrAttr.width = (UINT16)w;
                pn.colorPtrAttr.height = (UINT16)h;
                pn.colorPtrAttr.lengthAndMask = (UINT16)and_len;
                pn.colorPtrAttr.lengthXorMask = (UINT16)xor_len;
                pn.colorPtrAttr.xorMaskData = xor_mask;
                pn.colorPtrAttr.andMaskData = and_mask;
                (void)!update->pointer->PointerNew(&c->ctx, &pn);
            } else if (freerdp_settings_get_uint32(c->ctx.settings, FreeRDP_LargePointerFlag)) {
                POINTER_LARGE_UPDATE pl;

                memset(&pl, 0, sizeof(pl));
                pl.xorBpp = 32;
                pl.cacheIndex = 0;
                pl.hotSpotX = (UINT16)cur->hot_x;
                pl.hotSpotY = (UINT16)cur->hot_y;
                pl.width = (UINT16)w;
                pl.height = (UINT16)h;
                pl.lengthAndMask = (UINT32)and_len;
                pl.lengthXorMask = (UINT32)xor_len;
                pl.xorMaskData = xor_mask;
                pl.andMaskData = and_mask;
                (void)!update->pointer->PointerLarge(&c->ctx, &pl);
            }
            c->cursor_visible = 1;
        }
        free(xor_mask);
        free(and_mask);
    } else if (!c->cursor_visible) {
        POINTER_SYSTEM_UPDATE sys = {.type = SYSPTR_DEFAULT};

        (void)!update->pointer->PointerSystem(&c->ctx, &sys);
        c->cursor_visible = 1;
    }
    /* Move the client's pointer only when the desktop moved it, not to
     * echo where the client already put it. */
    if (cur->x != c->client_x || cur->y != c->client_y) {
        POINTER_POSITION_UPDATE pos = {.xPos = (UINT32)(cur->x < 0 ? 0 : cur->x),
                                       .yPos = (UINT32)(cur->y < 0 ? 0 : cur->y)};

        (void)!update->pointer->PointerPosition(&c->ctx, &pos);
        c->client_x = cur->x;
        c->client_y = cur->y;
    }
done:
    rdp_msg_buf_reset(&c->cursor_buf);
}

/** Act on one message from the session. */
static void session_dispatch(struct conn *c, struct rdp_msg *m)
{
    switch (m->hdr.type) {
    case RDP_MSG_FRAME:
        if (c->frame.lent) {
            conn_log(c, "the session lent a second frame");
            c->bye = RDP_BYE_ERROR;
            break;
        }
        if (frame_map(c, m, &c->frame) < 0) {
            conn_log(c, "a frame that cannot be mapped");
            c->bye = RDP_BYE_ERROR;
        }
        /* A whole frame after a request for the picture again is that
         * picture; a change that came first ended the sharpening. */
        c->frame.pass = c->sharpen_asked && (c->frame.f.flags & RDP_FRAME_FULL) &&
                        !(c->frame.f.flags & RDP_FRAME_RESIZE);
        c->sharpen_asked = 0;
        c->requested = 0;
        break;
    case RDP_MSG_CURSOR:
        session_cursor(c, m);
        break;
    case RDP_MSG_CLIP_OFFER:
    case RDP_MSG_CLIP_ASK:
    case RDP_MSG_CLIP_DATA:
        clip_from_session(c, m);
        break;
    case RDP_MSG_AUDIO:
        sound_play(c, m->body, m->hdr.len);
        break;
    case RDP_MSG_BYE: {
        const struct rdp_msg_bye *b = (const void *)m->body;

        c->bye = rdp_msg_fits(m, sizeof(*b)) && b->reason ? (int)b->reason : RDP_BYE_ERROR;
        break;
    }
    default:
        break;
    }
    rdp_msg_close_fds(m);
}

/**
 * Ask rdpd for the user's session, introduce the client to it and wait for
 * its first frame, whose size the client is then told. Returns 0 or -1.
 */
static int attach(struct conn *c)
{
    rdpSettings *s = c->ctx.settings;
    struct rdp_msg_attach q;
    struct rdp_msg_hello h;
    struct rdp_msg_request req = {.full = 1};
    const struct rdp_msg_attached *a;
    const char *shell = freerdp_settings_get_string(s, FreeRDP_AlternateShell);
    const char *host = freerdp_settings_get_string(s, FreeRDP_ClientHostname);
    struct timeval tv = {.tv_sec = 5};
    uint64_t deadline;
    int r;

    memset(&q, 0, sizeof(q));
    q.width = desktop_size(freerdp_settings_get_uint32(s, FreeRDP_DesktopWidth));
    q.height = desktop_size(freerdp_settings_get_uint32(s, FreeRDP_DesktopHeight));
    q.layout = freerdp_settings_get_uint32(s, FreeRDP_KeyboardLayout);
    if (shell && strcmp(shell, "screen") == 0)
        q.flags |= RDP_ATTACH_SCREEN;
    snprintf(q.client, sizeof(q.client), "%s", host ? host : "");
    memcpy(q.password, c->password, sizeof(q.password));
    explicit_bzero(c->password, sizeof(c->password));
    r = rdp_msg_send(c->ctl, RDP_MSG_ATTACH, &q, sizeof(q), NULL, 0);
    explicit_bzero(q.password, sizeof(q.password));
    if (r < 0)
        return -1;
    r = conn_wait_msg(c->ctl, c->msg, ANSWER_MS);
    if (r <= 0 || c->msg->hdr.type != RDP_MSG_ATTACHED || !rdp_msg_fits(c->msg, sizeof(*a))) {
        conn_log(c, "rdpd gave no session");
        rdp_msg_close_fds(c->msg);
        return -1;
    }
    a = (const void *)c->msg->body;
    if (a->ok != 1 || c->msg->hdr.nfds != 1) {
        conn_log(c, "no session: %.*s", (int)sizeof(a->reason), a->reason);
        rdp_msg_close_fds(c->msg);
        return -1;
    }
    c->sess = c->msg->fds[0];
    setsockopt(c->sess, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    c->sess_event = CreateFileDescriptorEventA(NULL, FALSE, FALSE, c->sess, WINPR_FD_READ);
    if (!c->sess_event)
        return -1;

    memset(&h, 0, sizeof(h));
    h.width = q.width;
    h.height = q.height;
    h.layout = q.layout;
    h.scale = freerdp_settings_get_uint32(s, FreeRDP_DesktopScaleFactor);
    if (h.scale < RDP_SCALE_NONE || h.scale > RDP_SCALE_MAX)
        h.scale = RDP_SCALE_NONE;
    h.flags = RDP_HELLO_AUDIO | (c->clip.ways ? RDP_HELLO_CLIP : 0);
    memcpy(h.client, q.client, sizeof(h.client));
    if (conn_send_session(c, RDP_MSG_HELLO, &h, sizeof(h)) < 0 ||
        conn_send_session(c, RDP_MSG_REQUEST, &req, sizeof(req)) < 0 || files_start(c) < 0)
        return -1;
    c->requested = 1;
    deadline = conn_now_ns() + (uint64_t)ANSWER_MS * 1000000ULL;
    while (!c->frame.lent && !c->bye) {
        uint64_t now = conn_now_ns();

        if (now >= deadline)
            break;
        r = conn_wait_msg(c->sess, c->msg, (int)((deadline - now) / 1000000ULL) + 1);
        if (r <= 0)
            break;
        session_dispatch(c, c->msg);
    }
    if (!c->frame.lent) {
        conn_log(c, "the session sent no first frame");
        return -1;
    }
    /* The client is told the desktop's size, which may not be the one it
     * asked for; the frame goes again in full once the client is active. */
    (void)!freerdp_settings_set_uint32(s, FreeRDP_DesktopWidth, c->frame.f.width);
    (void)!freerdp_settings_set_uint32(s, FreeRDP_DesktopHeight, c->frame.f.height);
    frame_release(c, &c->frame, 0);
    c->want_full = 1;
    conn_log(c, "attached to the session, %ux%u", c->frame.f.width, c->frame.f.height);
    return 0;
}

/** FreeRDP's PostConnect: the client's details are known; find its session. */
static BOOL on_post_connect(freerdp_peer *peer)
{
    struct conn *c = (struct conn *)peer->context;
    rdpSettings *s = peer->context->settings;

    if (!c->logged_on)
        return FALSE;
    conn_log(c, "client %s, %ux%u, %u bits, keyboard 0x%04x",
             freerdp_settings_get_string(s, FreeRDP_ClientHostname)
                 ? freerdp_settings_get_string(s, FreeRDP_ClientHostname)
                 : "",
             freerdp_settings_get_uint32(s, FreeRDP_DesktopWidth),
             freerdp_settings_get_uint32(s, FreeRDP_DesktopHeight),
             freerdp_settings_get_uint32(s, FreeRDP_ColorDepth),
             freerdp_settings_get_uint32(s, FreeRDP_KeyboardLayout));
    if (freerdp_settings_get_uint32(s, FreeRDP_ColorDepth) < 32 &&
        !freerdp_settings_get_bool(s, FreeRDP_SupportGraphicsPipeline)) {
        conn_log(c, "the client takes neither 32-bit colour nor the graphics pipeline");
        return FALSE;
    }
    if (!freerdp_settings_get_bool(s, FreeRDP_SupportGraphicsPipeline))
        conn_log(c, "the client has no graphics pipeline; bitmaps");
    return attach(c) == 0;
}

/** FreeRDP's Activate: the client draws now, after a resize too. */
static BOOL on_activate(freerdp_peer *peer)
{
    struct conn *c = (struct conn *)peer->context;
    rdpSettings *s = peer->context->settings;

    if (c->sess < 0)
        return FALSE;
    c->activated = 1;
    c->want_full = 1;
    c->cursor_visible = 0;
    c->graphics.width = freerdp_settings_get_uint32(s, FreeRDP_DesktopWidth);
    c->graphics.height = freerdp_settings_get_uint32(s, FreeRDP_DesktopHeight);
    if (!activated_ns)
        activated_ns = conn_now_ns();
    /* The pointer that came before, the hello's among them, was not shown;
     * the client needs its image again after every activation. */
    (void)conn_send_session(c, RDP_MSG_CURSOR_AGAIN, NULL, 0);
    if (c->sound.snd && !c->sound.snd_opened)
        sound_open(c);
    if (c->clip.ctx && !c->clip.opened)
        clip_open(c);
    drives_open(c);
    return TRUE;
}

/** Send a key to the session by its scan code. */
static BOOL on_key(rdpInput *input, UINT16 flags, UINT8 code)
{
    struct conn *c = (struct conn *)input->context;
    struct rdp_msg_key k = {.scancode = code};

    if (flags & KBD_FLAGS_RELEASE)
        k.flags |= RDP_KEY_UP;
    if (flags & KBD_FLAGS_EXTENDED)
        k.flags |= RDP_KEY_EXTENDED;
    if (flags & KBD_FLAGS_EXTENDED1)
        k.flags |= RDP_KEY_EXTENDED1;
    link_input(c, LINK_KEYBOARD);
    conn_send_session(c, RDP_MSG_KEY, &k, sizeof(k));
    return TRUE;
}

/** Send a character typed by its code, as an input method does. */
static BOOL on_unicode(rdpInput *input, UINT16 flags, UINT16 code)
{
    struct conn *c = (struct conn *)input->context;
    struct rdp_msg_unicode u = {.code = code, .flags = flags & KBD_FLAGS_RELEASE ? RDP_KEY_UP : 0};

    link_input(c, LINK_KEYBOARD);
    conn_send_session(c, RDP_MSG_UNICODE, &u, sizeof(u));
    return TRUE;
}

/** The signed rotation of a wheel event, in 120ths of a notch. */
static int32_t wheel_rotation(UINT16 flags)
{
    int32_t v = flags & 0xff;

    return flags & PTR_FLAGS_WHEEL_NEGATIVE ? v - 256 : v;
}

/** Send the pointer's state after an event. */
static void send_pointer(struct conn *c, int32_t wheel, int32_t hwheel)
{
    struct rdp_msg_pointer p = {.x = c->client_x,
                                .y = c->client_y,
                                .buttons = c->buttons,
                                .wheel = wheel,
                                .hwheel = hwheel};

    link_input(c, LINK_POINTER);
    conn_send_session(c, RDP_MSG_POINTER, &p, sizeof(p));
}

/** A pointer event: a move, a button of the three, or a wheel. */
static BOOL on_mouse(rdpInput *input, UINT16 flags, UINT16 x, UINT16 y)
{
    struct conn *c = (struct conn *)input->context;
    static const struct {
        UINT16 flag;
        uint32_t button;
    } buttons[] = {{PTR_FLAGS_BUTTON1, RDP_BUTTON_LEFT},
                   {PTR_FLAGS_BUTTON2, RDP_BUTTON_RIGHT},
                   {PTR_FLAGS_BUTTON3, RDP_BUTTON_MIDDLE}};
    size_t i;

    if (flags & PTR_FLAGS_WHEEL) {
        /* Up, away from the user, is positive on the wire. */
        send_pointer(c, -wheel_rotation(flags), 0);
        return TRUE;
    }
    if (flags & PTR_FLAGS_HWHEEL) {
        send_pointer(c, 0, wheel_rotation(flags));
        return TRUE;
    }
    c->client_x = x;
    c->client_y = y;
    for (i = 0; i < sizeof(buttons) / sizeof(buttons[0]); i++)
        if (flags & buttons[i].flag) {
            if (flags & PTR_FLAGS_DOWN)
                c->buttons |= buttons[i].button;
            else
                c->buttons &= ~buttons[i].button;
        }
    send_pointer(c, 0, 0);
    return TRUE;
}

/** The fourth and fifth buttons, back and forward. */
static BOOL on_extended_mouse(rdpInput *input, UINT16 flags, UINT16 x, UINT16 y)
{
    struct conn *c = (struct conn *)input->context;
    uint32_t b = 0;

    if (flags & PTR_XFLAGS_BUTTON1)
        b = RDP_BUTTON_X1;
    else if (flags & PTR_XFLAGS_BUTTON2)
        b = RDP_BUTTON_X2;
    c->client_x = x;
    c->client_y = y;
    if (flags & PTR_XFLAGS_DOWN)
        c->buttons |= b;
    else
        c->buttons &= ~b;
    send_pointer(c, 0, 0);
    return TRUE;
}

/** The client's lock keys, when its window gains focus. */
static BOOL on_sync(rdpInput *input, UINT32 flags)
{
    struct conn *c = (struct conn *)input->context;
    struct rdp_msg_sync s = {.locks = 0};

    if (flags & KBD_SYNC_SCROLL_LOCK)
        s.locks |= RDP_LOCK_SCROLL;
    if (flags & KBD_SYNC_NUM_LOCK)
        s.locks |= RDP_LOCK_NUM;
    if (flags & KBD_SYNC_CAPS_LOCK)
        s.locks |= RDP_LOCK_CAPS;
    if (flags & KBD_SYNC_KANA_LOCK)
        s.locks |= RDP_LOCK_KANA;
    conn_send_session(c, RDP_MSG_SYNC, &s, sizeof(s));
    return TRUE;
}

/** The client asks for parts of the screen again. */
static BOOL on_refresh(rdpContext *context, BYTE count, const RECTANGLE_16 *areas)
{
    (void)count;
    (void)areas;
    ((struct conn *)context)->want_full = 1;
    return TRUE;
}

/** The client's window was minimised, or shows again. */
static BOOL on_suppress(rdpContext *context, BYTE allow, const RECTANGLE_16 *area)
{
    struct conn *c = (struct conn *)context;

    (void)area;
    c->suppressed = !allow;
    if (allow)
        c->want_full = 1;
    return TRUE;
}

/** FreeRDP's ContextNew: the connection's state, and its channels. */
static BOOL conn_context_new(freerdp_peer *peer, rdpContext *context)
{
    struct conn *c = (struct conn *)context;

    c->peer = peer;
    c->ctl = CTL_FD;
    c->sess = -1;
    c->files.sock = -1;
    c->files.next_id = 1;
    pthread_mutex_init(&c->files.lock, NULL);
    c->msg = malloc(sizeof(*c->msg));
    if (!c->msg)
        return FALSE;
    c->cursor_buf.max = 4 << 20;
    c->vcm = WTSOpenServerA((LPSTR)context);
    if (!c->vcm || c->vcm == INVALID_HANDLE_VALUE)
        return FALSE;
    if (video_init(c) < 0 || clip_init(c) < 0 || sound_init(c) < 0 || disp_init(c) < 0)
        return FALSE;
    return TRUE;
}

/** FreeRDP's ContextFree. */
static void conn_context_free(freerdp_peer *peer, rdpContext *context)
{
    struct conn *c = (struct conn *)context;

    (void)peer;
    if (c->frame.lent)
        frame_release(c, &c->frame, 0);
    frame_unmap_all(c);
    coreinput_close(c);
    disp_free(c);
    sound_free(c);
    clip_free(c);
    files_close(c);
    video_free(c);
    if (c->vcm && c->vcm != INVALID_HANDLE_VALUE)
        WTSCloseServer(c->vcm);
    if (c->sess_event)
        CloseHandle(c->sess_event);
    if (c->ctl_event)
        CloseHandle(c->ctl_event);
    rdp_msg_buf_reset(&c->cursor_buf);
    explicit_bzero(c->password, sizeof(c->password));
    free(c->msg);
}

/** Set what the server offers: NLA alone, its certificate, and the codecs. */
static int configure(freerdp_peer *peer, const char *cert_pem, const char *key_pem)
{
    rdpSettings *s = peer->context->settings;
    rdpCertificate *cert = freerdp_certificate_new_from_pem(cert_pem);
    rdpPrivateKey *key = freerdp_key_new_from_pem(key_pem);

    if (!cert || !key) {
        conn_log(NULL, "the certificate or its key cannot be read");
        freerdp_certificate_free(cert);
        freerdp_key_free(key);
        return -1;
    }
    if (!freerdp_settings_set_pointer_len(s, FreeRDP_RdpServerCertificate, cert, 1) ||
        !freerdp_settings_set_pointer_len(s, FreeRDP_RdpServerRsaKey, key, 1))
        return -1;
    if (!freerdp_settings_set_bool(s, FreeRDP_NlaSecurity, TRUE) ||
        !freerdp_settings_set_bool(s, FreeRDP_TlsSecurity, FALSE) ||
        !freerdp_settings_set_bool(s, FreeRDP_RdpSecurity, FALSE) ||
        !freerdp_settings_set_bool(s, FreeRDP_ExtSecurity, FALSE) ||
        !freerdp_settings_set_bool(s, FreeRDP_RdstlsSecurity, FALSE) ||
        !freerdp_settings_set_uint32(s, FreeRDP_ColorDepth, 32) ||
        !freerdp_settings_set_bool(s, FreeRDP_SupportGraphicsPipeline, TRUE) ||
        !freerdp_settings_set_bool(s, FreeRDP_GfxH264, video_h264_available()) ||
        !freerdp_settings_set_bool(s, FreeRDP_GfxAVC444, video_h264_available()) ||
        !freerdp_settings_set_bool(s, FreeRDP_GfxAVC444v2, video_h264_available()) ||
        !freerdp_settings_set_bool(s, FreeRDP_GfxProgressive, TRUE) ||
        !freerdp_settings_set_bool(s, FreeRDP_GfxPlanar, TRUE) ||
        !freerdp_settings_set_bool(s, FreeRDP_RemoteFxCodec, FALSE) ||
        !freerdp_settings_set_bool(s, FreeRDP_NSCodec, FALSE) ||
        !freerdp_settings_set_bool(s, FreeRDP_SupportDisplayControl, TRUE) ||
        !freerdp_settings_set_bool(s, FreeRDP_DesktopResize, TRUE) ||
        !freerdp_settings_set_bool(s, FreeRDP_UnicodeInput, TRUE) ||
        !freerdp_settings_set_bool(s, FreeRDP_HasHorizontalWheel, TRUE) ||
        !freerdp_settings_set_bool(s, FreeRDP_HasExtendedMouseEvent, TRUE) ||
        !freerdp_settings_set_bool(s, FreeRDP_SupportMonitorLayoutPdu, TRUE) ||
        !freerdp_settings_set_bool(s, FreeRDP_SurfaceFrameMarkerEnabled, TRUE) ||
        !freerdp_settings_set_bool(s, FreeRDP_FrameMarkerCommandEnabled, TRUE) ||
        !freerdp_settings_set_bool(s, FreeRDP_WaitForOutputBufferFlush, FALSE) ||
        !freerdp_settings_set_bool(s, FreeRDP_RefreshRect, TRUE) ||
        !freerdp_settings_set_bool(s, FreeRDP_SuppressOutput, TRUE) ||
        !freerdp_settings_set_uint32(s, FreeRDP_LargePointerFlag, 0x3) ||
        !freerdp_settings_set_uint32(s, FreeRDP_PointerCacheSize, 1))
        return -1;
    return 0;
}

/** The longest the loop may sleep before the next thing it must do. */
static DWORD loop_timeout(struct conn *c, uint64_t blocked_since)
{
    uint64_t now = conn_now_ns(), wait = 1000000000ULL, l = link_wait_ns(c);

    if (l < wait)
        wait = l;
    if (blocked_since && wait > 10000000ULL)
        wait = 10000000ULL;
    if (c->frame.lent && c->next_frame_ns > now && c->next_frame_ns - now < wait)
        wait = c->next_frame_ns - now;
    /* pump_frames() kept it for a deadline that has come since. */
    if (c->frame.lent && c->activated && !c->suppressed && c->next_frame_ns <= now)
        wait = 0;
    if (c->activated && !c->requested && !c->frame.lent && !c->suppressed) {
        uint64_t g = video_wait_ns(c);

        if (g < wait)
            wait = g;
        if (c->next_frame_ns > now && c->next_frame_ns - now < wait)
            wait = c->next_frame_ns - now;
    }
    if (c->activated && !c->sharpen_asked && !c->frame.lent && !c->suppressed) {
        uint64_t s = video_sharpen_ns(c, now);

        if (s == 0 && c->next_frame_ns > now)
            s = c->next_frame_ns - now;
        if (s < wait)
            wait = s;
    }
    return (DWORD)(wait / 1000000ULL) + 1;
}

/**
 * The VA encoder no longer needs the RGB or NV12 shared memory. Give it
 * back so the session can capture and convert one picture during encoding.
 */
void conn_prefetch_frame(void *opaque)
{
    struct conn *c = opaque;
    struct rdp_msg_request q = {.prepare = 1};

    if (!c->frame.lent || c->requested || c->want_full)
        return;
    if (frame_release(c, &c->frame, 1) < 0) {
        c->bye = RDP_BYE_ERROR;
        return;
    }
    if (conn_send_session(c, RDP_MSG_REQUEST, &q, sizeof(q)) == 0)
        c->requested = 1;
}

/**
 * Send the lent frame if the client can take it, else give it back unsent,
 * and ask the session for the next one when the client can take that. A
 * frame the encoder skipped is given back too, and its damage is asked for
 * again a frame's time later, whether or not anything new changes. A request
 * out that waits for a change is made one for the whole picture when the
 * client needs that, since on a still desktop it would wait for ever. Once
 * the picture stands still and what the client shows of it is coarse, ask
 * for the picture again, which the session sends at once, whole, to sharpen
 * it.
 */
static void pump_frames(struct conn *c)
{
    uint64_t now = conn_now_ns();
    int can = c->activated && !c->suppressed && video_can_send(c);

    if (c->frame.lent) {
        struct rdp_frame frame = c->frame.f;
        int r;

        if (c->activated && !c->suppressed && now < c->next_frame_ns)
            return;
        r = can ? video_send(c, &frame, c->frame.pass) : -EAGAIN;

        if (r == -EAGAIN)
            c->graphics.frames_dropped++;
        else if (r < 0)
            c->bye = RDP_BYE_ERROR;
        if (c->frame.lent)
            frame_release(c, &c->frame, r >= 0);
        else if (r < 0) {
            c->graphics.keyframe = 1;
            c->want_full = 1;
        }
        if (can)
            c->next_frame_ns = now + 1000000000ULL / c->graphics.fps;
        can = can && video_can_send(c);
    }
    if (can && !c->requested && !c->frame.lent && now >= c->next_frame_ns) {
        struct rdp_msg_request q = {.full = (uint32_t)c->want_full};

        if (conn_send_session(c, RDP_MSG_REQUEST, &q, sizeof(q)) == 0) {
            c->requested = 1;
            c->want_full = 0;
        }
    } else if (c->requested && c->want_full && c->activated && !c->suppressed &&
               !c->frame.lent) {
        struct rdp_msg_request q = {.full = 1};

        if (conn_send_session(c, RDP_MSG_REQUEST, &q, sizeof(q)) == 0)
            c->want_full = 0;
    }
    if (c->activated && !c->suppressed && !c->sharpen_asked && !c->frame.lent &&
        now >= c->next_frame_ns && video_sharpen_ns(c, now) == 0) {
        struct rdp_msg_request q = {.full = 1};

        if (conn_send_session(c, RDP_MSG_REQUEST, &q, sizeof(q)) == 0) {
            c->requested = 1;
            c->sharpen_asked = 1;
        }
    }
}

/** Open the dynamic channels once the client's channel for them is ready. */
static int open_dynamic(struct conn *c)
{
    if (!c->activated || !WTSVirtualChannelManagerIsChannelJoined(c->vcm, DRDYNVC_SVC_CHANNEL_NAME))
        return 0;
    switch (WTSVirtualChannelManagerGetDrdynvcState(c->vcm)) {
    case DRDYNVC_STATE_NONE:
        if (!WTSVirtualChannelManagerCheckFileDescriptorEx(c->vcm, TRUE))
            return -1;
        break;
    case DRDYNVC_STATE_READY:
        if (!c->disp.tried)
            disp_open(c);
        if (c->link.offered && !c->coreinput.tried)
            coreinput_open(c);
        if (!c->graphics.gfx_opened &&
            freerdp_settings_get_bool(c->ctx.settings, FreeRDP_SupportGraphicsPipeline))
            video_open(c);
        if ((c->perms & RDP_PERM_MICROPHONE) && !c->sound.audin_opened)
            sound_open(c);
        break;
    default:
        break;
    }
    return 0;
}

/** Serve the client until it leaves, the session ends it, or something fails. */
static void serve(struct conn *c)
{
    freerdp_peer *peer = c->peer;
    rdpSettings *s = c->ctx.settings;
    uint64_t blocked_since = 0, last_stats = conn_now_ns();

    while (!c->bye) {
        HANDLE h[MAXIMUM_WAIT_OBJECTS];
        DWORD n, status;
        HANDLE ev;
        int i, blocked;

        n = peer->GetEventHandles(peer, h, 32);
        if (n == 0)
            break;
        h[n++] = WTSVirtualChannelManagerGetEventHandle(c->vcm);
        if (c->ctl_event)
            h[n++] = c->ctl_event;
        if (c->sess_event)
            h[n++] = c->sess_event;
        if ((ev = video_event(c)))
            h[n++] = ev;
        if ((ev = coreinput_event(c)))
            h[n++] = ev;
        if ((ev = sound_event(c)))
            h[n++] = ev;
        if ((ev = files_event(c)))
            h[n++] = ev;
        status = WaitForMultipleObjects(n, h, FALSE, loop_timeout(c, blocked_since));
        if (status == WAIT_FAILED)
            break;

        /* The client's input first, so that keys and the pointer never
         * wait for a frame. */
        if (!peer->CheckFileDescriptor(peer))
            break;
        /* The dynamic channels open once the client is active: a request
         * that comes sooner, while its channels start, goes unanswered. */
        if (open_dynamic(c) < 0 ||
            !WTSVirtualChannelManagerCheckFileDescriptorEx(c->vcm, c->activated))
            break;
        coreinput_poll(c);
        if (video_poll(c) < 0 || sound_poll(c) < 0)
            break;
        files_poll(c);
        link_tick(c);
        if (c->bye)
            break;
        if (c->activated && freerdp_settings_get_bool(s, FreeRDP_SupportGraphicsPipeline) &&
            !c->graphics.caps_confirmed && conn_now_ns() - activated_ns > GFX_WAIT_NS) {
            conn_log(c, "the client did not open the graphics pipeline; bitmaps instead");
            (void)!freerdp_settings_set_bool(s, FreeRDP_SupportGraphicsPipeline, FALSE);
            c->want_full = 1;
        }

        /* rdpd has nothing more to say after the logon; its end is not
         * this connection's. */
        if (c->ctl >= 0 && readable(c->ctl)) {
            int r = rdp_msg_recv(c->ctl, c->msg);

            if (r <= 0 && r != -EAGAIN) {
                CloseHandle(c->ctl_event);
                c->ctl_event = NULL;
                close(c->ctl);
                c->ctl = -1;
            } else if (r > 0) {
                rdp_msg_close_fds(c->msg);
            }
        }
        for (i = 0; i < 64 && c->sess >= 0 && !c->bye && readable(c->sess); i++) {
            int r = rdp_msg_recv(c->sess, c->msg);

            if (r == -EAGAIN)
                break;
            /* A peer that closes with messages unread makes Linux report
             * ECONNRESET first; what it sent before is still queued. */
            if (r == -ECONNRESET)
                continue;
            if (r <= 0) {
                conn_log(c, "the session went away");
                c->bye = RDP_BYE_ERROR;
                break;
            }
            session_dispatch(c, c->msg);
        }

        pump_frames(c);
        blocked = peer->DrainOutputBuffer(peer);
        if (blocked < 0)
            break;
        if (blocked == 0) {
            blocked_since = 0;
        } else if (!blocked_since) {
            blocked_since = conn_now_ns();
        } else if (conn_now_ns() - blocked_since > BLOCKED_NS) {
            conn_log(c, "the client took no output for 30 s");
            break;
        }
        if (conn_now_ns() - last_stats > 60000000000ULL) {
            video_stats(c);
            last_stats = conn_now_ns();
        }
    }
}

/** Tell the client why the connection ends, when it is the session's doing. */
static void say_goodbye(struct conn *c)
{
    rdpContext *ctx = &c->ctx;
    uint64_t deadline = conn_now_ns() + 1000000000ULL;

    if (c->bye == RDP_BYE_LOGOUT)
        freerdp_set_error_info(ctx->rdp, ERRINFO_LOGOFF_BY_USER);
    else if (c->bye == RDP_BYE_REPLACED)
        freerdp_set_error_info(ctx->rdp, ERRINFO_DISCONNECTED_BY_OTHER_CONNECTION);
    else
        return;
    if (!freerdp_send_error_info(ctx->rdp))
        return;
    while (c->peer->DrainOutputBuffer(c->peer) > 0 && conn_now_ns() < deadline)
        usleep(10000);
}

/** rdp-connection, with the client on fd 3 and rdpd on fd 4. */
int main(void)
{
    freerdp_peer *peer;
    struct conn *c;
    struct rdp_msg *m;
    char *cert = NULL, *key = NULL;
    struct conn setup;
    int rc = 1;

    /* The process holds the session's keys and, for a moment, what the
     * client delegated: no core file and no ptrace by the same account. */
    prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stderr, NULL, _IOLBF, 0);
    if (fcntl(CLIENT_FD, F_GETFD) < 0 || fcntl(CTL_FD, F_GETFD) < 0) {
        fprintf(stderr, "rdp-connection: rdpd starts this program\n");
        return 2;
    }
    fcntl(CLIENT_FD, F_SETFD, FD_CLOEXEC);
    fcntl(CTL_FD, F_SETFD, FD_CLOEXEC);

    memset(&setup, 0, sizeof(setup));
    setup.ctl = CTL_FD;
    m = malloc(sizeof(*m));
    if (!m)
        return 1;
    setup.msg = m;
    if (read_setup(&setup, &cert, &key) < 0) {
        conn_log(NULL, "no setup from rdpd");
        return 1;
    }
    free(m);

    if (!WTSRegisterWtsApiFunctionTable(FreeRDP_InitWtsApi()) ||
        !winpr_InitializeSSL(WINPR_SSL_INIT_DEFAULT))
        return 1;
    peer = freerdp_peer_new(CLIENT_FD);
    if (!peer)
        return 1;
    peer->ContextSize = sizeof(struct conn);
    peer->ContextNew = conn_context_new;
    peer->ContextFree = conn_context_free;
    if (!freerdp_peer_context_new(peer)) {
        conn_log(NULL, "cannot create the FreeRDP peer context");
        goto out_peer;
    }
    c = (struct conn *)peer->context;
    c->graphics.fps = setup.graphics.fps;
    c->clip.ways = setup.clip.ways;
    if (configure(peer, cert, key) < 0 || link_init(c, setup.link.enabled) < 0)
        goto out;
    c->ctl_event = CreateFileDescriptorEventA(NULL, FALSE, FALSE, c->ctl, WINPR_FD_READ);
    peer->PostConnect = on_post_connect;
    peer->Activate = on_activate;
    peer->Logon = on_logon;
    peer->SspiNtlmSessionKeyCallback = on_ntlm_response;
    peer->context->input->KeyboardEvent = on_key;
    peer->context->input->UnicodeKeyboardEvent = on_unicode;
    peer->context->input->MouseEvent = on_mouse;
    peer->context->input->ExtendedMouseEvent = on_extended_mouse;
    peer->context->input->SynchronizeEvent = on_sync;
    peer->context->update->RefreshRect = on_refresh;
    peer->context->update->SuppressOutput = on_suppress;
    if (!c->ctl_event || !peer->Initialize(peer))
        goto out;

    serve(c);
    link_close(c);
    if (c->sess >= 0 && c->bye != RDP_BYE_REPLACED && c->bye != RDP_BYE_LOGOUT) {
        struct rdp_msg_bye b = {.reason = RDP_BYE_CLOSED};

        conn_send_session(c, RDP_MSG_BYE, &b, sizeof(b));
    }
    say_goodbye(c);
    if (c->graphics.frames_sent)
        video_stats(c);
    conn_log(c, "the connection ends");
    rc = 0;
out:
    peer->Disconnect(peer);
    freerdp_peer_context_free(peer);
out_peer:
    if (key)
        explicit_bzero(key, strlen(key));
    free(cert);
    free(key);
    freerdp_peer_free(peer);
    return rc;
}
