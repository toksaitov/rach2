/*
 * clip.c: the clipboard channel ([MS-RDPECLIP]), which joins the client's
 * clipboard and the session's for text in both directions.
 *
 * The channel runs a thread of its own, from which its callbacks come; they
 * only send messages to the session, whose socket takes whole messages from
 * any thread. What the session sends comes to clip_from_session() on the
 * connection's thread.
 */

#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>

#include <freerdp/channels/cliprdr.h>
#include <winpr/string.h>
#include <winpr/user.h>

#include "conn.h"

/* The longest text either side's clipboard passes, in bytes of UTF-8. */
#define CLIP_MAX (1 << 20)

/** Whether a format list offers text. */
static int offers_text(const CLIPRDR_FORMAT_LIST *list)
{
    UINT32 i;

    for (i = 0; i < list->numFormats; i++)
        if (list->formats[i].formatId == CF_UNICODETEXT)
            return 1;
    return 0;
}

/** The client copied: say so to the session, which asks for the text. */
static UINT on_client_format_list(CliprdrServerContext *ctx, const CLIPRDR_FORMAT_LIST *list)
{
    struct conn *c = ctx->custom;
    CLIPRDR_FORMAT_LIST_RESPONSE r;

    memset(&r, 0, sizeof(r));
    r.common.msgType = CB_FORMAT_LIST_RESPONSE;
    r.common.msgFlags = CB_RESPONSE_OK;
    if (ctx->ServerFormatListResponse(ctx, &r) != CHANNEL_RC_OK)
        return ERROR_INTERNAL_ERROR;
    __atomic_store_n(&c->clip.client_has_text, offers_text(list), __ATOMIC_SEQ_CST);
    if (c->clip.client_has_text)
        conn_send_session(c, RDP_MSG_CLIP_OFFER, NULL, 0);
    return CHANNEL_RC_OK;
}

/** The client's text arrived: pass it to the session in UTF-8. */
static UINT on_client_data(CliprdrServerContext *ctx, const CLIPRDR_FORMAT_DATA_RESPONSE *r)
{
    struct conn *c = ctx->custom;
    size_t wlen = r->common.dataLen / sizeof(WCHAR), len = 0;
    char *text = NULL;

    __atomic_store_n(&c->clip.asked_client, 0, __ATOMIC_SEQ_CST);
    if (r->common.msgFlags == CB_RESPONSE_OK && r->requestedFormatData && wlen) {
        const WCHAR *w = (const WCHAR *)r->requestedFormatData;

        while (wlen && w[wlen - 1] == 0)
            wlen--;
        text = ConvertWCharNToUtf8Alloc(w, wlen, &len);
        if (!text || len > CLIP_MAX) {
            free(text);
            text = NULL;
            len = 0;
        }
    }
    conn_send_session(c, RDP_MSG_CLIP_TEXT, text, len);
    free(text);
    return CHANNEL_RC_OK;
}

/** The client pastes the session's text: ask the session for it. */
static UINT on_client_request(CliprdrServerContext *ctx, const CLIPRDR_FORMAT_DATA_REQUEST *q)
{
    struct conn *c = ctx->custom;

    if (q->requestedFormatId != CF_UNICODETEXT) {
        CLIPRDR_FORMAT_DATA_RESPONSE r;

        memset(&r, 0, sizeof(r));
        r.common.msgType = CB_FORMAT_DATA_RESPONSE;
        r.common.msgFlags = CB_RESPONSE_FAIL;
        return ctx->ServerFormatDataResponse(ctx, &r);
    }
    __atomic_store_n(&c->clip.client_waits, 1, __ATOMIC_SEQ_CST);
    conn_send_session(c, RDP_MSG_CLIP_ASK, NULL, 0);
    return CHANNEL_RC_OK;
}

/** The client took the server's capabilities; nothing to do. */
static UINT on_client_caps(CliprdrServerContext *ctx, const CLIPRDR_CAPABILITIES *caps)
{
    struct conn *c = ctx->custom;

    (void)caps;
    __atomic_store_n(&c->clip.ready, 1, __ATOMIC_SEQ_CST);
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
    ctx->rdpcontext = &c->ctx;
    ctx->custom = c;
    ctx->autoInitializationSequence = TRUE;
    ctx->useLongFormatNames = TRUE;
    ctx->streamFileClipEnabled = FALSE;
    ctx->fileClipNoFilePaths = TRUE;
    ctx->canLockClipData = FALSE;
    ctx->ClientCapabilities = on_client_caps;
    ctx->ClientFormatList = on_client_format_list;
    ctx->ClientFormatListResponse = on_client_list_response;
    ctx->ClientFormatDataRequest = on_client_request;
    ctx->ClientFormatDataResponse = on_client_data;
    c->clip.ctx = ctx;
    c->clip.text.max = CLIP_MAX;
    return 0;
}

/** Open the channel, when the client joined it. */
int clip_open(struct conn *c)
{
    CliprdrServerContext *ctx = c->clip.ctx;

    if (c->clip.opened ||
        !WTSVirtualChannelManagerIsChannelJoined(c->vcm, CLIPRDR_SVC_CHANNEL_NAME))
        return 0;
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
    rdp_msg_buf_reset(&c->clip.text);
    c->clip.ctx = NULL;
}

/** Send the client the session's text, which it asked for. */
static void answer_client(struct conn *c, const char *text, size_t len)
{
    CliprdrServerContext *ctx = c->clip.ctx;
    CLIPRDR_FORMAT_DATA_RESPONSE r;
    size_t wlen = 0;
    WCHAR *w = NULL;

    memset(&r, 0, sizeof(r));
    r.common.msgType = CB_FORMAT_DATA_RESPONSE;
    r.common.msgFlags = CB_RESPONSE_FAIL;
    if (len)
        w = ConvertUtf8NToWCharAlloc(text, len, &wlen);
    if (w || !len) {
        static const WCHAR nul = 0;

        r.common.msgFlags = CB_RESPONSE_OK;
        r.common.dataLen = (UINT32)((wlen + 1) * sizeof(WCHAR));
        r.requestedFormatData = w ? (const BYTE *)w : (const BYTE *)&nul;
    }
    (void)ctx->ServerFormatDataResponse(ctx, &r);
    free(w);
}

/** Act on the session's clipboard messages. */
int clip_from_session(struct conn *c, const struct rdp_msg *m)
{
    CliprdrServerContext *ctx = c->clip.ctx;

    if (!c->clip.opened)
        return 0;
    switch (m->hdr.type) {
    case RDP_MSG_CLIP_OFFER: {
        CLIPRDR_FORMAT format = {.formatId = CF_UNICODETEXT};
        CLIPRDR_FORMAT_LIST list;

        memset(&list, 0, sizeof(list));
        list.common.msgType = CB_FORMAT_LIST;
        list.numFormats = 1;
        list.formats = &format;
        (void)ctx->ServerFormatList(ctx, &list);
        break;
    }
    case RDP_MSG_CLIP_ASK:
        if (__atomic_load_n(&c->clip.client_has_text, __ATOMIC_SEQ_CST)) {
            CLIPRDR_FORMAT_DATA_REQUEST q;

            memset(&q, 0, sizeof(q));
            q.common.msgType = CB_FORMAT_DATA_REQUEST;
            q.requestedFormatId = CF_UNICODETEXT;
            __atomic_store_n(&c->clip.asked_client, 1, __ATOMIC_SEQ_CST);
            (void)ctx->ServerFormatDataRequest(ctx, &q);
        } else {
            conn_send_session(c, RDP_MSG_CLIP_TEXT, NULL, 0);
        }
        break;
    case RDP_MSG_CLIP_TEXT: {
        int r = rdp_msg_gather(&c->clip.text, m);

        if (r == 0)
            break;
        if (__atomic_exchange_n(&c->clip.client_waits, 0, __ATOMIC_SEQ_CST))
            answer_client(c, r > 0 ? (const char *)c->clip.text.data : "",
                          r > 0 ? c->clip.text.len : 0);
        rdp_msg_buf_reset(&c->clip.text);
        break;
    }
    default:
        break;
    }
    return 0;
}
