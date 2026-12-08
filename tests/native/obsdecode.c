/*
 * obsdecode.c: the Lenovo's OBS case's decoder: it writes the tone the case
 * plays and measures what OBS recorded, the moving pattern's step in each
 * video frame and the tone in the audio track (tests/native/obs.sh).
 *
 *   obsdecode tone OUT SECONDS HZ DBFS
 *   obsdecode measure FILE CANVAS HZ DBFS
 *
 * `tone` writes OUT, a WAV file of SECONDS seconds of a sine of HZ at DBFS
 * decibels below full scale, 16-bit stereo at 48 kHz, for paplay.
 *
 * `measure` decodes FILE's first video and audio streams with the system's
 * libavformat and libavcodec and prints
 *
 *   obsdecode: video: CODEC WxH, N frames
 *   obsdecode: steps: read R, distinct D, backward B, advance A, spread S
 *   obsdecode: audio: CODEC RATE Hz, S s
 *   obsdecode: tone: T s at HZ, frequency X Hz, level Y dBFS
 *
 * The video was drawn by the pattern client of tests/graphics/screencast
 * full screen on a canvas CANVAS pixels wide, as tall as the frame, and
 * scaled to the frame's width, as OBS scales a 1366-pixel canvas to 1364.
 * R frames showed the pattern; D of them showed a new picture of it, the
 * first counted; B of those moved the step back; A is the steps the screen
 * advanced over the read frames, within some 20; and S is the largest spread
 * of a read frame's squares, which shows how much the encoding lost
 * (read_pattern says how each is read). T is the time over which the audio's
 * strongest frequency was within 10 Hz of HZ and its level within 6 dB of
 * DBFS, measured in windows of 4096 samples every 2048; X and Y are the
 * medians of those windows, or of every window when none qualified.
 *
 * The status is 0 once the file was decoded, whatever it held, and 1 when
 * it could not be, with `obsdecode: DETAIL` on stderr; bad words exit 2.
 *
 * The root has FFmpeg 7.1's libraries, which OBS uses, and not their
 * headers, so this file declares the few functions it calls and the leading
 * members of the structures it reads, as FFmpeg 7.1 lays them out (the
 * offsets were checked against its headers with offsetof). Build it with
 *
 *   lib=/usr/lib/x86_64-linux-gnu
 *   gcc -O2 -o obsdecode obsdecode.c $lib/libavformat.so.61 \
 *       $lib/libavcodec.so.61 $lib/libavutil.so.59 -lm
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pattern.h"

/* FFmpeg 7.1's ABI: libavformat 61, libavcodec 61, libavutil 59. */
enum { MEDIA_VIDEO = 0, MEDIA_AUDIO = 1 };
enum { PIX_YUV420P = 0, PIX_YUVJ420P = 12, SAMPLE_FLTP = 8 };
#define ERR_EAGAIN (-11)
#define ERR_EOF    (-541478725)

struct av_codec { /* AVCodec */
    const char *name;
    const char *long_name;
    int type;
    int id;
};

struct av_stream { /* AVStream */
    const void *av_class;
    int index;
    int id;
    void *codecpar;
};

struct av_format { /* AVFormatContext */
    const void *av_class;
    const void *iformat;
    const void *oformat;
    void *priv_data;
    void *pb;
    int ctx_flags;
    unsigned nb_streams;
    struct av_stream **streams;
};

struct av_packet { /* AVPacket */
    void *buf;
    int64_t pts;
    int64_t dts;
    uint8_t *data;
    int size;
    int stream_index;
};

struct av_frame { /* AVFrame */
    uint8_t *data[8];
    int linesize[8];
    uint8_t **extended_data;
    int width;
    int height;
    int nb_samples; /* audio samples per channel */
    int format;     /* a pixel or sample format of the enums above */
};

int avformat_open_input(struct av_format **ps, const char *url, const void *fmt, void **options);
int avformat_find_stream_info(struct av_format *ic, void **options);
int av_find_best_stream(struct av_format *ic, int type, int wanted, int related,
                        const struct av_codec **decoder, int flags);
void avformat_close_input(struct av_format **s);
int av_read_frame(struct av_format *s, struct av_packet *pkt);
void *avcodec_alloc_context3(const struct av_codec *codec);
int avcodec_parameters_to_context(void *codec, const void *par);
int avcodec_open2(void *avctx, const struct av_codec *codec, void **options);
int avcodec_send_packet(void *avctx, const struct av_packet *avpkt);
int avcodec_receive_frame(void *avctx, struct av_frame *frame);
void avcodec_free_context(void **avctx);
struct av_packet *av_packet_alloc(void);
void av_packet_free(struct av_packet **pkt);
void av_packet_unref(struct av_packet *pkt);
struct av_frame *av_frame_alloc(void);
void av_frame_free(struct av_frame **frame);
int av_opt_get_int(void *obj, const char *name, int search_flags, int64_t *out_val);
int av_strerror(int errnum, char *errbuf, size_t errbuf_size);

#define RATE      48000 /* the tone's sample rate */
#define WINDOW    4096
#define HOP       2048
#define FREQ_TOL  10.0 /* Hz */
#define LEVEL_TOL 6.0  /* dB */
#define SPREAD    12.0 /* the most a kind's squares stray from its colour */
#define KINDS     40.0 /* the least the kinds' U and V differ by, summed */
#define CHANGE    12.0 /* the least the kinds' U and V move in a new picture */
#define BACK      32   /* a low byte that falls by more went back */

static const char *file;

/** Print `obsdecode: FILE: MSG` and AVERROR `err`'s text, if any; exit 1. */
static void die(const char *msg, int err)
{
    char text[128] = "";

    if (err < 0)
        av_strerror(err, text, sizeof(text));
    fprintf(stderr, "obsdecode: %s: %s%s%s\n", file ? file : "-", msg, err < 0 ? ": " : "", text);
    exit(1);
}

/** Write a 16-bit little-endian value. */
static void put16(FILE *f, unsigned v)
{
    fputc(v & 0xff, f);
    fputc(v >> 8 & 0xff, f);
}

/** Write a 32-bit little-endian value. */
static void put32(FILE *f, unsigned long v)
{
    put16(f, v & 0xffff);
    put16(f, v >> 16 & 0xffff);
}

/** Write the tone: SECONDS of HZ at DBFS, stereo 16-bit WAV at RATE. */
static int tone(const char *out, double seconds, double hz, double dbfs)
{
    unsigned long n = (unsigned long)(seconds * RATE), i;
    double amp = pow(10.0, dbfs / 20.0) * 32767.0;
    FILE *f = fopen(out, "wb");

    if (!f) {
        perror(out);
        return 1;
    }
    fwrite("RIFF", 1, 4, f);
    put32(f, 36 + n * 4);
    fwrite("WAVEfmt ", 1, 8, f);
    put32(f, 16);
    put16(f, 1); /* PCM */
    put16(f, 2);
    put32(f, RATE);
    put32(f, RATE * 4);
    put16(f, 4);
    put16(f, 16);
    fwrite("data", 1, 4, f);
    put32(f, n * 4);
    for (i = 0; i < n; i++) {
        int s = (int)lrint(amp * sin(2.0 * M_PI * hz * (double)i / RATE));
        put16(f, (unsigned)s & 0xffff);
        put16(f, (unsigned)s & 0xffff);
    }
    if (fclose(f) != 0) {
        perror(out);
        return 1;
    }
    return 0;
}

/* What the frames read so far showed of the pattern. */
static struct {
    long frames;       /* frames decoded */
    long read;         /* frames that showed the pattern */
    long distinct;     /* of those, the first and each that changed */
    long backward;     /* changes that moved the step back */
    long advance;      /* the step's low byte, unwrapped, from first to last */
    double spread;     /* the largest spread of a kind's squares read */
    int have;          /* a frame has been read */
    double last[2][3]; /* the last frame's kinds' colours */
    double lo;         /* the last frame's low byte */
} steps;

/** Order two doubles for qsort. */
static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

/** Return the median of `n` values, which it sorts. */
static double median(double *v, size_t n)
{
    qsort(v, n, sizeof(*v), cmp_double);
    return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2;
}

/* One frame's squares, by kind: Y, U and V in full range, n of each kind. */
struct kinds {
    double *v[2][3];
    int n[2];
};

/**
 * Average every whole square of a canvas `canvas` pixels wide, scaled to the
 * frame's width, over its middle 16 by 16 pixels, into `q`, whose arrays
 * hold a value for every square.
 */
static void sample_squares(const struct av_frame *f, int canvas, struct kinds *q)
{
    int cols = canvas / PATTERN_CELL, rows = f->height / PATTERN_CELL, cx, cy;
    int full = f->format == PIX_YUVJ420P;
    double sx = (double)f->width / canvas;
    double ys = full ? 1.0 : 255.0 / 219.0, cs = full ? 1.0 : 255.0 / 224.0;

    q->n[0] = q->n[1] = 0;
    for (cy = 0; cy < rows; cy++) {
        for (cx = 0; cx < cols; cx++) {
            int x0 = (int)lrint((cx * PATTERN_CELL + 8) * sx), x1 = x0 + 16;
            int y0 = cy * PATTERN_CELL + 8, y1 = y0 + 16, x, y, k = (cx ^ cy) & 1;
            double Y = 0, U = 0, V = 0;

            if (x1 > f->width)
                continue;
            for (y = y0; y < y1; y++)
                for (x = x0; x < x1; x++)
                    Y += f->data[0][y * f->linesize[0] + x];
            for (y = y0 / 2; y < y1 / 2; y++)
                for (x = x0 / 2; x < x1 / 2; x++) {
                    U += f->data[1][y * f->linesize[1] + x];
                    V += f->data[2][y * f->linesize[2] + x];
                }
            q->v[k][0][q->n[k]] = (Y / 256 - (full ? 0 : 16)) * ys;
            q->v[k][1][q->n[k]] = (U / 64 - 128) * cs;
            q->v[k][2][q->n[k]] = (V / 64 - 128) * cs;
            q->n[k]++;
        }
    }
}

/**
 * Set `col` to each kind's colour, its squares' median, and return the
 * largest mean difference of a kind's squares from it in one channel.
 */
static double kind_colours(struct kinds *q, double col[2][3])
{
    double spread = 0;
    int k, j, i;

    for (k = 0; k < 2; k++)
        for (j = 0; j < 3; j++) {
            double dev = 0, *w = q->v[k][j];
            col[k][j] = median(w, (size_t)q->n[k]);
            for (i = 0; i < q->n[k]; i++)
                dev += fabs(w[i] - col[k][j]);
            if (dev / q->n[k] > spread)
                spread = dev / q->n[k];
        }
    return spread;
}

/** Count a frame that showed the pattern in the kinds' colours `col`. */
static void count_frame(double col[2][3], double spread)
{
    /* BT.709: R = Y + 1.5748 V; the second kind's red is 255 - lo. */
    double lo = (col[0][0] + 1.5748 * col[0][2] + 255 - (col[1][0] + 1.5748 * col[1][2])) / 2;
    double moved = 0;
    int k, j;

    steps.read++;
    if (spread > steps.spread)
        steps.spread = spread;
    if (!steps.have) {
        steps.distinct = 1;
        steps.have = 1;
    } else {
        for (k = 0; k < 2; k++)
            for (j = 1; j < 3; j++)
                moved += fabs(col[k][j] - steps.last[k][j]);
        if (moved > CHANGE) {
            double d = fmod(lo - steps.lo + 256 + 128, 256) - 128;
            steps.distinct++;
            steps.advance += lrint(d);
            steps.backward += d < -BACK;
        }
    }
    memcpy(steps.last, col, sizeof(steps.last));
    steps.lo = lo;
}

/**
 * Read the pattern from a decoded 4:2:0 picture.
 *
 * All squares of one kind show one colour, so a kind's colour is its
 * squares' median (sample_squares and kind_colours), and the frame shows
 * the pattern when each kind's squares lie within SPREAD of it and the two
 * kinds differ by more than KINDS in U and V; the check byte's two forms
 * differ by at least 91, which keeps the kinds apart in U.
 *
 * H.264 at the recording's rate keeps luma but loses chroma by up to some
 * 10 units in a frame, and the step's check byte repeats after 7 steps, so
 * the exact step cannot be read. What survives (count_frame): a new step
 * moves the check byte, and with it U or V, by tens of units, so a frame
 * whose kinds' U and V moved by more than CHANGE from the last frame's
 * shows a new picture; and the low byte, red in the first kind and its
 * complement in the second, reads within some 20 and rises by one a step,
 * so its change between frames, unwrapped modulo 256, counts the steps the
 * screen advanced, and a change below -BACK is a step back.
 */
static void read_pattern(const struct av_frame *f, int canvas)
{
    size_t squares = (size_t)(canvas / PATTERN_CELL) * (size_t)(f->height / PATTERN_CELL);
    struct kinds q;
    double col[2][3], spread;
    int k, j;

    for (k = 0; k < 2; k++)
        for (j = 0; j < 3; j++)
            if (!(q.v[k][j] = malloc(sizeof(double) * (squares + 1))))
                die("out of memory", 0);
    sample_squares(f, canvas, &q);
    steps.frames++;
    if (q.n[0] && q.n[1]) {
        spread = kind_colours(&q, col);
        if (spread <= SPREAD && fabs(col[0][1] - col[1][1]) + fabs(col[0][2] - col[1][2]) > KINDS)
            count_frame(col, spread);
    }
    for (k = 0; k < 2; k++)
        for (j = 0; j < 3; j++)
            free(q.v[k][j]);
}

/* The audio's first channel, as decoded. */
static struct {
    float *v;
    size_t n, cap;
} pcm;

/** Append a frame's first channel, planar float as AAC decodes. */
static void add_audio(const struct av_frame *f)
{
    if (f->format != SAMPLE_FLTP)
        die("the audio is not planar float", 0);
    if (pcm.n + (size_t)f->nb_samples > pcm.cap) {
        pcm.cap = (pcm.n + (size_t)f->nb_samples) * 2;
        pcm.v = realloc(pcm.v, pcm.cap * sizeof(*pcm.v));
        if (!pcm.v)
            die("out of memory", 0);
    }
    memcpy(pcm.v + pcm.n, f->data[0], (size_t)f->nb_samples * sizeof(*pcm.v));
    pcm.n += (size_t)f->nb_samples;
}

/** Transform `n` complex values in place; `n` is a power of two. */
static void fft(double *re, double *im, int n)
{
    int i, j, len;

    for (i = 1, j = 0; i < n; i++) {
        int bit = n >> 1;
        for (; j & bit; bit >>= 1)
            j ^= bit;
        j ^= bit;
        if (i < j) {
            double t = re[i];
            re[i] = re[j];
            re[j] = t;
            t = im[i];
            im[i] = im[j];
            im[j] = t;
        }
    }
    for (len = 2; len <= n; len <<= 1) {
        double a = -2 * M_PI / len, wr = cos(a), wi = sin(a);
        for (i = 0; i < n; i += len) {
            double cr = 1, ci = 0;
            for (j = 0; j < len / 2; j++) {
                int p = i + j, q = p + len / 2;
                double tr = re[q] * cr - im[q] * ci, ti = re[q] * ci + im[q] * cr, t;
                re[q] = re[p] - tr;
                im[q] = im[p] - ti;
                re[p] += tr;
                im[p] += ti;
                t = cr * wr - ci * wi;
                ci = cr * wi + ci * wr;
                cr = t;
            }
        }
    }
}

/**
 * Measure the tone in the audio's first channel at `rate`: print how long
 * the strongest frequency was within FREQ_TOL of `hz` and the level within
 * LEVEL_TOL of `dbfs`, and the medians of those windows' frequency and
 * level. The level is the sine's amplitude in dB of full scale, from the
 * Hann window's peak, interpolated with its neighbours.
 */
static void measure_tone(int rate, double hz, double dbfs)
{
    size_t windows = pcm.n >= WINDOW ? (pcm.n - WINDOW) / HOP + 1 : 0, w, good = 0;
    double *re = malloc(WINDOW * sizeof(double)), *im = malloc(WINDOW * sizeof(double));
    double *fq = malloc((windows + 1) * sizeof(double)),
           *lv = malloc((windows + 1) * sizeof(double));
    double *afq = malloc((windows + 1) * sizeof(double)),
           *alv = malloc((windows + 1) * sizeof(double));
    int k, kmin = (int)(50.0 * WINDOW / rate) + 1;

    if (!re || !im || !fq || !lv || !afq || !alv)
        die("out of memory", 0);
    for (w = 0; w < windows; w++) {
        int peak = kmin;
        double a, b, c, p, f, level;
        for (k = 0; k < WINDOW; k++) {
            re[k] = pcm.v[w * HOP + k] * (0.5 - 0.5 * cos(2 * M_PI * k / WINDOW));
            im[k] = 0;
        }
        fft(re, im, WINDOW);
        /* The log magnitudes from kmin - 1 to WINDOW / 2 - 1 replace re. */
        for (k = kmin - 1; k < WINDOW / 2; k++)
            re[k] = log(hypot(re[k], im[k]) + 1e-12);
        for (k = kmin + 1; k < WINDOW / 2 - 1; k++)
            if (re[k] > re[peak])
                peak = k;
        a = re[peak - 1];
        b = re[peak];
        c = re[peak + 1];
        p = a - 2 * b + c != 0 ? 0.5 * (a - c) / (a - 2 * b + c) : 0;
        f = (peak + p) * rate / WINDOW;
        /* A sine of amplitude A peaks at A * WINDOW / 4 under Hann. */
        level = 20 * log10(exp(b - 0.25 * (a - c) * p) * 4 / WINDOW + 1e-12);
        afq[w] = f;
        alv[w] = level;
        if (fabs(f - hz) <= FREQ_TOL && fabs(level - dbfs) <= LEVEL_TOL) {
            fq[good] = f;
            lv[good] = level;
            good++;
        }
    }
    if (good)
        printf("obsdecode: tone: %.2f s at %g Hz, frequency %.1f Hz, level %.1f dBFS\n",
               (double)good * HOP / rate, hz, median(fq, good), median(lv, good));
    else
        printf("obsdecode: tone: 0.00 s at %g Hz, frequency %.1f Hz, level %.1f dBFS\n", hz,
               windows ? median(afq, windows) : 0.0, windows ? median(alv, windows) : -999.0);
    free(re);
    free(im);
    free(fq);
    free(lv);
    free(afq);
    free(alv);
}

/* One stream's decoder. */
struct dec {
    int index;
    const struct av_codec *codec;
    void *ctx;
};

/** Open the best stream of `type` and its decoder; return 0, or -1. */
static int open_dec(struct av_format *fmt, int type, struct dec *d)
{
    int err;

    d->index = av_find_best_stream(fmt, type, -1, -1, &d->codec, 0);
    if (d->index < 0)
        return -1;
    d->ctx = avcodec_alloc_context3(d->codec);
    if (!d->ctx)
        die("out of memory", 0);
    err = avcodec_parameters_to_context(d->ctx, fmt->streams[d->index]->codecpar);
    if (err < 0)
        die("the stream's parameters", err);
    err = avcodec_open2(d->ctx, d->codec, NULL);
    if (err < 0)
        die(d->codec->name, err);
    return 0;
}

/* The canvas's width, and the video's size as decoded. */
static int canvas_width, video_width, video_height;

/** Take the decoder's frames, after `pkt`, or every frame left when NULL. */
static void drain(struct dec *d, const struct av_packet *pkt, struct av_frame *frame, int video)
{
    int err = avcodec_send_packet(d->ctx, pkt);

    if (err < 0 && err != ERR_EOF)
        die(d->codec->name, err);
    for (;;) {
        err = avcodec_receive_frame(d->ctx, frame);
        if (err == ERR_EAGAIN || err == ERR_EOF)
            return;
        if (err < 0)
            die(d->codec->name, err);
        if (video) {
            if (frame->format != PIX_YUV420P && frame->format != PIX_YUVJ420P)
                die("the video is not 8-bit 4:2:0", 0);
            video_width = frame->width;
            video_height = frame->height;
            read_pattern(frame, canvas_width);
        } else {
            add_audio(frame);
        }
    }
}

/** Decode FILE and print what it holds, as the header says. */
static int measure(double hz, double dbfs)
{
    struct av_format *fmt = NULL;
    struct dec v, a;
    struct av_packet *pkt = av_packet_alloc();
    struct av_frame *frame = av_frame_alloc();
    int err, has_audio;
    int64_t rate = 0;

    if (!pkt || !frame)
        die("out of memory", 0);
    err = avformat_open_input(&fmt, file, NULL, NULL);
    if (err < 0)
        die("open", err);
    err = avformat_find_stream_info(fmt, NULL);
    if (err < 0)
        die("stream info", err);
    if (open_dec(fmt, MEDIA_VIDEO, &v) < 0)
        die("no video stream", 0);
    has_audio = open_dec(fmt, MEDIA_AUDIO, &a) == 0;
    if (has_audio && (av_opt_get_int(a.ctx, "ar", 0, &rate) < 0 || rate <= 0))
        die("no audio sample rate", 0);
    while ((err = av_read_frame(fmt, pkt)) >= 0) {
        if (pkt->stream_index == v.index)
            drain(&v, pkt, frame, 1);
        else if (has_audio && pkt->stream_index == a.index)
            drain(&a, pkt, frame, 0);
        av_packet_unref(pkt);
    }
    if (err != ERR_EOF)
        fprintf(stderr, "obsdecode: %s: read: ended early: %d\n", file, err);
    drain(&v, NULL, frame, 1);
    if (has_audio)
        drain(&a, NULL, frame, 0);
    printf("obsdecode: video: %s %dx%d, %ld frames\n", v.codec->name, video_width, video_height,
           steps.frames);
    printf("obsdecode: steps: read %ld, distinct %ld, backward %ld, advance %ld, spread %.1f\n",
           steps.read, steps.distinct, steps.backward, steps.advance, steps.spread);
    if (has_audio) {
        printf("obsdecode: audio: %s %d Hz, %.2f s\n", a.codec->name, (int)rate,
               (double)pcm.n / (double)rate);
        measure_tone((int)rate, hz, dbfs);
        avcodec_free_context(&a.ctx);
    } else {
        printf("obsdecode: audio: none\n");
    }
    avcodec_free_context(&v.ctx);
    av_frame_free(&frame);
    av_packet_free(&pkt);
    avformat_close_input(&fmt);
    free(pcm.v);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 6 && !strcmp(argv[1], "tone"))
        return tone(argv[2], atof(argv[3]), atof(argv[4]), atof(argv[5]));
    if (argc == 6 && !strcmp(argv[1], "measure") && atoi(argv[3]) >= PATTERN_CELL) {
        file = argv[2];
        canvas_width = atoi(argv[3]);
        return measure(atof(argv[4]), atof(argv[5]));
    }
    fprintf(stderr, "usage: obsdecode tone OUT SECONDS HZ DBFS\n"
                    "       obsdecode measure FILE CANVAS HZ DBFS\n");
    return 2;
}
