/* services: the kernel's services with timers of their own, one stage at a time:
 * an idle machine, sound, two displays' vblanks, timers with their signal
 * waiting or ignored, and a reader of the kernel's log. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#define SNDCTL_DSP_SYNC 0x5001
#define SNDCTL_DSP_SPEED 0xC0045002
#define SNDCTL_DSP_SETFMT 0xC0045005
#define SNDCTL_DSP_CHANNELS 0xC0045006
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static char names[64][24]; static unsigned long long a[64], b[64], cy[64], cz[64];
static int rows(unsigned long long *v, unsigned long long *c) { char l[256]; int n = 0; FILE *f = fopen("/sys/kernel/debug/bkl/tick", "r");
    while (f && n < 64 && fgets(l, sizeof l, f)) if (sscanf(l, "%23s %llu %llu", names[n], &v[n], &c[n]) == 3) n++;
    if (f) fclose(f); return n; }
static void begin(void) { rows(a, cy); }
static void end(const char *what) { int i, n = rows(b, cz); printf("services: %s: rows:", what);
    for (i = 0; i < n; i++) if (b[i] != a[i]) printf(" %s %llu/%lluk", names[i], b[i] - a[i], (cz[i] - cy[i]) / 1000);
    printf("\n"); }
static void pin(int cpu) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(cpu, &s); sched_setaffinity(0, sizeof s, &s); }
static void sound(void) {
    static short buf[48000 * 2 * 2]; int fd = open("/dev/dsp", O_WRONLY), v, i; double t0, t1; long done = 0;
    if (fd < 0) { perror("services: /dev/dsp"); return; }
    v = 16; ioctl(fd, SNDCTL_DSP_SETFMT, &v); v = 2; ioctl(fd, SNDCTL_DSP_CHANNELS, &v); v = 48000; ioctl(fd, SNDCTL_DSP_SPEED, &v);
    for (i = 0; i < 48000 * 2; i++) buf[2 * i] = buf[2 * i + 1] = (short)((i % 100) * 300 - 15000);
    begin(); t0 = now();
    while (done < (long)sizeof buf) { long n = write(fd, (char *)buf + done, sizeof buf - done); if (n <= 0) { perror("services: write"); break; } done += n; }
    t1 = now(); v = ioctl(fd, SNDCTL_DSP_SYNC, 0);
    printf("services: sound: %ld bytes, 2 s of 48 kHz, written in %.0f ms, played in %.0f ms, sync %d\n", done, t1 - t0, now() - t0, v);
    end("sound"); close(fd);
}
static void vblanks(int card) {
    char path[32]; int fd, i; uint32_t ids[8][8]; struct drm_mode_card_res r; struct drm_mode_get_connector c; struct drm_mode_modeinfo modes[64];
    struct drm_mode_create_dumb d; struct drm_mode_fb_cmd fb; struct drm_mode_crtc cr; union drm_wait_vblank w; double t0, last, min = 1e9, max = 0; uint32_t s0; struct drm_version ver; char drv[32];
    snprintf(path, sizeof path, "/dev/dri/card%d", card); fd = open(path, O_RDWR); if (fd < 0) return;
    memset(&ver, 0, sizeof ver); memset(drv, 0, sizeof drv); ver.name = drv; ver.name_len = 31; ioctl(fd, DRM_IOCTL_VERSION, &ver);
    ioctl(fd, DRM_IOCTL_SET_MASTER, 0);
    memset(&r, 0, sizeof r); r.fb_id_ptr = (uintptr_t)ids[0]; r.crtc_id_ptr = (uintptr_t)ids[1]; r.connector_id_ptr = (uintptr_t)ids[2]; r.encoder_id_ptr = (uintptr_t)ids[3];
    r.count_fbs = r.count_crtcs = r.count_connectors = r.count_encoders = 8;
    if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &r) || !r.count_crtcs) { printf("services: %s %s: no display\n", path, drv); close(fd); return; }
    memset(&c, 0, sizeof c); c.connector_id = ids[2][0]; c.modes_ptr = (uintptr_t)modes; c.count_modes = 64; c.encoders_ptr = (uintptr_t)ids[4]; c.count_encoders = 8;
    { static uint32_t p[64]; static uint64_t pv[64]; c.props_ptr = (uintptr_t)p; c.prop_values_ptr = (uintptr_t)pv; c.count_props = 64; }
    if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) || !c.count_modes) { printf("services: %s: no mode (%s)\n", drv, strerror(errno)); close(fd); return; }
    memset(&d, 0, sizeof d); d.width = modes[0].hdisplay; d.height = modes[0].vdisplay; d.bpp = 32; if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &d)) perror("services: dumb");
    memset(&fb, 0, sizeof fb); fb.width = d.width; fb.height = d.height; fb.pitch = d.pitch; fb.bpp = 32; fb.depth = 24; fb.handle = d.handle; if (ioctl(fd, DRM_IOCTL_MODE_ADDFB, &fb)) perror("services: addfb");
    memset(&cr, 0, sizeof cr); cr.crtc_id = ids[1][0]; cr.fb_id = fb.fb_id; cr.set_connectors_ptr = (uintptr_t)&ids[2][0]; cr.count_connectors = 1; cr.mode = modes[0]; cr.mode_valid = 1;
    if (ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &cr)) { printf("services: %s: setcrtc: %s\n", drv, strerror(errno)); }
    memset(&w, 0, sizeof w); w.request.type = _DRM_VBLANK_RELATIVE; w.request.sequence = 1; if (ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &w)) { printf("services: %s: wait: %s\n", drv, strerror(errno)); close(fd); return; }
    begin(); t0 = last = now(); s0 = w.reply.sequence;
    for (i = 0; i < 120; i++) { double t; memset(&w, 0, sizeof w); w.request.type = _DRM_VBLANK_RELATIVE; w.request.sequence = 1; if (ioctl(fd, DRM_IOCTL_WAIT_VBLANK, &w)) { perror("services: wait"); break; } t = now(); if (t - last < min) min = t - last; if (t - last > max) max = t - last; last = t; }
    printf("services: %s %ux%u@%u: 120 waits of a vblank: %u counted, mean %.3f ms, least %.3f, most %.3f\n", drv, d.width, d.height, modes[0].vrefresh, w.reply.sequence - s0, (last - t0) / 120, min, max);
    end(drv); close(fd);
}
static volatile int hits; static void hit(int s) { (void)s; hits++; }
static void ptimers(void) {
    timer_t t; struct sigevent e; struct itimerspec it; sigset_t set; siginfo_t si; double t0, worst = 0; int i;
    memset(&e, 0, sizeof e); e.sigev_notify = SIGEV_SIGNAL; e.sigev_signo = SIGRTMIN; sigemptyset(&set); sigaddset(&set, SIGRTMIN); sigprocmask(SIG_BLOCK, &set, 0);
    timer_create(CLOCK_MONOTONIC, &e, &t); memset(&it, 0, sizeof it); it.it_value.tv_nsec = it.it_interval.tv_nsec = 1000000;
    begin(); t0 = now(); timer_settime(t, 0, &it, 0); usleep(2000000); sigwaitinfo(&set, &si);
    printf("services: timer of 1 ms, its signal blocked: overrun %d after %.1f ms\n", si.si_overrun, now() - t0); end("blocked"); timer_delete(t);
    e.sigev_signo = SIGUSR1; signal(SIGUSR1, SIG_IGN); timer_create(CLOCK_MONOTONIC, &e, &t); begin(); timer_settime(t, 0, &it, 0); usleep(1000000); end("ignored"); 
    signal(SIGUSR1, hit); hits = 0; t0 = now(); while (now() - t0 < 200) pause(); printf("services: then taken again: %d in 200 ms\n", hits); timer_delete(t);
    e.sigev_signo = SIGRTMIN; timer_create(CLOCK_MONOTONIC, &e, &t); it.it_value.tv_nsec = it.it_interval.tv_nsec = 37000000; t0 = now(); timer_settime(t, 0, &it, 0);
    for (i = 1; i <= 50; i++) { double late; sigwaitinfo(&set, &si); late = now() - t0 - i * 37.0; if (late > worst) worst = late; }
    printf("services: 50 of 37 ms: the latest %.3f ms late\n", worst); timer_delete(t);
}
static int kfd; static double wrote; static void *logger(void *x) { int fd = open("/dev/kmsg", O_WRONLY); (void)x; pin(1); usleep(300000); wrote = now(); write(fd, "services: a line\n", 11); close(fd); return 0; }
static void kmsg(void) {
    char l[1024]; pthread_t t; struct pollfd p; int i; double sum = 0, most = 0; kfd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK); pin(0);
    for (i = 0; i < 10; i++) { double d; while (read(kfd, l, sizeof l) > 0) ; pthread_create(&t, 0, logger, 0); p.fd = kfd; p.events = POLLIN; poll(&p, 1, 3000); d = now() - wrote; pthread_join(t, 0); sum += d; if (d > most) most = d; }
    printf("services: a log line reaches its reader on another processor after %.3f ms, at most %.3f\n", sum / 10, most);
}
int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0); usleep(2500000); begin(); usleep(5000000); end("idle 5 s");
    sound(); vblanks(0); vblanks(1); ptimers(); kmsg(); begin(); usleep(3000000); end("idle 3 s at the end"); return 0; }
