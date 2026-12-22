/*
 * tone.c: play a steady tone through a PulseAudio server with a small buffer,
 * as SDL2's games do, and print each underrun with its time.
 *
 * Usage: tone FRAMES SECONDS [LEVEL]
 *
 * The buffer is FRAMES frames, and no write is longer. The program is killed
 * by SIGALRM when the server asks for no more sound. LEVEL is the wave's peak, 12000
 * of 32767 when it is not given and 0 for silence. The left channel's wave is 48
 * frames long and the right's 49, so that the two phases together give the
 * length of a jump. A stream that ran dry goes on where it stopped.
 */
#include <pulse/pulseaudio.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static pa_mainloop *loop;
static uint64_t at;
static size_t chunk;
static double end, level = 12000;
static unsigned under, over;

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void on_write(pa_stream *s, size_t room, void *arg)
{
    static int16_t buf[2 * 65536];
    static double last;
    double t = now();
    (void)arg;
    if (last && t - last > 2.0 * chunk / 48000 && t < end)
        printf("tone: %.4f late: %.1f ms since the last write\n", t, (t - last) * 1e3);
    last = t;
    if (t >= end) {
        pa_mainloop_quit(loop, 0);
        return;
    }
    /* All that the server asks for, since it may want a buffer below FRAMES. */
    while (room >= 4) {
        size_t n = room / 4 < chunk ? room / 4 : chunk;

        for (size_t i = 0; i < n; i++, at++) {
            buf[2 * i] = (int16_t)lrint(level * sin(2 * M_PI * (double)(at % 48) / 48));
            buf[2 * i + 1] = (int16_t)lrint(level * sin(2 * M_PI * (double)(at % 49) / 49));
        }
        if (pa_stream_write(s, buf, n * 4, NULL, 0, PA_SEEK_RELATIVE) < 0)
            exit(1);
        room -= n * 4;
    }
}

static void on_under(pa_stream *s, void *arg)
{
    (void)s; (void)arg;
    under++;
    printf("tone: %.4f underrun\n", now());
}

static void on_over(pa_stream *s, void *arg)
{
    (void)s; (void)arg;
    over++;
    printf("tone: %.4f overrun\n", now());
}

static void on_attr(pa_stream *s, void *arg)
{
    const pa_buffer_attr *a = pa_stream_get_buffer_attr(s);
    printf("tone: %.4f %s: tlength %u prebuf %u minreq %u bytes\n", now(), (char *)arg,
           a->tlength, a->prebuf, a->minreq);
}

static void on_stream(pa_stream *s, void *arg)
{
    (void)arg;
    if (pa_stream_get_state(s) == PA_STREAM_READY)
        on_attr(s, "ready");
    else if (pa_stream_get_state(s) == PA_STREAM_FAILED)
        exit(1);
}

static void on_context(pa_context *c, void *arg)
{
    pa_sample_spec spec = {PA_SAMPLE_S16LE, 48000, 2};
    pa_buffer_attr attr = {(uint32_t)-1, chunk * 4, (uint32_t)-1, (uint32_t)-1, (uint32_t)-1};
    pa_stream *s;
    (void)arg;
    if (pa_context_get_state(c) == PA_CONTEXT_FAILED)
        exit(1);
    if (pa_context_get_state(c) != PA_CONTEXT_READY)
        return;
    s = pa_stream_new(c, "tone", &spec, NULL);
    pa_stream_set_state_callback(s, on_stream, NULL);
    pa_stream_set_write_callback(s, on_write, NULL);
    pa_stream_set_underflow_callback(s, on_under, NULL);
    pa_stream_set_overflow_callback(s, on_over, NULL);
    pa_stream_set_buffer_attr_callback(s, on_attr, "new buffer");
    pa_stream_connect_playback(s, NULL, &attr, PA_STREAM_ADJUST_LATENCY, NULL, NULL);
}

int main(int argc, char **argv)
{
    pa_context *c;
    int rc;
    if (argc != 3 && argc != 4)
        return 2;
    if (argc == 4)
        level = atof(argv[3]);
    setvbuf(stdout, NULL, _IOLBF, 0);
    chunk = strtoul(argv[1], NULL, 10);
    end = now() + atof(argv[2]);
    alarm((unsigned)atof(argv[2]) + 5);
    loop = pa_mainloop_new();
    c = pa_context_new(pa_mainloop_get_api(loop), "tone");
    pa_context_set_state_callback(c, on_context, NULL);
    pa_context_connect(c, NULL, 0, NULL);
    pa_mainloop_run(loop, &rc);
    printf("tone: %.4f end: %u underruns, %u overruns, %llu frames\n", now(), under, over,
           (unsigned long long)at);
    return 0;
}
