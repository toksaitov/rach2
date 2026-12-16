/*
 * clip.c: rdp-clip, the 720p30 clip that rdp-measure's video workload
 * watches: a moving scene with each frame's number in a marker at the top
 * and again at the bottom, written to standard output as YUV4MPEG2.
 */

#include "picture.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WIDTH  1280
#define HEIGHT 720
#define FPS    30

/* The markers' cells, and the places of their corners. */
#define CELL     16
#define MARK_X   64
#define MARK_TOP 32
#define MARK_BOT (HEIGHT - 32 - CELL * MARKER_TALL)

/** The frame being drawn: full luma and the two chroma planes at half size. */
struct frame {
    uint8_t y[HEIGHT][WIDTH];
    uint8_t u[HEIGHT / 2][WIDTH / 2];
    uint8_t v[HEIGHT / 2][WIDTH / 2];
};

static uint8_t grain[256][256];

/** Fill the texture with noise that is the same on every run. */
static void grain_make(void)
{
    unsigned seed = 1;
    int x;
    int y;

    for (y = 0; y < 256; y++) {
        for (x = 0; x < 256; x++) {
            seed = seed * 1103515245u + 12345u;
            grain[y][x] = (uint8_t)((seed >> 16) % 40);
        }
    }
}

/** A scene that pans, with a textured ground and a disc that crosses it. */
static void scene_draw(struct frame *f, int n)
{
    double t = n / (double)FPS;
    int cx = (int)(WIDTH / 2 + 480 * sin(t * 1.3));
    int cy = (int)(HEIGHT / 2 + 180 * sin(t * 1.9));
    int x;
    int y;

    for (y = 0; y < HEIGHT; y++) {
        for (x = 0; x < WIDTH; x++) {
            int far = (x - cx) * (x - cx) + (y - cy) * (y - cy);
            int wave = (int)(40 * sin((x + n * 4) * 0.02) * cos(y * 0.03));

            f->y[y][x] = (uint8_t)(90 + wave + grain[y & 255][(x + n * 4) & 255]);
            if (far < 90 * 90)
                f->y[y][x] = (uint8_t)(200 - far / 100);
        }
    }
    for (y = 0; y < HEIGHT / 2; y++) {
        for (x = 0; x < WIDTH / 2; x++) {
            f->u[y][x] = (uint8_t)(128 + 30 * sin((2 * x + n * 4) * 0.01));
            f->v[y][x] = (uint8_t)(128 + 30 * cos(2 * y * 0.02));
        }
    }
}

/** Draw a marker of the frame's number, with a light border of a cell. */
static void marker_draw(struct frame *f, int top, int n)
{
    uint32_t bits = marker_bits((unsigned)n);
    int x;
    int y;
    int i;

    for (y = top - CELL; y < top + CELL * (MARKER_TALL + 1); y++)
        memset(&f->y[y][MARK_X - CELL], 235, CELL * (MARKER_CELLS + 2));
    for (y = (top - CELL) / 2; y < (top + CELL * (MARKER_TALL + 1)) / 2; y++) {
        memset(&f->u[y][(MARK_X - CELL) / 2], 128, CELL * (MARKER_CELLS + 2) / 2);
        memset(&f->v[y][(MARK_X - CELL) / 2], 128, CELL * (MARKER_CELLS + 2) / 2);
    }
    for (i = 0; i < MARKER_CELLS; i++) {
        if (!(bits >> (MARKER_CELLS - 1 - i) & 1u))
            continue;
        for (y = top; y < top + CELL * MARKER_TALL; y++) {
            for (x = 0; x < CELL; x++)
                f->y[y][MARK_X + i * CELL + x] = 16;
        }
    }
}

int main(int argc, char **argv)
{
    int seconds = argc > 1 ? atoi(argv[1]) : 60;
    struct frame *f = malloc(sizeof(*f));
    int n;

    if (argc > 2 || seconds < 1 || seconds > 2000 || !f) {
        fprintf(stderr, "usage: rdp-clip [SECONDS] > CLIP.y4m\n");
        free(f);
        return 2;
    }
    grain_make();
    printf("YUV4MPEG2 W%d H%d F%d:1 Ip A1:1 C420mpeg2\n", WIDTH, HEIGHT, FPS);
    for (n = 0; n < seconds * FPS; n++) {
        scene_draw(f, n);
        marker_draw(f, MARK_TOP, n);
        marker_draw(f, MARK_BOT, n);
        if (printf("FRAME\n") < 0 || fwrite(f, 1, sizeof(*f), stdout) != sizeof(*f))
            break;
    }
    free(f);
    if (fflush(stdout) != 0 || ferror(stdout)) {
        fprintf(stderr, "rdp-clip: the clip was not written whole\n");
        return 1;
    }
    return 0;
}
