/*
 * conn.h: the state of one RDP connection's process, rdp-connection, which
 * connection.c, the graphics and the channels share.
 */

#ifndef RDP_SERVER_CONN_H
#define RDP_SERVER_CONN_H

#include <stdint.h>

#include <freerdp/freerdp.h>
#include <freerdp/peer.h>
#include <freerdp/server/audin.h>
#include <freerdp/server/cliprdr.h>
#include <freerdp/server/disp.h>
#include <freerdp/server/rdpgfx.h>
#include <freerdp/server/rdpsnd.h>
#include <freerdp/server/udp.h>
#include <winpr/wtsapi.h>

#include "capture.h"
#include "proto.h"

/* The frames sent without an acknowledgement, at least and at most. */
#define CONN_MIN_IN_FLIGHT 1
#define CONN_MAX_IN_FLIGHT 4
/* The bytes the client may leave unread in the TCP socket before frames wait. */
#define CONN_BACKLOG_BYTES (512 * 1024)

struct conn;

/** A frame the session lent, mapped into this process. */
struct conn_frame {
    struct rdp_frame f;
    int lent;  /* 1 while the session waits for its release */
    void *map; /* the mapping f.data points into */
    size_t map_size;
};

/** The graphics: the pipeline's state, or the bitmaps' when there is none. */
struct graphics {
    RdpgfxServerContext *gfx;
    int gfx_opened;     /* the channel is open */
    uint32_t channel_id; /* the dynamic channel's, 0 before it opens */
    int caps_confirmed; /* the codecs are chosen */
    int surface;        /* a surface exists for the current size */
    uint16_t surface_id;
    uint32_t width; /* the size the client knows */
    uint32_t height;
    enum {
        CODEC_NONE,
        CODEC_AVC444V2,
        CODEC_AVC444,
        CODEC_AVC420,
        CODEC_PROGRESSIVE,
        CODEC_PLANAR
    } codec;
    void *h264;             /* H264_CONTEXT, software H.264 */
    void *progressive;      /* PROGRESSIVE_CONTEXT */
    void *planar;           /* BITMAP_PLANAR_CONTEXT */
    struct rdp_encoder *hw; /* a GPU's encoder from rdp_encoders, or NULL */
    int hw_failed;          /* no GPU encoder serves this size */
    const char *encoder_sent; /* the last encoder reported in the log */
    uint32_t fps;           /* the frame ceiling from rdpd */
    int keyframe;           /* the next H.264 picture must be an IDR */

    /* Flow control. Frame ids go up by one a frame. */
    uint32_t frame_id;  /* the last sent */
    uint32_t acked_id;  /* the last the client acknowledged */
    int acks_suspended; /* the client said it will acknowledge nothing */
    int ever_acked;
    uint32_t in_flight_max; /* the limit now, CONN_MIN_IN_FLIGHT to CONN_MAX_IN_FLIGHT */
    uint64_t sent_ns[64];   /* when frame id % 64 went out */
    uint8_t sent_alone[64]; /* whether it went out with no other frame in flight */
    uint64_t rtt_ns;        /* smoothed time from a frame to its acknowledgement */
    uint64_t rtt_min_ns;    /* the least of frames sent alone, the link's best */
    uint64_t rtt_min_at;    /* when rtt_min_ns was measured; it ages out */
    uint64_t last_sent_ns;
    uint64_t last_ack_ns;
    uint64_t delay_ns; /* from frames to their answers, summed since the last report */
    uint32_t delays;   /* the frames in that sum, */
    uint32_t late;     /* and those far behind the link's best */
    uint32_t bitrate;    /* what H.264 aims for, bits a second */
    uint64_t bytes_sent; /* of frames, for the log */
    uint64_t frames_sent;
    uint64_t frames_dropped; /* captures given back unsent */
};

/** The clipboard, which joins the client's and the session's. */
struct clip {
    CliprdrServerContext *ctx;
    int opened;
    int ready;               /* the client sent its capabilities */
    int client_has_text;     /* the client's last format list offered text */
    int asked_client;        /* a request to the client is out */
    int client_waits;        /* the client asked for the session's text */
    struct rdp_msg_buf text; /* the session's text being gathered */
};

/** The sound to the client, and the microphone from it. */
struct sound {
    RdpsndServerContext *snd;
    int snd_opened;
    int snd_ready;       /* a format both sides have is selected */
    uint16_t snd_format; /* the client's index of it */
    uint16_t timestamp;
    audin_server_context *audin;
    int audin_opened;
    uint64_t mic_bytes; /* received from the client */
};

/** The display channel, by which the client asks for a new size. */
struct disp {
    DispServerContext *ctx;
    int tried;
};

/** How input came; link_input() names each in the log. */
enum link_way { LINK_MAIN, LINK_CORE_TCP, LINK_CORE_UDP };
enum link_kind { LINK_KEYBOARD, LINK_POINTER, LINK_KINDS };

/** The connection's TCP and the UDP tunnel beside it. Times are conn_now_ns()'s. */
struct link {
    int enabled; /* rdpd has a UDP port */
    int offered; /* rdpd gave this connection a tunnel's socket */
    FreeRDP_UdpLinkState state;
    int ending;        /* the connection ends, and the tunnel with it */
    int reported_loss; /* rdpd knows that the tunnel failed */
    int pictures_udp;  /* the pictures go to the client by UDP */
    int answers_udp;   /* the client's answers to them come by UDP */
    enum link_way way; /* how the input being handled came */
    int came[LINK_KINDS]; /* 1 + the way each kind came last, 0 before */

    /* The questions out to the client over each path, and what they found. */
    uint16_t tcp_seq, udp_seq;
    uint64_t probed_ns;
    uint64_t tcp_asked_ns, udp_asked_ns; /* 0 when answered */
    uint64_t tcp_answered_ns;            /* when the last question answered was asked */
    uint64_t udp_heard_ns;               /* when anything last came through the tunnel */
    uint64_t tcp_rtt_ns, udp_rtt_ns;     /* smoothed */

    /* Since the last report to rdpd. */
    uint64_t since_ns;
    uint64_t blocked_ns; /* the time the line held as much as it should */
    uint64_t ticked_ns;
    int was_blocked;
};

/** The channel for the keyboard and the pointer beside the main connection. */
struct coreinput {
    HANDLE channel;
    HANDLE event;
    uint32_t id;
    int tried;
    int ready; /* the client asked for it and was answered */
};

/** One connection, FreeRDP's context first. */
struct conn {
    rdpContext ctx;
    freerdp_peer *peer;
    HANDLE vcm;
    int ctl;  /* the control socket to rdpd */
    int sess; /* the session's socket, -1 before the logon */
    HANDLE ctl_event;
    HANDLE sess_event;
    struct rdp_msg *msg; /* the receive buffer */

    char user[RDP_NAME_MAX]; /* the local user rdpd accepted, "" before */
    uint32_t perms;          /* RDP_PERM_* rdpd gave that user */
    int checked;             /* rdpd accepted a response */
    int logged_on;           /* FreeRDP called Logon and it agreed */
    int activated;           /* the client is active and draws */
    int suppressed;          /* the client's window shows nothing */
    int bye;                 /* the reason the session ended it, 0 while it lasts */

    /* Frames. */
    int requested;           /* a request is out */
    int want_full;           /* the next request asks for a whole frame */
    struct conn_frame frame; /* the frame being sent, when lent */
    uint64_t next_frame_ns;  /* the earliest the next may go at the frame ceiling */
    void *maps[2];           /* the session's buffers, mapped once */
    size_t map_sizes[2];
    uint64_t map_ids[2]; /* each buffer's inode */

    /* The pointer. */
    uint64_t cursor_serial;
    int cursor_visible;
    int32_t client_x, client_y; /* where the client last put it */
    uint32_t buttons;           /* held, RDP_BUTTON_* */
    struct rdp_msg_buf cursor_buf;

    struct graphics graphics;
    struct clip clip;
    struct sound sound;
    struct disp disp;
    struct link link;
    struct coreinput coreinput;
};

/* connection.c */
uint64_t conn_now_ns(void);
int conn_wait_msg(int fd, struct rdp_msg *m, int ms);
int conn_send_session(struct conn *c, uint32_t type, const void *body, size_t len);
void conn_log(struct conn *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* graphics/frame.c */
int frame_map(struct conn *c, struct rdp_msg *m, struct conn_frame *frame);
void frame_release(struct conn *c, struct conn_frame *frame, int sent);
void frame_unmap_all(struct conn *c);

/* graphics/gfx.c: the video, which FreeRDP calls graphics */
int video_h264_available(void);
int video_init(struct conn *c);
void video_free(struct conn *c);
int video_open(struct conn *c);
HANDLE video_event(struct conn *c);
int video_poll(struct conn *c);
int video_can_send(struct conn *c);
int video_send(struct conn *c, const struct rdp_frame *f);
uint64_t video_wait_ns(struct conn *c);
void video_stats(struct conn *c);

/* channels/clip.c */
int clip_init(struct conn *c);
int clip_open(struct conn *c);
void clip_free(struct conn *c);
int clip_from_session(struct conn *c, const struct rdp_msg *m);

/* channels/sound.c */
int sound_init(struct conn *c);
int sound_open(struct conn *c);
HANDLE sound_event(struct conn *c);
int sound_poll(struct conn *c);
int sound_play(struct conn *c, const void *pcm, size_t len);
void sound_free(struct conn *c);

/* multitransport/link.c */
int link_init(struct conn *c, int udp);
void link_tick(struct conn *c);
uint64_t link_wait_ns(struct conn *c);
int link_blocked(struct conn *c);
int link_heard(struct conn *c, uint32_t channel);
void link_input(struct conn *c, enum link_kind kind);
void link_lost(struct conn *c);
void link_close(struct conn *c);

/* multitransport/coreinput.c */
void coreinput_open(struct conn *c);
void coreinput_close(struct conn *c);
HANDLE coreinput_event(struct conn *c);
void coreinput_poll(struct conn *c);

/* channels/disp.c */
int disp_init(struct conn *c);
int disp_open(struct conn *c);
void disp_free(struct conn *c);

#endif
