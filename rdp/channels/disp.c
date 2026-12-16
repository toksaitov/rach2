/*
 * disp.c: the display channel ([MS-RDPEDISP]), by which a client whose
 * window changed size asks the desktop for the new one.
 */

#define _GNU_SOURCE
#include <string.h>

#include <freerdp/channels/disp.h>

#include "conn.h"

/** Pass the client's primary monitor's size and scale to the session. */
static UINT on_layout(DispServerContext *ctx, const DISPLAY_CONTROL_MONITOR_LAYOUT_PDU *pdu)
{
    struct conn *c = ctx->custom;
    struct rdp_msg_resize r;
    UINT32 i;

    for (i = 0; i < pdu->NumMonitors; i++) {
        const DISPLAY_CONTROL_MONITOR_LAYOUT *m = &pdu->Monitors[i];

        if (!(m->Flags & DISPLAY_CONTROL_MONITOR_PRIMARY) && pdu->NumMonitors > 1)
            continue;
        /* [MS-RDPEDISP] 2.2.2.2.1: the width is even, 200 to 8192. */
        r.width = m->Width & ~1u;
        r.height = m->Height & ~1U;
        r.scale = m->DesktopScaleFactor >= RDP_SCALE_NONE && m->DesktopScaleFactor <= RDP_SCALE_MAX
                      ? m->DesktopScaleFactor
                      : RDP_SCALE_NONE;
        if (r.width < 200 || r.width > 8192 || m->Height < 200 || m->Height > 8192)
            return CHANNEL_RC_OK;
        conn_send_session(c, RDP_MSG_RESIZE, &r, sizeof(r));
        return CHANNEL_RC_OK;
    }
    return CHANNEL_RC_OK;
}

/** Make the channel's context. */
int disp_init(struct conn *c)
{
    DispServerContext *ctx = disp_server_context_new(c->vcm);

    if (!ctx)
        return -1;
    ctx->custom = c;
    ctx->rdpcontext = &c->ctx;
    ctx->MaxNumMonitors = 1;
    ctx->MaxMonitorAreaFactorA = 8192;
    ctx->MaxMonitorAreaFactorB = 8192;
    ctx->DispMonitorLayout = on_layout;
    c->disp.ctx = ctx;
    return 0;
}

/** Open the channel, once; a client without it keeps its first size. */
int disp_open(struct conn *c)
{
    c->disp.tried = 1;
    if (c->disp.ctx->Open(c->disp.ctx) != CHANNEL_RC_OK) {
        conn_log(c, "the display channel does not open");
        return -1;
    }
    return 0;
}

/** Close the channel and free it. */
void disp_free(struct conn *c)
{
    if (!c->disp.ctx)
        return;
    (void)c->disp.ctx->Close(c->disp.ctx);
    disp_server_context_free(c->disp.ctx);
    c->disp.ctx = NULL;
}
