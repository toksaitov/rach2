/*
 * proto.h: the messages between the RDP server's processes: the service
 * rdpd, a connection's process and a user's session.
 */

#ifndef RDP_SESSION_PROTO_H
#define RDP_SESSION_PROTO_H

#include <stddef.h>
#include <stdint.h>

/*
 * Every message is one packet of a SOCK_SEQPACKET socket: a header, a body
 * of the type's own layout, and up to RDP_MSG_MAX_FDS descriptors passed
 * with it. Numbers are in the host's order, since both ends are processes of
 * one machine. A body longer than RDP_MSG_MAX_BODY is sent in pieces, each a
 * message of its own with RDP_MSG_MORE on all but the last.
 */

#define RDP_MSG_MAX_BODY 65536
#define RDP_MSG_MAX_FDS  5 /* four DMA-BUF planes and their producer fence */
#define RDP_MSG_MORE     0x1 /* rdp_msg_hdr.flags: a piece that another follows */

/* The types. The comment says who sends it to whom: rdpd (d), a connection
 * (c), a session (s). */
enum rdp_msg_type {
    /* Between rdpd and a connection, on the connection's control socket. */
    RDP_MSG_SETUP = 1,  /* d->c: struct rdp_msg_setup, the PEM files follow */
    RDP_MSG_CHECK,      /* c->d: struct rdp_msg_check, an NTLMv2 response */
    RDP_MSG_CHECKED,    /* d->c: struct rdp_msg_checked */
    RDP_MSG_ATTACH,     /* c->d: struct rdp_msg_attach, after the logon */
    RDP_MSG_ATTACHED,   /* d->c: struct rdp_msg_attached, the session's socket */
    RDP_MSG_PEM,        /* d->c: a certificate or key, in pieces */
                        /* Between a connection and its session. */
    RDP_MSG_HELLO,      /* c->s: struct rdp_msg_hello */
    RDP_MSG_KEY,        /* c->s: struct rdp_msg_key */
    RDP_MSG_UNICODE,    /* c->s: struct rdp_msg_unicode */
    RDP_MSG_POINTER,    /* c->s: struct rdp_msg_pointer */
    RDP_MSG_SYNC,       /* c->s: struct rdp_msg_sync, the lock keys */
    RDP_MSG_REQUEST,    /* c->s: struct rdp_msg_request, a frame wanted */
    RDP_MSG_RELEASE,    /* c->s: struct rdp_msg_release, a frame done with */
    RDP_MSG_RESIZE,     /* c->s: struct rdp_msg_resize */
    RDP_MSG_FRAME,      /* s->c: struct rdp_msg_frame, its buffer's descriptors */
    RDP_MSG_CURSOR,     /* s->c: struct rdp_msg_cursor, then the image */
    RDP_MSG_CLIP_OFFER, /* both: struct rdp_msg_clip, what the sender's clipboard has */
    RDP_MSG_CLIP_ASK,   /* both: struct rdp_msg_clip, the one kind wanted of it */
    RDP_MSG_CLIP_DATA,  /* both: struct rdp_msg_clip, then that kind, in pieces */
    RDP_MSG_AUDIO,      /* s->c: PCM, 48 kHz, two channels, 16 bits, little-endian */
    RDP_MSG_MIC,        /* c->s: the client's microphone, PCM, 48 kHz, one channel, 16 bits */
    RDP_MSG_FILES,      /* c->s: the socket that the session's rdp-files gets */
    RDP_MSG_BYE,        /* both: struct rdp_msg_bye, the end of the connection */
                        /* Between rdpd, a connection and the UDP relay rdp-udp (u). */
    RDP_MSG_UDP_OFFER,  /* c->d: struct rdp_msg_udp_offer, a tunnel wanted */
    RDP_MSG_UDP_ANSWER, /* d->c: struct rdp_msg_udp_answer, the tunnel's socket */
    RDP_MSG_UDP_EXPECT, /* d->u: struct rdp_msg_udp_expect, the socket's other end */
    RDP_MSG_PATH,       /* c->d: struct rdp_msg_path, what the connection measured */
    RDP_MSG_CURSOR_AGAIN, /* c->s: send the pointer's image again */
};

/** The start of every message. */
struct rdp_msg_hdr {
    uint32_t type;  /* enum rdp_msg_type */
    uint32_t flags; /* RDP_MSG_MORE */
    uint32_t len;   /* bytes of the body after this header */
    uint32_t nfds;  /* descriptors passed with the message */
};

/** What rdpd tells a new connection. Two PEM messages follow: the
 * certificate chain, then the key. */
struct rdp_msg_setup {
    uint32_t fps; /* the connection's frame ceiling, 30 or 60 */
    uint32_t udp; /* 1 when the connection may ask for a UDP tunnel */
    uint32_t clip; /* RDP_CLIP_IN and RDP_CLIP_OUT, the ways the clipboard works */
    char hostname[64];
};
#define RDP_CLIP_IN  0x1 /* from the client to the desktop */
#define RDP_CLIP_OUT 0x2 /* from the desktop to the client */

/* The longest user and domain names, in UTF-8 with their terminators. */
#define RDP_NAME_MAX 256

/** An NTLMv2 response to check: NTProofStr and the bytes it is the HMAC of. */
struct rdp_msg_check {
    char user[RDP_NAME_MAX];
    char domain[RDP_NAME_MAX];
    uint8_t ntproofstr[16];
    uint32_t proof_len; /* bytes of proof[] used */
    uint8_t proof[4096];
};

/** The answer to a check. */
struct rdp_msg_checked {
    int32_t ok;              /* 1 when the response is right for an allowed user */
    uint8_t basekey[16];     /* the SessionBaseKey when ok */
    char user[RDP_NAME_MAX]; /* the local account's name */
    uint32_t perms;          /* RDP_PERM_* of that account */
};

/* What an enrolled user may do beyond a private desktop. */
#define RDP_PERM_MICROPHONE 0x1 /* the client's microphone reaches the desktop */
#define RDP_PERM_SCREEN     0x2 /* attach to the machine's own screen */
#define RDP_PERM_FILES      0x4 /* files are copied and pasted, not text and pictures alone */
#define RDP_PERM_DRIVES     0x8 /* the drives the client shares reach the desktop */

/* The longest password a connection passes on, in UTF-8 with its terminator:
 * rdp-cred's limit of 511 bytes. */
#define RDP_PASSWORD_MAX 512

/** What the client asked for, when the connection asks for its session. */
struct rdp_msg_attach {
    uint32_t width;
    uint32_t height;
    uint32_t layout; /* the client's keyboard layout, a Windows input locale */
    uint32_t flags;  /* RDP_ATTACH_* */
    char client[64]; /* the client's computer name */
    /* The password the client delegated, or "": a new session opens the
     * login keyring with it. Wiped by each side once read. */
    char password[RDP_PASSWORD_MAX];
};
#define RDP_ATTACH_SCREEN 0x1 /* the machine's own screen, not the private desktop */

/** The session's answer; its socket comes with it when ok. */
struct rdp_msg_attached {
    int32_t ok;
    char reason[128]; /* why not, for the log, when not ok */
};

/** A connection's first message to its session. */
struct rdp_msg_hello {
    uint32_t width;
    uint32_t height;
    uint32_t layout;
    uint32_t flags; /* RDP_HELLO_* */
    char client[64];
    uint32_t scale; /* the client's scale in percent, 100 to 500 */
};
#define RDP_HELLO_AUDIO 0x1 /* the client plays sound */
#define RDP_HELLO_CLIP  0x2 /* the client shares its clipboard */

/* A connection sends RDP_MSG_AUDIO's PCM to its client in blocks of this many
 * milliseconds, and holds a block until it is full; a session follows each
 * sound with as much silence, which pushes the sound's end out at once. */
#define RDP_AUDIO_BLOCK_MS 60

/* The kinds of what a clipboard holds. A picture is a PNG file. Files are named
 * by lines of UTF-8: those of the desktop by the file URIs its programs gave,
 * those of the client by their paths in the directory of rdp-files. */
#define RDP_CLIP_TEXT  0x1
#define RDP_CLIP_IMAGE 0x2
#define RDP_CLIP_FILES 0x4

/* The most of each kind that either side passes, in bytes. */
#define RDP_CLIP_TEXT_MAX  (1u << 20)
#define RDP_CLIP_IMAGE_MAX (32u << 20)
#define RDP_CLIP_FILES_MAX (1u << 20)

/** What a clipboard offers, as bits, or the one kind asked for or sent. An
 * asker has one question out at a time, and an answer with nothing after this
 * says that there is none. */
struct rdp_msg_clip {
    uint32_t kind;
};

/* rdp_msg_key.flags */
#define RDP_KEY_UP        0x1
#define RDP_KEY_EXTENDED  0x2 /* the E0 prefix */
#define RDP_KEY_EXTENDED1 0x4 /* the E1 prefix, Pause */

/** A key by its scan code, set 1, as the client sends it. */
struct rdp_msg_key {
    uint32_t scancode;
    uint32_t flags;
};

/** A character the client typed by its code, as an IME or a phone does. */
struct rdp_msg_unicode {
    uint32_t code;
    uint32_t flags; /* RDP_KEY_UP */
};

/* rdp_msg_pointer.buttons */
#define RDP_BUTTON_LEFT   0x1
#define RDP_BUTTON_RIGHT  0x2
#define RDP_BUTTON_MIDDLE 0x4
#define RDP_BUTTON_X1     0x8
#define RDP_BUTTON_X2     0x10

/** The pointer: where it is, the buttons held, and the wheels turned. */
struct rdp_msg_pointer {
    int32_t x;
    int32_t y;
    uint32_t buttons;
    int32_t wheel;  /* notches down, as 120ths of a notch; up is negative */
    int32_t hwheel; /* to the right, in 120ths */
};

/* rdp_msg_sync.locks */
#define RDP_LOCK_SCROLL 0x1
#define RDP_LOCK_NUM    0x2
#define RDP_LOCK_CAPS   0x4
#define RDP_LOCK_KANA   0x8

/** The client's lock keys, when it gains focus. */
struct rdp_msg_sync {
    uint32_t locks;
};

/** A frame request. A prepared memory frame carries a second fd for NV12. */
struct rdp_msg_request {
    uint32_t full;
    uint32_t prepare; /* supply a padded NV12 view alongside RGB when possible */
};

/** A frame given back, as rdp_capture_ops.release(). */
struct rdp_msg_release {
    uint64_t seq;
    uint32_t sent;
};

/** A new size for the desktop, or a new scale at the same size. */
struct rdp_msg_resize {
    uint32_t width;
    uint32_t height;
    uint32_t scale; /* in percent, 100 to 500, as struct rdp_msg_hello's */
};

/* The scale of a desktop that the client says nothing of, and the bounds of
 * one it may ask for ([MS-RDPBCGR] 2.2.1.3.2, [MS-RDPEDISP] 2.2.2.2.1). */
#define RDP_SCALE_NONE 100
#define RDP_SCALE_MAX  500

/**
 * A frame lent to the connection, as struct rdp_frame without its pointers
 * and descriptors: a memory frame's memfd, or a GPU buffer's planes and then
 * its fence, come with it in that order.
 */
struct rdp_msg_frame {
    uint64_t seq;
    uint64_t time_ns;
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t flags;
    uint32_t kind;
    uint32_t stride;
    uint64_t mem_offset;
    uint64_t mem_size; /* bytes of the memfd the connection maps */
    uint32_t nplanes;
    uint32_t has_fence;
    uint32_t offset[4];
    uint32_t pitch[4];
    uint64_t modifier;
    uint32_t ndamage;
    uint32_t pad;
    int32_t damage[32][4]; /* x, y, w, h */
};

/** The pointer. The image, width * height ARGB8888 pixels, follows. */
struct rdp_msg_cursor {
    uint64_t serial;
    int32_t visible;
    int32_t x;
    int32_t y;
    uint32_t width;
    uint32_t height;
    uint32_t hot_x;
    uint32_t hot_y;
    uint32_t has_image; /* 0 when only the position or visibility changed */
};

/* rdp_msg_bye.reason */
enum rdp_bye_reason {
    RDP_BYE_CLOSED = 1, /* either side closed the connection */
    RDP_BYE_REPLACED,   /* another connection took the session */
    RDP_BYE_LOGOUT,     /* the user logged out of the desktop */
    RDP_BYE_ERROR,      /* something failed; see the log */
};

/** The end of a connection, and why. */
struct rdp_msg_bye {
    uint32_t reason;
};

/** A connection's wish for a UDP tunnel, by the hash of the cookie that its
 * client repeats in the first datagram ([MS-RDPEUDP] 2.2.2.9). */
struct rdp_msg_udp_offer {
    uint8_t hash[32];
};

/** The answer: the connection's end of a SOCK_SEQPACKET pair comes with it
 * when ok, and each message there is one datagram. */
struct rdp_msg_udp_answer {
    int32_t ok;
    char reason[64]; /* why the connection stays on TCP, when not ok */
};

/** A client whose datagrams rdp-udp is to relay. The other end of the pair
 * comes with it, and the route lasts until that end closes. */
struct rdp_msg_udp_expect {
    uint8_t hash[32];
    uint8_t addr[16]; /* the client's address, an IPv4 one mapped into IPv6 */
    uint32_t pid;     /* the connection's, for the log */
};

/** What a connection measured of its transports, sent when its tunnel fails
 * and when it ends. */
struct rdp_msg_path {
    uint32_t udp;        /* the pictures went by UDP */
    uint32_t failed;     /* the tunnel was lost, or never came up */
    uint32_t frames;     /* the frames the figures below are of */
    uint32_t delay_ms;   /* mean time from a frame's sending to its answer */
    uint32_t late_pm;    /* thousandths of the frames answered late */
    uint32_t blocked_pm; /* thousandths of the time the line held frames back */
    uint32_t tcp_rtt_ms; /* the round trip by TCP, 0 when not measured */
    uint32_t udp_rtt_ms; /* the same through the tunnel */
};

/**
 * Send one message of `len` bytes of body and `nfds` descriptors. A body over
 * RDP_MSG_MAX_BODY goes in pieces, with the descriptors on the first.
 * Returns 0, or -errno; -EAGAIN when a nonblocking socket is full.
 */
int rdp_msg_send(int sock, uint32_t type, const void *body, size_t len, const int *fds, int nfds);

/**
 * Send a message whose body is the `hlen` bytes of `head` and then `body`,
 * which follow each other in the pieces of a long one. `flags` is the last
 * piece's: RDP_MSG_MORE when the caller sends the rest itself. Returns as
 * rdp_msg_send().
 */
int rdp_msg_send_head(int sock, uint32_t type, uint32_t flags, const void *head, size_t hlen,
                      const void *body, size_t len);

/** A received message: the header, the body, and the descriptors, which the
 * caller owns and closes. */
struct rdp_msg {
    struct rdp_msg_hdr hdr;
    uint8_t body[RDP_MSG_MAX_BODY];
    int fds[RDP_MSG_MAX_FDS];
};

/**
 * Receive one message, a piece of a long body as it is. Returns 1 with *msg
 * filled, 0 at the end of the stream, -EAGAIN when a nonblocking socket has
 * nothing, or -errno; -EPROTO for a message whose header lies about its
 * length, whose descriptors were cut, or that is too long.
 */
int rdp_msg_recv(int sock, struct rdp_msg *msg);

/** Close the descriptors a message brought. */
void rdp_msg_close_fds(struct rdp_msg *msg);

/**
 * Whether a message's body is at least `size` bytes, so that it may be read
 * as a structure of that size; the bytes past `len` up to `size` are zero.
 */
int rdp_msg_fits(const struct rdp_msg *msg, size_t size);

/** A long body put back together from its pieces. */
struct rdp_msg_buf {
    uint8_t *data;
    size_t len;
    size_t max; /* the most it may grow to */
    uint32_t over; /* it passed that, and its other pieces are dropped */
};

/**
 * Add a piece to `buf`. Returns 1 when the piece was the last, 0 when more
 * follow, -E2BIG at the last of a whole that passed buf->max, or -ENOMEM.
 */
int rdp_msg_gather(struct rdp_msg_buf *buf, const struct rdp_msg *msg);

/** Free a gathered body and empty `buf`. */
void rdp_msg_buf_reset(struct rdp_msg_buf *buf);

#endif
