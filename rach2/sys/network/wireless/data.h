/* The station's data path: transmit, receive, keys, BlockAck reordering and
 * rate selection, between the registry's Ethernet adapter and the radio. */
#ifndef _WLAN_DATA_H_
#define _WLAN_DATA_H_

#include "wireless.h"
#include "wcrypto.h"
#include "../../lib/spinlock.h"

/* Pairwise keys take index 0 or 1, as Extended Key ID allows. */
#define WLAN_DATA_PAIRWISE_KEYS 2
#define WLAN_DATA_IGTK_FIRST    4
/* Frames waiting in the transmit queue; a full queue refuses the next. Its
 * last WLAN_DATA_TX_EAPOL slots take only EAPOL, so that a handshake's reply
 * finds room behind a bulk transfer, as Linux's voice queue gives it. A frame
 * whose sender sends it again may be refused early, and any other refused is
 * lost: so the WLAN_DATA_TX_OTHER slots before those take no bare
 * acknowledgement, which TCP sends afresh on its next tick, and the
 * WLAN_DATA_TX_ACK before them take no TCP data, which TCP keeps. A bulk
 * transfer each way stops at 14 and 18 and leaves a ping or a lookup room, as
 * Linux's per-flow queues do. */
#define WLAN_DATA_TX_QUEUE      24
#define WLAN_DATA_TX_EAPOL      2
#define WLAN_DATA_TX_OTHER      4
#define WLAN_DATA_TX_ACK        4
/* Received frames and transmit completions waiting for the worker. The
 * receive queue holds what one service of ath9k's two FIFOs can hand up; a
 * radio stops reading when it is full, so that a frame it has acknowledged
 * waits in the radio's buffers. The completion queue holds one status per
 * frame and is as long as ath9k's four rings of ATH9K_TX_RING frames, so that
 * no frame's status is lost. A report of tries alone (WLAN_TX_NO_FRAME) goes
 * to a queue of its own, where one that finds it full is merged into another,
 * so that it never takes a frame's place. */
#define WLAN_DATA_RX_QUEUE      144
/* Received frames the worker takes before it sends what is queued. */
#define WLAN_DATA_RX_BATCH      8
/* Frames and completions one call of the receive work takes before it queues
 * itself again behind the work then due, so that a steady stream holds up no
 * timer. */
#define WLAN_DATA_RX_BUDGET     32
#define WLAN_DATA_STATUS_QUEUE  256
#define WLAN_DATA_TRIES_QUEUE   16
#define WLAN_DATA_ETH_MAX       1514
/* Why the transmit drain is stopped, as mac80211 keeps its queue stop reasons
 * apart: a channel switch of mode 1 and a scan's absence end separately. */
#define WLAN_DATA_STOP_CSA      1
#define WLAN_DATA_STOP_SCAN     2
/* MSDUs being reassembled at once, and how long one may take, as Linux's
 * mac80211 keeps them (IEEE80211_FRAGMENT_MAX and its two seconds). */
#define WLAN_DATA_DEFRAG        4
#define WLAN_DATA_FRAG_TIMEOUT  2000
/* After a pairwise key is replaced: how long, in ms, a number this far past
 * the new key's is the old count's, the jump being the widest BlockAck
 * window; how far below the old key's last it no longer is, the deepest queue
 * of an AP, some 2 s of air; and how far from that last number
 * wlan_rx_old_far counts one. */
#define WLAN_DATA_REKEY_SETTLE  2000
#define WLAN_DATA_REKEY_NEAR    256
#define WLAN_DATA_REKEY_JUMP    64
#define WLAN_DATA_REKEY_BACK    8192
/* Replays of one TID in a row, none taken, that doubt its counter. */
#define WLAN_DATA_REPLAY_RUN    32
/* The ms a pairwise key waits for the queue: the AP gives a renewal up some
 * 4 s after its first message, and until then message 4 must leave under
 * the old key, since the AP cannot read it under the new one. */
#define WLAN_DATA_REKEY_WAIT    4000
#define WLAN_DATA_BA_WAIT       1000 /* ms a key waits for a DELBA to queue */
#define WLAN_DATA_MAX_FRAGS     16
/* A reordering buffer holds at most 64 MPDUs, and releases a frame that
 * waited 100 ms past a hole, mac80211's HT_RX_REORDER_BUF_TIMEOUT. */
#define WLAN_BA_MAX_WINDOW      64
#define WLAN_BA_TIMEOUT         100
/* Frames over a window behind the head end a session that has taken none
 * for this many ms, as a window of them in a row does, so that a slow link
 * whose AP numbers its frames from the start again is not cut off for long. */
#define WLAN_BA_STALE_WAIT      2000
/* A transmit session's ADDBA request waits a second for its response, and
 * a request declined or unanswered waits 15 seconds for the next, as
 * mac80211's ADDBA_RESP_INTERVAL and HT_AGG_RETRIES_PERIOD have it. */
#define WLAN_BA_TX_RESPONSE     1000
#define WLAN_BA_TX_RETRY        15000
#define WLAN_BA_TX_AGAIN        10 /* after a DELBA that found no room */
/* Set in every transmit cookie the data path makes, so that whoever routes
 * transmit status can tell its frames from the scan's and the MLME's. */
#define WLAN_DATA_COOKIE        ((uint64_t)1 << 61)
/* A data frame, whose rate the station reports. */
#define WLAN_DATA_COOKIE_DATA   ((uint64_t)1 << 60)
/* A data frame to a group address, whose ACK says nothing of whether the AP
 * reads the sender's pairwise key: the AP ACKs it before it relays it. */
#define WLAN_DATA_COOKIE_GROUP  ((uint64_t)1 << 59)
/* The bits of a cookie that count the data path's frames. */
#define WLAN_DATA_COOKIE_COUNT  (WLAN_DATA_COOKIE_GROUP - 1)
#define WLAN_PN_MAX             0xffffffffffffULL

/* What wlan_data_rx_mgmt found: a frame that arrived protected and passed
 * its check, now plaintext, or one that arrived without protection. */
#define WLAN_DATA_UNPROTECTED 0
#define WLAN_DATA_PROTECTED   1

struct wlan_data;

/** Hand on one complete MPDU: decrypted, reassembled, out of any A-MSDU,
 * Protected and More Fragments clear, FromDS with three addresses, the form
 * `wlan_decap` takes. The frame is borrowed until return. Worker only. */
typedef int (*wlan_data_deliver_fn)(struct wlan_data *d, const uint8_t *frame, unsigned len);

/** Report a station event; nl80211's `wlan_event`, passed in so that the
 * data path has no link-time dependence on it. */
typedef void (*wlan_data_event_fn)(struct wlan *wlan, const struct wlan_event *event);

/* An installed key with what the data path keeps beside it. */
struct wlan_data_key {
    struct wlan_key key;               /* the installed copy, with its counters */
    struct wlan_aes128 aes;            /* CCMP or BIP schedule; unused for TKIP */
    uint64_t rx_mgmt_pn;               /* replay counter of robust management frames */
    uint64_t old_pn;                   /* highest count of the key this one replaced */
    uint64_t old_until;                /* tick when old-count numbers stop being dropped */
    uint8_t replay_run[WLAN_NUM_TIDS]; /* by TID: replays since a frame was taken */
    unsigned gen;                      /* zero while the entry is empty, else unique */
};

/* An MSDU being reassembled. */
struct wlan_defrag {
    uint8_t frame[IEEE80211_MAX_FRAME_LEN]; /* header, then the bodies so far */
    unsigned len;                           /* zero while the entry is free */
    unsigned hdrlen;
    uint16_t seq;     /* sequence number, 12 bits */
    uint8_t tid;      /* 0 to 15, or WLAN_NON_QOS_TID */
    uint8_t frag;     /* the last fragment number taken */
    uint64_t pn;      /* the last fragment's PN or TSC */
    unsigned key_gen; /* the key all fragments came under, 0 for none */
    uint64_t started; /* tick of the first fragment */
};

/* A received MPDU held in a reordering buffer, with its receive status. */
struct wlan_ba_frame {
    struct wlan_rx_status status;
    uint64_t arrived; /* tick it came in */
    unsigned len;
    uint8_t frame[1]; /* len bytes; allocated past the end */
};

/* One TID's BlockAck receive session. */
struct wlan_ba_rx {
    struct wlan_ba_frame *slot[WLAN_BA_MAX_WINDOW]; /* by SN mod 64 */
    unsigned active;
    uint16_t head;    /* the next SN to hand on, 12 bits */
    uint16_t window;  /* 1 to WLAN_BA_MAX_WINDOW */
    unsigned stored;  /* frames held */
    uint8_t token;    /* the dialog token of the request that started it */
    uint16_t timeout; /* the AP's, in TU; 0 for none */
    uint64_t last_rx; /* tick of the session's last frame or BlockAckReq */
    uint64_t taken;   /* tick of the last frame taken, or of the start */
    uint16_t stale;   /* frames since the last one taken, over a window behind */
    /* The head before a frame over a window ahead moved it, until a frame in
     * the new window proves the move; jumped is 0 when none is unproved. */
    uint16_t jumped_from;
    uint8_t jumped;
    uint8_t started; /* a frame at or past the first number has come */
};

/* One TID's BlockAck transmit session, which the station originates. */
enum wlan_ba_tx_state { WLAN_BA_TX_IDLE, WLAN_BA_TX_REQUESTED, WLAN_BA_TX_ACTIVE };
struct wlan_ba_tx {
    uint8_t state;     /* enum wlan_ba_tx_state */
    uint8_t token;     /* the dialog token of the request */
    uint16_t ssn;      /* the request's starting sequence number */
    uint16_t window;   /* the recipient's buffer, while active */
    uint64_t since;    /* tick of the request */
    uint64_t retry_at; /* no request before this tick */
};

/* A work record of the data path. The worker refuses to queue a record
 * from its own callback, so each job has two, either of which may be
 * queued while the other runs. */
struct wlan_data_work {
    struct wlan_work work;
    struct wlan_data *data;
};

/** Take a management frame first, plaintext, with WLAN_MLME_RX_PROTECTED
 * (1) in flags when it came protected; the MLME's wlan_mlme_rx. Returns 1
 * when it handled or dropped the frame, 0 to let the data path pass it on. */
typedef int (*wlan_data_mgmt_fn)(struct wlan *wlan, const uint8_t *frame, unsigned len,
                                 unsigned flags);

/** Learn a transmit completion, after the data path counted it. */
typedef void (*wlan_data_status_fn)(struct wlan *wlan, const struct wlan_tx_status *status);

/* A received frame waiting for the worker. */
struct wlan_data_rxq {
    struct wlan_rx_status status;
    unsigned len;
    uint8_t frame[IEEE80211_MAX_FRAME_LEN];
};

/* A frame the Ethernet adapter queued for transmission. */
struct wlan_data_txq {
    uint8_t frame[WLAN_DATA_ETH_MAX];
    unsigned len;
};

/* The data path of one station. The registry allocates it and attaches it
 * once. Every field is under the station's lock (wireless.h) but the transmit
 * queue, which the adapter fills under net_lock, and what the radio reports
 * from interrupts, each under a spinlock of its own. */
struct wlan_data {
    struct wlan *wlan;
    struct wlan_radio *radio;
    struct wlan_counters *counters; /* the station's, which /proc reports */
    wlan_data_deliver_fn deliver;
    wlan_data_event_fn event;

    /* The connection, from wlan_data_connect until wlan_data_disconnect,
     * which ends it under txq_lock too. */
    int connected;
    uint8_t bssid[6];
    const struct wlan_bss *bss; /* held by the MLME while connected */
    uint16_t frequency;         /* MHz */
    int qos;                    /* the AP takes QoS data (WMM) */
    int privacy;                /* the network is protected */
    int mfp;                    /* management-frame protection is in use */

    /* Rate selection's view of the BSS: bits of the radio's band rates. */
    uint32_t rates_basic, rates_supported;

    /* The rate of the last data frame acknowledged and of the last frame
     * received from the BSS, in 100 kbit/s, which nl80211's station dump
     * reports; zero until one comes. */
    uint16_t tx_rate, rx_rate;

    /* The tick of the last unicast frame received from the BSS or ACK of a
     * frame sent, which the connection monitor reads; zero for none. */
    uint64_t heard;

    /* The tick the BSS's message 1 reached a connection that has a pairwise
     * key, until the new key is proved or the connection ends; zero for
     * none. wlan_data_renewal reads it with the fields below. */
    uint64_t renewing;
    uint64_t renewed;      /* the tick the renewal's key went in; zero before */
    uint64_t renew_cookie; /* next_cookie then: later data went under the key */
    uint64_t renew_acked;  /* the tick the first unicast one was ACKed; zero before */
    uint64_t eapol_cookie; /* the renewal's last EAPOL frame, unreported */
    int eapol_failed;      /* that frame came back without an ACK */
    int renew_asked;       /* the gateway was asked for an answer under the key */

    /* The tick at which the last frame from the BSS opened under a key was
     * received on the connection's channel, which a move on a beacon's word
     * needs for proof; zero for none. A frame the reordering buffer held
     * counts from its reception, and one heard on another channel not at
     * all. */
    uint64_t sealed;

    /* Sequence numbers to send, per TID; WLAN_NON_QOS_TID counts non-QoS
     * data and management frames, as one counter. */
    uint16_t tx_seq[WLAN_NUM_TIDS];
    uint64_t next_cookie;

    /* The last power save null frame: its cookie until its status comes,
     * its power management bit, whether it may go once more, and whether
     * the AP acknowledged it. */
    uint64_t sleep_cookie;
    uint16_t sleep_pm;
    uint8_t sleep_again;
    uint8_t sleep_acked;

    /* The last sequence control received, per TID, for the duplicate check;
     * 0xffff before any. */
    uint16_t rx_seq[WLAN_NUM_TIDS];

    /* Keys: pairwise by index, then the slots of wireless.h, 0 to 3 group
     * and 4 and 5 integrity. */
    struct wlan_data_key pairwise[WLAN_DATA_PAIRWISE_KEYS];
    struct wlan_data_key group[WLAN_KEY_SLOTS];
    unsigned tx_pairwise; /* index of the pairwise key that transmits */
    unsigned default_group, default_igtk;
    unsigned key_gen; /* last generation given to a key */

    struct wlan_defrag defrag[WLAN_DATA_DEFRAG];
    struct wlan_ba_rx ba[8];               /* by TID; 8 to 15 never start a session */
    struct wlan_data_work ba_work[2];      /* the reordering timeout */
    struct wlan_data_work ba_idle_work[2]; /* the sessions' inactivity timeout */
    struct wlan_data_work ba_wait_work[2]; /* the end of a request's wait, on queued frames */
    struct wlan_ba_tx ba_tx[8];            /* the transmit sessions, by TID */
    uint8_t ba_tx_token;                   /* the last dialog token used */
    uint8_t ba_tx_off;                     /* the radio refused one; none until reconnection */

    struct wlan_data_txq txq[WLAN_DATA_TX_QUEUE];
    unsigned txq_head, txq_count; /* under txq_lock */
    /* Under txq_lock: the radio refused the head with -ENOBUFS, so the
     * queue waits for its next completion rather than for a new frame. */
    int txq_held;
    /* Under txq_lock: the frames that were queued when a pairwise key came
     * and have still to go under the key it replaces. */
    unsigned txq_rekey;
    struct spinlock txq_lock;
    /* The tick a pairwise key stops waiting for them, or 0 when none waits;
     * worker only. */
    uint64_t rekey_due;
    /* A pairwise key returned -EINPROGRESS and has one wait, which the end
     * of the connection ends; nl80211, the only caller, holds the supplicant
     * until it returns, so no new connection comes first. Worker only. */
    int install_wait;
    uint64_t ba_stop_due; /* tick wlan_ba_rekey stops waiting for room; 0 unset */
    uint8_t ba_blocked;   /* a pairwise key is replacing: no session starts */
    /* The AP's channel switch of mode 1 stops the drain, which keeps the
     * queue until the switch; worker only. */
    int tx_stopped;                   /* WLAN_DATA_STOP_*: why the drain sends nothing */
    struct wlan_data_work tx_work[2]; /* drain the queue; data.c sets run */

    /* What the radio reported from interrupts, under rxq_lock: received
     * frames, which the worker reads in place before it frees their slot,
     * and transmit completions. */
    struct wlan_data_rxq *rxq; /* WLAN_DATA_RX_QUEUE slots */
    unsigned rxq_head, rxq_count;
    uint64_t rxq_since;   /* the tick the oldest frame queued, or the last taken */
    uint32_t rxq_dropped; /* frames the full queue refused, not yet in rx_dropped */
    struct wlan_tx_status statq[WLAN_DATA_STATUS_QUEUE];
    unsigned statq_head, statq_count;
    struct wlan_tx_status triesq[WLAN_DATA_TRIES_QUEUE]; /* WLAN_TX_NO_FRAME */
    unsigned triesq_head, triesq_count;
    struct spinlock rxq_lock;
    struct wlan_data_work rx_work[2]; /* drain both queues */

    /* Installed by whoever embeds the MLME; either may be NULL. */
    wlan_data_mgmt_fn rx_mgmt;
    wlan_data_status_fn tx_status;

    uint8_t buf[IEEE80211_MAX_FRAME_LEN];  /* the frame being sent */
    uint8_t mbuf[IEEE80211_MAX_FRAME_LEN]; /* a management frame being sent */
    uint8_t sub[IEEE80211_MAX_FRAME_LEN];  /* an A-MSDU's subframe */
    uint8_t eth[WLAN_DATA_ETH_MAX + 64];   /* a frame for the adapter */
};

/* data.c: the attachment to the station record. */

/** Allocate the data path of a registered station, attach it as the
 * station's data_priv, and install its transmit and quiesce hooks; `event`
 * is the registry's `wlan_event`. Under the station's lock, without
 * net_lock. Returns 0, -EINVAL, -EBUSY when attached already, or -ENOMEM. */
int wlan_data_attach(struct wlan *wlan, wlan_data_event_fn event);

/** Cancel the data path's work, drop what its queues hold, remove its keys
 * and free it, after the radio stopped. The registry's unregister calls it.
 * Under the station's lock, outside every bracket (../net.h). */
void wlan_data_detach(struct wlan *wlan);

/** Begin the station's counters anew at an association, but for the signal,
 * the noise and what counts across associations, with the queues' locks held,
 * since a sender and the radio's interrupts count too. */
void wlan_data_count_anew(struct wlan *wlan);

/** The data path attached to `wlan`, or NULL. */
struct wlan_data *wlan_data_of(const struct wlan *wlan);

/**
 * Send a management frame for the MLME: its ops tx, `flags` bit 0 asking
 * for protection. The frame is copied first; it goes on the channel the
 * radio is tuned to. Worker only. Returns 0 or wlan_data_tx_mgmt's error.
 */
int wlan_data_mlme_tx(struct wlan *wlan, const uint8_t *frame, unsigned len, unsigned flags);

/**
 * Follow a committed station state; the registry's wlan_set_state calls it.
 * Reaching association, or moving it to another BSS, connects the data path
 * to `bss`, with QoS when the BSS sends WMM parameters and privacy when its
 * capability says so, and without management protection, which the
 * softMAC station sets in `mfp` once the commit returns; leaving it
 * disconnects, which removes the keys. Worker only.
 */
void wlan_data_state(struct wlan *wlan, const struct wlan_bss *bss, enum wlan_sta_state old_state,
                     enum wlan_sta_state new_state);

/** Take what the worker drained from the radio's queues: a data or control
 * frame to wlan_data_rx; a management frame to wlan_data_rx_mgmt, then to
 * rx_mgmt, then by default a beacon or probe response to the BSS table, a
 * Block Ack action to wlan_data_rx_action and another action to nl80211 as
 * WLAN_EVENT_FRAME. Worker only; the frame is changed in place. */
void wlan_data_dispatch(struct wlan_data *d, uint8_t *frame, unsigned len,
                        const struct wlan_rx_status *status);

/* tx.c */

/** Make `d` empty, idle and unconnected, using `radio`, `counters` and the
 * two callbacks, which stay valid while `d` is used. `wlan` is passed back
 * to `event`. Any context; no allocation. */
void wlan_data_init(struct wlan_data *d, struct wlan *wlan, struct wlan_radio *radio,
                    struct wlan_counters *counters, wlan_data_deliver_fn deliver,
                    wlan_data_event_fn event);

/**
 * Begin a connection to `bss`: the data path takes the BSSID, channel and
 * rates from it, and keeps the pointer, which the MLME holds until
 * wlan_data_disconnect. `qos` says the AP takes QoS data, `privacy` that
 * unprotected data other than EAPOL is refused, `mfp` that robust
 * management frames must come protected. Sequence numbers, the duplicate
 * check and reassembly start afresh. Worker only. Returns 0 or -EINVAL.
 */
int wlan_data_connect(struct wlan_data *d, const struct wlan_bss *bss, int qos, int privacy,
                      int mfp);

/** End the connection: stop every BlockAck session, drop what reassembly,
 * reordering and the transmit queue hold, and remove every key from the
 * radio and erase it. Under the station's lock, without net_lock. */
void wlan_data_disconnect(struct wlan_data *d);

/**
 * Send one station data frame from `frame`, a non-QoS ToDS MPDU of `len`
 * bytes with three addresses, the form `wlan_encap` makes, in a buffer of
 * `cap` bytes, which the data path changes in place. With `qos` set at
 * connection it becomes QoS data of TID `priority` (0 to 7), in that TID's
 * access category. The frame takes the TID's next sequence number and,
 * when a pairwise key is installed, its next PN: CCMP or TKIP in software,
 * or the headers and room the radio fills when the key is in its slot.
 * EAPOL goes at the lowest basic rate; other data at what rate selection
 * gives. On a connection to a BSS with privacy, a frame other than EAPOL
 * needs a pairwise key. Worker only. Returns 0 once the radio took the
 * frame, -ENOTCONN, -EINVAL for a frame that is not such data, -ENOKEY for
 * such a frame without the key, -ENOSPC when cap is short, -EOVERFLOW when
 * the key's PN is spent, or the radio's error.
 */
int wlan_data_tx(struct wlan_data *d, uint8_t *frame, unsigned len, unsigned cap,
                 unsigned priority);

/**
 * Send a management frame the MLME or the BlockAck code built, `len` bytes
 * in a buffer of `cap`, on `frequency` MHz, or on the connection's channel
 * when it is zero: the frame takes the non-QoS sequence number and the
 * lowest basic rate, and with `protect` set CCMP under the pairwise key
 * when individually addressed and a BIP MMIE under the default integrity
 * key when group addressed, both in software. Sets *cookie, if not NULL,
 * to the frame's transmit cookie. Worker only. Returns 0, -EINVAL,
 * -ENOKEY when protect finds no key, -ENOSPC, -EOVERFLOW or the radio's
 * error.
 */
int wlan_data_tx_mgmt(struct wlan_data *d, uint8_t *frame, unsigned len, unsigned cap,
                      unsigned frequency, int protect, uint64_t *cookie);

/**
 * Send the AP a null data frame, a QoS Null of TID 7 when the connection
 * uses QoS, as mac80211's ieee80211_send_nullfunc builds it to ask whether
 * the AP is there: unprotected, with the power management bit clear, at
 * the lowest basic rate, on the voice queue, and without a sequence number
 * when it is a QoS Null. Sets *cookie, if not NULL, to its transmit cookie.
 * Worker only. Returns 0, -ENOTCONN, or the radio's error.
 */
int wlan_data_tx_null(struct wlan_data *d, uint64_t *cookie);

/** Send the AP a null frame like the monitor's with the power management bit
 * of `asleep`, as ieee80211_send_nullfunc tells it of an absence, so that it
 * buffers what it has for the station. A frame the radio refuses or the AP
 * does not acknowledge goes once more, where Linux leaves it; a wake that
 * fails twice is mended by the next data frame, whose bit is clear too.
 * Worker only. Returns as wlan_data_tx_null does, for the last attempt. */
int wlan_data_tx_sleep(struct wlan_data *d, int asleep);

/** How the last wlan_data_tx_sleep ended: 1 when the AP acknowledged it or
 * there is no AP to tell, -1 when each attempt failed, 0 while the status
 * is awaited. Worker only. */
int wlan_data_sleep_told(const struct wlan_data *d);

/** Account for the transmit status of a frame whose cookie has
 * WLAN_DATA_COOKIE set, and pass it to rate selection. Worker only. */
void wlan_data_tx_status(struct wlan_data *d, const struct wlan_tx_status *status);

/** Queue one of a job's two work records, `work[0]` and `work[1]`, for tick
 * `due`, or immediately at zero. Returns 0, or -EBUSY when both are queued
 * or running already, so that one of them runs after this call. */
int wlan_data_kick(struct wlan_data_work *work, uint64_t due);

/** Copy an Ethernet frame into the transmit queue and queue its drain;
 * the adapter's tx_ethernet calls it in a bracket, so it never sleeps.
 * The drain is not queued while the queue is held. Returns 0, -EINVAL,
 * -ENOTCONN or -ENOBUFS when the queue is full, which for a frame other
 * than EAPOL is when only the WLAN_DATA_TX_EAPOL slots are left, for a bare
 * TCP acknowledgement when the WLAN_DATA_TX_OTHER slots are left too, and for
 * TCP data when the WLAN_DATA_TX_ACK slots are left as well. A refusal is
 * counted in tx_refused_tcp, tx_refused_ack or tx_refused_other. */
int wlan_data_queue(struct wlan_data *d, const uint8_t *frame, unsigned len);

/** Copy the oldest frame of the transmit queue into `out`, of
 * WLAN_DATA_ETH_MAX bytes, and set *len, leaving it queued. Returns 1, or 0
 * when the queue is empty. */
int wlan_data_peek(struct wlan_data *d, uint8_t *out, unsigned *len);

/** Say whether installing pairwise key `key` replaces a different key in the
 * radio, which ends the BlockAck sessions. */
int wlan_data_key_replaces(struct wlan_data *d, const struct wlan_key *key);

/** Return how many frames of the transmit queue, from its head, end with its
 * last EAPOL frame, 0 with none. txq_lock is held. */
unsigned wlan_data_eapol_end(const struct wlan_data *d);

/** Say whether an EAPOL frame waits in the transmit queue. A pairwise key
 * must not go in over one: it was written for the key in place. */
int wlan_data_eapol_queued(struct wlan_data *d);

/** Take the oldest frame off the transmit queue, if any. Worker only, so
 * that nothing but a disconnect changes the head between a peek and a pop. */
void wlan_data_pop(struct wlan_data *d);

/** Mark the transmit queue held (`held` != 0) or free: while held, a frame
 * queued does not queue the drain, which the radio's next completion does.
 * Worker only. */
void wlan_data_hold(struct wlan_data *d, int held);

/** Stop sending queued data frames (`stopped` != 0), keeping them queued,
 * while the AP's channel switch of mode 1 is under way, as mac80211 stops
 * its queues for IEEE80211_QUEUE_STOP_REASON_CSA, or send them again. A
 * disconnect ends the stop. Worker only. */
void wlan_data_stop_tx(struct wlan_data *d, int stopped);

/** Stop sending queued data frames (`stopped` != 0), keeping them queued, for
 * a scan's absence, as mac80211's IEEE80211_QUEUE_STOP_REASON_OFFCHANNEL, or
 * send them again unless a channel switch still stops them. */
void wlan_data_stop_scan(struct wlan_data *d, int stopped);

/** Say whether frames wait in the transmit queue. */
int wlan_data_waiting(struct wlan_data *d);

/** Move the connection to `frequency` MHz, the AP's channel after a
 * channel switch, which frames sent from now on name. Worker only. */
void wlan_data_set_frequency(struct wlan_data *d, unsigned frequency);

/** The length of a data or management frame's MAC header, Address 4, QoS
 * Control and HT Control included, or 0 when `len` bytes cannot hold it or
 * the frame is neither. */
unsigned wlan_data_hdrlen(const uint8_t *frame, unsigned len);

/** The 802.1D priority of an Ethernet frame: EAPOL 7, IPv4 and IPv6 the
 * top three bits of their DSCP, anything else 0. */
unsigned wlan_data_priority(const uint8_t *ethernet, unsigned len);

/** The access category of TID `tid`, as 802.11-2020 Table 10-1 maps the
 * user priorities 0 to 7. */
unsigned wlan_data_ac(unsigned tid);

/** The CRC-32 of 802.3, which is TKIP's ICV: the library's crc32_le
 * inverted at both ends. */
uint32_t wlan_crc32(const uint8_t *data, unsigned len);

/* rx.c */

/**
 * Take one received data frame, or a BlockAckReq, from the BSS: check it
 * for duplicates, put it in order under BlockAck, decrypt it and check its
 * replay counter, reassemble its fragments, check TKIP's Michael MIC, split
 * an A-MSDU, and hand each MSDU to `deliver`. A Michael failure is
 * reported as WLAN_EVENT_MIC_FAILURE. The frame, of `len` bytes, is
 * changed in place. Worker only. Returns 0 when the frame was taken, held
 * or handed on, or a negative errno when it was dropped, which the
 * counters record: -ENOTCONN, -EINVAL, -EALREADY for a duplicate,
 * -ENOKEY, -EBADMSG for a failed check, -ESTALE for a replay or a frame the
 * radio opened under a key since replaced, -EACCES for unprotected data on
 * a protected network.
 */
int wlan_data_rx(struct wlan_data *d, uint8_t *frame, unsigned len,
                 const struct wlan_rx_status *status);

/**
 * Check the protection of a management frame from the BSS and remove it:
 * CCMP under the pairwise key when individually addressed, BIP under the
 * integrity key its MMIE names when group addressed. Sets *len to the
 * plaintext's length. A frame from another BSS, a beacon, and one that came
 * without protection are left as they are. Returns WLAN_DATA_PROTECTED,
 * WLAN_DATA_UNPROTECTED, or a negative errno for a frame to drop: -EINVAL,
 * -ENOKEY, -EBADMSG or -ESTALE. Whether an unprotected frame is acceptable
 * is the caller's policy. Worker only.
 */
int wlan_data_rx_mgmt(struct wlan_data *d, uint8_t *frame, unsigned *len,
                      const struct wlan_rx_status *status);

/** Whether a management frame of `len` bytes is robust, so that it must
 * come protected once management-frame protection is in use: a
 * deauthentication, a disassociation, or an action frame of a robust
 * category (802.11-2020 Table 9-51). */
int wlan_data_robust_mgmt(const uint8_t *frame, unsigned len);

/* key.c; wireless.h declares wlan_install_key, wlan_remove_key and
 * wlan_default_key, which call these through wlan_data_of. */

/** Install a copy of `key`, or replace the key of its peer and index; keys
 * the radio takes in a slot by set_key, others in software. Worker only.
 * Returns 0, -EINVAL for a cipher, length, index or peer that do not go
 * together, or the radio's error, keeping the old key. */
int wlan_data_install_key(struct wlan_data *d, const struct wlan_key *key);

/** Remove a key from the radio and erase it. Returns 0, -EINVAL, -ENOENT
 * or the radio's error, which keeps the key. Worker only. */
int wlan_data_remove_key(struct wlan_data *d, const uint8_t peer[6], unsigned index);

/** Select the default group (management 0) or integrity key. */
int wlan_data_default_key(struct wlan_data *d, unsigned index, int management);

/** Remove every key from the radio and erase it. */
void wlan_data_clear_keys(struct wlan_data *d);

/** Put the keys back into the radio's slots after it restarted, which
 * loses them; a key the radio refuses now goes on in software. Worker only,
 * after the radio's start. */
void wlan_data_restore_keys(struct wlan_data *d);

/** The installed pairwise key of `index`, or NULL. */
struct wlan_data_key *wlan_data_pairwise_key(struct wlan_data *d, unsigned index);

/**
 * The tick from which the wait of a renewal of the pairwise key counts,
 * 0 when nothing is owed, and in *cause, if not NULL, the rescue a wait
 * that runs out would be:
 *
 *   * before the key, message 1's tick, WLAN_RESCUE_KEY;
 *   * after it, when the renewal's last EAPOL frame failed or has no
 *     status yet, the key's tick, WLAN_RESCUE_MESSAGE4;
 *   * after it, the tick the AP first ACKed data under the key,
 *     WLAN_RESCUE_SILENT.
 *
 * A key with message 4 ACKed and no data ACKed under it is an idle link,
 * which owes nothing however long it stays idle; the renewal stays recorded,
 * so that the first data ACKed under the key starts the wait. Worker only.
 */
uint64_t wlan_data_renewal(struct wlan_data *d, enum wlan_rescue *cause);

/** Forget the renewal under way, as a new connection does. */
void wlan_data_renewal_end(struct wlan_data *d);

/** Take a unicast frame opened under `k`. Under the renewal's key it shows
 * that the AP took message 4, so that no EAPOL frame is owed any more; it
 * says nothing of whether the AP takes our frames under the key. `answer`,
 * an ARP reply that follows the question of wlan_data_renewal_ask, does, and
 * ends the renewal, on whatever TID it came. Worker only. */
void wlan_data_renewal_proved(struct wlan_data *d, const struct wlan_data_key *k, int answer);

/** Note a data frame of `cookie` the radio took: EAPOL, set in `eapol`, is
 * the renewal's message 2 or 4 when sent before the key, or after it while
 * message 4's failure stands or its status is owed, so that a later message
 * 4 that is acknowledged clears the failure. Worker only. */
void wlan_data_renewal_sent(struct wlan_data *d, uint64_t cookie, int eapol);

/** Note the status of a frame of the data path for the renewal under way:
 * the renewal's last EAPOL frame, or the first unicast data ACKed under the
 * new key: a group frame's ACK starts no wait, since the AP ACKs it unread.
 * Worker only. */
void wlan_data_renewal_status(struct wlan_data *d, const struct wlan_tx_status *status);

/** Treat the key as a renewal's that the AP ACKs and may not pass frames
 * under: a run of WLAN_DATA_REPLAY_RUN replays with none taken says a frame
 * set a TID's counter above the AP's, an old count past the settle, which
 * nothing but a new key would lower. The renewal's question and its bound
 * settle it. The answer may come on any TID: one that proves the link ends
 * the renewal, and a TID it leaves high stays so until the next key, as it
 * does on Linux, so that replays alone never make the station leave. A
 * renewal left idle, its key in and no data ACKed, takes the same clock.
 * Nothing once a renewal's clock runs. Worker only. */
void wlan_data_renewal_doubted(struct wlan_data *d);

/** Count the rescue wlan_data_renewal names, as the station leaves on it;
 * the renewal stands until the next connection. Worker only. */
void wlan_data_renewal_rescued(struct wlan_data *d);

/**
 * Settle a renewal under way. Once the AP has ACKed data under the new key,
 * WLAN_RESCUE_SILENT, only a reply to something the station sent shows that
 * the AP passes our frames on, since its radio ACKs before the replay check
 * and its own frames need nothing from us. So with a gateway the caller asks
 * it a question whose answer comes as an ARP reply under the new key, and
 * wlan_data_renewal_proved counts that answer in rescue_saved. Without one
 * there is nobody to ask and nothing shows the link wrong: the renewal ends,
 * whatever started it.
 *
 * Returns 1 when the caller is to ask the gateway now, 0 when the renewal
 * has no question, for the other causes, and -1 when the renewal is over and
 * nothing is owed. Worker only.
 */
int wlan_data_renewal_ask(struct wlan_data *d, int gateway);

/** Note that the question of wlan_data_renewal_ask left: only then can an ARP
 * reply answer it. Worker only. */
void wlan_data_renewal_asked(struct wlan_data *d);

/** The installed group or integrity key in slot `index`, or NULL. */
struct wlan_data_key *wlan_data_group_key(struct wlan_data *d, unsigned index);

/* agg_rx.c */

/**
 * Answer an ADDBA request, take the response to the station's own, or
 * take a DELBA from the AP; `frame` is a Block Ack action frame of `len`
 * bytes and `protected` says whether it came protected, which `mfp`
 * requires. An accepted request starts the TID's reordering buffer, tells
 * the radio by ampdu_action, and is answered with success; a refused one is
 * answered with status 37. A response of success to the pending request
 * starts the transmit session in the radio; a DELBA ends the session of
 * whichever side the AP is. Worker only. Returns 0, -EINVAL, -ENOTCONN,
 * -EACCES or -EOPNOTSUPP for another action.
 */
int wlan_data_rx_action(struct wlan_data *d, const uint8_t *frame, unsigned len, int protected);

/**
 * Put a QoS data MPDU through its TID's reordering buffer: hand on, in
 * order of sequence number, every frame the window lets go, and hold the
 * rest until their holes fill, the window moves past them, or they wait
 * WLAN_BA_TIMEOUT. Until a frame at or past the session's first number
 * comes, one before it was sent before the session and goes on outside it,
 * as mac80211's does. After that a frame before the head is a duplicate and
 * moves neither the head nor the session's idle time. Once a window's worth of
 * frames more than a window behind the head has come with none taken
 * between, or one such frame WLAN_BA_STALE_WAIT after the last taken, the
 * AP's numbers began again without a DELBA: the session ends with a DELBA of
 * its own, and the frame goes on as one outside it. A frame over a window
 * ahead moves the head unproved until a frame lands inside the new window;
 * meanwhile a frame of the window it left ends the session the same way at
 * once. Returns
 * 1 when the TID has no session and the caller hands the frame on itself,
 * 0 when the buffer took it, or a negative errno for a duplicate or a lost
 * allocation. Worker only.
 */
int wlan_ba_rx_reorder(struct wlan_data *d, const uint8_t *frame, unsigned len,
                       const struct wlan_rx_status *status, unsigned tid);

/** Move the TID's window to `ssn`, as a BlockAckReq asks, handing on what
 * it passes. */
void wlan_ba_rx_bar(struct wlan_data *d, unsigned tid, unsigned ssn);

/** Hand on, in order, all that the sessions' buffers hold, and move each
 * head past the last frame held, for a pairwise key about to be replaced:
 * the sessions go on. */
void wlan_ba_rx_flush(struct wlan_data *d);

/** End the TID's session, handing on what its buffer holds in order when
 * `flush` is set and dropping it otherwise, and tell the radio. */
void wlan_ba_rx_stop(struct wlan_data *d, unsigned tid, int flush);

/** The reordering timeout's work: hand on what waited too long. */
void wlan_ba_rx_timeout(struct wlan_work *work);

/**
 * Ask the AP for a transmit session of TID `tid` after a QoS data frame of
 * it was sent, unless one is asked for or running, or cannot be: the radio
 * has no ampdu_action or HT, the AP no HT Capabilities, the TID is of the
 * voice category, the frame was EAPOL (`eapol`), a protected network has no
 * pairwise key yet, the radio refused a session on this connection, or the
 * last request was declined or went unanswered less than
 * WLAN_BA_TX_RETRY ms ago. The request's window starts at the TID's next
 * sequence number. Worker only.
 */
void wlan_ba_tx_check(struct wlan_data *d, unsigned tid, int eapol);

/**
 * Return the tick at which a data frame of TID `tid` stops waiting for the
 * answer to the TID's ADDBA request, or 0 when it need not wait. The AP's
 * window starts at the request's number, so a frame sent before the session
 * reaches the AP outside it and leaves a hole that the window stops at; as
 * mac80211 keeps a TID's frames in tid_tx->pending until the session is
 * operational, the frame stays queued and keeps that number. A request
 * unanswered for WLAN_BA_TX_RESPONSE is stopped with a DELBA, as mac80211's
 * ieee80211_stop_tx_ba_session does, since the AP may have taken it and lost
 * only its answer, tried again for one more WLAN_BA_TX_RESPONSE while the
 * DELBA finds no room, and a pairwise key on its way waits for nothing, since
 * it ends the session before it can start. Worker only.
 */
uint64_t wlan_ba_tx_waits(struct wlan_data *d, unsigned tid);

/** End the TID's transmit session, telling the radio, and wait
 * WLAN_BA_TX_RETRY before asking again; `delba` sends the AP a DELBA as
 * the originator. Worker only. */
void wlan_ba_tx_stop(struct wlan_data *d, unsigned tid, int delba);

/** End with a DELBA each receive session idle for the timeout the AP asked
 * for, as mac80211's sta_rx_agg_session_timer_expired does. Worker only. */
void wlan_ba_rx_idle(struct wlan_work *work);

/** End every BlockAck session, each way, with a DELBA, as mac80211's
 * ieee80211_pairwise_rekey does before a pairwise key in the radio is
 * replaced, and a request under way, which the AP may have taken, the same;
 * a transmit session may be asked for again with the next frame.
 * Returns 0, or -EINPROGRESS when a DELBA found the radio's queue full:
 * the session stays for the caller to come again, for at most
 * WLAN_DATA_BA_WAIT, after which it ends with its DELBA unsent. No session
 * starts either way until the key is in (`ba_blocked`), as WLAN_STA_BLOCK_BA
 * has it. Worker only. */
int wlan_ba_rekey(struct wlan_data *d);

/** The second half of receive, for each MPDU the reordering buffer lets go:
 * duplicates, decryption, reassembly and delivery. `arrived` is the tick the
 * frame came in, which a frame held for reordering keeps. Defined in rx.c. */
int wlan_data_rx_mpdu(struct wlan_data *d, uint8_t *frame, unsigned len,
                      const struct wlan_rx_status *status, uint64_t arrived);

/* rate.c */

/** Read the BSS's basic and supported rates as bits of the radio's band
 * rates; a BSS that names none of them leaves the lowest band rate. */
void wlan_rate_connect(struct wlan_data *d, const struct wlan_bss *bss);

/** Fill the rate series of a frame: the lowest basic rate alone, with ten
 * tries, when `lowest` is set, else the radio's rate_ops, else the basic
 * table. */
void wlan_rate_select(struct wlan_data *d, const uint8_t *frame, unsigned len, int lowest,
                      struct wlan_tx_rate rates[WLAN_TX_RATE_SERIES]);

/** Pass a transmit status to the radio's rate_ops, if it has any. */
void wlan_rate_status(struct wlan_data *d, const struct wlan_tx_status *status);

/** The bit rate in 100 kbit/s of `index` with WLAN_RATE_* `flags` in
 * `band`: a band rate, or an HT20 MCS of one stream, long or short guard
 * interval; zero for one that is not. */
unsigned wlan_rate_value(const struct wlan_band *band, int index, unsigned flags);

#endif
