/*
 * vol.c: change the default sink's volume between two levels through one
 * PulseAudio connection that stays open.
 *
 * Usage: vol COUNT PERIOD_MS PERCENT PERCENT
 */
#include <pulse/pulseaudio.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static int done;

static void on_done(pa_context *c, int ok, void *arg)
{
    (void)c; (void)arg;
    done = ok ? 1 : -1;
}

int main(int argc, char **argv)
{
    pa_mainloop *loop = pa_mainloop_new();
    pa_context *c = pa_context_new(pa_mainloop_get_api(loop), "vol");
    struct timespec t, n;
    pa_cvolume v;
    if (argc != 5)
        return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    pa_context_connect(c, NULL, 0, NULL);
    while (pa_context_get_state(c) != PA_CONTEXT_READY)
        if (pa_mainloop_iterate(loop, 1, NULL) < 0 || !PA_CONTEXT_IS_GOOD(pa_context_get_state(c)))
            return 1;
    clock_gettime(CLOCK_MONOTONIC, &t);
    for (int i = 0; i < atoi(argv[1]); i++) {
        long ms = atol(argv[2]);
        t.tv_sec += ms / 1000;
        t.tv_nsec += ms % 1000 * 1000000;
        if (t.tv_nsec >= 1000000000) {
            t.tv_nsec -= 1000000000;
            t.tv_sec++;
        }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL);
        pa_cvolume_set(&v, 2, (pa_volume_t)(PA_VOLUME_NORM * atof(argv[3 + i % 2]) / 100));
        clock_gettime(CLOCK_MONOTONIC, &n);
        printf("change: %ld.%04ld\n", (long)n.tv_sec, n.tv_nsec / 100000);
        done = 0;
        pa_operation_unref(pa_context_set_sink_volume_by_name(c, "@DEFAULT_SINK@", &v, on_done, NULL));
        while (!done)
            if (pa_mainloop_iterate(loop, 1, NULL) < 0)
                return 1;
        if (done < 0)
            return 1;
    }
    return 0;
}
