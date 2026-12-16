/* Record capture and H.264 encoding stages, and write one Annex B stream. */

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

#include "capture.h"
#include "encoder.h"

/* Pictures a named encoder may fail one after another before the run ends.
 * The encoder codes an IDR after each, as it does in the server. */
#define FAILURES 3

struct run {
    struct rdp_capture *capture;
    const struct rdp_encoder_ops *encoder;
    struct rdp_encoder *active;
    struct rdp_encoder_config cfg;
    FILE *stream;
    uint64_t late;
    uint64_t written;
    int fallback;
    int failed;  /* pictures the named encoder failed */
    int failing; /* of those, the ones since the last it coded */
};

/** Read CLOCK_MONOTONIC in nanoseconds. */
static uint64_t now_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + ts.tv_nsec;
}

/** Return the age in microseconds. A capture timestamp may use another clock. */
static int64_t age(uint64_t end, uint64_t start)
{
    if (end >= start && end - start <= INT64_MAX)
        return (int64_t)(end - start) / 1000;
    return -1;
}

/** Open the requested encoder or try the registry in priority order. */
static int open_encoder(struct run *run, const struct rdp_encoder_ops *after)
{
    const struct rdp_encoder_ops *const *ops = rdp_encoders;
    int rc;

    if (run->encoder)
        return run->encoder->open(&run->cfg, &run->active);
    if (after) {
        while (*ops && *ops != after)
            ops++;
        if (*ops)
            ops++;
    }
    for (; *ops; ops++) {
        rc = (*ops)->open(&run->cfg, &run->active);
        if (rc != -ENOTSUP)
            return rc;
    }
    return -ENOTSUP;
}

/** Request and lend the next completed picture. */
static int next_frame(struct run *run, struct rdp_frame *frame)
{
    struct rdp_capture *cap = run->capture;
    const struct rdp_capture_ops *ops = cap->ops;
    struct pollfd pfd = {.fd = ops->get_fd(cap), .events = POLLIN};
    int rc = ops->request(cap, run->active == NULL);

    while (!rc) {
        int bits;

        if (poll(&pfd, 1, 5000) <= 0)
            return -ETIMEDOUT;
        bits = ops->dispatch(cap);
        if (bits < 0)
            return bits;
        if (bits & RDP_CAPTURE_CURSOR) {
            struct rdp_cursor cursor;

            if (ops->cursor && ops->cursor(cap, &cursor) == 0)
                fprintf(stderr, "rdp-encodebench: cursor: %" PRIu64 " %d %d %d\n", cursor.serial,
                        cursor.x, cursor.y, cursor.visible);
        }
        if (bits & RDP_CAPTURE_FRAME)
            return ops->acquire(cap, frame);
    }
    return rc;
}

/** Code one desktop frame, falling back in auto mode when an encoder fails. */
static int encode(struct run *run, const struct rdp_frame *frame, struct rdp_encoded *out)
{
    struct rdp_encoder_config *cfg = &run->cfg;
    int rc;

    if (run->active && (frame->width != cfg->width || frame->height != cfg->height ||
                        frame->format != cfg->format || frame->kind != cfg->kind)) {
        run->active->ops->close(run->active);
        run->active = NULL;
    }
    cfg->width = frame->width;
    cfg->height = frame->height;
    cfg->format = frame->format;
    cfg->kind = frame->kind;
    if (!run->active && (rc = open_encoder(run, NULL)))
        return rc;
    while ((rc = run->active->ops->encode(run->active, frame, 0, out)) && !run->encoder) {
        const struct rdp_encoder_ops *failed = run->active->ops;

        fprintf(stderr, "rdp-encodebench: %s: %s\n", failed->name, strerror(-rc));
        failed->close(run->active);
        run->active = NULL;
        run->fallback++;
        if ((rc = open_encoder(run, failed)))
            return rc;
    }
    return rc;
}

/**
 * Write both views in decoding order and record the stage ages of the
 * picture. Returns 0, 1 when the named encoder failed the picture and the
 * run goes on, or -errno.
 */
static int record(struct run *run, const struct rdp_frame *frame, uint64_t requested,
                  uint64_t acquired)
{
    struct rdp_encoded encoded;
    struct rdp_encode_time time;
    size_t bytes = 0;
    uint64_t pixels = 0;
    int rc, i;

    rc = encode(run, frame, &encoded);
    if (rc && run->encoder && rc != -ENOMEM && ++run->failing < FAILURES) {
        fprintf(stderr, "rdp-encodebench: frame %" PRIu64 ": %s: %s\n", frame->seq,
                run->encoder->name, strerror(-rc));
        run->failed++;
        return 1;
    }
    if (rc)
        return rc;
    if (run->failing)
        fprintf(stderr, "rdp-encodebench: frame %" PRIu64 ": %s: recovered, idr %d\n",
                frame->seq, run->encoder->name, encoded.keyframe);
    run->failing = 0;
    rc = rdp_encode_time(run->active, &time);
    if (rc)
        return rc;
    for (i = 0; i < encoded.nstreams; i++) {
        size_t size = encoded.stream[i].size;

        bytes += size;
        if (run->stream && fwrite(encoded.stream[i].data, 1, size, run->stream) != size)
            return -EIO;
    }
    if (run->stream && fflush(run->stream))
        return -EIO;
    for (i = 0; i < frame->ndamage; i++)
        pixels += (uint64_t)frame->damage[i].w * frame->damage[i].h;
    printf("%" PRIu64 ",%s,%s,%u,%u,%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRIu64
           ",%" PRIu64 ",%zu,%d,%u,%d,%" PRIu64 ",%" PRIu64 ",%u,%u,%" PRId64 "\n",
           frame->seq, run->active->ops->name,
           frame->kind == RDP_FRAME_DMABUF ? "dmabuf" : "memory", frame->width, frame->height,
           age(acquired, frame->time_ns), age(time.converted_ns, frame->time_ns),
           age(time.encoded_ns, frame->time_ns), run->stream ? age(now_ns(), frame->time_ns) : -1,
           time.downloaded, time.copied, bytes, encoded.keyframe, frame->flags, frame->ndamage,
           pixels, time.converted, time.upload, time.surface, age(frame->time_ns, requested));
    /* A test reads the rows while the run goes on. */
    if (fflush(stdout))
        return -EIO;
    run->written += bytes;
    return 0;
}

/** Run at most fps requests per second and report skipped presentation slots. */
static int measure(struct run *run, unsigned count)
{
    uint64_t interval = 1000000000u / run->cfg.fps;
    uint64_t start = now_ns(), next = start;
    struct rusage usage;
    unsigned i;

    puts("frame,encoder,source,width,height,capture_us,convert_us,encode_us,sink_us,download_bytes,"
         "upload_bytes,bitstream_bytes,idr,frame_flags,damage_rects,damage_pixels,converted_pixels,"
         "upload_mode,va_surface,request_to_ready_us");
    fflush(stdout);
    for (i = 0; i < count; i++) {
        struct timespec wake = {next / 1000000000u, next % 1000000000u};
        struct rdp_frame frame;
        uint64_t now, requested;
        int rc;

        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &wake, NULL);
        requested = now_ns();
        rc = next_frame(run, &frame);
        if (rc)
            return rc;
        now = now_ns();
        rc = record(run, &frame, requested, now);
        run->capture->ops->release(run->capture, &frame, rc == 0);
        if (rc < 0)
            return rc;
        next += interval;
        now = now_ns();
        if (now > next) {
            uint64_t missed = (now - next) / interval + 1;

            run->late += missed;
            next += missed * interval;
        }
    }
    if (getrusage(RUSAGE_SELF, &usage) == 0)
        fprintf(stderr, "rdp-encodebench: result: %u frames, %" PRIu64 " us elapsed, "
                        "%ld.%06ld user s, %ld.%06ld system s, %" PRIu64 " bytes, "
                        "%" PRIu64 " missed slots, %d fallbacks, %d failed pictures\n",
                count, (now_ns() - start) / 1000, (long)usage.ru_utime.tv_sec,
                (long)usage.ru_utime.tv_usec, (long)usage.ru_stime.tv_sec,
                (long)usage.ru_stime.tv_usec, run->written, run->late, run->fallback,
                run->failed);
    return 0;
}

/** Parse one positive argument in a bounded range. */
static unsigned number(const char *arg, unsigned limit)
{
    char *end;
    unsigned long n = strtoul(arg, &end, 10);

    return *end || !n || n > limit ? 0 : (unsigned)n;
}

/** Measure the named capture and encoder, optionally at a bit rate. */
int main(int argc, char **argv)
{
    const struct rdp_capture_ops *capture;
    struct run run = {0};
    unsigned count;
    int rc, next = 7;

    if (argc < 7)
        goto usage;
    capture = rdp_capture_find(argv[1]);
    if (strcmp(argv[3], "auto") != 0)
        run.encoder = rdp_encoder_find(argv[3]);
    if (strcmp(argv[4], "420") == 0)
        run.cfg.codec = RDP_CODEC_AVC420;
    else if (strcmp(argv[4], "444") == 0)
        run.cfg.codec = RDP_CODEC_AVC444;
    else if (strcmp(argv[4], "444v2") == 0)
        run.cfg.codec = RDP_CODEC_AVC444V2;
    run.cfg.fps = number(argv[5], 240);
    run.cfg.qp = 22;
    count = number(argv[6], 100000);
    if (argc > next && strcmp(argv[next], "-b") == 0) {
        if (argc <= ++next)
            goto usage;
        run.cfg.bitrate = number(argv[next++], INT_MAX);
        if (run.cfg.bitrate < 1000)
            goto usage;
    }
    if (!capture || (!run.encoder && strcmp(argv[3], "auto")) || !run.cfg.codec || !run.cfg.fps ||
        !count || argc > next + 1)
        goto usage;
    rc = capture->open(argv[2], &run.capture);
    if (!rc && argc > next) {
        run.stream = fopen(argv[next], "wb");
        if (!run.stream)
            rc = -errno;
    }
    if (!rc)
        rc = measure(&run, count);
    if (run.active)
        run.active->ops->close(run.active);
    if (run.capture)
        capture->close(run.capture);
    if (run.stream && fclose(run.stream) && !rc)
        rc = -errno;
    if (rc)
        fprintf(stderr, "rdp-encodebench: %s\n", strerror(-rc));
    return rc != 0;

usage:
    fputs("usage: rdp-encodebench source arg encoder 420|444|444v2 fps frames"
          " [-b bits-per-second] [out.h264]\n", stderr);
    return 2;
}
