/*
 * conn.h: the state of one RDP connection's process, rdp-connection, which
 * connection.c, the graphics and the channels share.
 */

#ifndef RDP_SERVER_CONN_H
#define RDP_SERVER_CONN_H

#include <pthread.h>
#include <stdint.h>

#include <freerdp/freerdp.h>
#include <freerdp/peer.h>
#include <freerdp/server/audin.h>
#include <freerdp/server/cliprdr.h>
#include <freerdp/server/disp.h>
#include <freerdp/server/rdpdr.h>
#include <freerdp/server/rdpgfx.h>
#include <freerdp/server/rdpsnd.h>
#include <freerdp/server/udp.h>
#include <winpr/shell.h>
#include <winpr/wtsapi.h>

#include "capture.h"
#include "proto.h"
#include "wire.h"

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
    int pass;  /* it answers a request for the picture again, to sharpen it */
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
    struct rdp_encoder *hw; /* the encoder of rdp_encoders in use, or NULL */
    int hw_next;            /* rdp_encoders' index of hw, or of the next to open */
    /* The encoders before that one, which are tried again after a failure.
     * Bit i of a mask stands for rdp_encoders[i]. */
    uint32_t hw_worked;   /* those that coded a picture on this connection */
    uint32_t hw_failed;   /* those that failed and have coded none since */
    uint64_t hw_open_ns;  /* when hw opened */
    uint64_t hw_wait_ns;  /* the wait after the last failure in a row, 0 with none */
    uint64_t hw_again_ns; /* when the next try is due, 0 for never */
    int hw_tries;         /* the tries while none of those before had worked */
    const char *encoder_sent; /* the last encoder reported in the log */
    uint32_t fps;           /* the frame ceiling from rdpd */
    int keyframe;           /* the next H.264 picture must be an IDR */

    /* Flow control. Frame ids go up by one a frame. */
    uint32_t frame_id;  /* the last sent */
    uint32_t acked_id;  /* the last the client acknowledged */
    int acks_suspended; /* the client said it will acknowledge nothing, and
                           the transport's own figures stand in */
    int ever_acked;
    uint32_t in_flight_max; /* the limit now, CONN_MIN_IN_FLIGHT to CONN_MAX_IN_FLIGHT */
    uint64_t sent_ns[64];   /* when frame id % 64 went out */
    uint8_t sent_alone[64]; /* whether it went out with no other frame in flight */
    uint32_t sent_bytes[64]; /* its coded size */
    uint64_t rtt_ns;        /* smoothed time from a frame to its acknowledgement,
                               or the transport's round trip while they are
                               suspended */
    uint64_t rtt_min_ns;    /* the least of frames sent alone, or of the
                               transport's when idle, the link's best */
    uint64_t rtt_min_at;    /* when rtt_min_ns was measured; it ages out */
    uint64_t last_sent_ns;
    uint64_t last_ack_ns;
    uint64_t delay_ns; /* from frames to their answers, summed since the last report */
    uint32_t delays;   /* the frames in that sum, */
    uint32_t late;     /* and those far behind the link's best */
    uint32_t retrans;  /* TCP's count of segments sent again, when last read */
    uint64_t wait_ns;  /* since when bytes written to TCP wait unsent, 0 if none */
    uint64_t wait_pos; /* the bytes TCP had been given by then */
    uint64_t blocked_at_ns; /* first poll that found TCP blocked, 0 when clear */
    int held;          /* a wait ran late and adapt() has not yet seen it */
    uint64_t congested_ns;    /* since when each reading found the line congested, 0 if not */
    uint64_t congested_at_ns; /* the last reading that did */
    uint64_t blocked_seen_ns; /* the tunnel's link.blocked_total_ns when last read */
    int followed;      /* 1 + whether the tunnel's figures were read last, 0 before */
    uint32_t bitrate;    /* what H.264 aims for, bits a second */
    uint32_t hw_rate;    /* what hw codes at, which may lag a rise of bitrate */
    uint32_t hw_restarts; /* streams hw started for a new rate, for the log */
    uint64_t bytes_sent; /* of frames, for the log */
    uint64_t frames_sent;
    uint64_t frames_dropped; /* captures given back unsent */

    /* Sharpening: the picture coded again, finer, once it stands still. */
    int coarse;          /* what the client shows may be coarser than sharp text */
    uint32_t passes;     /* the passes since the last change */
    uint32_t change_id;  /* the last frame sent that was not a pass */
    uint64_t change_ns;  /* when it went */
    /* The longest time between two changes sent one after the other since
     * the last pass or a longer pause, of those under SHARPEN_IDLE_MAX_NS:
     * how long the picture of a motion may stand before it moves again. */
    uint64_t motion_gap_ns;
    uint64_t passes_sent; /* for the log */
};

/* The lists of copied files kept, so that a transfer outlives the next copy. */
#define CLIP_LISTS   4
/* The questions of the client's that may wait for the session, and the
 * pieces of files it may wait for. */
#define CLIP_WAITS   8
#define CLIP_FETCHES 32

/** A piece of a desktop's file that the client asked for. */
struct clip_fetch {
    uint32_t id;     /* what rdp-files answers with, 0 when free */
    uint32_t stream; /* what the client wants in the answer */
    uint32_t list, entry;
    uint64_t offset;
    uint32_t want, got;
    uint8_t *data; /* NULL when the client asked for the length */
};

/**
 * The clipboard, which joins the client's and the session's. The channel's
 * thread and the connection's share it under `lock`.
 */
struct clip {
    CliprdrServerContext *ctx;
    pthread_mutex_t lock;
    int opened;
    int ready;            /* the client sent its first list of formats */
    int early;            /* the desktop offered before then, */
    uint32_t early_kinds; /* these kinds */
    uint32_t ways;        /* RDP_CLIP_IN, RDP_CLIP_OUT, from rdpd */
    uint32_t kinds;       /* RDP_CLIP_* that may pass */

    /* What the client copied. */
    uint32_t client_kinds;
    uint32_t image_format, files_format; /* the client's numbers of them */
    int image_is_png;
    uint32_t wanted;          /* the kinds still to ask it for, one at a time, */
    uint32_t asked;           /* the one it was asked for, */
    int stale;                /* and whether it has copied anew since */
    uint32_t list[CLIP_LISTS]; /* its lists that rdp-files shows, the newest first */
    char *names;              /* the newest's, as the session gets them */

    /* What the desktop copied. */
    uint32_t serial;            /* which copy it is */
    int ours;                   /* the client's clipboard has it */
    uint32_t waits[CLIP_WAITS]; /* the formats the client waits for, in order */
    int nwaits;
    struct rdp_msg_buf data; /* being gathered from the session */
    struct {
        uint32_t id;     /* rdp-files' list, 0 for none */
        uint32_t serial; /* the copy it is of */
    } copy[CLIP_LISTS];  /* the newest first */
    struct {
        uint32_t id, serial;
    } locked[CLIP_LISTS]; /* the client's names of the copies it holds */
    FILEDESCRIPTORW *descriptors; /* of the list being gathered from rdp-files */
    uint32_t ndescriptors;
    int copying; /* the client waits for that list */
    struct clip_fetch fetch[CLIP_FETCHES];
};

/** rdp-files, the user's program that shows the client's files, and the
 * drives that it asks for. */
struct files {
    int sock; /* to rdp-files, or -1 */
    HANDLE event;
    uint32_t next_id; /* of the questions to it */
    RdpdrServerContext *drives;
    int drives_tried;
    pthread_mutex_t lock;     /* of the list of questions */
    struct drive_ask *asks;   /* those the client has yet to answer */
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
    uint64_t blocked_total_ns; /* the same since the connection began */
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
    /* The password the client delegated, from the logon to the request for
     * the session, which passes it on and wipes it; "" otherwise. */
    char password[RDP_PASSWORD_MAX];
    uint32_t perms;          /* RDP_PERM_* rdpd gave that user */
    int checked;             /* rdpd accepted a response */
    int logged_on;           /* FreeRDP called Logon and it agreed */
    int activated;           /* the client is active and draws */
    int suppressed;          /* the client's window shows nothing */
    int bye;                 /* the reason the session ended it, 0 while it lasts */

    /* Frames. */
    int requested;           /* a request is out */
    int want_full;           /* the next request asks for a whole frame */
    int sharpen_asked;       /* a request for the picture again is out */
    struct conn_frame frame; /* the frame being sent, when lent */
    uint64_t next_frame_ns;  /* the earliest the next may go at the frame ceiling */
    void *maps[3];           /* two RGB buffers and the session's NV12 view */
    size_t map_sizes[3];
    uint64_t map_ids[3]; /* each buffer's inode */

    /* The pointer. */
    uint64_t cursor_serial;
    int cursor_visible;
    int32_t client_x, client_y; /* where the client last put it */
    uint32_t buttons;           /* held, RDP_BUTTON_* */
    struct rdp_msg_buf cursor_buf;

    struct graphics graphics;
    struct clip clip;
    struct files files;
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
int frame_release(struct conn *c, struct conn_frame *frame, int sent);
void conn_prefetch_frame(void *opaque);
void frame_unmap_all(struct conn *c);

/* graphics/gfx.c: the video, which FreeRDP calls graphics */
int video_h264_available(void);
int video_init(struct conn *c);
void video_free(struct conn *c);
int video_open(struct conn *c);
HANDLE video_event(struct conn *c);
int video_poll(struct conn *c);
int video_can_send(struct conn *c);
int video_send(struct conn *c, const struct rdp_frame *f, int pass);
uint64_t video_wait_ns(struct conn *c);
uint64_t video_sharpen_ns(struct conn *c, uint64_t now);
void video_stats(struct conn *c);

/* channels/clip.c */
int clip_init(struct conn *c);
int clip_open(struct conn *c);
void clip_free(struct conn *c);
int clip_from_session(struct conn *c, const struct rdp_msg *m);
void clip_ask_client(struct conn *c);
void clip_offer_session(struct conn *c);
void clip_answer_client(struct conn *c, const void *data, size_t len);

/* channels/clipfiles.c; the first two are called with the clipboard's lock held */
void clipfiles_list(struct conn *c, const void *data, size_t len);
void clipfiles_copy(struct conn *c, const void *uris, size_t len);
void clipfiles_reply(struct conn *c, const struct rdp_msg *m);
void clipfiles_asked(struct conn *c, const struct rdp_file_ask *q);
void clipfiles_lost(struct conn *c);
void clipfiles_init(CliprdrServerContext *ctx);
void clipfiles_free(struct conn *c);

/* channels/image.c */
int image_available(void);
int image_dib_to_png(const void *dib, size_t len, uint8_t **png, size_t *png_len);
int image_png_to_dib(const void *png, size_t len, uint8_t **dib, size_t *dib_len);

/* redirect/redirect.c */
int files_start(struct conn *c);
HANDLE files_event(struct conn *c);
void files_poll(struct conn *c);
int files_send(struct conn *c, uint32_t type, uint32_t flags, const void *head, size_t hlen,
               const void *body, size_t len);
void files_reply(struct conn *c, uint32_t id, int error, uint64_t value, uint64_t other,
                 const void *data, size_t len);
size_t files_put_entry(uint8_t *out, size_t room, uint64_t size, int64_t mtime_ns, int dir,
                       int readonly, const char *path);
void drives_open(struct conn *c);
void files_close(struct conn *c);
int64_t files_time(uint64_t filetime);
uint64_t files_filetime(int64_t ns);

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
