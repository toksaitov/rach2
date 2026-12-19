/*
 * capture.h: the interface between the RDP server and the sources of a
 * desktop's frames, and between its graphics pipeline and the H.264 encoders.
 */

#ifndef RDP_CAPTURE_H
#define RDP_CAPTURE_H

#include <stddef.h>
#include <stdint.h>

/*
 * A source delivers the frames of one desktop as the desktop changes: a
 * compositor's screen copy, a PipeWire stream, or a desktop drawn in memory.
 * The server pulls. It asks for a frame with request() when the client has
 * room for one, by the frames in flight that its acknowledgements allow; the
 * source makes the next frame that differs from the last one it delivered,
 * and its descriptor turns readable. dispatch() then says the frame is ready,
 * acquire() lends it and release() gives it back. A source that captures
 * continuously keeps only its newest frame and merges the damage of each one
 * it drops into the next, so that a frame acquired late is never older than
 * the desktop's last change before the request. The cursor travels apart
 * from the frames, so that the pointer moves while a frame is being encoded.
 *
 * Every call is made from the thread that opened the source, and none of
 * them blocks. A negative return is -errno.
 */

/* The pixel formats, by their DRM fourcc codes (drm_fourcc.h). XRGB8888 is
 * the bytes B, G, R, X in memory, the order Windows calls BGRX32. */
#define RDP_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define RDP_FORMAT_XRGB8888 RDP_FOURCC('X', 'R', '2', '4')
#define RDP_FORMAT_ARGB8888 RDP_FOURCC('A', 'R', '2', '4')
#define RDP_FORMAT_XBGR8888 RDP_FOURCC('X', 'B', '2', '4')
#define RDP_FORMAT_NV12     RDP_FOURCC('N', 'V', '1', '2')

/* The rectangles a frame carries at most. A source with more merges them;
 * one whose damage is unknown sets RDP_FRAME_FULL. */
#define RDP_CAPTURE_MAX_RECTS  32
#define RDP_CAPTURE_MAX_PLANES 4

/* The modifier of a linear buffer, DRM_FORMAT_MOD_LINEAR. */
#define RDP_MODIFIER_LINEAR 0

/** A rectangle of the frame, in pixels from its top left corner. */
struct rdp_rect {
    int32_t x;
    int32_t y;
    int32_t w; /* > 0 */
    int32_t h; /* > 0 */
};

/* Where a frame's pixels are. */
enum rdp_frame_kind {
    RDP_FRAME_MEMORY = 1, /* mapped: data and stride */
    RDP_FRAME_DMABUF = 2, /* a GPU buffer: nplanes and plane[] */
};

/* rdp_frame.flags */
#define RDP_FRAME_FULL   0x1 /* every pixel may have changed: the first frame, a new size */
#define RDP_FRAME_RESIZE 0x2 /* the size differs from the last frame's */

/** One plane of a GPU buffer. The descriptor is the source's. */
struct rdp_plane {
    int fd;
    uint32_t offset;
    uint32_t pitch; /* bytes from one row to the next */
};

/**
 * A frame, lent by acquire() until release().
 *
 * The damage is the pixels that changed since the frame acquired before
 * this one, with the changes of a frame released unsent merged in. Every
 * rectangle lies inside the frame. With RDP_FRAME_FULL the list is empty.
 */
struct rdp_frame {
    uint64_t seq;     /* 1 for the first frame, one more for each delivered after it */
    uint64_t time_ns; /* CLOCK_MONOTONIC, when the desktop finished drawing it */
    uint32_t width;
    uint32_t height;
    uint32_t format; /* RDP_FORMAT_* */
    uint32_t flags;  /* RDP_FRAME_* */
    enum rdp_frame_kind kind;

    /* RDP_FRAME_MEMORY: the pixels, rows `stride` bytes apart. `memfd` is a
     * descriptor of the memory that holds them, at `mem_offset`, so that
     * another process may map the same pages, or -1 when there is none. */
    const uint8_t *data;
    uint32_t stride;
    int memfd;
    uint64_t mem_offset;
    /* A prepared AVC420 view or NULL: padded luma followed by interleaved
     * chroma. Both strides and the luma height are multiples of 16. */
    const uint8_t *nv12;

    /* RDP_FRAME_DMABUF: the buffer's planes and layout. `fence_fd` is a
     * sync_file that signals when the GPU has finished writing it, or -1 when
     * it already has. A frame of this kind has data NULL. */
    int nplanes;
    struct rdp_plane plane[RDP_CAPTURE_MAX_PLANES];
    uint64_t modifier;
    int fence_fd;

    int ndamage;
    struct rdp_rect damage[RDP_CAPTURE_MAX_RECTS];
};

/**
 * The pointer as the desktop shows it. The image is lent until the next
 * dispatch().
 */
struct rdp_cursor {
    uint64_t serial; /* changes whenever the image changes */
    int visible;     /* 0 when the desktop hides the pointer */
    int32_t x;       /* the hotspot's position in the frame */
    int32_t y;
    uint32_t width; /* 0 when there is no image; then the default arrow */
    uint32_t height;
    uint32_t hot_x;
    uint32_t hot_y;
    const uint32_t *argb; /* width * height pixels, ARGB8888, not premultiplied */
};

/* What dispatch() found, as bits. */
#define RDP_CAPTURE_FRAME  0x1 /* acquire() will lend a frame */
#define RDP_CAPTURE_CURSOR 0x2 /* cursor() has a new position or image */
#define RDP_CAPTURE_OFF    0x4 /* no picture can be taken now, as of an output that is off */

/** What every source's state begins with. */
struct rdp_capture {
    const struct rdp_capture_ops *ops;
};

/**
 * The operations of a source. An operation the source does not have is
 * NULL, except open, get_fd, dispatch, request, acquire, release and close.
 */
struct rdp_capture_ops {
    const char *name; /* what rdp_capture_find() takes */

    /**
     * Start capturing the desktop that `arg` names, in the source's own
     * syntax. On success sets *out, whose ops is this table, and returns 0.
     */
    int (*open)(const char *arg, struct rdp_capture **out);

    /** The descriptor to poll for input; dispatch() when it is readable. */
    int (*get_fd)(struct rdp_capture *cap);

    /**
     * Handle what is waiting on the descriptor without blocking. Returns
     * RDP_CAPTURE_* bits, 0 when nothing came of it, or -errno once the
     * source is of no more use, -EPIPE when the desktop has gone. What can
     * pass is not an error: an output that is off, or gone until another
     * takes its place, gives RDP_CAPTURE_OFF, again at each vain try, and
     * the request that waits is served once a picture can be taken.
     */
    int (*dispatch)(struct rdp_capture *cap);

    /**
     * Ask for the next frame that differs from the last one acquired, or for
     * a whole frame when `full` is nonzero, as after a client's reset. The
     * first request after open gets a whole frame. A request while one is
     * pending only adds `full` to it.
     */
    int (*request)(struct rdp_capture *cap, int full);

    /**
     * Lend the ready frame. Returns 0, or -EAGAIN when none is ready. One
     * frame is lent at a time.
     */
    int (*acquire)(struct rdp_capture *cap, struct rdp_frame *frame);

    /**
     * Give the frame back. With `sent` zero the server dropped it unsent, and
     * the source puts its damage into the next frame.
     */
    void (*release)(struct rdp_capture *cap, struct rdp_frame *frame, int sent);

    /** Read the pointer. Returns 0, or -ENOENT before the desktop has one. */
    int (*cursor)(struct rdp_capture *cap, struct rdp_cursor *cursor);

    /**
     * Ask the desktop for a new size, as when the client's window changes.
     * The frame of the new size comes with RDP_FRAME_RESIZE. Returns 0 or
     * -ENOTSUP when the desktop keeps its size.
     */
    int (*resize)(struct rdp_capture *cap, uint32_t width, uint32_t height);

    /** Stop capturing and free the source. A lent frame is released first. */
    void (*close)(struct rdp_capture *cap);
};

/*
 * An encoder turns frames into H.264 for the graphics pipeline's AVC420 and
 * AVC444 codecs ([MS-RDPEGFX] 2.2.4.4 and 2.2.4.6). It codes every frame
 * whole with no B-frames, so that each output can be decoded at once; the
 * damage of the frame tells the client which areas to show again and is the
 * server's, not the encoder's.
 */

enum rdp_codec {
    RDP_CODEC_AVC420 = 1,   /* one 4:2:0 stream */
    RDP_CODEC_AVC444 = 2,   /* two 4:2:0 streams that carry 4:4:4, version 1 */
    /* The same, version 2's layout of the second, whose right half, the V
     * samples, starts at half of the frame's width rounded up to a multiple
     * of 32. Both pictures are coded at that rounded width. */
    RDP_CODEC_AVC444V2 = 3,
};

/** What an encoder is opened for. */
struct rdp_encoder_config {
    enum rdp_codec codec;
    enum rdp_frame_kind kind; /* of the frames to come */
    uint32_t width;           /* the frame's; the encoder pads to whole macroblocks */
    uint32_t height;
    uint32_t format;  /* RDP_FORMAT_* of the frames to come */
    uint32_t fps;     /* the most frames a second the server will send */
    uint32_t bitrate; /* bits a second to aim for; 0 for a constant qp */
    uint32_t qp;      /* 0 to 51, the quantizer when bitrate is 0 */
};

/** A coded picture in the Annex B byte stream, lent until the next encode. */
struct rdp_bitstream {
    const uint8_t *data;
    size_t size;
};

/** What encode() made of one frame. */
struct rdp_encoded {
    int keyframe; /* an IDR picture, which needs no earlier one */
    int nstreams; /* 1, or 2 for AVC444 when both views are coded */
    /* AVC444's LC field: 0 both views, 1 the luma view alone, 2 the chroma
     * view alone; 0 for AVC420. A single stream is stream[0]. An encoder
     * may code only the views that changed. */
    int lc;
    struct rdp_bitstream stream[2];
    /* The coarser quantizer of the views coded now, on average over their
     * macroblocks, or -1 when the encoder does not say. */
    int qp;
    /* Each view of the client's picture is refined as far as it goes: its
     * last refinement came out under rdp_small_bytes(), at RDP_SHARP_QP or
     * finer when the encoder says, and no change since was coded coarser.
     * An average can hide rows that the rate control coded coarser; an
     * encoder that codes each view whole at one quantizer calls it sharp
     * once every part of it was last coded at RDP_SHARP_QP or finer. */
    int sharp;
    /* With RDP_ENCODE_REFINE, 1 when the frame differed from the last after
     * all and was coded as a change; an encoder that keeps no copy of the
     * last frame takes the caller's word, and says 0. */
    int changed;
};

/* encode() flags */
#define RDP_ENCODE_KEYFRAME 0x1 /* code an IDR picture, as after a loss */
/* The frame shows what the last one did: code it again, finer where the last
 * was coarse. An encoder that chooses each picture's quantizer codes it at
 * RDP_SHARP_QP, which makes it sharp in one pass. libx264's first
 * refinements keep within the frame's share of the rate, a second's bits
 * over the frames a second, so that a change that follows waits behind
 * little; later ones may take more, to finish what the rate control kept
 * coarse. With AVC444 the luma view is refined until it is sharp, then the
 * chroma view. */
#define RDP_ENCODE_REFINE 0x2

/* The quantizer at which text is sharp, where refinement may stop. */
#define RDP_SHARP_QP 24

/**
 * The size in bytes under which a coded picture is small: an eighth of a
 * frame's share of `bitrate` bits a second at `fps` frames a second, or at
 * 30 when fps is 0. A refinement under it found little left to code; a
 * change as big or bigger, from an encoder that does not say its quantizer,
 * leaves the client's picture coarse.
 */
static inline uint32_t rdp_small_bytes(uint32_t bitrate, uint32_t fps)
{
    return bitrate / 8 / (fps ? fps : 30) / 8;
}

/** What every encoder's state begins with. */
struct rdp_encoder {
    const struct rdp_encoder_ops *ops;
    /* 1 when set_rate() starts a new stream, whose first picture is an IDR
     * that the driver codes afresh: a VA-API encoder whose driver takes no
     * quantizer for each picture, which codes at the constant bit rate that
     * FFmpeg gives it only when it opens. */
    int rate_restarts;
    /* Called after the encoder has finished reading the input frame. */
    void (*input_done)(void *);
    void *input_arg;
};

/** The operations of an encoder. */
struct rdp_encoder_ops {
    const char *name; /* what rdp_encoder_find() takes */

    /**
     * Open an encoder for `config`. Returns 0 and sets *out, or -ENOTSUP
     * when this encoder cannot code that codec, size, kind or format here,
     * so that the server tries the next one.
     */
    int (*open)(const struct rdp_encoder_config *config, struct rdp_encoder **out);

    /**
     * Code one frame of the configured size and format. Waits for the
     * frame's fence. Returns 0 with *out filled, or -errno; after an error
     * the next call codes a keyframe.
     */
    int (*encode)(struct rdp_encoder *enc, const struct rdp_frame *frame, unsigned flags,
                  struct rdp_encoded *out);

    /**
     * Change the rate the encoder aims for, from the next frame. An encoder
     * that cannot change it within its stream starts a new one, whose first
     * picture is an IDR, and sets the encoder's rate_restarts.
     */
    int (*set_rate)(struct rdp_encoder *enc, uint32_t bitrate, uint32_t fps);

    void (*close)(struct rdp_encoder *enc);
};

/** The source named `name`, or NULL. */
const struct rdp_capture_ops *rdp_capture_find(const char *name);

/** The encoder named `name`, or NULL. */
const struct rdp_encoder_ops *rdp_encoder_find(const char *name);

/** The encoders in the order the server tries them, the GPU's first, and a
 * NULL after the last. */
extern const struct rdp_encoder_ops *const rdp_encoders[];

/* The desktop drawn in memory, rdp/capture/memory.c. Its argument is
 * "WIDTHxHEIGHT", or "WIDTHxHEIGHT@FPS" to have it draw a moving test
 * pattern FPS times a second. Whatever draws on it uses the calls below. */
extern const struct rdp_capture_ops rdp_capture_memory;

/** The pixels of a memory source, XRGB8888, rows *stride bytes apart. */
uint8_t *rdp_memory_pixels(struct rdp_capture *cap, uint32_t *width, uint32_t *height,
                           uint32_t *stride);

/** Mark a rectangle of a memory source changed. */
void rdp_memory_damage(struct rdp_capture *cap, const struct rdp_rect *rect);

/** Set a memory source's pointer; `argb` is copied, NULL keeps the image. */
void rdp_memory_cursor(struct rdp_capture *cap, int32_t x, int32_t y, int visible,
                       const uint32_t *argb, uint32_t width, uint32_t height, uint32_t hot_x,
                       uint32_t hot_y);

#endif
