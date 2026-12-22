/*
 * gfx.c: the frames a connection sends, through the graphics pipeline
 * ([MS-RDPEGFX]) with the best codec both sides have, or as bitmaps to a
 * client without it, and the flow control that keeps the client's backlog
 * short.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

#include <freerdp/channels/rdpgfx.h>
#include <freerdp/codec/color.h>
#include <freerdp/codec/h264.h>
#include <freerdp/codec/planar.h>
#include <freerdp/codec/progressive.h>
#include <freerdp/codec/region.h>
#include <freerdp/server/rdpgfx.h>
#include <freerdp/server/udp.h>

#include "conn.h"

#define CLIENT_FD 3

/* The bits a second H.264 aims for: at first, and the bounds adaptation
 * keeps to, for a desktop of 1920x1080; other sizes scale by area, and none
 * goes below RATE_MIN. */
#define RATE_START    6000000u
#define RATE_MIN      1500000u
#define RATE_MAX      24000000u
/* How long, in ns, each reading of the line must find it congested before
 * the rate falls: a spike of the round trip, as Wi-Fi or a tunnel gives a
 * remote link, passes sooner, while a queue that the rate builds stays. */
#define CONGESTED_NS  500000000ULL
/* How long, in ns, the link's best round trip stands before a new one replaces it. */
#define LINK_AGE_NS   10000000000ULL
/* How long a client that never acknowledged waits for its next frame. */
#define ACK_STALL_NS  2000000000ULL
/* A frame answered this long after twice the link's best round trip is late. */
#define LATE_NS       100000000ULL
/* How long, in ns, the picture stands still before it is coded again finer:
 * at least SHARPEN_IDLE_NS, and a quarter more than the longest it stood
 * between two changes of the motion that came before, up to
 * SHARPEN_IDLE_MAX_NS. A pass in the middle of a motion that only paused, as
 * a browser's scrolling does at 2992x1692 on two cores, would delay the next
 * change by a whole picture coded finely. */
#define SHARPEN_IDLE_NS     150000000ULL
#define SHARPEN_IDLE_MAX_NS 500000000ULL
/* The most passes that sharpen one picture: two seconds' at 30 a second. */
#define SHARPEN_PASSES  60
/* The passes in flight at least, whatever the frames in flight: one need not
 * wait for the answer to the one before it. */
#define SHARPEN_IN_FLIGHT 2u
/* The passes in flight at most, well within the 64 frames that sent_ns keeps. */
#define SHARPEN_IN_FLIGHT_MAX 32u
/* How long, in ns, after an encoder of rdp_encoders fails it is opened
 * again: HW_WAIT_NS at first and twice the last wait after each failure in a
 * row, up to HW_WAIT_MAX_NS. A failure of one that has been open for
 * HW_STEADY_NS is the first of a new row. */
#define HW_WAIT_NS     1000000000ULL
#define HW_WAIT_MAX_NS 60000000000ULL
#define HW_STEADY_NS   30000000000ULL
/* The tries of encoders that have coded nothing on this connection, as those
 * of a machine whose GPU codes no H.264. */
#define HW_TRIES 3
/* How often, with the client's acknowledgements suspended, TCP is asked
 * again what it still holds of the frames, since no answer wakes the loop. */
#define TCP_POLL_NS 5000000ULL

/** The FreeRDP format of a capture format, which name the same bytes. */
static UINT32 pixel_format(uint32_t format)
{
    switch (format) {
    case RDP_FORMAT_ARGB8888:
        return PIXEL_FORMAT_BGRA32;
    case RDP_FORMAT_XBGR8888:
        return PIXEL_FORMAT_RGBX32;
    default:
        return PIXEL_FORMAT_BGRX32;
    }
}

/**
 * The format a surface command names on the wire, XRGB or ARGB, whatever the
 * order of the frame's bytes. The codecs read the frame in its own format and
 * give the client its colours; FreeRDP refuses a command of any other format,
 * such as the red-first pictures a compositor on GLES gives.
 */
static UINT32 wire_format(uint32_t format)
{
    return format == RDP_FORMAT_ARGB8888 ? PIXEL_FORMAT_BGRA32 : PIXEL_FORMAT_BGRX32;
}

/** Whether the software H.264 encoder works here. */
int video_h264_available(void)
{
    static int known = -1;

    if (known < 0) {
        H264_CONTEXT *h = h264_context_new(TRUE);

        known = h && h264_context_reset(h, 64, 64);
        h264_context_free(h);
    }
    return known;
}

/** The bit rate for a desktop of the given size, scaled from 1080p's. */
static uint32_t scaled_rate(uint32_t rate, uint32_t w, uint32_t h)
{
    uint64_t r = (uint64_t)rate * w * h / (1920ULL * 1080ULL);

    return r < RATE_MIN ? RATE_MIN : r > RATE_MAX ? RATE_MAX : (uint32_t)r;
}

/** Give hw the flow control's rate, and count the streams that starts. */
static void hw_rate_set(struct graphics *g)
{
    if (g->hw->ops->set_rate(g->hw, g->bitrate, g->fps) == 0) {
        g->hw_rate = g->bitrate;
        g->hw_restarts += g->hw->rate_restarts;
    }
}

/**
 * Tell the encoders the rate the flow control chose. An encoder that starts
 * a new stream for a new rate takes a fall at once and leaves a rise to
 * rate_rise().
 */
static void apply_rate(struct graphics *g)
{
    if (g->h264)
        h264_context_set_option(g->h264, H264_CONTEXT_OPTION_BITRATE, g->bitrate);
    if (g->hw && g->bitrate != g->hw_rate &&
        (!g->hw->rate_restarts || g->bitrate < g->hw_rate))
        hw_rate_set(g);
}

/**
 * Before a change of `area` pixels, give an encoder that starts a new stream
 * for a new rate the rise that waited, once the rate has doubled since the
 * encoder's own or reached the top, and only for an IDR asked for anyway
 * (`key`) or a change of half the picture or more. The new stream's IDR codes
 * the whole picture afresh at the driver's first quantizer, coarser than the
 * stream it ends, and the driver comes down to the finest only over the
 * frames that follow. A key typed that carried it would show its letter in
 * that coarse picture, and the passes that sharpen it would follow 150 ms
 * later; in steps of a sixteenth the rate would start some 23 streams on its
 * way to the top.
 */
static void rate_rise(struct graphics *g, uint64_t area, int key)
{
    uint32_t top = scaled_rate(RATE_MAX, g->width, g->height);

    if (!g->hw || !g->hw->rate_restarts || g->bitrate <= g->hw_rate)
        return;
    if (g->bitrate < 2ULL * g->hw_rate && g->bitrate < top)
        return;
    if (key || 2 * area >= (uint64_t)g->width * g->height)
        hw_rate_set(g);
}

/** What TCP says of the client's connection. */
struct tcp_line {
    uint64_t rtt_ns;  /* the smoothed round trip, 0 before the first */
    uint32_t retrans; /* segments sent again, which grows with loss */
    int idle;         /* nothing waits to be sent or acknowledged */
    int counted;      /* the kernel gave the fields below */
    uint32_t unsent;  /* bytes written to the socket and not yet sent */
    uint64_t sent;    /* bytes sent once, retransmissions aside */
};

/**
 * Read TCP_INFO from the client's socket. A kernel older than Linux 4.19
 * gives no count of bytes sent; `counted` is 0 then. Returns -1 when the
 * socket gives not even the round trip and the retransmissions.
 */
static int tcp_line(struct tcp_line *t)
{
    struct tcp_info ti;
    socklen_t len = sizeof(ti);

    memset(&ti, 0, sizeof(ti));
    if (getsockopt(CLIENT_FD, IPPROTO_TCP, TCP_INFO, &ti, &len) < 0 ||
        len < offsetof(struct tcp_info, tcpi_total_retrans) + sizeof(ti.tcpi_total_retrans))
        return -1;
    t->rtt_ns = (uint64_t)ti.tcpi_rtt * 1000ULL;
    t->retrans = ti.tcpi_total_retrans;
    t->counted = len >= offsetof(struct tcp_info, tcpi_bytes_retrans) + sizeof(ti.tcpi_bytes_retrans);
    t->unsent = t->counted ? ti.tcpi_notsent_bytes : 0;
    t->sent = t->counted ? ti.tcpi_bytes_sent - ti.tcpi_bytes_retrans : 0;
    t->idle = !ti.tcpi_unacked && !t->unsent;
    return 0;
}

/**
 * With the client's acknowledgements suspended, the frames TCP has not yet
 * sent: the newest ones whose coded bytes, with a share for the framing of
 * the channel and TLS, the bytes waiting in the socket cover. What waits is
 * only theirs while the line is full, the only time it counts. Over the
 * UDP tunnel, which says only whether it is blocked, none.
 */
static uint32_t frames_unsent(struct conn *c)
{
    struct graphics *g = &c->graphics;
    struct tcp_line t;
    uint64_t covered = 0;
    uint32_t n = 0;

    if (c->link.pictures_udp || tcp_line(&t) < 0)
        return 0;
    while (covered < t.unsent && n < 64 && n < g->frame_id) {
        uint32_t bytes = g->sent_bytes[(g->frame_id - n) % 64];

        covered += bytes + bytes / 8;
        n++;
    }
    return n;
}

/**
 * The frames sent that the client has not yet taken: those it has not
 * acknowledged or, with its acknowledgements suspended, those its transport
 * has not yet sent.
 */
static uint32_t frames_out(struct conn *c)
{
    struct graphics *g = &c->graphics;

    return g->acks_suspended ? frames_unsent(c) : g->frame_id - g->acked_id;
}

/**
 * Take a frame's time from its sending to its acknowledgement. Only a frame
 * that went out `alone`, with no other in flight, shows the link's best: one
 * sent behind others shows their queue too.
 */
static void measure(struct graphics *g, uint64_t rtt, int alone, uint64_t now)
{
    g->rtt_ns = g->rtt_ns ? (7 * g->rtt_ns + rtt) / 8 : rtt;
    g->delay_ns += rtt;
    g->delays++;
    if (g->rtt_min_ns && rtt > 2 * g->rtt_min_ns + LATE_NS)
        g->late++;
    /* The best ages out, so that a link that became slower is seen. */
    if (alone && (!g->rtt_min_ns || rtt < g->rtt_min_ns || now - g->rtt_min_at > LINK_AGE_NS)) {
        g->rtt_min_ns = rtt;
        g->rtt_min_at = now;
    }
}

/**
 * Adapt to the link after an acknowledgement, or before a frame while they
 * are suspended: fewer frames in flight and a lower rate once the line has
 * looked congested at every reading for CONGESTED_NS, by a round trip that
 * exceeds the link's best by more than its own delay, by the client or the
 * line holding frames back (`held`) or by TCP sending again (`lost`); more
 * of both, slowly, while `grow` allows it and the round trip stays near the
 * link's best. Readings further apart than CONGESTED_NS and the smoothed
 * round trip start the count again: on a slow line each acknowledgement
 * comes about a round trip after the last, since a frame takes most of it to
 * cross. Returns whether it changed them.
 */
static int adapt(struct conn *c, int held, int lost, int grow)
{
    struct graphics *g = &c->graphics;
    static uint64_t last_change;
    uint64_t now = conn_now_ns();
    uint32_t max = scaled_rate(RATE_MAX, g->width, g->height);
    uint32_t min = scaled_rate(RATE_MIN, g->width, g->height);
    int congested;

    if (!g->rtt_min_ns)
        return 0;
    congested = lost || held || g->rtt_ns > 2 * g->rtt_min_ns + 80000000ULL;
    if (!congested)
        g->congested_ns = 0;
    else if (!g->congested_ns || now - g->congested_at_ns > CONGESTED_NS + g->rtt_ns)
        g->congested_ns = now;
    if (congested)
        g->congested_at_ns = now;
    if (now - last_change < 500000000ULL)
        return 0;
    if (congested && now - g->congested_ns >= CONGESTED_NS) {
        if (g->in_flight_max > CONN_MIN_IN_FLIGHT)
            g->in_flight_max--;
        g->bitrate = g->bitrate * 3 / 4 < min ? min : g->bitrate * 3 / 4;
    } else if (grow && g->rtt_ns < g->rtt_min_ns + 30000000ULL &&
               now - last_change > 2000000000ULL) {
        if (g->in_flight_max < CONN_MAX_IN_FLIGHT)
            g->in_flight_max++;
        g->bitrate = g->bitrate + g->bitrate / 16 > max ? max : g->bitrate + g->bitrate / 16;
    } else {
        return 0;
    }
    apply_rate(g);
    last_change = now;
    return 1;
}

/**
 * With the client's acknowledgements suspended, take the link's state from
 * the transport before each frame and while TCP holds one back, and adapt
 * as an acknowledgement would. Over TCP: its smoothed round trip, the best
 * of it, its retransmissions, whether a byte written to it has waited
 * unsent or the transport has been blocked as long as a late frame's
 * round trip. Over the UDP tunnel, which counts no retransmissions and
 * lengthens its round trip by them: its smoothed round trip, and whether it
 * held the frames back that long since
 * the last. The first round trip is the best until a lower one comes, since
 * a busy line may never be idle; an idle one replaces an old best. A wait
 * that ran late counts at the next reading, though it ended before it.
 */
static void follow_line(struct conn *c, uint64_t now, int blocked)
{
    struct graphics *g = &c->graphics;
    uint64_t rtt, late;
    int held = 0, lost = 0, idle;

    /* Each transport measures a best of its own. */
    if (g->followed != 1 + c->link.pictures_udp) {
        g->followed = 1 + c->link.pictures_udp;
        g->rtt_ns = g->rtt_min_ns = 0;
        g->wait_ns = 0;
        g->blocked_at_ns = 0;
        g->held = 0;
        g->blocked_seen_ns = c->link.blocked_total_ns;
    }
    late = 2 * g->rtt_min_ns + LATE_NS;
    if (c->link.pictures_udp) {
        FreeRDP_UdpSendState s;

        memset(&s, 0, sizeof(s));
        s.size = sizeof(s);
        if (!freerdp_peer_get_udp_send_state(c->peer, &s) || !s.rttMs)
            return;
        rtt = (uint64_t)s.rttMs * 1000000ULL;
        idle = c->link.blocked_total_ns == g->blocked_seen_ns;
        held = c->link.blocked_total_ns - g->blocked_seen_ns > late;
        g->blocked_seen_ns = c->link.blocked_total_ns;
    } else {
        struct tcp_line t;

        if (g->blocked_at_ns && now - g->blocked_at_ns > late)
            g->held = 1;
        if (!blocked)
            g->blocked_at_ns = 0;
        else if (!g->blocked_at_ns)
            g->blocked_at_ns = now;
        if (tcp_line(&t) < 0 || !t.rtt_ns)
            return;
        rtt = t.rtt_ns;
        idle = t.idle;
        lost = t.retrans != g->retrans;
        g->retrans = t.retrans;
        /* A wait ends once every byte TCP had been given when it began
         * has gone; the next begins with what TCP has been given now. */
        held = g->wait_ns && now - g->wait_ns > late;
        if (!t.unsent)
            g->wait_ns = 0;
        else if (!g->wait_ns || t.sent >= g->wait_pos) {
            g->wait_ns = now;
            g->wait_pos = t.sent + t.unsent;
        }
    }
    g->rtt_ns = rtt;
    if (!g->rtt_min_ns || rtt < g->rtt_min_ns || (idle && now - g->rtt_min_at > LINK_AGE_NS)) {
        g->rtt_min_ns = rtt;
        g->rtt_min_at = now;
    }
    adapt(c, held || g->held, lost, !blocked);
    g->held = 0;
}

/** Check the send limit and measure a TCP block through the first clear poll. */
static int video_blocked(struct conn *c)
{
    struct graphics *g = &c->graphics;
    int blocked = link_blocked(c);

    if (g->caps_confirmed && g->acks_suspended && !c->link.pictures_udp &&
        (blocked || g->blocked_at_ns || g->wait_ns || g->held))
        follow_line(c, conn_now_ns(), blocked);
    return blocked;
}

/** The client acknowledged a frame, or suspended its acknowledgements. */
static UINT on_frame_ack(RdpgfxServerContext *ctx, const RDPGFX_FRAME_ACKNOWLEDGE_PDU *pdu)
{
    struct conn *c = ctx->custom;
    struct graphics *g = &c->graphics;
    uint64_t now = conn_now_ns();
    struct tcp_line t;
    uint32_t share = g->bitrate / 8 / (g->fps ? g->fps : 30);
    int lost = 0;

    link_heard(c, g->channel_id);

    /* Acknowledgements and the transport each measure a best of their own. */
    if ((pdu->queueDepth == SUSPEND_FRAME_ACKNOWLEDGEMENT) != g->acks_suspended) {
        g->acks_suspended = !g->acks_suspended;
        g->rtt_ns = g->rtt_min_ns = 0;
        g->followed = 0;
        conn_log(c, "the client %s, at %u kbit/s",
                 g->acks_suspended ? "suspends its frame acknowledgements"
                                   : "acknowledges its frames again",
                 g->bitrate / 1000);
    }
    if (g->acks_suspended)
        return CHANNEL_RC_OK;
    /* TCP's losses are not the tunnel's, whose own show in the delay. */
    if (!c->link.pictures_udp && tcp_line(&t) == 0) {
        lost = t.retrans != g->retrans;
        g->retrans = t.retrans;
    }
    if ((int32_t)(pdu->frameId - g->acked_id) > 0 && (int32_t)(g->frame_id - pdu->frameId) >= 0) {
        uint32_t i = pdu->frameId % 64;

        if (g->frame_id - pdu->frameId < 64)
            measure(g, now - g->sent_ns[i], g->sent_alone[i], now);
        g->acked_id = pdu->frameId;
    }
    g->ever_acked = 1;
    g->last_ack_ns = now;
    /* queueDepth counts the bytes the client has yet to decode
     * ([MS-RDPEGFX] 2.2.2.13), 0 when it does not say. */
    adapt(c, pdu->queueDepth > 2 * share, lost, 1);
    return CHANNEL_RC_OK;
}

/** The client's report of how long a frame took it; nothing uses it yet. */
static UINT on_qoe_ack(RdpgfxServerContext *ctx, const RDPGFX_QOE_FRAME_ACKNOWLEDGE_PDU *pdu)
{
    (void)ctx;
    (void)pdu;
    return CHANNEL_RC_OK;
}

/** Choose the codecs from the client's capability sets and confirm one. */
static UINT on_caps_advertise(RdpgfxServerContext *ctx, const RDPGFX_CAPS_ADVERTISE_PDU *pdu)
{
    static const UINT32 versions[] = {
        RDPGFX_CAPVERSION_107, RDPGFX_CAPVERSION_106, RDPGFX_CAPVERSION_106_ERR,
        RDPGFX_CAPVERSION_105, RDPGFX_CAPVERSION_104, RDPGFX_CAPVERSION_103,
        RDPGFX_CAPVERSION_102, RDPGFX_CAPVERSION_101, RDPGFX_CAPVERSION_10,
        RDPGFX_CAPVERSION_81,  RDPGFX_CAPVERSION_8,
    };
    struct conn *c = ctx->custom;
    struct graphics *g = &c->graphics;
    rdpSettings *s = c->ctx.settings;
    const int h264 = video_h264_available() || rdp_encoders[0] != NULL;
    RDPGFX_CAPS_CONFIRM_PDU confirm;
    RDPGFX_CAPSET caps;
    size_t v;
    UINT32 i;
    UINT rc;

    for (i = 0; i < pdu->capsSetCount; i++)
        conn_log(c, "graphics capability 0x%05x flags 0x%08x", pdu->capsSets[i].version,
                 pdu->capsSets[i].flags);
    for (v = 0; v < sizeof(versions) / sizeof(versions[0]); v++)
        for (i = 0; i < pdu->capsSetCount; i++)
            if (pdu->capsSets[i].version == versions[v])
                goto found;
    conn_log(c, "the client offers no graphics pipeline version known here");
    return CHANNEL_RC_UNSUPPORTED_VERSION;
found:
    caps = pdu->capsSets[i];
    g->codec = CODEC_PLANAR;
    if (caps.version >= RDPGFX_CAPVERSION_10) {
        if (!h264)
            caps.flags |= RDPGFX_CAPS_FLAG_AVC_DISABLED;
        /* Windows App on macOS needs one H.264 picture per command. */
        g->codec = caps.flags & RDPGFX_CAPS_FLAG_AVC_DISABLED ? CODEC_PROGRESSIVE : CODEC_AVC420;
    } else if (caps.version == RDPGFX_CAPVERSION_81) {
        if (!h264)
            caps.flags &= ~RDPGFX_CAPS_FLAG_AVC420_ENABLED;
        g->codec = caps.flags & RDPGFX_CAPS_FLAG_AVC420_ENABLED ? CODEC_AVC420 : CODEC_PROGRESSIVE;
    }
    (void)!freerdp_settings_set_bool(s, FreeRDP_GfxH264,
                                     g->codec <= CODEC_AVC420 && g->codec != CODEC_NONE);
    (void)!freerdp_settings_set_bool(s, FreeRDP_GfxAVC444, g->codec == CODEC_AVC444);
    (void)!freerdp_settings_set_bool(s, FreeRDP_GfxAVC444v2, g->codec == CODEC_AVC444V2);
    confirm.capsSet = &caps;
    rc = ctx->CapsConfirm(ctx, &confirm);
    if (rc != CHANNEL_RC_OK)
        return rc;
    g->caps_confirmed = 1;
    g->surface = 0;
    c->want_full = 1;
    conn_log(c, "graphics pipeline 0x%05x, %s", caps.version,
             g->codec == CODEC_AVC444V2      ? "AVC444v2"
             : g->codec == CODEC_AVC444      ? "AVC444"
             : g->codec == CODEC_AVC420      ? "AVC420"
             : g->codec == CODEC_PROGRESSIVE ? "progressive"
                                             : "planar");
    return CHANNEL_RC_OK;
}

/** The pipeline's channel was given its number. */
static BOOL on_channel_id(RdpgfxServerContext *ctx, UINT32 id)
{
    ((struct conn *)ctx->custom)->graphics.channel_id = id;
    return TRUE;
}

/** Make the pipeline's channel and the codecs that need no size. */
int video_init(struct conn *c)
{
    struct graphics *g = &c->graphics;

    g->gfx = rdpgfx_server_context_new(c->vcm);
    if (!g->gfx)
        return -1;
    g->gfx->rdpcontext = &c->ctx;
    g->gfx->custom = c;
    g->gfx->ChannelIdAssigned = on_channel_id;
    g->gfx->CapsAdvertise = on_caps_advertise;
    g->gfx->FrameAcknowledge = on_frame_ack;
    g->gfx->QoeFrameAcknowledge = on_qoe_ack;
    if (!g->gfx->Initialize(g->gfx, TRUE))
        return -1;
    g->planar = freerdp_bitmap_planar_context_new(PLANAR_FORMAT_HEADER_RLE, 64, 64);
    if (!g->planar)
        return -1;
    g->in_flight_max = 2;
    g->bitrate = 0; /* chosen by the first surface's size */
    g->surface_id = 1;
    return 0;
}

/** Free what video_init() and the frames made. */
void video_free(struct conn *c)
{
    struct graphics *g = &c->graphics;

    if (g->gfx) {
        if (g->gfx_opened)
            (void)!g->gfx->Close(g->gfx);
        rdpgfx_server_context_free(g->gfx);
    }
    if (g->hw)
        g->hw->ops->close(g->hw);
    h264_context_free(g->h264);
    progressive_context_free(g->progressive);
    freerdp_bitmap_planar_context_free(g->planar);
    memset(g, 0, sizeof(*g));
}

/** Open the pipeline's channel; without it the client gets bitmaps. */
int video_open(struct conn *c)
{
    struct graphics *g = &c->graphics;

    if (g->gfx_opened)
        return 0;
    if (!g->gfx->Open(g->gfx)) {
        conn_log(c, "the graphics pipeline does not open; bitmaps instead");
        (void)!freerdp_settings_set_bool(c->ctx.settings, FreeRDP_SupportGraphicsPipeline, FALSE);
        c->want_full = 1;
        return -1;
    }
    g->gfx_opened = 1;
    return 0;
}

/** The pipeline's event, set when the client sent something on it. */
HANDLE video_event(struct conn *c)
{
    return c->graphics.gfx_opened ? rdpgfx_server_get_event_handle(c->graphics.gfx) : NULL;
}

/** Read what the client sent on the pipeline. */
int video_poll(struct conn *c)
{
    HANDLE ev = video_event(c);

    if (!ev || WaitForSingleObject(ev, 0) != WAIT_OBJECT_0)
        return 0;
    return rdpgfx_server_handle_messages(c->graphics.gfx) == CHANNEL_RC_OK ? 0 : -1;
}

/** Whether frames go through the pipeline, as opposed to bitmaps. */
static int using_gfx(struct conn *c)
{
    return freerdp_settings_get_bool(c->ctx.settings, FreeRDP_SupportGraphicsPipeline);
}

/** Whether the client can take a frame now. */
int video_can_send(struct conn *c)
{
    struct graphics *g = &c->graphics;
    uint32_t out;

    if (video_blocked(c))
        return 0;
    if (!using_gfx(c))
        return 1;
    if (!g->caps_confirmed)
        return 0;
    out = frames_out(c);
    if (out < g->in_flight_max)
        return 1;
    /* Passes in flight hold back no change: it goes beside them. */
    if (g->frame_id - g->change_id >= out)
        return 1;
    /* TCP holds a change back: how long it waits counts. */
    if (g->acks_suspended)
        follow_line(c, conn_now_ns(), 0);
    return !g->acks_suspended && !g->ever_acked &&
           conn_now_ns() - g->last_sent_ns >= ACK_STALL_NS;
}

/**
 * How long until the picture may be asked for again, to sharpen what the
 * client shows: 0 when it may be now, UINT64_MAX when it needs no sharpening
 * or waits for an acknowledgement, which wakes the loop itself, and
 * TCP_POLL_NS when it waits for TCP to send. The first pass waits until no
 * change has come for the time SHARPEN_IDLE_NS describes and the client has
 * taken the last, as frames_out() counts; the passes then go at the frame
 * ceiling, which the caller keeps, with as many out as a round trip holds at
 * that rate, and no fewer than other frames or SHARPEN_IN_FLIGHT. The bytes
 * out stay within what the rate carries in a round trip, a pass at a time
 * when one is bigger, so that a change waits behind no queue on the link.
 */
uint64_t video_sharpen_ns(struct conn *c, uint64_t now)
{
    struct graphics *g = &c->graphics;
    uint64_t rtt = g->rtt_min_ns ? g->rtt_min_ns : g->rtt_ns;
    uint64_t most = rtt * (g->fps ? g->fps : 30) / 1000000000ULL + 1;
    uint64_t bytes = 0, round = g->bitrate / 8 * rtt / 1000000000ULL;
    uint64_t wait = g->acks_suspended ? TCP_POLL_NS : UINT64_MAX;
    uint64_t idle = g->motion_gap_ns + g->motion_gap_ns / 4;
    uint32_t id, out;

    if (!using_gfx(c) || !g->caps_confirmed || !g->coarse || !g->hw || g->keyframe)
        return UINT64_MAX;
    idle = idle < SHARPEN_IDLE_NS ? SHARPEN_IDLE_NS : idle > SHARPEN_IDLE_MAX_NS ? SHARPEN_IDLE_MAX_NS : idle;
    if (now - g->change_ns < idle)
        return g->change_ns + idle - now;
    if (video_blocked(c))
        return 10000000ULL;
    if (most < g->in_flight_max)
        most = g->in_flight_max;
    if (most < SHARPEN_IN_FLIGHT)
        most = SHARPEN_IN_FLIGHT;
    if (most > SHARPEN_IN_FLIGHT_MAX)
        most = SHARPEN_IN_FLIGHT_MAX;
    out = frames_out(c);
    if (g->frame_id - g->change_id < out || out >= most)
        return wait;
    for (id = g->frame_id - out + 1; id != g->frame_id + 1; id++)
        bytes += g->sent_bytes[id % 64];
    return bytes && bytes >= round ? wait : 0;
}

/** How long until video_can_send() may change without an event. */
uint64_t video_wait_ns(struct conn *c)
{
    struct graphics *g = &c->graphics;

    if (video_blocked(c))
        return 10000000ULL;
    if (using_gfx(c) && g->caps_confirmed && g->acks_suspended && !video_can_send(c))
        return TCP_POLL_NS;
    if (using_gfx(c) && g->caps_confirmed && !g->ever_acked)
        return 100000000ULL;
    return 1000000000ULL;
}

/** Log the connection's graphics so far: frames, bytes, delay and rate. */
void video_stats(struct conn *c)
{
    struct graphics *g = &c->graphics;

    conn_log(c,
             "frames: %llu sent, %llu of them to sharpen, %llu given back, %llu KiB, rtt %llu ms, "
             "%u in flight at most, %u kbit/s, coded at %u, %u new streams for the rate",
             (unsigned long long)g->frames_sent, (unsigned long long)g->passes_sent,
             (unsigned long long)g->frames_dropped,
             (unsigned long long)(g->bytes_sent / 1024),
             (unsigned long long)(g->rtt_ns / 1000000ULL), g->in_flight_max, g->bitrate / 1000,
             g->hw_rate / 1000, g->hw_restarts);
}

/** Give the client a new surface of the frame's size. */
static int gfx_reset(struct conn *c, uint32_t w, uint32_t h)
{
    struct graphics *g = &c->graphics;
    RdpgfxServerContext *ctx = g->gfx;
    RDPGFX_RESET_GRAPHICS_PDU reset;
    RDPGFX_CREATE_SURFACE_PDU create;
    RDPGFX_MAP_SURFACE_TO_OUTPUT_PDU map;
    MONITOR_DEF monitor;

    if (g->surface) {
        RDPGFX_DELETE_SURFACE_PDU del = {.surfaceId = g->surface_id};

        if (ctx->DeleteSurface(ctx, &del) != CHANNEL_RC_OK)
            return -1;
        g->surface_id++;
        g->surface = 0;
    }
    memset(&monitor, 0, sizeof(monitor));
    monitor.right = (INT32)w - 1;
    monitor.bottom = (INT32)h - 1;
    monitor.flags = MONITOR_PRIMARY;
    memset(&reset, 0, sizeof(reset));
    reset.width = w;
    reset.height = h;
    reset.monitorCount = 1;
    reset.monitorDefArray = &monitor;
    if (ctx->ResetGraphics(ctx, &reset) != CHANNEL_RC_OK)
        return -1;
    memset(&create, 0, sizeof(create));
    create.surfaceId = g->surface_id;
    create.width = (UINT16)w;
    create.height = (UINT16)h;
    create.pixelFormat = GFX_PIXEL_FORMAT_XRGB_8888;
    if (ctx->CreateSurface(ctx, &create) != CHANNEL_RC_OK)
        return -1;
    memset(&map, 0, sizeof(map));
    map.surfaceId = g->surface_id;
    if (ctx->MapSurfaceToOutput(ctx, &map) != CHANNEL_RC_OK)
        return -1;
    g->surface = 1;
    /* The link stays as it was: the rate learned on it carries over to the
     * new size, in proportion to the area. */
    if (g->bitrate && g->width && g->height) {
        uint64_t r = (uint64_t)g->bitrate * w * h / ((uint64_t)g->width * g->height);
        uint32_t min = scaled_rate(RATE_MIN, w, h), max = scaled_rate(RATE_MAX, w, h);

        g->bitrate = r < min ? min : r > max ? max : (uint32_t)r;
    } else {
        g->bitrate = scaled_rate(RATE_START, w, h);
    }
    g->width = w;
    g->height = h;
    (void)!freerdp_settings_set_uint32(c->ctx.settings, FreeRDP_DesktopWidth, w);
    (void)!freerdp_settings_set_uint32(c->ctx.settings, FreeRDP_DesktopHeight, h);
    if (g->h264 && !h264_context_reset(g->h264, w, h))
        return -1;
    if (g->progressive && !progressive_context_reset(g->progressive))
        return -1;
    if (g->hw) {
        g->hw->ops->close(g->hw);
        g->hw = NULL;
    }
    /* The next frame tries every encoder at the new size. */
    g->hw_next = 0;
    g->hw_again_ns = 0;
    g->keyframe = 1;
    g->coarse = 0;
    apply_rate(g);
    return 0;
}

/** The rectangles of a frame to send: its damage, or all of it. */
static int frame_rects(const struct rdp_frame *f, int full, RECTANGLE_16 *r, RECTANGLE_16 *bounds)
{
    int i, n = 0;

    if (full || f->ndamage == 0) {
        r[0].left = r[0].top = 0;
        r[0].right = (UINT16)f->width;
        r[0].bottom = (UINT16)f->height;
        *bounds = r[0];
        return 1;
    }
    for (i = 0; i < f->ndamage; i++) {
        r[n].left = (UINT16)f->damage[i].x;
        r[n].top = (UINT16)f->damage[i].y;
        r[n].right = (UINT16)(f->damage[i].x + f->damage[i].w);
        r[n].bottom = (UINT16)(f->damage[i].y + f->damage[i].h);
        if (n == 0) {
            *bounds = r[0];
        } else {
            bounds->left = r[n].left < bounds->left ? r[n].left : bounds->left;
            bounds->top = r[n].top < bounds->top ? r[n].top : bounds->top;
            bounds->right = r[n].right > bounds->right ? r[n].right : bounds->right;
            bounds->bottom = r[n].bottom > bounds->bottom ? r[n].bottom : bounds->bottom;
        }
        n++;
    }
    return n;
}

/** A metablock that names the given rectangles, for a GPU encoder's stream. */
static int meta_from_rects(RDPGFX_H264_METABLOCK *meta, const RECTANGLE_16 *r, int n)
{
    int i;

    memset(meta, 0, sizeof(*meta));
    meta->regionRects = calloc((size_t)n, sizeof(*meta->regionRects));
    meta->quantQualityVals = calloc((size_t)n, sizeof(*meta->quantQualityVals));
    if (!meta->regionRects || !meta->quantQualityVals) {
        free(meta->regionRects);
        free(meta->quantQualityVals);
        return -1;
    }
    for (i = 0; i < n; i++) {
        meta->regionRects[i] = r[i];
        meta->quantQualityVals[i].qp = 22;
        meta->quantQualityVals[i].qualityVal = 100;
    }
    meta->numRegionRects = (UINT32)n;
    return 0;
}

/** The bytes of an AVC420 stream with its metablock ([MS-RDPEGFX] 2.2.4.4). */
static UINT32 avc420_size(const RDPGFX_AVC420_BITMAP_STREAM *s)
{
    return 4 + s->meta.numRegionRects * 10 + s->length;
}

/** The codec's id on the wire. */
static UINT16 codec_id(int codec)
{
    switch (codec) {
    case CODEC_AVC444V2:
        return RDPGFX_CODECID_AVC444v2;
    case CODEC_AVC444:
        return RDPGFX_CODECID_AVC444;
    case CODEC_AVC420:
        return RDPGFX_CODECID_AVC420;
    case CODEC_PROGRESSIVE:
        return RDPGFX_CODECID_CAPROGRESSIVE;
    default:
        return RDPGFX_CODECID_PLANAR;
    }
}

/**
 * Set when the encoders before hw_next, which come first in rdp_encoders
 * since they are better, are tried again: for as long as the connection
 * lasts, at waits that grow to HW_WAIT_MAX_NS, when one of them has coded a
 * picture on it, and otherwise HW_TRIES times.
 */
static void hw_later(struct graphics *g, uint64_t now)
{
    uint64_t wait;

    if (g->hw_worked & ((1u << g->hw_next) - 1)) {
        wait = g->hw_wait_ns ? 2 * g->hw_wait_ns : HW_WAIT_NS;
        g->hw_wait_ns = wait = wait < HW_WAIT_MAX_NS ? wait : HW_WAIT_MAX_NS;
    } else if (g->hw_next && g->hw_tries < HW_TRIES) {
        wait = HW_WAIT_NS << g->hw_tries++;
    } else {
        g->hw_again_ns = 0;
        return;
    }
    g->hw_again_ns = now + wait;
}

/**
 * Have an encoder of rdp_encoders open for f, where one takes it: when none
 * is, the first from hw_next on, and when hw_later()'s time has come, the
 * first from the best that has worked. The encoder in use stays when none
 * before it opens; when one does, its first picture is an IDR of the whole
 * desktop.
 */
static void hw_open(struct graphics *g, const struct rdp_frame *f)
{
    const struct rdp_encoder_config cfg = {
        .codec = g->codec == CODEC_AVC444V2 ? RDP_CODEC_AVC444V2
                 : g->codec == CODEC_AVC444 ? RDP_CODEC_AVC444
                                            : RDP_CODEC_AVC420,
        .kind = f->kind,
        .width = f->width,
        .height = f->height,
        .format = f->format,
        .fps = g->fps,
        .bitrate = g->bitrate,
    };
    const uint64_t now = conn_now_ns();
    const int again = g->hw_again_ns && now >= g->hw_again_ns;
    const uint32_t worked = g->hw_worked & ((1u << g->hw_next) - 1);
    struct rdp_encoder *hw = NULL;
    int i = again ? (worked ? ffs((int)worked) - 1 : 0) : g->hw_next;

    if (!again && (g->hw || !rdp_encoders[i]))
        return;
    for (; rdp_encoders[i] && !(g->hw && i == g->hw_next); i++)
        if (rdp_encoders[i]->open(&cfg, &hw) == 0)
            break;
    g->hw_next = i;
    if (hw) {
        if (g->hw)
            g->hw->ops->close(g->hw);
        g->hw = hw;
        g->hw_rate = cfg.bitrate;
        g->hw_open_ns = now;
        g->keyframe = 1;
    }
    if (again || !g->hw_again_ns)
        hw_later(g, now);
}

/**
 * Code a frame with the encoder that hw_open() left open; a `pass` refines
 * the picture the client has. An encoder that fails a picture is closed, the
 * next in the list takes over at the next frame, from an IDR of the whole
 * picture, and hw_later() says when the one that failed is tried again; the
 * log has the first failure since it last coded a picture. A producer's
 * fence that did not signal in time is no such failure: the same encoder
 * waits for it again. Returns 1 with the command's extra filled and *out
 * holding what the encoder said of the picture, 0 when no such encoder serves
 * it, -EAGAIN when the encoder skipped or failed it.
 */
static int hw_encode(struct conn *c, const struct rdp_frame *f, const RECTANGLE_16 *r, int n,
                     int pass, struct rdp_encoded *out, RDPGFX_AVC420_BITMAP_STREAM *avc420,
                     RDPGFX_AVC444_BITMAP_STREAM *avc444)
{
    struct graphics *g = &c->graphics;
    const uint32_t self = 1u << g->hw_next;
    int i, err;

    if (!g->hw)
        return 0;
    if (g->codec == CODEC_AVC420 && f->kind == RDP_FRAME_MEMORY && !pass &&
        strcmp(g->hw->ops->name, "vaapi-upload") == 0) {
        g->hw->input_done = conn_prefetch_frame;
        g->hw->input_arg = c;
    }
    err = g->hw->ops->encode(
        g->hw, f, (g->keyframe ? RDP_ENCODE_KEYFRAME : 0) | (pass ? RDP_ENCODE_REFINE : 0), out);
    g->hw->input_done = NULL;
    if (err == -EAGAIN)
        return -EAGAIN;
    if (err < 0 || out->nstreams < 1) {
        uint64_t now = conn_now_ns();

        /* The encoder codes its next picture as an IDR; the client must
         * have it whole. */
        g->keyframe = 1;
        if (err == -ETIMEDOUT)
            return -EAGAIN;
        if (!(g->hw_failed & self))
            conn_log(c, "encoder %s failed: %s", g->hw->ops->name,
                     strerror(err < 0 ? -err : EIO));
        g->hw_failed |= self;
        g->hw->ops->close(g->hw);
        g->hw = NULL;
        if (now - g->hw_open_ns >= HW_STEADY_NS)
            g->hw_wait_ns = 0;
        g->hw_next++;
        hw_later(g, now);
        return -EAGAIN;
    }
    g->hw_worked |= self;
    g->hw_failed &= ~self;
    if (g->codec == CODEC_AVC420) {
        avc420->data = (BYTE *)out->stream[0].data;
        avc420->length = (UINT32)out->stream[0].size;
        return meta_from_rects(&avc420->meta, r, n) < 0 ? -ENOMEM : 1;
    }
    avc444->LC = (BYTE)out->lc;
    for (i = 0; i < out->nstreams && i < 2; i++) {
        avc444->bitstream[i].data = (BYTE *)out->stream[i].data;
        avc444->bitstream[i].length = (UINT32)out->stream[i].size;
        if (meta_from_rects(&avc444->bitstream[i].meta, r, n) < 0)
            return -ENOMEM;
    }
    return 1;
}

/**
 * Note a frame sent; `out` is what an encoder of rdp_encoders said of it,
 * or NULL. A change coded coarser than sharp text, or not small by
 * rdp_small_bytes() at the encoder's own rate from an encoder that does not
 * say how finely, makes the client's picture coarse and starts the count of
 * passes again; a fine or small one leaves both as they were, so that a
 * blinking cursor neither ends nor renews the passes. A pass leaves the
 * picture coarse until the encoder calls it sharp or the pass is the last
 * that SHARPEN_PASSES allows. A pass that the encoder found to be a change,
 * since the picture moved again before the session took it whole, counts as
 * a change: the next pass waits for the picture to stand still again.
 */
static void sharpen_note(struct graphics *g, int pass, const struct rdp_encoded *out,
                         uint32_t bytes)
{
    uint32_t small = rdp_small_bytes(g->hw_rate, g->fps);
    uint64_t now = conn_now_ns();

    if (!pass || (out && out->changed)) {
        /* A pass between two changes ended the motion: the picture stood. */
        if (g->change_ns && g->change_id + 1 == g->frame_id &&
            now - g->change_ns < SHARPEN_IDLE_MAX_NS) {
            if (now - g->change_ns > g->motion_gap_ns)
                g->motion_gap_ns = now - g->change_ns;
        } else {
            g->motion_gap_ns = 0;
        }
        g->change_id = g->frame_id;
        g->change_ns = now;
        if (!out) {
            g->coarse = 0;
        } else if (out->qp > RDP_SHARP_QP || (out->qp < 0 && bytes >= small)) {
            g->coarse = 1;
            g->passes = 0;
        }
        return;
    }
    g->passes++;
    g->passes_sent++;
    if (!out || out->sharp || g->passes >= SHARPEN_PASSES)
        g->coarse = 0;
}

/**
 * Send a frame through the graphics pipeline; a `pass` is the client's
 * picture again, to sharpen it. Returns 0, -EAGAIN when the encoder skipped
 * the frame and its damage must come again, or -errno.
 */
static int gfx_send(struct conn *c, const struct rdp_frame *f, int full, int pass)
{
    struct graphics *g = &c->graphics;
    RdpgfxServerContext *ctx = g->gfx;
    RECTANGLE_16 rects[RDP_CAPTURE_MAX_RECTS], bounds;
    RDPGFX_SURFACE_COMMAND cmd;
    RDPGFX_START_FRAME_PDU start;
    RDPGFX_END_FRAME_PDU end;
    RDPGFX_AVC420_BITMAP_STREAM avc420;
    RDPGFX_AVC444_BITMAP_STREAM avc444;
    struct rdp_encoded out;
    const UINT32 fmt = pixel_format(f->format);
    int n, i, rc = 0, err = 0, hw = 0;
    UINT error = CHANNEL_RC_OK;
    uint32_t bytes = 0;

    if (!g->surface || f->width != g->width || f->height != g->height) {
        if (gfx_reset(c, f->width, f->height) < 0)
            return -EIO;
        full = 1;
    }
    if (g->acks_suspended)
        follow_line(c, conn_now_ns(), 0);
    if (g->codec >= CODEC_AVC444V2 && g->codec <= CODEC_AVC420)
        hw_open(g, f);
    /* A pass refines what an encoder of ours coded before, and shows the
     * whole of it: outside the last changes too it may be finer now. */
    pass = pass && g->coarse && g->hw && !g->keyframe;
    n = frame_rects(f, full || pass || g->keyframe, rects, &bounds);
    memset(&cmd, 0, sizeof(cmd));
    memset(&avc420, 0, sizeof(avc420));
    memset(&avc444, 0, sizeof(avc444));
    memset(&start, 0, sizeof(start));
    memset(&end, 0, sizeof(end));
    start.frameId = end.frameId = g->frame_id + 1;
    start.timestamp = (UINT32)(conn_now_ns() / 1000000ULL);
    cmd.surfaceId = g->surface_id;
    cmd.codecId = codec_id(g->codec);
    cmd.format = wire_format(f->format);
    cmd.right = f->width;
    cmd.bottom = f->height;
    cmd.width = f->width;
    cmd.height = f->height;

    switch (g->codec) {
    case CODEC_AVC420:
    case CODEC_AVC444:
    case CODEC_AVC444V2:
        if (!pass) {
            uint64_t area = 0;

            for (i = 0; i < n; i++)
                area += (uint64_t)(rects[i].right - rects[i].left) *
                        (rects[i].bottom - rects[i].top);
            rate_rise(g, area, g->keyframe);
        }
        rc = hw_encode(c, f, rects, n, pass, &out, &avc420, &avc444);
        if (rc == -EAGAIN || rc == -ENOMEM) {
            err = rc;
            goto out;
        }
        hw = rc == 1;
        if (!hw) {
            if (!f->data)
                return -ENOTSUP;
            if (!g->h264) {
                g->h264 = h264_context_new(TRUE);
                if (!g->h264 || !h264_context_reset(g->h264, f->width, f->height))
                    return -EIO;
                h264_context_set_option(g->h264, H264_CONTEXT_OPTION_USAGETYPE,
                                        H264_SCREEN_CONTENT_REAL_TIME);
                h264_context_set_option(g->h264, H264_CONTEXT_OPTION_RATECONTROL,
                                        H264_RATECONTROL_VBR);
                h264_context_set_option(g->h264, H264_CONTEXT_OPTION_FRAMERATE, g->fps);
                h264_context_set_option(g->h264, H264_CONTEXT_OPTION_BITRATE, g->bitrate);
            } else if (g->keyframe && !h264_context_reset(g->h264, f->width, f->height)) {
                return -EIO;
            }
            if (g->codec == CODEC_AVC420)
                rc = avc420_compress(g->h264, f->data, fmt, f->stride, f->width, f->height, &bounds,
                                     &avc420.data, &avc420.length, &avc420.meta);
            else
                rc = avc444_compress(g->h264, f->data, fmt, f->stride, f->width, f->height,
                                     g->codec == CODEC_AVC444V2 ? 2 : 1, &bounds, &avc444.LC,
                                     &avc444.bitstream[0].data, &avc444.bitstream[0].length,
                                     &avc444.bitstream[1].data, &avc444.bitstream[1].length,
                                     &avc444.bitstream[0].meta, &avc444.bitstream[1].meta);
            if (rc < 0) {
                g->keyframe = 1;
                err = -EIO;
                goto out;
            }
            if (rc == 2) {
                err = -EAGAIN; /* the rate control skipped it; its damage comes again */
                goto out;
            }
            if (rc == 0)
                goto out; /* nothing changed */
        }
        if (g->codec == CODEC_AVC420) {
            cmd.extra = &avc420;
            bytes = avc420.length;
        } else {
            /* With only the chroma view changed, LC 2, the chroma stream is
             * the first and only one on the wire; avc444_compress() leaves it
             * in the second place. */
            if (avc444.LC == 2 && !hw) {
                RDPGFX_AVC420_BITMAP_STREAM empty = avc444.bitstream[0];

                avc444.bitstream[0] = avc444.bitstream[1];
                avc444.bitstream[1] = empty;
            }
            /* A view without a stream is lost to the client, and the encoder
             * may hold it as coded: start again from a whole picture. */
            if (!avc444.bitstream[0].length || (avc444.LC == 0 && !avc444.bitstream[1].length)) {
                g->keyframe = 1;
                err = -EAGAIN;
                goto out;
            }
            avc444.cbAvc420EncodedBitstream1 = avc420_size(&avc444.bitstream[0]);
            cmd.extra = &avc444;
            bytes = avc444.bitstream[0].length + avc444.bitstream[1].length;
        }
        error = ctx->SurfaceFrameCommand(ctx, &cmd, &start, &end);
        break;

    case CODEC_PROGRESSIVE: {
        REGION16 region;

        if (!f->data)
            return -ENOTSUP;
        if (!g->progressive && !(g->progressive = progressive_context_new(TRUE)))
            return -ENOMEM;
        region16_init(&region);
        for (i = 0; i < n; i++)
            if (!region16_union_rect(&region, &region, &rects[i])) {
                region16_uninit(&region);
                return -ENOMEM;
            }
        rc = progressive_compress(g->progressive, f->data, f->stride * f->height, fmt, f->width,
                                  f->height, f->stride, &region, &cmd.data, &cmd.length);
        region16_uninit(&region);
        if (rc < 0) {
            err = -EIO;
            goto out;
        }
        if (rc == 0)
            goto out;
        bytes = cmd.length;
        error = ctx->SurfaceFrameCommand(ctx, &cmd, &start, &end);
        cmd.data = NULL;
        break;
    }

    default:
        if (!f->data)
            return -ENOTSUP;
        error = ctx->StartFrame(ctx, &start);
        for (i = 0; i < n && error == CHANNEL_RC_OK; i++) {
            UINT32 w = rects[i].right - rects[i].left, h = rects[i].bottom - rects[i].top;
            const BYTE *src = f->data + (size_t)rects[i].top * f->stride + rects[i].left * 4u;

            if (!freerdp_bitmap_planar_context_reset(g->planar, w, h))
                return -ENOMEM;
            freerdp_planar_topdown_image(g->planar, TRUE);
            cmd.data = freerdp_bitmap_compress_planar(g->planar, src, fmt, w, h, f->stride, NULL,
                                                      &cmd.length);
            if (!cmd.data)
                return -ENOMEM;
            cmd.left = rects[i].left;
            cmd.top = rects[i].top;
            cmd.right = rects[i].right;
            cmd.bottom = rects[i].bottom;
            cmd.width = w;
            cmd.height = h;
            bytes += cmd.length;
            error = ctx->SurfaceCommand(ctx, &cmd);
            free(cmd.data);
            cmd.data = NULL;
        }
        if (error == CHANNEL_RC_OK)
            error = ctx->EndFrame(ctx, &end);
        break;
    }
    if (error != CHANNEL_RC_OK) {
        err = -EIO;
        goto out;
    }
    if (g->codec >= CODEC_AVC444V2 && g->codec <= CODEC_AVC420) {
        const char *encoder = hw ? g->hw->ops->name : "software (OpenH264)";

        if (!g->encoder_sent || strcmp(g->encoder_sent, encoder) != 0) {
            conn_log(c, "frames coded by %s", encoder);
            g->encoder_sent = encoder;
        }
    }
    g->sent_alone[(g->frame_id + 1) % 64] = g->frame_id == g->acked_id && !g->acks_suspended;
    g->frame_id++;
    g->sent_ns[g->frame_id % 64] = conn_now_ns();
    g->sent_bytes[g->frame_id % 64] = bytes;
    g->last_sent_ns = g->sent_ns[g->frame_id % 64];
    g->bytes_sent += bytes;
    g->frames_sent++;
    g->keyframe = 0;
    sharpen_note(g, pass, hw ? &out : NULL, bytes);
out:
    if (hw) {
        free(avc420.meta.regionRects);
        free(avc420.meta.quantQualityVals);
        for (i = 0; i < 2; i++) {
            free(avc444.bitstream[i].meta.regionRects);
            free(avc444.bitstream[i].meta.quantQualityVals);
        }
    } else {
        free_h264_metablock(&avc420.meta);
        free_h264_metablock(&avc444.bitstream[0].meta);
        free_h264_metablock(&avc444.bitstream[1].meta);
    }
    return err;
}

/**
 * Send a frame as bitmap updates, in 64-pixel tiles compressed with the
 * planar codec, to a client without the pipeline. Returns 0 or -errno.
 */
static int bitmap_send(struct conn *c, const struct rdp_frame *f, int full)
{
    struct graphics *g = &c->graphics;
    rdpUpdate *update = c->ctx.update;
    rdpSettings *s = c->ctx.settings;
    const UINT32 fmt = pixel_format(f->format);
    const UINT32 max = freerdp_settings_get_uint32(s, FreeRDP_MultifragMaxRequestSize);
    RECTANGLE_16 rects[RDP_CAPTURE_MAX_RECTS], bounds;
    BITMAP_DATA tiles[64];
    uint8_t *bufs[64], tile[64 * 64 * 4];
    UINT32 ntiles = 0, size = 0, x, y;
    int n, i, err = 0;

    if (f->width != g->width || f->height != g->height) {
        /* The client takes a new size by activating again. */
        (void)!freerdp_settings_set_uint32(s, FreeRDP_DesktopWidth, f->width);
        (void)!freerdp_settings_set_uint32(s, FreeRDP_DesktopHeight, f->height);
        if (!update->DesktopResize(update->context))
            return -EIO;
        c->activated = 0;
        g->width = f->width;
        g->height = f->height;
        return -EAGAIN;
    }
    if (!f->data)
        return -ENOTSUP;
    n = frame_rects(f, full, rects, &bounds);
    memset(bufs, 0, sizeof(bufs));
    for (i = 0; i < n && !err; i++) {
        /* Tiles on a 64-pixel grid, so that two rectangles share theirs. */
        UINT32 x0 = rects[i].left & ~63u, y0 = rects[i].top & ~63u;

        for (y = y0; y < rects[i].bottom && !err; y += 64)
            for (x = x0; x < rects[i].right && !err; x += 64) {
                BITMAP_DATA *b = &tiles[ntiles];
                UINT32 w = f->width - x < 64 ? f->width - x : 64;
                UINT32 h = f->height - y < 64 ? f->height - y : 64;
                UINT32 pw = (w + 3) & ~3u, ph = (h + 3) & ~3u, row, len = 0;

                /* A bitmap's sides are multiples of 4; the copy is padded
                 * and the destination clips it. */
                memset(tile, 0, sizeof(tile));
                for (row = 0; row < h; row++)
                    memcpy(tile + row * 256, f->data + (size_t)(y + row) * f->stride + x * 4,
                           w * 4);
                if (!freerdp_bitmap_planar_context_reset(g->planar, pw, ph)) {
                    err = -ENOMEM;
                    break;
                }
                bufs[ntiles] =
                    freerdp_bitmap_compress_planar(g->planar, tile, fmt, pw, ph, 256, NULL, &len);
                if (!bufs[ntiles]) {
                    err = -ENOMEM;
                    break;
                }
                memset(b, 0, sizeof(*b));
                b->destLeft = x;
                b->destTop = y;
                b->destRight = x + w - 1;
                b->destBottom = y + h - 1;
                b->width = pw;
                b->height = ph;
                b->bitsPerPixel = 32;
                b->compressed = TRUE;
                b->bitmapDataStream = bufs[ntiles];
                b->bitmapLength = len;
                b->cbCompMainBodySize = len;
                b->cbScanWidth = pw * 4;
                b->cbUncompressedSize = pw * ph * 4;
                size += len + 32;
                ntiles++;
                if (ntiles == 64 || size > max / 2) {
                    BITMAP_UPDATE u = {.number = ntiles, .rectangles = tiles};

                    if (!update->BitmapUpdate(&c->ctx, &u))
                        err = -EIO;
                    g->bytes_sent += size;
                    while (ntiles)
                        free(bufs[--ntiles]);
                    size = 0;
                }
            }
    }
    if (!err && ntiles) {
        BITMAP_UPDATE u = {.number = ntiles, .rectangles = tiles};

        if (!update->BitmapUpdate(&c->ctx, &u))
            err = -EIO;
        g->bytes_sent += size;
    }
    while (ntiles)
        free(bufs[--ntiles]);
    if (!err) {
        g->frames_sent++;
        g->last_sent_ns = conn_now_ns();
    }
    return err;
}

/**
 * Send a frame; a `pass` answers a request for the picture again, which only
 * the graphics pipeline's H.264 sharpens. Returns 0, -EAGAIN when it should
 * go again later with its damage, or -errno when the connection cannot go on.
 */
int video_send(struct conn *c, const struct rdp_frame *f, int pass)
{
    int full = (f->flags & RDP_FRAME_FULL) != 0;

    if (using_gfx(c))
        return gfx_send(c, f, full, pass);
    return bitmap_send(c, f, full);
}
