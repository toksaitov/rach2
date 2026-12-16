/*
 * link.c: a connection's two transports, TCP and the UDP tunnel beside it
 * ([MS-RDPEMT], [MS-RDPEUDP2]).
 *
 * FreeRDP speaks the protocols. Here the connection asks rdpd for the
 * tunnel's socket, follows the tunnel from its offer to its use, measures
 * both paths while it lasts, and tells rdpd what they were like, from which
 * rdpd chooses the transport of the client's next connection. The dynamic
 * channels move to the tunnel all at once and never back ([MS-RDPEDYC]
 * 3.1.5.3), so a tunnel lost before that leaves the connection on TCP, and
 * one lost after it ends the connection, which the client then makes anew.
 */

#define _GNU_SOURCE
#include <string.h>

#include <freerdp/autodetect.h>
#include <freerdp/server/udp.h>
#include <freerdp/settings.h>
#include <freerdp/transport_io.h>

#include "conn.h"
#include "tcp.h"

#define CLIENT_FD 3

/* How long rdpd has to answer an offer, ms. It only starts a program. */
#define OFFER_MS 5000
/* How often both paths are measured. */
#define PROBE_NS 2000000000ULL
/* How long the tunnel may be silent, with a question out that TCP has
 * answered meanwhile, before it counts as lost. RDP-UDP's own timer takes
 * four times as long, and the screen stands still until then. */
#define SILENT_NS 4000000000ULL

/** Ask rdpd for the tunnel's socket; -1 keeps the connection on TCP. */
static int on_offer(void *custom, const BYTE hash[32])
{
    struct conn *c = custom;
    struct rdp_msg_udp_offer q;
    const struct rdp_msg_udp_answer *a;
    int fd = -1;

    if (c->link.offered || !c->checked)
        return -1;
    memcpy(q.hash, hash, sizeof(q.hash));
    if (rdp_msg_send(c->ctl, RDP_MSG_UDP_OFFER, &q, sizeof(q), NULL, 0) < 0 ||
        conn_wait_msg(c->ctl, c->msg, OFFER_MS) <= 0)
        return -1;
    a = (const void *)c->msg->body;
    if (c->msg->hdr.type == RDP_MSG_UDP_ANSWER && rdp_msg_fits(c->msg, sizeof(*a)) && a->ok == 1 &&
        c->msg->hdr.nfds == 1) {
        fd = c->msg->fds[0];
        c->msg->fds[0] = -1;
        c->link.offered = 1;
    }
    rdp_msg_close_fds(c->msg);
    return fd;
}

/** The tunnel's state changed: log it, and report one that is lost. */
static void on_link_changed(void *custom, FreeRDP_UdpLinkState state)
{
    struct conn *c = custom;
    static const char *const names[] = {"lost", "offered", "the client's first datagram came",
                                        "the client proved its cookie", "ready"};

    if (state <= FREERDP_UDP_LINK_READY)
        conn_log(c, "UDP: %s", names[state]);
    if (state == FREERDP_UDP_LINK_NONE && c->link.state != FREERDP_UDP_LINK_NONE && !c->link.ending)
        link_lost(c);
    c->link.state = state;
}

/** A client answered the question asked over TCP. */
static BOOL on_tcp_answer(rdpAutoDetect *a, RDP_TRANSPORT_TYPE transport, UINT16 seq)
{
    struct conn *c = (struct conn *)a->context;
    struct link *l = &c->link;
    uint64_t rtt;

    (void)transport;
    if (!l->tcp_asked_ns || seq != l->tcp_seq)
        return TRUE;
    rtt = conn_now_ns() - l->tcp_asked_ns;
    l->tcp_rtt_ns = l->tcp_rtt_ns ? (3 * l->tcp_rtt_ns + rtt) / 4 : rtt;
    l->tcp_answered_ns = l->tcp_asked_ns;
    l->tcp_asked_ns = 0;
    return TRUE;
}

/** A client answered the question asked through the tunnel. */
static BOOL on_udp_answer(rdpAutoDetect *a, RDP_TRANSPORT_TYPE transport, UINT16 seq, UINT16 type,
                          UINT32 ms, UINT32 bytes)
{
    struct conn *c = (struct conn *)a->context;
    struct link *l = &c->link;
    uint64_t rtt;

    (void)type;
    (void)ms;
    (void)bytes;
    if (transport != RDP_TRANSPORT_UDP_R || !l->udp_asked_ns || seq != l->udp_seq)
        return TRUE;
    rtt = conn_now_ns() - l->udp_asked_ns;
    l->udp_rtt_ns = l->udp_rtt_ns ? (3 * l->udp_rtt_ns + rtt) / 4 : rtt;
    l->udp_asked_ns = 0;
    return TRUE;
}

/** Set what FreeRDP offers: the reliable tunnel when rdpd has a UDP port. */
int link_init(struct conn *c, int udp)
{
    rdpSettings *s = c->ctx.settings;
    rdpAutoDetect *a = autodetect_get(&c->ctx);
    FreeRDP_UdpPeerCallbacks cb;

    c->link.enabled = udp;
    if (!freerdp_settings_set_bool(s, FreeRDP_SupportMultitransport, udp) ||
        !freerdp_settings_set_uint32(s, FreeRDP_MultitransportFlags,
                                     udp ? TRANSPORT_TYPE_UDP_FECR | SOFTSYNC_TCP_TO_UDP : 0))
        return -1;
    if (!udp)
        return 0;
    memset(&cb, 0, sizeof(cb));
    cb.size = sizeof(cb);
    cb.LinkChanged = on_link_changed;
    cb.Offer = on_offer;
    a->RTTMeasureResponse = on_tcp_answer;
    a->BandwidthMeasureResults = on_udp_answer;
    return freerdp_peer_set_udp_callbacks(c->peer, &cb, c) ? 0 : -1;
}

/** Tell rdpd what the pictures' transport measured since the last report. */
static void report(struct conn *c, int failed)
{
    struct link *l = &c->link;
    struct graphics *g = &c->graphics;
    uint64_t now = conn_now_ns(), span = now - l->since_ns;
    struct rdp_msg_path m;

    if (!l->enabled || c->ctl < 0)
        return;
    memset(&m, 0, sizeof(m));
    m.udp = (uint32_t)l->pictures_udp;
    m.failed = (uint32_t)failed;
    m.frames = g->delays;
    if (g->delays) {
        m.delay_ms = (uint32_t)(g->delay_ns / g->delays / 1000000ULL);
        m.late_pm = (uint32_t)((uint64_t)g->late * 1000 / g->delays);
    }
    if (l->since_ns && span)
        m.blocked_pm = (uint32_t)(l->blocked_ns * 1000 / span);
    m.tcp_rtt_ms = (uint32_t)(l->tcp_rtt_ns / 1000000ULL);
    m.udp_rtt_ms = (uint32_t)(l->udp_rtt_ns / 1000000ULL);
    rdp_msg_send(c->ctl, RDP_MSG_PATH, &m, sizeof(m), NULL, 0);
    if (m.frames)
        conn_log(c,
                 "path: %u frames by %s answered in %u ms, %u per mille late, held back %u per "
                 "mille of the time, round trip %u ms by TCP, %u ms by UDP",
                 m.frames, m.udp ? "UDP" : "TCP", m.delay_ms, m.late_pm, m.blocked_pm, m.tcp_rtt_ms,
                 m.udp_rtt_ms);
    g->delay_ns = 0;
    g->delays = g->late = 0;
    l->blocked_ns = 0;
    l->since_ns = now;
}

/** The tunnel is gone; what used it ends with the connection. */
void link_lost(struct conn *c)
{
    if (c->link.reported_loss)
        return;
    c->link.reported_loss = 1;
    report(c, 1);
}

/** The connection ends: the last report, before FreeRDP takes the tunnel down. */
void link_close(struct conn *c)
{
    if (!c->link.reported_loss)
        report(c, 0);
    c->link.ending = 1;
}

/** Whether a dynamic channel's data goes to the client by UDP, and whether the
 * client's last came that way. */
static void channel_transport(struct conn *c, uint32_t id, int *to, int *from)
{
    BOOL t = FALSE, f = FALSE;

    if (!id || c->link.state != FREERDP_UDP_LINK_READY ||
        !freerdp_server_get_channel_transport(c->vcm, id, &t, &f))
        t = f = FALSE;
    *to = t;
    *from = f;
}

/** Whether what the client last sent on a dynamic channel came by UDP, which
 * also shows that the tunnel lives. */
int link_heard(struct conn *c, uint32_t channel)
{
    int to, from;

    channel_transport(c, channel, &to, &from);
    if (from)
        c->link.udp_heard_ns = conn_now_ns();
    return from;
}

/** Log how a kind of input came, when that changed. */
void link_input(struct conn *c, enum link_kind kind)
{
    static const char *const ways[] = {"the main connection", "Core Input over TCP",
                                       "Core Input over UDP"};
    static const char *const kinds[] = {"the keyboard", "the pointer"};

    if (c->link.came[kind] == 1 + (int)c->link.way)
        return;
    c->link.came[kind] = 1 + (int)c->link.way;
    if (c->link.offered)
        conn_log(c, "%s comes by %s", kinds[kind], ways[c->link.way]);
}

/** Whether the line to the client holds as much as it should. */
int link_blocked(struct conn *c)
{
    FreeRDP_UdpSendState s;

    if (c->link.pictures_udp) {
        memset(&s, 0, sizeof(s));
        s.size = sizeof(s);
        return !freerdp_peer_get_udp_send_state(c->peer, &s) || s.writeBlocked;
    }
    return c->peer->IsWriteBlocked(c->peer) || rdp_tcp_unsent(CLIENT_FD) > CONN_BACKLOG_BYTES;
}

/** Whether the client answers the questions that probe() asks. */
static int can_probe(struct conn *c)
{
    return freerdp_settings_get_bool(c->ctx.settings, FreeRDP_NetworkAutoDetect);
}

/** Ask both paths a question, and give the tunnel up when only TCP answers. */
static void probe(struct conn *c, uint64_t now)
{
    struct link *l = &c->link;
    rdpAutoDetect *a = autodetect_get(&c->ctx);
    uint64_t heard = l->udp_heard_ns > l->udp_asked_ns ? l->udp_heard_ns : l->udp_asked_ns;

    if (l->udp_asked_ns && l->pictures_udp && now - heard > SILENT_NS &&
        l->tcp_answered_ns > l->udp_asked_ns) {
        conn_log(c, "UDP: silent for %llu ms while TCP answers; the connection starts again",
                 (unsigned long long)((now - heard) / 1000000ULL));
        link_lost(c);
        c->bye = RDP_BYE_ERROR;
        return;
    }
    if (now - l->probed_ns < PROBE_NS || !can_probe(c))
        return;
    l->probed_ns = now;
    /* The tunnel takes no round-trip request; the answer to an empty
     * bandwidth measurement ([MS-RDPBCGR] 2.2.14.1.2, 2.2.14.1.4) tells as
     * much. */
    if (!l->udp_asked_ns && l->state == FREERDP_UDP_LINK_READY) {
        l->udp_seq++;
        if (a->BandwidthMeasureStart(a, RDP_TRANSPORT_UDP_R, l->udp_seq) &&
            a->BandwidthMeasureStop(a, RDP_TRANSPORT_UDP_R, l->udp_seq, 0))
            l->udp_asked_ns = now;
    }
    if (!l->tcp_asked_ns) {
        /* Later than the tunnel's question, so that its answer counts. */
        l->tcp_seq++;
        l->tcp_asked_ns = now + 1;
        if (!a->RTTMeasureRequest(a, RDP_TRANSPORT_TCP, l->tcp_seq))
            l->tcp_asked_ns = 0;
    }
}

/** Follow the transports; called on each turn of the connection's loop. */
void link_tick(struct conn *c)
{
    struct link *l = &c->link;
    uint64_t now = conn_now_ns();
    int to, from;

    if (!l->enabled || !c->activated)
        return;
    if (!l->since_ns)
        l->since_ns = now;
    if (l->was_blocked) {
        l->blocked_ns += now - l->ticked_ns;
        l->blocked_total_ns += now - l->ticked_ns;
    }
    l->ticked_ns = now;
    l->was_blocked = link_blocked(c);
    channel_transport(c, c->graphics.channel_id, &to, &from);
    if (to && !l->pictures_udp) {
        /* What TCP measured until now is told apart from what UDP will. */
        report(c, 0);
        l->pictures_udp = 1;
        conn_log(c, "the pictures go by UDP");
    }
    if (from && !l->answers_udp) {
        l->answers_udp = 1;
        conn_log(c, "the pictures' answers come by UDP");
    }
    probe(c, now);
}

/**
 * How long until link_tick() has something to do, in ns. A client without
 * network autodetection is asked nothing, and its tunnel is never found
 * silent, so only a blocked line needs a turn.
 */
uint64_t link_wait_ns(struct conn *c)
{
    uint64_t now = conn_now_ns();

    if (!c->link.enabled || !c->activated)
        return UINT64_MAX;
    if (c->link.was_blocked)
        return 10000000ULL;
    if (!can_probe(c))
        return UINT64_MAX;
    return now - c->link.probed_ns < PROBE_NS ? PROBE_NS - (now - c->link.probed_ns) : 0;
}
