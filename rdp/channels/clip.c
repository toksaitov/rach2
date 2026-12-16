/*
 * clip.c: the clipboard channel ([MS-RDPECLIP]), which joins the client's
 * clipboard and the session's: text, pictures and, with clipfiles.c, files,
 * each way as rdpd allows.
 *
 * Either side says only what kinds it has, and is asked for one when the
 * other pastes. The channel runs a thread of its own, from which its
 * callbacks come; what the session sends comes to clip_from_session() on the
 * connection's thread.
 */

#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>

#include <freerdp/channels/cliprdr.h>
#include <winpr/string.h>
#include <winpr/user.h>

#include "conn.h"

/* The numbers of the formats the server names itself. */
#define FORMAT_PNG      0xc001
#define FORMAT_FILES    0xc002
#define FORMAT_CONTENTS 0xc003

/** Send the session one kind of the client's clipboard; `data` NULL says that
 * there is none. */
static void send_session(struct conn *c, uint32_t kind, const void *data, size_t len)
{
    struct rdp_msg_clip m = {kind};

    if (c->sess >= 0)
        (void)rdp_msg_send_head(c->sess, RDP_MSG_CLIP_DATA, 0, &m, sizeof(m), data, len);
}

/** Tell the session what the client's clipboard has, with the lock held. */
void clip_offer_session(struct conn *c)
{
    struct rdp_msg_clip m = {c->clip.client_kinds};

    conn_send_session(c, RDP_MSG_CLIP_OFFER, &m, sizeof(m));
}

/** Ask the client for the next kind wanted, with the lock held. */
void clip_ask_client(struct conn *c)
{
    struct clip *p = &c->clip;
    CLIPRDR_FORMAT_DATA_REQUEST q;

    if (p->asked || !p->wanted)
        return;
    p->asked = p->wanted & -p->wanted;
    p->wanted &= ~p->asked;
    p->stale = 0;
    memset(&q, 0, sizeof(q));
    q.common.msgType = CB_FORMAT_DATA_REQUEST;
    q.requestedFormatId = p->asked == RDP_CLIP_TEXT    ? CF_UNICODETEXT
                          : p->asked == RDP_CLIP_IMAGE ? p->image_format
                                                       : p->files_format;
    (void)p->ctx->ServerFormatDataRequest(p->ctx, &q);
}

/** Note what a list of the client's formats offers. */
static void read_formats(struct clip *p, const CLIPRDR_FORMAT_LIST *list)
{
    UINT32 i;

    p->client_kinds = 0;
    p->image_is_png = 0;
    for (i = 0; i < list->numFormats; i++) {
        const CLIPRDR_FORMAT *f = &list->formats[i];
        const char *name = f->formatName ? f->formatName : "";

        if (f->formatId == CF_UNICODETEXT) {
            p->client_kinds |= RDP_CLIP_TEXT;
        } else if (strcmp(name, "PNG") == 0 || strcmp(name, "image/png") == 0) {
            p->client_kinds |= RDP_CLIP_IMAGE;
            p->image_format = f->formatId;
            p->image_is_png = 1;
        } else if (f->formatId == CF_DIB && !p->image_is_png && image_available()) {
            p->client_kinds |= RDP_CLIP_IMAGE;
            p->image_format = f->formatId;
        } else if (strcmp(name, "FileGroupDescriptorW") == 0) {
            p->client_kinds |= RDP_CLIP_FILES;
            p->files_format = f->formatId;
        }
    }
    p->client_kinds &= p->kinds;
}

static void offer_client(struct conn *c, uint32_t kinds);

/**
 * The client's first list of formats ends the channel's start ([MS-RDPECLIP]
 * 1.3.2.1): offer it what the desktop had copied before, which the hello
 * brought, unless the client brings a copy of its own, which the desktop
 * takes, with the lock held.
 */
static void channel_ready(struct conn *c)
{
    struct clip *p = &c->clip;

    if (p->ready)
        return;
    p->ready = 1;
    if (p->early && (!(p->ways & RDP_CLIP_IN) || !p->client_kinds))
        offer_client(c, p->early_kinds);
    p->early = 0;
}

/**
 * The client copied: say so to the session. A list of files is fetched first,
 * since the session needs their names to offer them.
 */
static UINT on_client_format_list(CliprdrServerContext *ctx, const CLIPRDR_FORMAT_LIST *list)
{
    struct conn *c = ctx->custom;
    struct clip *p = &c->clip;
    CLIPRDR_FORMAT_LIST_RESPONSE r;

    memset(&r, 0, sizeof(r));
    r.common.msgType = CB_FORMAT_LIST_RESPONSE;
    r.common.msgFlags = CB_RESPONSE_OK;
    if (ctx->ServerFormatListResponse(ctx, &r) != CHANNEL_RC_OK)
        return ERROR_INTERNAL_ERROR;
    pthread_mutex_lock(&p->lock);
    if (!(p->ways & RDP_CLIP_IN)) {
        channel_ready(c);
        pthread_mutex_unlock(&p->lock);
        return CHANNEL_RC_OK;
    }
    p->ours = 0;
    read_formats(p, list);
    p->stale = 1;
    if (p->wanted & RDP_CLIP_TEXT)
        send_session(c, RDP_CLIP_TEXT, NULL, 0);
    if (p->wanted & RDP_CLIP_IMAGE)
        send_session(c, RDP_CLIP_IMAGE, NULL, 0);
    p->wanted = 0;
    if (p->client_kinds & RDP_CLIP_FILES) {
        p->wanted = RDP_CLIP_FILES;
        clip_ask_client(c);
    } else {
        clip_offer_session(c);
    }
    channel_ready(c);
    pthread_mutex_unlock(&p->lock);
    return CHANNEL_RC_OK;
}

/** Pass the client's text on in UTF-8. */
static void text_to_session(struct conn *c, const void *data, size_t size)
{
    const WCHAR *w = data;
    size_t wlen = size / sizeof(WCHAR), len = 0;
    char *text = NULL;

    while (wlen && w[wlen - 1] == 0)
        wlen--;
    if (wlen)
        text = ConvertWCharNToUtf8Alloc(w, wlen, &len);
    if (len > RDP_CLIP_TEXT_MAX) {
        conn_log(c, "clipboard: the client's text is too long: %zu bytes", len);
        len = 0;
    }
    send_session(c, RDP_CLIP_TEXT, text, len);
    free(text);
}

/** Pass the client's picture on as a PNG file. */
static void image_to_session(struct conn *c, const void *data, size_t size, int is_png)
{
    uint8_t *png = NULL;
    size_t len = 0;

    if (is_png) {
        len = size;
    } else if (size && image_dib_to_png(data, size, &png, &len) < 0) {
        conn_log(c, "clipboard: the client's picture cannot be read");
        len = 0;
    }
    if (len > RDP_CLIP_IMAGE_MAX) {
        conn_log(c, "clipboard: the client's picture is too large: %zu bytes", len);
        len = 0;
    }
    send_session(c, RDP_CLIP_IMAGE, png ? png : data, len);
    free(png);
}

/** What the client was asked for arrived. */
static UINT on_client_data(CliprdrServerContext *ctx, const CLIPRDR_FORMAT_DATA_RESPONSE *r)
{
    struct conn *c = ctx->custom;
    struct clip *p = &c->clip;
    const void *data = r->requestedFormatData;
    size_t size = r->common.msgFlags == CB_RESPONSE_OK && data ? r->common.dataLen : 0;
    uint32_t kind;
    int stale, png;

    pthread_mutex_lock(&p->lock);
    kind = p->asked;
    stale = p->stale;
    png = p->image_is_png;
    if (kind == RDP_CLIP_FILES && !stale)
        clipfiles_list(c, data, size);
    pthread_mutex_unlock(&p->lock);
    /* The session drops an answer to what it asked before the client copied
     * anew, and asks again; it needs one all the same. */
    if (kind == RDP_CLIP_TEXT)
        text_to_session(c, data, stale ? 0 : size);
    else if (kind == RDP_CLIP_IMAGE)
        image_to_session(c, data, stale ? 0 : size, png);
    pthread_mutex_lock(&p->lock);
    p->asked = 0;
    clip_ask_client(c);
    pthread_mutex_unlock(&p->lock);
    return CHANNEL_RC_OK;
}

/** Refuse the client's question. */
static UINT refuse(CliprdrServerContext *ctx)
{
    CLIPRDR_FORMAT_DATA_RESPONSE r;

    memset(&r, 0, sizeof(r));
    r.common.msgType = CB_FORMAT_DATA_RESPONSE;
    r.common.msgFlags = CB_RESPONSE_FAIL;
    return ctx->ServerFormatDataResponse(ctx, &r);
}

/** The kind of one of the server's formats. */
static uint32_t format_kind(uint32_t format)
{
    switch (format) {
    case CF_UNICODETEXT:
        return RDP_CLIP_TEXT;
    case CF_DIB:
    case FORMAT_PNG:
        return RDP_CLIP_IMAGE;
    case FORMAT_FILES:
        return RDP_CLIP_FILES;
    default:
        return 0;
    }
}

/** Ask the session for what the client waits for first, with the lock held. */
static void ask_session(struct conn *c)
{
    struct rdp_msg_clip m = {format_kind(c->clip.waits[0])};

    conn_send_session(c, RDP_MSG_CLIP_ASK, &m, sizeof(m));
}

/** The client pastes what the desktop copied: ask the session for it. */
static UINT on_client_request(CliprdrServerContext *ctx, const CLIPRDR_FORMAT_DATA_REQUEST *q)
{
    struct conn *c = ctx->custom;
    struct clip *p = &c->clip;

    if (!(format_kind(q->requestedFormatId) & p->kinds) || !(p->ways & RDP_CLIP_OUT))
        return refuse(ctx);
    pthread_mutex_lock(&p->lock);
    if (p->nwaits == CLIP_WAITS) {
        pthread_mutex_unlock(&p->lock);
        return refuse(ctx);
    }
    p->waits[p->nwaits++] = q->requestedFormatId;
    if (p->nwaits == 1)
        ask_session(c);
    pthread_mutex_unlock(&p->lock);
    return CHANNEL_RC_OK;
}

/** The client's capabilities, which FreeRDP has noted. */
static UINT on_client_caps(CliprdrServerContext *ctx, const CLIPRDR_CAPABILITIES *caps)
{
    (void)ctx;
    (void)caps;
    return CHANNEL_RC_OK;
}

/** The client's answer to the server's format list; nothing to do. */
static UINT on_client_list_response(CliprdrServerContext *ctx,
                                    const CLIPRDR_FORMAT_LIST_RESPONSE *r)
{
    (void)ctx;
    (void)r;
    return CHANNEL_RC_OK;
}

/** Make the channel's context. */
int clip_init(struct conn *c)
{
    CliprdrServerContext *ctx = cliprdr_server_context_new(c->vcm);

    if (!ctx)
        return -1;
    pthread_mutex_init(&c->clip.lock, NULL);
    ctx->rdpcontext = &c->ctx;
    ctx->custom = c;
    ctx->autoInitializationSequence = TRUE;
    ctx->useLongFormatNames = TRUE;
    ctx->ClientCapabilities = on_client_caps;
    ctx->ClientFormatList = on_client_format_list;
    ctx->ClientFormatListResponse = on_client_list_response;
    ctx->ClientFormatDataRequest = on_client_request;
    ctx->ClientFormatDataResponse = on_client_data;
    clipfiles_init(ctx);
    c->clip.ctx = ctx;
    c->clip.data.max = sizeof(struct rdp_msg_clip) + RDP_CLIP_IMAGE_MAX;
    return 0;
}

/** Open the channel, when the client joined it. */
int clip_open(struct conn *c)
{
    CliprdrServerContext *ctx = c->clip.ctx;
    int files = (c->perms & RDP_PERM_FILES) && c->files.sock >= 0;

    if (c->clip.opened || !c->clip.ways ||
        !WTSVirtualChannelManagerIsChannelJoined(c->vcm, CLIPRDR_SVC_CHANNEL_NAME))
        return 0;
    c->clip.kinds = RDP_CLIP_TEXT | RDP_CLIP_IMAGE | (files ? RDP_CLIP_FILES : 0);
    ctx->streamFileClipEnabled = files;
    ctx->fileClipNoFilePaths = TRUE;
    ctx->canLockClipData = files;
    ctx->hasHugeFileSupport = files;
    if (ctx->Open(ctx) != CHANNEL_RC_OK || ctx->Start(ctx) != CHANNEL_RC_OK) {
        conn_log(c, "the clipboard channel does not open");
        return -1;
    }
    c->clip.opened = 1;
    return 0;
}

/** Stop the channel's thread and free it. */
void clip_free(struct conn *c)
{
    if (!c->clip.ctx)
        return;
    if (c->clip.opened) {
        (void)c->clip.ctx->Stop(c->clip.ctx);
        (void)c->clip.ctx->Close(c->clip.ctx);
    }
    cliprdr_server_context_free(c->clip.ctx);
    rdp_msg_buf_reset(&c->clip.data);
    clipfiles_free(c);
    pthread_mutex_destroy(&c->clip.lock);
    c->clip.ctx = NULL;
}

/**
 * Answer the client's first question, or refuse it when `data` is NULL, and
 * go on to its next one, with the lock held.
 */
void clip_answer_client(struct conn *c, const void *data, size_t len)
{
    struct clip *p = &c->clip;
    CLIPRDR_FORMAT_DATA_RESPONSE r;

    if (!p->nwaits)
        return;
    memset(&r, 0, sizeof(r));
    r.common.msgType = CB_FORMAT_DATA_RESPONSE;
    r.common.msgFlags = data ? CB_RESPONSE_OK : CB_RESPONSE_FAIL;
    r.common.dataLen = data ? (UINT32)len : 0;
    r.requestedFormatData = data;
    (void)p->ctx->ServerFormatDataResponse(p->ctx, &r);
    p->nwaits--;
    memmove(p->waits, p->waits + 1, (size_t)p->nwaits * sizeof(p->waits[0]));
    if (p->nwaits)
        ask_session(c);
}

/** Turn what the session sent into the format the client asked for. */
static void answer_from_session(struct conn *c, uint32_t kind, const uint8_t *data, size_t len)
{
    struct clip *p = &c->clip;
    uint32_t format = p->nwaits ? p->waits[0] : 0;
    uint8_t *dib = NULL;
    size_t size = 0;

    if (format_kind(format) != kind || (!len && kind != RDP_CLIP_TEXT)) {
        clip_answer_client(c, NULL, 0);
    } else if (kind == RDP_CLIP_TEXT) {
        static const WCHAR nul = 0;
        WCHAR *w = len ? ConvertUtf8NToWCharAlloc((const char *)data, len, &size) : NULL;

        if (len && !w)
            clip_answer_client(c, NULL, 0);
        else
            clip_answer_client(c, w ? w : &nul, (size + 1) * sizeof(WCHAR));
        free(w);
    } else if (kind == RDP_CLIP_FILES) {
        clipfiles_copy(c, data, len);
    } else if (format == FORMAT_PNG) {
        clip_answer_client(c, data, len);
    } else {
        if (image_png_to_dib(data, len, &dib, &size) < 0)
            conn_log(c, "clipboard: the desktop's picture cannot be read");
        clip_answer_client(c, dib, size);
        free(dib);
    }
}

/** Tell the client what the desktop copied, with the lock held. */
static void offer_client(struct conn *c, uint32_t kinds)
{
    struct clip *p = &c->clip;
    CLIPRDR_FORMAT format[5];
    CLIPRDR_FORMAT_LIST list;
    UINT32 n = 0;

    /* An empty list would wipe what the client copied itself. */
    if (!(p->ways & RDP_CLIP_OUT) || (!(kinds & p->kinds) && !p->ours))
        return;
    memset(format, 0, sizeof(format));
    kinds &= p->kinds;
    if (!p->ctx->streamFileClipEnabled)
        kinds &= ~(uint32_t)RDP_CLIP_FILES;
    if (kinds & RDP_CLIP_FILES) {
        format[n].formatId = FORMAT_FILES;
        format[n++].formatName = (char *)"FileGroupDescriptorW";
        format[n].formatId = FORMAT_CONTENTS;
        format[n++].formatName = (char *)"FileContents";
    }
    if (kinds & RDP_CLIP_IMAGE) {
        format[n].formatId = FORMAT_PNG;
        format[n++].formatName = (char *)"PNG";
        if (image_available())
            format[n++].formatId = CF_DIB;
    }
    if (kinds & RDP_CLIP_TEXT)
        format[n++].formatId = CF_UNICODETEXT;
    memset(&list, 0, sizeof(list));
    list.common.msgType = CB_FORMAT_LIST;
    list.numFormats = n;
    list.formats = format;
    p->serial++;
    p->ours = n != 0;
    (void)p->ctx->ServerFormatList(p->ctx, &list);
}

/** The session asks for one kind of the client's clipboard, with the lock held. */
static void session_asks(struct conn *c, uint32_t kind)
{
    struct clip *p = &c->clip;

    if (kind == RDP_CLIP_FILES && (p->client_kinds & kind)) {
        send_session(c, kind, p->names, p->names ? strlen(p->names) : 0);
    } else if ((kind == RDP_CLIP_TEXT || kind == RDP_CLIP_IMAGE) && (p->client_kinds & kind)) {
        p->wanted |= kind;
        clip_ask_client(c);
    } else {
        send_session(c, kind, NULL, 0);
    }
}

/**
 * Act on the session's clipboard messages. An offer that comes before the
 * channel is ready, as the one the hello brings does, waits for
 * channel_ready(); the channel's thread runs only once it is open.
 */
int clip_from_session(struct conn *c, const struct rdp_msg *m)
{
    struct clip *p = &c->clip;
    const struct rdp_msg_clip *k = (const void *)m->body;
    int offer = m->hdr.type == RDP_MSG_CLIP_OFFER && rdp_msg_fits(m, sizeof(*k)), r;

    if (!p->opened) {
        if (offer) {
            p->early = 1;
            p->early_kinds = k->kind;
        }
        return 0;
    }
    pthread_mutex_lock(&p->lock);
    if (offer && !p->ready) {
        p->early = 1;
        p->early_kinds = k->kind;
    } else if (offer) {
        offer_client(c, k->kind);
    } else if (m->hdr.type == RDP_MSG_CLIP_ASK && rdp_msg_fits(m, sizeof(*k))) {
        session_asks(c, k->kind);
    } else if (m->hdr.type == RDP_MSG_CLIP_DATA) {
        r = rdp_msg_gather(&p->data, m);
        if (r > 0 && p->data.len >= sizeof(*k))
            answer_from_session(c, ((const struct rdp_msg_clip *)(const void *)p->data.data)->kind,
                                p->data.data + sizeof(*k), p->data.len - sizeof(*k));
        else if (r)
            clip_answer_client(c, NULL, 0);
        if (r)
            rdp_msg_buf_reset(&p->data);
    }
    pthread_mutex_unlock(&p->lock);
    return 0;
}
