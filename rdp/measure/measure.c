/*
 * measure.c: rdp-measure, which works a remote desktop as a user does and
 * times what the user sees: the delay from an input to its first correct
 * picture, the frames of a motion, its freezes, and the return of sharp text.
 */

#include "work.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/** A workload by its name on the command line. */
struct workload {
    const char *name;
    work_fn *run;
    size_t count; /* observations when -n does not say */
    int rate;     /* inputs a second when -e does not say */
};

static const struct workload workloads[] = {
    {"point", work_point, 200, 0}, {"type", work_type, 200, 0},  {"scroll", work_scroll, 40, 30},
    {"drag", work_drag, 40, 60},   {"video", work_video, 0, 0},
};

/** What the command line asks for. */
struct request {
    const char *work;
    const char *directory; /* where the values and the last picture go */
    const char *reference; /* look: the picture to compare with */
    struct plan plan;
    int grabbed; /* -g was given */
};

static void usage(void)
{
    fprintf(stderr,
            "usage: rdp-measure [-n COUNT] [-r X,Y,W,H] [-g X,Y] [-e RATE] [-q MS] [-t SECONDS]\n"
            "                   [-o DIR] [-c PICTURE.ppm] WORKLOAD -- FREERDP-OPTION...\n"
            "workloads: look, point, type, scroll, drag, video\n");
}

/** Print one series' count and quantiles. */
static void print_series(const char *work, const char *what, const struct series *s)
{
    if (s->count == 0)
        return;
    printf("measure: %s: %s: %zu values, median %.1f ms, p95 %.1f, p99 %.1f, most %.1f\n", work,
           what, s->count, series_quantile(s, 0.5), series_quantile(s, 0.95),
           series_quantile(s, 0.99), series_quantile(s, 1.0));
    if (s->broken)
        printf("measure: %s: %s: some values were lost for want of memory\n", work, what);
}

static void print_result(const char *work, const struct result *r)
{
    const struct motion *m = &r->motion;
    int moves = strcmp(work, "point") != 0 && strcmp(work, "type") != 0;

    if (r->asked)
        printf("measure: %s: %zu of %zu inputs answered\n", work, r->answered, r->asked);
    if (r->unsettled)
        printf("measure: %s: %zu inputs left out, their picture never at rest\n", work,
               r->unsettled);
    print_series(work, "input to first correct picture", &r->answer);
    print_series(work, "input to sharp text", &r->sharp);
    print_series(work, "window behind the pointer", &r->lag);
    if (moves) {
        printf("measure: %s: %zu distinct frames in %.1f s of motion, %.1f a second\n", work,
               m->frames, m->span / 1000.0,
               m->span > 0 ? (double)m->steps * 1000.0 / m->span : 0.0);
        print_series(work, "frame to frame", &m->interval);
        printf("measure: %s: freezes: %zu over 250 ms, %zu over a second\n", work, m->freezes,
               m->stops);
    }
    print_series(work, "end of motion to sharp text", &r->text);
    if (strcmp(work, "video") == 0)
        printf("measure: %s: %zu frames never shown, %zu pictures torn\n", work, r->skipped,
               r->torn);
    if (strcmp(work, "drag") == 0)
        printf("measure: %s: the window came to rest within %d pixels of its place\n", work,
               r->miss);
    if (r->unread)
        printf("measure: %s: the marker was unreadable in %zu pictures\n", work, r->unread);
}

/** Print what carried the pictures since `then`, `seconds` ago. */
static void print_facts(struct view *v, const struct view_facts *then, double seconds)
{
    struct view_facts now;
    int i;
    int k;

    view_facts(v, &now);
    printf("measure: client: %s, %dx%d, %s\n", now.client, now.width, now.height, now.transport);
    for (i = 0; i < now.ncodecs; i++) {
        unsigned long before = 0;

        for (k = 0; k < then->ncodecs; k++) {
            if (strcmp(then->codec[k].name, now.codec[i].name) == 0)
                before = then->codec[k].pictures;
        }
        if (now.codec[i].pictures > before)
            printf("measure: codec: %s, %lu pictures\n", now.codec[i].name,
                   now.codec[i].pictures - before);
    }
    printf("measure: traffic: %.0f kbit/s in, %.0f out, over %.1f s\n",
           (double)(now.bytes_in - then->bytes_in) * 8e-3 / seconds,
           (double)(now.bytes_out - then->bytes_out) * 8e-3 / seconds, seconds);
}

static void write_series(FILE *f, const char *name, const struct series *s)
{
    size_t i;

    for (i = 0; i < s->count; i++)
        fprintf(f, "%s %.3f\n", name, s->value[i]);
}

/** Write every value, one a line after its name, as DIR/WORKLOAD.values. */
static int write_values(const char *dir, const char *work, const struct result *r)
{
    char path[4096];
    FILE *f;

    snprintf(path, sizeof(path), "%s/%s.values", dir, work);
    f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "measure: %s: %s\n", path, strerror(errno));
        return -1;
    }
    write_series(f, "answer", &r->answer);
    write_series(f, "sharp", &r->sharp);
    write_series(f, "lag", &r->lag);
    write_series(f, "interval", &r->motion.interval);
    write_series(f, "text", &r->text);
    if (fclose(f) != 0) {
        fprintf(stderr, "measure: %s: %s\n", path, strerror(errno));
        return -1;
    }
    return 0;
}

/** Write the desktop as DIR/WORKLOAD.ppm. */
static int write_picture(struct view *v, const char *dir, const char *work)
{
    char path[4096];
    int w;
    int h;
    uint8_t *rgb = view_colour(v, &w, &h);
    FILE *f;
    int status = -1;

    snprintf(path, sizeof(path), "%s/%s.ppm", dir, work);
    f = rgb ? fopen(path, "wb") : NULL;
    if (f) {
        size_t size = (size_t)w * (size_t)h * 3;

        fprintf(f, "P6\n%d %d\n255\n", w, h);
        status = fwrite(rgb, 1, size, f) == size ? 0 : -1;
        if (fclose(f) != 0)
            status = -1;
    }
    if (status != 0)
        fprintf(stderr, "measure: %s: not written\n", path);
    free(rgb);
    return status;
}

/** Read a PPM of the desktop's size. Returns its pixels or NULL. */
static uint8_t *read_picture(const char *path, int w, int h)
{
    size_t size = (size_t)w * (size_t)h * 3;
    uint8_t *rgb = malloc(size);
    FILE *f = fopen(path, "rb");
    int pw = 0;
    int ph = 0;
    int ok = rgb && f && fscanf(f, "P6 %d %d 255", &pw, &ph) == 2 && pw == w && ph == h &&
             isspace(fgetc(f)) && fread(rgb, 1, size, f) == size;

    if (f)
        fclose(f);
    if (!ok) {
        fprintf(stderr, "measure: %s: not a binary PPM of %dx%d with no comment\n", path, w, h);
        free(rgb);
        return NULL;
    }
    return rgb;
}

/** One pixel's brightness, as view.c reckons it. */
static uint8_t brightness(const uint8_t *rgb)
{
    return (uint8_t)((77 * rgb[0] + 150 * rgb[1] + 29 * rgb[2]) >> 8);
}

/**
 * Compare the desktop at rest with the server's own picture of it: the
 * likeness of the text, and the colour that is furthest off, averaged over
 * blocks of 8 by 8 pixels so that the codec's noise at an edge is not it.
 */
static int compare(const uint8_t *ref, const uint8_t *now, int w, int h, struct area in)
{
    uint8_t *luma = malloc((size_t)w * (size_t)h * 2);
    struct plane a = {luma, w, h, w};
    struct plane b = {luma ? luma + (size_t)w * (size_t)h : NULL, w, h, w};
    double worst = 0.0;
    size_t i;
    int x;
    int y;
    int c;

    if (!luma)
        return -1;
    for (i = 0; i < (size_t)w * (size_t)h; i++) {
        luma[i] = brightness(ref + 3 * i);
        luma[(size_t)w * (size_t)h + i] = brightness(now + 3 * i);
    }
    for (y = in.y; y + 8 <= in.y + in.h; y += 8) {
        for (x = in.x; x + 8 <= in.x + in.w; x += 8) {
            for (c = 0; c < 3; c++) {
                int sum = 0;
                int k;

                for (k = 0; k < 64; k++) {
                    size_t at = ((size_t)(y + k / 8) * (size_t)w + (size_t)(x + k % 8)) * 3 +
                                (size_t)c;

                    sum += ref[at] - now[at];
                }
                worst = fabs(sum / 64.0) > worst ? fabs(sum / 64.0) : worst;
            }
        }
    }
    printf("measure: look: similarity to the reference %.4f, colour off by at most %.1f of 255\n",
           picture_ssim(&a, &b, in), worst);
    free(luma);
    return 0;
}

/** The look workload: the markers on the desktop, and the comparison. */
static int look(struct view *v, const struct request *q)
{
    const struct plan *p = &q->plan;
    struct area all = {0, 0, p->in.w, p->in.h};
    struct shot *shots;
    struct marker m;
    size_t count;
    int status = 0;

    if (view_watch(v, &p->in, 1) != 0)
        return -1;
    view_rest(v, p->quiet, 10 * INT64_C(1000000000));
    shots = view_take(v, &count);
    if (!shots)
        return -1;
    if (marker_find(&shots[count - 1].part[0], all, 0, &m) == 0)
        printf("measure: look: marker %d at %d,%d, cells of %d pixels\n", m.value, p->in.x + m.x,
               p->in.y + m.y, m.cell);
    else
        printf("measure: look: no marker\n");
    shots_free(shots, count);
    if (q->reference) {
        int w;
        int h;
        uint8_t *now = view_colour(v, &w, &h);
        uint8_t *ref = now ? read_picture(q->reference, w, h) : NULL;

        status = ref ? compare(ref, now, w, h, p->in) : -1;
        free(ref);
        free(now);
    }
    return status;
}

/** Read `count` integers separated by commas. Returns 0 or -1. */
static int read_numbers(const char *text, int *out, int count)
{
    int i;

    for (i = 0; i < count; i++) {
        char *end;
        long v = strtol(text, &end, 10);

        if (end == text || v < 0 || v > 65535 || *end != (i + 1 < count ? ',' : '\0'))
            return -1;
        out[i] = (int)v;
        text = end + 1;
    }
    return 0;
}

/** Read the options before the `--`. Returns 0 or -1. */
static int read_options(int argc, char **argv, struct request *q)
{
    int n[4];
    int opt;

    while ((opt = getopt(argc, argv, "+n:r:g:e:q:t:o:c:")) != -1) {
        int wanted = opt == 'r' ? 4 : opt == 'g' ? 2 : 1;

        if (opt == '?')
            return -1;
        if (opt == 'o') {
            q->directory = optarg;
            continue;
        }
        if (opt == 'c') {
            q->reference = optarg;
            continue;
        }
        if (read_numbers(optarg, n, wanted) != 0 || (wanted == 1 && n[0] == 0)) {
            fprintf(stderr, "measure: -%c: bad value: %s\n", opt, optarg);
            return -1;
        }
        if (opt == 'n')
            q->plan.count = (size_t)n[0];
        else if (opt == 'e')
            q->plan.rate = n[0];
        else if (opt == 'q')
            q->plan.quiet = n[0] * INT64_C(1000000);
        else if (opt == 't')
            q->plan.seconds = n[0];
        else if (opt == 'g') {
            q->plan.grab_x = n[0];
            q->plan.grab_y = n[1];
            q->grabbed = 1;
        } else {
            struct area in = {n[0], n[1], n[2], n[3]};

            q->plan.in = in;
        }
    }
    return 0;
}

/** Run the workload on a view that is open. Returns 0 or -1. */
static int run(struct view *v, const struct workload *w, struct request *q)
{
    struct view_facts then;
    struct result r;
    int64_t start;
    int status;

    memset(&r, 0, sizeof(r));
    view_facts(v, &then);
    if (q->plan.in.w == 0) {
        q->plan.in.w = then.width;
        q->plan.in.h = then.height;
    }
    start = view_now();
    if (w) {
        q->plan.count = q->plan.count ? q->plan.count : w->count;
        q->plan.rate = q->plan.rate ? q->plan.rate : w->rate;
        status = w->run(v, &q->plan, &r);
        print_result(w->name, &r);
    } else {
        status = look(v, q);
    }
    print_facts(v, &then, (double)(view_now() - start) / 1e9);
    if (q->directory) {
        if (w && write_values(q->directory, w->name, &r) != 0)
            status = -1;
        if (write_picture(v, q->directory, q->work) != 0)
            status = -1;
    }
    result_free(&r);
    return status;
}

int main(int argc, char **argv)
{
    struct request q;
    const struct workload *w = NULL;
    struct view *v;
    int status;
    size_t i;

    memset(&q, 0, sizeof(q));
    q.plan.quiet = 500 * INT64_C(1000000);
    q.plan.seconds = 30;
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (read_options(argc, argv, &q) != 0 || optind + 2 > argc ||
        strcmp(argv[optind + 1], "--") != 0) {
        usage();
        return 2;
    }
    q.work = argv[optind];
    for (i = 0; i < sizeof(workloads) / sizeof(workloads[0]); i++) {
        if (strcmp(workloads[i].name, q.work) == 0)
            w = &workloads[i];
    }
    if (!w && strcmp(q.work, "look") != 0) {
        usage();
        return 2;
    }
    if (strcmp(q.work, "drag") == 0 && !q.grabbed) {
        fprintf(stderr, "measure: drag: -g X,Y must name a point on the window's title bar\n");
        return 2;
    }
    /* FreeRDP reads its options after a program name, here the `--`. */
    v = view_open(argc - optind - 1, argv + optind + 1);
    if (!v)
        return 1;
    status = run(v, w, &q);
    view_close(v);
    return status == 0 ? 0 : 1;
}
