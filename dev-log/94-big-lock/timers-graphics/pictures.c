/* pictures.c: how evenly pictures reach a display when each waits for its
 * drawing: alone, beside late works of the drivers while another thread holds
 * the big lock 60 ms at a time (a test kernel's sched_yield of the thread named
 * holdbkl), and beside threads that compute. The display is vkms at 60 Hz
 * (rach2.vkms), the drawing a fence of vgem that a thread signals 3 ms after
 * the picture was handed over, and the late works are vgem's fences that nobody
 * signals, whose time is up after 10 s. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/vgem_drm.h>

#define LATE 900
static int vkms = -1, vgem = -1;
static uint32_t crtc, conn, plane, p_fb, p_crtc, fb[2], bo[2];
static volatile int stop;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static void nap(double ms) { struct timespec t; t.tv_sec = (time_t)(ms / 1e3); t.tv_nsec = (long)((ms - t.tv_sec * 1e3) * 1e6); nanosleep(&t, NULL); }
static void die(const char *what) { printf("pictures: %s: %s\n", what, strerror(errno)); exit(1); }
static int cmp(const void *a, const void *b) { double x = *(double *)a, y = *(double *)b; return x < y ? -1 : x > y; }

static uint32_t prop(uint32_t obj, uint32_t type, const char *name, uint64_t *value)
{
    uint32_t ids[64]; uint64_t vals[64]; unsigned i; struct drm_mode_obj_get_properties g; struct drm_mode_get_property p;
    memset(&g, 0, sizeof g); g.obj_id = obj; g.obj_type = type; g.props_ptr = (uintptr_t)ids; g.prop_values_ptr = (uintptr_t)vals; g.count_props = 64;
    if (ioctl(vkms, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &g)) die("properties");
    for (i = 0; i < g.count_props; i++) {
        memset(&p, 0, sizeof p); p.prop_id = ids[i];
        if (!ioctl(vkms, DRM_IOCTL_MODE_GETPROPERTY, &p) && !strcmp(p.name, name)) { if (value) *value = vals[i]; return ids[i]; }
    }
    return 0;
}
static uint32_t vgem_bo(uint32_t w, uint32_t h, uint32_t *pitch)
{
    struct drm_mode_create_dumb d; memset(&d, 0, sizeof d); d.width = w; d.height = h; d.bpp = 32;
    if (ioctl(vgem, DRM_IOCTL_MODE_CREATE_DUMB, &d)) die("dumb"); if (pitch) *pitch = d.pitch; return d.handle;
}
static uint32_t attach(uint32_t handle)
{
    struct drm_vgem_fence_attach a; memset(&a, 0, sizeof a); a.handle = handle; a.flags = VGEM_FENCE_WRITE;
    if (ioctl(vgem, DRM_IOCTL_VGEM_FENCE_ATTACH, &a)) die("attach"); return a.out_fence;
}
static void done(uint32_t fence) { struct drm_vgem_fence_signal s; memset(&s, 0, sizeof s); s.fence = fence; if (ioctl(vgem, DRM_IOCTL_VGEM_FENCE_SIGNAL, &s) && errno != ETIMEDOUT) die("signal"); }

static void setup(void)
{
    char path[32], name[32]; int i, fd; struct drm_version v; uint32_t ids[4][16], pitch, planes[16]; struct drm_mode_card_res r; struct drm_mode_get_connector c;
    static struct drm_mode_modeinfo modes[64]; static uint32_t cp[64], ce[8]; static uint64_t cv[64]; struct drm_mode_get_plane_res pr; struct drm_mode_crtc cr; struct drm_set_client_cap cap;
    for (i = 0; i < 8; i++) {
        snprintf(path, sizeof path, "/dev/dri/card%d", i); fd = open(path, O_RDWR); if (fd < 0) continue;
        memset(&v, 0, sizeof v); memset(name, 0, sizeof name); v.name = name; v.name_len = 31; ioctl(fd, DRM_IOCTL_VERSION, &v);
        if (!strcmp(name, "vkms")) vkms = fd; else if (!strcmp(name, "vgem")) vgem = fd; else close(fd);
    }
    if (vkms < 0 || vgem < 0) { printf("pictures: no vkms or vgem\n"); exit(1); }
    ioctl(vkms, DRM_IOCTL_SET_MASTER, 0);
    cap.capability = DRM_CLIENT_CAP_UNIVERSAL_PLANES; cap.value = 1; if (ioctl(vkms, DRM_IOCTL_SET_CLIENT_CAP, &cap)) die("planes");
    cap.capability = DRM_CLIENT_CAP_ATOMIC; if (ioctl(vkms, DRM_IOCTL_SET_CLIENT_CAP, &cap)) die("atomic");
    memset(&r, 0, sizeof r); r.fb_id_ptr = (uintptr_t)ids[0]; r.crtc_id_ptr = (uintptr_t)ids[1]; r.connector_id_ptr = (uintptr_t)ids[2]; r.encoder_id_ptr = (uintptr_t)ids[3]; r.count_fbs = r.count_crtcs = r.count_connectors = r.count_encoders = 16;
    if (ioctl(vkms, DRM_IOCTL_MODE_GETRESOURCES, &r)) die("resources"); crtc = ids[1][0]; conn = ids[2][0];
    memset(&c, 0, sizeof c); c.connector_id = conn; if (ioctl(vkms, DRM_IOCTL_MODE_GETCONNECTOR, &c)) die("connector");
    c.modes_ptr = (uintptr_t)modes; c.count_modes = 64; c.encoders_ptr = (uintptr_t)ce; c.count_encoders = 8; c.props_ptr = (uintptr_t)cp; c.prop_values_ptr = (uintptr_t)cv; c.count_props = 64;
    if (ioctl(vkms, DRM_IOCTL_MODE_GETCONNECTOR, &c) || !c.count_modes) die("modes");
    for (i = 0; i < 2; i++) {
        struct drm_prime_handle h; struct drm_mode_fb_cmd2 f; int p;
        bo[i] = vgem_bo(modes[0].hdisplay, modes[0].vdisplay, &pitch);
        memset(&h, 0, sizeof h); h.handle = bo[i]; h.flags = DRM_CLOEXEC | DRM_RDWR; if (ioctl(vgem, DRM_IOCTL_PRIME_HANDLE_TO_FD, &h)) die("export"); p = h.fd;
        memset(&h, 0, sizeof h); h.fd = p; if (ioctl(vkms, DRM_IOCTL_PRIME_FD_TO_HANDLE, &h)) die("import");
        memset(&f, 0, sizeof f); f.width = modes[0].hdisplay; f.height = modes[0].vdisplay; f.pixel_format = 0x34325258; f.handles[0] = h.handle; f.pitches[0] = pitch;
        if (ioctl(vkms, DRM_IOCTL_MODE_ADDFB2, &f)) die("addfb2"); fb[i] = f.fb_id;
    }
    memset(&cr, 0, sizeof cr); cr.crtc_id = crtc; cr.fb_id = fb[0]; cr.set_connectors_ptr = (uintptr_t)&conn; cr.count_connectors = 1; cr.mode = modes[0]; cr.mode_valid = 1;
    if (ioctl(vkms, DRM_IOCTL_MODE_SETCRTC, &cr)) die("setcrtc");
    memset(&pr, 0, sizeof pr); pr.plane_id_ptr = (uintptr_t)planes; pr.count_planes = 16; if (ioctl(vkms, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr)) die("planes");
    for (i = 0; i < (int)pr.count_planes; i++) { uint64_t type = 9; prop(planes[i], DRM_MODE_OBJECT_PLANE, "type", &type); if (type == 1) plane = planes[i]; }
    p_fb = prop(plane, DRM_MODE_OBJECT_PLANE, "FB_ID", NULL); p_crtc = prop(plane, DRM_MODE_OBJECT_PLANE, "CRTC_ID", NULL);
    if (!plane || !p_fb || !p_crtc) die("no plane");
}

/* The longest and the sum of each step of a picture, in ms. */
static const char *const steps[] = {"attach", "commit", "wait for the event", "signal"};
static double most[4], all[4];
static void step(int i, double t) { t = now() - t; all[i] += t; if (t > most[i]) most[i] = t; }
static sem_t drawn; static volatile uint32_t drawing;
static void *draw(void *a) { (void)a; for (;;) { sem_wait(&drawn); if (stop == 2) return NULL; { double t = now() + 3; while (now() < t) ; t = now(); done(drawing); step(3, t); } } }

/* `n` pictures: when each was shown, by its event; the gaps between them. */
static void show(const char *what, int n)
{
    static double gap[1000]; double b, last = 0, sum = 0; int i, k = 0, late = 0; uint32_t seq0 = 0, seq = 0;
    for (i = 0; i <= n; i++) {
        struct drm_mode_atomic at; uint32_t objs[1], cnt[1], props[1]; uint64_t vals[1]; char buf[256]; struct drm_event_vblank *e = (struct drm_event_vblank *)buf; double t;
        b = now(); drawing = attach(bo[i & 1]); step(0, b);
        objs[0] = plane; cnt[0] = 1; props[0] = p_fb; vals[0] = fb[i & 1];
        memset(&at, 0, sizeof at); at.flags = DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT; at.count_objs = 1; at.objs_ptr = (uintptr_t)objs; at.count_props_ptr = (uintptr_t)cnt; at.props_ptr = (uintptr_t)props; at.prop_values_ptr = (uintptr_t)vals;
        b = now(); if (ioctl(vkms, DRM_IOCTL_MODE_ATOMIC, &at)) die("atomic commit"); step(1, b);
        sem_post(&drawn);
        b = now(); if (read(vkms, buf, sizeof buf) < (int)sizeof *e) die("event"); step(2, b);
        t = e->tv_sec * 1e3 + e->tv_usec / 1e3; seq = e->sequence;
        if (i) { gap[k++] = t - last; sum += t - last; late += t - last > 25; } else seq0 = seq;
        last = t;
    }
    qsort(gap, k, sizeof *gap, cmp);
    printf("ROW %-34s %d pictures in %u frames: gap ms mean %.1f median %.1f 9of10 %.1f 99of100 %.1f longest %.1f; %d later than their frame\n", what, k, seq - seq0, sum / k, gap[k / 2], gap[k * 9 / 10], gap[k * 99 / 100], gap[k - 1], late);
    printf("    ms a picture, mean and longest:"); for (i = 0; i < 4; i++) { printf(" %s %.2f %.1f;", steps[i], all[i] / (k + 1), most[i]); all[i] = most[i] = 0; } printf("\n");
}
/* The entries that took the big lock since `zero`. */
static void zero(void) { int f = open("/sys/kernel/debug/bkl/calls", O_WRONLY); write(f, "0", 1); close(f); }
static void takes(void)
{
    char l[200]; FILE *f = fopen("/sys/kernel/debug/bkl/calls", "r"); char k[20], n[20]; long long num, calls, wall, holds, held, wait;
    while (f && fgets(l, sizeof l, f)) if (sscanf(l, "%19s %19s %lld %lld %lld %lld %lld", k, n, &calls, &wall, &holds, &held, &wait) == 7 && holds && wait > 100) printf("    took the big lock: %s", l);
    (void)num; if (f) fclose(f);
}
static void on(int c) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(c, &s); sched_setaffinity(0, sizeof s, &s); }
static void *hold(void *a) { (void)a; on(0); prctl(PR_SET_NAME, "holdbkl"); while (!stop) { sched_yield(); nap(0.3); } return NULL; }
static void *spin(void *a) { (void)a; while (!stop) ; return NULL; }

#ifdef RACE
/* The race of a blocking commit that finishes a queued one while the queued
 * one's work waits for the commit lock, 300 times, every fifth with a mode set
 * queued in place of a picture. */
static uint32_t c_active;
static void commit(uint32_t flags, int picture, int active)
{
    struct drm_mode_atomic at; uint32_t objs[2], cnt[2], props[2]; uint64_t vals[2]; int n = 0, r;
    memset(&at, 0, sizeof at); at.flags = flags;
    objs[n] = plane; cnt[n] = 1; props[n] = p_fb; vals[n] = fb[picture]; n++;
    if (active >= 0) { objs[n] = crtc; cnt[n] = 1; props[n] = c_active; vals[n] = active; n++; at.flags |= DRM_MODE_ATOMIC_ALLOW_MODESET; }
    at.count_objs = n; at.objs_ptr = (uintptr_t)objs; at.count_props_ptr = (uintptr_t)cnt; at.props_ptr = (uintptr_t)props; at.prop_values_ptr = (uintptr_t)vals;
    while ((r = ioctl(vkms, DRM_IOCTL_MODE_ATOMIC, &at)) && (errno == EBUSY || errno == EINTR)) sched_yield();
    if (r) die(active < 0 ? "commit" : "mode set");
}
static unsigned wait_us;
static void *sign(void *a) { (void)a; for (;;) { sem_wait(&drawn); if (stop) return NULL; { double t = now() + wait_us / 1e3; while (now() < t) ; done(drawing); } } }
static long free_kib(void) { char l[128]; long v = 0; FILE *f = fopen("/proc/meminfo", "r"); while (f && fgets(l, sizeof l, f)) if (sscanf(l, "MemFree: %ld", &v) == 1) break; if (f) fclose(f); return v; }
int main(void)
{
    pthread_t d; int i, pass; long mem[3]; double t, most = 0;
    setvbuf(stdout, NULL, _IOLBF, 0); sem_init(&drawn, 0, 0); setup(); c_active = prop(crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE", NULL); pthread_create(&d, NULL, sign, NULL);
    for (pass = 0; pass < 3; pass++) {
        for (i = 0; i < 100; i++) {
            int mode = i % 5 == 4;
            drawing = attach(bo[0]); wait_us = (unsigned)(i * 37) % 1500;
            commit(DRM_MODE_ATOMIC_NONBLOCK, 0, mode ? 0 : -1);
            sem_post(&drawn);
            t = now(); commit(0, 1, mode ? 1 : -1); t = now() - t; if (t > most) most = t;
        }
        mem[pass] = free_kib();
    }
    stop = 1; sem_post(&drawn); pthread_join(d, NULL);
    printf("ROW race: 300 rounds, longest blocking commit %.1f ms, free KiB after each hundred %ld %ld %ld\n", most, mem[0], mem[1], mem[2]);
    printf("pictures: OK\n"); return 0;
}
#else
int main(void)
{
    static uint32_t late[LATE]; pthread_t d, t[12]; int i; double t0;
    setvbuf(stdout, NULL, _IOLBF, 0); sem_init(&drawn, 0, 0); setup(); pthread_create(&d, NULL, draw, NULL);
    show("alone", 120);
    for (i = 0; i < LATE; i++) late[i] = vgem_bo(16, 16, NULL);
    t0 = now(); for (i = 0; i < LATE; i++) { attach(late[i]); nap(3); }
    printf("pictures: %d late works queued in %.0f ms, due 10 s after\n", LATE, now() - t0);
    for (i = 0; i < 12; i++) pthread_create(&t[i], NULL, spin, NULL);
    show("beside 12 threads that compute", 150); stop = 1; for (i = 0; i < 12; i++) pthread_join(t[i], NULL); stop = 0;
    while (now() - t0 < 10050) nap(5);
    show("beside late works", 60);
    pthread_create(&t[0], NULL, hold, NULL); nap(20);
    zero(); show("beside late works, big lock held", 60); takes();
    stop = 1; pthread_join(t[0], NULL); stop = 2; sem_post(&drawn); pthread_join(d, NULL);
    printf("pictures: OK\n"); return 0;
}
#endif
