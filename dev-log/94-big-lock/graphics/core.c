/* core.c: the races of the graphics core's own state, each for a few seconds,
 * as process 1 or as a program: the master role, magics, leases, one dma-buf
 * imported by several threads, commits beside commits and closes, buffers
 * shared by two devices to their end, and the listings of debugfs beside all.
 * The display is vkms (rach2.vkms) and the other device vgem. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <drm/vgem_drm.h>

#define T 6
static char vkms_path[32], vgem_path[32], render_path[32];
static uint32_t crtc, conn, plane, p_fb, c_active, pitch;
static struct drm_mode_modeinfo mode;

/* The time in seconds. */
static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/* Print the line of one race: whether it went wrong. */
static int say(const char *what, long tries, long bad, const char *note)
{
    printf("ROW %-10s tries %ld wrong %ld %s\n", what, tries, bad, note);
    return bad != 0;
}

/* Give up, with the reason, and end the guest. */
static void die(const char *w)
{
    printf("gfx: %s: %s\n", w, strerror(errno));
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    exit(1);
}

static pthread_barrier_t start, end;
static char cmdline[2048];
static volatile int quit;
static volatile long tries, wrong;
static long secs = 3;
static volatile int leave; /* what thread 0 read of `quit`, for all, between two barriers */

/* The id and the value of an object's property by its name, or 0. */
static uint32_t prop(int fd, uint32_t obj, uint32_t type, const char *name, uint64_t *value)
{
    uint32_t ids[64];
    uint64_t vals[64];
    unsigned i;
    struct drm_mode_obj_get_properties g;
    struct drm_mode_get_property p;
    memset(&g, 0, sizeof g);
    g.obj_id = obj;
    g.obj_type = type;
    g.props_ptr = (uintptr_t)ids;
    g.prop_values_ptr = (uintptr_t)vals;
    g.count_props = 64;
    if (ioctl(fd, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &g))
        die("properties");
    for (i = 0; i < g.count_props; i++) {
        memset(&p, 0, sizeof p);
        p.prop_id = ids[i];
        if (!ioctl(fd, DRM_IOCTL_MODE_GETPROPERTY, &p) && !strcmp(p.name, name)) {
            if (value)
                *value = vals[i];
            return ids[i];
        }
    }
    return 0;
}

/* Ask for the universal planes and the atomic calls. */
static void caps(int fd)
{
    struct drm_set_client_cap cap;
    cap.capability = DRM_CLIENT_CAP_UNIVERSAL_PLANES;
    cap.value = 1;
    if (ioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &cap))
        die("planes");
    cap.capability = DRM_CLIENT_CAP_ATOMIC;
    if (ioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &cap))
        die("atomic");
}

/* Find the display, its CRTC, connector, plane and mode, and vgem. */
static void find(void)
{
    int i, fd;
    char path[32], name[32];
    struct drm_version v;
    uint32_t ids[4][16], planes[16];
    struct drm_mode_card_res r;
    struct drm_mode_get_connector c;
    struct drm_mode_get_plane_res pr;
    static struct drm_mode_modeinfo modes[64];
    for (i = 0; i < 8; i++) {
        snprintf(path, sizeof path, "/dev/dri/card%d", i);
        fd = open(path, O_RDWR);
        if (fd < 0)
            continue;
        memset(&v, 0, sizeof v);
        memset(name, 0, sizeof name);
        v.name = name;
        v.name_len = 31;
        ioctl(fd, DRM_IOCTL_VERSION, &v);
        printf("gfx: %s is %s\n", path, name);
        if (!strcmp(name, "vkms") && !vkms_path[0])
            strcpy(vkms_path, path);
        if (!strcmp(name, "virtio_gpu") || !strcmp(name, "bochs-drm"))
            strcpy(vkms_path, path);
        if (!strcmp(name, "vgem")) {
            strcpy(vgem_path, path);
            snprintf(render_path, sizeof render_path, "/dev/dri/renderD%d", 128 + i);
        }
        close(fd);
    }
    if (!vkms_path[0])
        die("no display");
    if (!vgem_path[0])
        strcpy(vgem_path, vkms_path);
    fd = open(vkms_path, O_RDWR);
    if (fd < 0)
        die("open");
    caps(fd);
    memset(&r, 0, sizeof r);
    r.fb_id_ptr = (uintptr_t)ids[0];
    r.crtc_id_ptr = (uintptr_t)ids[1];
    r.connector_id_ptr = (uintptr_t)ids[2];
    r.encoder_id_ptr = (uintptr_t)ids[3];
    r.count_fbs = r.count_crtcs = r.count_connectors = r.count_encoders = 16;
    if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &r))
        die("resources");
    crtc = ids[1][0];
    conn = ids[2][0];
    memset(&c, 0, sizeof c);
    c.connector_id = conn;
    if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c))
        die("connector");
    c.modes_ptr = (uintptr_t)modes;
    c.count_modes = 64;
    c.count_encoders = c.count_props = 0;
    if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) || !c.count_modes)
        die("modes");
    mode = modes[0];
    memset(&pr, 0, sizeof pr);
    pr.plane_id_ptr = (uintptr_t)planes;
    pr.count_planes = 16;
    if (ioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pr))
        die("planes");
    for (i = 0; i < (int)pr.count_planes; i++) {
        uint64_t type = 9;
        prop(fd, planes[i], DRM_MODE_OBJECT_PLANE, "type", &type);
        if (type == 1)
            plane = planes[i];
    }
    p_fb = prop(fd, plane, DRM_MODE_OBJECT_PLANE, "FB_ID", NULL);
    c_active = prop(fd, crtc, DRM_MODE_OBJECT_CRTC, "ACTIVE", NULL);
    close(fd);
}

/* A dumb buffer's handle, or 0; its pitch goes to `pitch`. */
static uint32_t dumb(int fd, uint32_t w, uint32_t h)
{
    struct drm_mode_create_dumb d;
    memset(&d, 0, sizeof d);
    d.width = w;
    d.height = h;
    d.bpp = 32;
    if (ioctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &d))
        return 0;
    pitch = d.pitch;
    return d.handle;
}

/* Export a handle as a dma-buf. */
static int toFd(int fd, uint32_t h)
{
    struct drm_prime_handle a;
    memset(&a, 0, sizeof a);
    a.handle = h;
    a.flags = DRM_CLOEXEC | DRM_RDWR;
    return ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &a) ? -1 : a.fd;
}

/* Import a dma-buf: its handle, or 0. */
static uint32_t toHandle(int fd, int buf)
{
    struct drm_prime_handle a;
    memset(&a, 0, sizeof a);
    a.fd = buf;
    return ioctl(fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &a) ? 0 : a.handle;
}

/* Close a handle. */
static void closeHandle(int fd, uint32_t h)
{
    struct drm_gem_close c;
    c.handle = h;
    c.pad = 0;
    ioctl(fd, DRM_IOCTL_GEM_CLOSE, &c);
}

/* A framebuffer of the mode's size over a handle, or 0. */
static uint32_t addfb(int fd, uint32_t h)
{
    struct drm_mode_fb_cmd2 f;
    memset(&f, 0, sizeof f);
    f.width = mode.hdisplay;
    f.height = mode.vdisplay;
    f.pixel_format = 0x34325258;
    f.handles[0] = h;
    f.pitches[0] = pitch;
    return ioctl(fd, DRM_IOCTL_MODE_ADDFB2, &f) ? 0 : f.fb_id;
}

/* Threads that run `fn` for `secs` seconds. */
static void with(int n, void *(*fn)(void *))
{
    pthread_t t[16];
    int i;
    double e = now() + secs;
    quit = 0;
    tries = wrong = 0;
    for (i = 0; i < n; i++)
        pthread_create(&t[i], NULL, fn, (void *)(intptr_t)i);
    while (now() < e)
        usleep(20000);
    quit = 1;
    for (i = 0; i < n; i++)
        pthread_join(t[i], NULL);
}

/* One role: between a SET_MASTER that answered 0 and the DROP_MASTER no other file's answers 0. */
static volatile int holders;
static void *role(void *a)
{
    unsigned k = (unsigned)(intptr_t)a;
    while (!quit) {
        int fd = open(vkms_path, O_RDWR | O_CLOEXEC);
        struct drm_unique u;
        struct drm_set_version sv;
        char name[64];
        if (fd < 0) {
            __sync_fetch_and_add(&wrong, 1);
            continue;
        }
        if (ioctl(fd, DRM_IOCTL_SET_MASTER, 0) == 0) {
            if (__sync_add_and_fetch(&holders, 1) != 1)
                __sync_fetch_and_add(&wrong, 1);
            sv.drm_di_major = 1;
            sv.drm_di_minor = 4;
            sv.drm_dd_major = sv.drm_dd_minor = -1;
            ioctl(fd, DRM_IOCTL_SET_VERSION, &sv);
            if (k++ & 1)
                sched_yield();
            __sync_sub_and_fetch(&holders, 1);
            if (k & 2)
                ioctl(fd, DRM_IOCTL_DROP_MASTER, 0);
        }
        memset(&u, 0, sizeof u);
        u.unique_len = sizeof name;
        u.unique = name;
        ioctl(fd, DRM_IOCTL_GET_UNIQUE, &u);
        close(fd);
        __sync_fetch_and_add(&tries, 1);
    }
    return NULL;
}

/* Magics of one master's clients differ. */
static uint32_t magic[16];
static int nmagic;
static void *client(void *a)
{
    int i = (int)(intptr_t)a, k;
    for (;;) {
        int fd = open(vkms_path, O_RDWR | O_CLOEXEC);
        struct drm_auth m;
        m.magic = 0;
        pthread_barrier_wait(&start);
        if (ioctl(fd, DRM_IOCTL_GET_MAGIC, &m))
            m.magic = 0;
        magic[i] = m.magic;
        pthread_barrier_wait(&end);
        if (i == 0) {
            int x, y, b = 0;
            for (x = 0; x < nmagic; x++)
                for (y = 0; y < x; y++)
                    b |= magic[x] == magic[y] || !magic[x];
            tries++;
            wrong += b;
        }
        if (i == 0)
            leave = quit;
        pthread_barrier_wait(&start);
        k = leave;
        close(fd);
        if (pthread_barrier_wait(&end), k)
            return NULL;
    }
}

/* One lessee has a connector: of the threads that lease it at once, one gets it; and lessees have
 * ids of their own. */
static int lessor;
static volatile int got;
static uint32_t lid[16];
static void *lease(void *a)
{
    int i = (int)(intptr_t)a, k;
    for (;;) {
        struct drm_mode_create_lease l;
        uint32_t o[3];
        int fd = -1, none = -1;
        o[0] = conn;
        o[1] = crtc;
        o[2] = plane;
        memset(&l, 0, sizeof l);
        l.object_ids = (uintptr_t)o;
        l.object_count = 3;
        l.flags = O_CLOEXEC;
        if (i == 0)
            got = 0;
        pthread_barrier_wait(&start);
        if (ioctl(lessor, DRM_IOCTL_MODE_CREATE_LEASE, &l) == 0) {
            fd = l.fd;
            __sync_fetch_and_add(&got, 1);
        }
        memset(&l, 0, sizeof l);
        l.flags = O_CLOEXEC;
        lid[i] = 0;
        if (ioctl(lessor, DRM_IOCTL_MODE_CREATE_LEASE, &l) == 0) {
            none = l.fd;
            lid[i] = l.lessee_id;
        }
        pthread_barrier_wait(&end);
        if (i == 0) {
            int x, y, b = got != 1;
            for (x = 0; x < T; x++)
                for (y = 0; y < x; y++)
                    b |= lid[x] == lid[y] || !lid[x];
            tries++;
            wrong += b;
        }
        if (i == 0)
            leave = quit;
        pthread_barrier_wait(&start);
        k = leave;
        if (fd >= 0)
            close(fd);
        if (none >= 0)
            close(none);
        if (pthread_barrier_wait(&end), k)
            return NULL;
    }
}

/* One buffer has one handle in a file, however many threads import it at once. */
static int imp, shared;
static uint32_t hs[16];
static void *import(void *a)
{
    int i = (int)(intptr_t)a, k;
    for (;;) {
        if (i == 0) {
            int g = open(vgem_path, O_RDWR);
            uint32_t h = dumb(g, 64, 64);
            shared = toFd(g, h);
            close(g);
        }
        pthread_barrier_wait(&start);
        hs[i] = toHandle(imp, shared);
        pthread_barrier_wait(&end);
        if (i == 0) {
            int x, b = 0;
            for (x = 0; x < T; x++)
                b |= hs[x] != hs[0] || !hs[x];
            tries++;
            wrong += b;
            for (x = 0; x < T; x++) {
                int y, s = 0;
                for (y = 0; y < x; y++)
                    s |= hs[y] == hs[x];
                if (!s)
                    closeHandle(imp, hs[x]);
            }
            close(shared);
        }
        if (i == 0)
            leave = quit;
        pthread_barrier_wait(&start);
        k = leave;
        if (pthread_barrier_wait(&end), k)
            return NULL;
    }
}

/* Pictures of a buffer that vgem owns, on vkms: committed by two threads, with its fences signalled
 * by a third, and each buffer ended while it shows. */
static int show;
static volatile uint32_t fbs[2];
static void *commits(void *a)
{
    int i = (int)(intptr_t)a;
    char buf[512];
    while (!quit) {
        if (i == 2) {
            int g = open(vgem_path, O_RDWR), p;
            uint32_t h = dumb(g, mode.hdisplay, mode.vdisplay), v, f, old;
            struct drm_vgem_fence_attach at;
            struct drm_vgem_fence_signal s;
            if (!h || (p = toFd(g, h)) < 0) {
                close(g);
                continue;
            }
            memset(&at, 0, sizeof at);
            at.handle = h;
            at.flags = VGEM_FENCE_WRITE;
            if (ioctl(g, DRM_IOCTL_VGEM_FENCE_ATTACH, &at))
                wrong++;
            v = toHandle(show, p);
            close(p);
            f = addfb(show, v);
            closeHandle(show, v);
            old = fbs[tries & 1];
            fbs[tries & 1] = f;
            usleep(2000);
            s.fence = at.out_fence;
            s.flags = 0;
            ioctl(g, DRM_IOCTL_VGEM_FENCE_SIGNAL, &s);
            close(g);
            if (old) {
                struct drm_mode_closefb cf;
                memset(&cf, 0, sizeof cf);
                cf.fb_id = old;
                if (ioctl(show, DRM_IOCTL_MODE_CLOSEFB, &cf))
                    wrong++;
            }
            __sync_fetch_and_add(&tries, 1);
        } else if (i == 3) {
            struct pollfd q;
            q.fd = show;
            q.events = POLLIN;
            if (poll(&q, 1, 20) > 0)
                (void)!read(show, buf, sizeof buf);
        } else {
            struct drm_mode_atomic at;
            uint32_t objs[2], cnt[2], props[2];
            uint64_t vals[2];
            int n = 1;
            uint32_t f = fbs[i & 1];
            if (!f) {
                sched_yield();
                continue;
            }
            memset(&at, 0, sizeof at);
            objs[0] = plane;
            cnt[0] = 1;
            props[0] = p_fb;
            vals[0] = f;
            at.flags = i ? DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT : 0;
            at.count_objs = n;
            at.objs_ptr = (uintptr_t)objs;
            at.count_props_ptr = (uintptr_t)cnt;
            at.props_ptr = (uintptr_t)props;
            at.prop_values_ptr = (uintptr_t)vals;
            if (ioctl(show, DRM_IOCTL_MODE_ATOMIC, &at) && errno != EBUSY && errno != ENOENT &&
                errno != EINVAL && errno != ENOMEM) {
                printf("gfx: commit: %s\n", strerror(errno));
                wrong++;
            }
        }
    }
    return NULL;
}

/* Show a buffer of its own on the display. */
static void light(void)
{
    struct drm_mode_crtc cr;
    uint32_t h = dumb(show, mode.hdisplay, mode.vdisplay), f = addfb(show, h);
    memset(&cr, 0, sizeof cr);
    cr.crtc_id = crtc;
    cr.fb_id = f;
    cr.set_connectors_ptr = (uintptr_t)&conn;
    cr.count_connectors = 1;
    cr.mode = mode;
    cr.mode_valid = 1;
    if (ioctl(show, DRM_IOCTL_MODE_SETCRTC, &cr))
        die("setcrtc");
}

/* Cards lit and closed, with the console between them. */
static void *lights(void *a)
{
    unsigned r = 7;
    (void)a;
    while (!quit) {
        int fd = open(vkms_path, O_RDWR), k, fb;
        struct drm_mode_crtc cr, g;
        uint32_t h, f;
        if (fd < 0 || ioctl(fd, DRM_IOCTL_SET_MASTER, 0)) {
            printf("gfx: light: master: %s\n", strerror(errno));
            __sync_fetch_and_add(&wrong, 1);
            break;
        }
        h = dumb(fd, mode.hdisplay, mode.vdisplay);
        f = addfb(fd, h);
        memset(&cr, 0, sizeof cr);
        cr.crtc_id = crtc;
        cr.fb_id = f;
        cr.set_connectors_ptr = (uintptr_t)&conn;
        cr.count_connectors = 1;
        cr.mode = mode;
        cr.mode_valid = 1;
        if (ioctl(fd, DRM_IOCTL_MODE_SETCRTC, &cr)) {
            printf("gfx: light: %s\n", strerror(errno));
            __sync_fetch_and_add(&wrong, 1);
        }
        for (k = 0; k < 5; k++) {
            usleep(1000);
            memset(&g, 0, sizeof g);
            g.crtc_id = crtc;
            if (ioctl(fd, DRM_IOCTL_MODE_GETCRTC, &g) || g.fb_id != f) {
                __sync_fetch_and_add(&wrong, 1);
                break;
            }
        }
        fb = open("/fb", O_RDWR);
        if (fb >= 0 || errno != EBUSY) {
            if (fb < 0)
                printf("gfx: fb: %s\n", strerror(errno));
            __sync_fetch_and_add(&wrong, 1);
        }
        if (fb >= 0)
            close(fb);
        close(fd);
        __sync_fetch_and_add(&tries, 1);
        r = r * 1103515245u + 12345u;
        usleep((strstr(cmdline, "quick") ? 20000 : 2000000) - 2000 + (r >> 16) % 40000);
    }
    return NULL;
}

static volatile int listing = 1;
static long listed;

/* Read debugfs and /sys beside every race. */
static void *list(void *a)
{
    static const char *const p[] = {
        "/sys/kernel/debug/dri/0/clients", "/sys/kernel/debug/dri/0/name",
        "/sys/kernel/debug/dri/1/clients", "/sys/kernel/debug/dri/1/gem_names",
        "/sys/class/drm/card0/uevent"};
    char b[4096];
    int i = 0;
    (void)a;
    while (listing) {
        int f = open(p[i++ % 5], O_RDONLY);
        if (f >= 0) {
            while (read(f, b, sizeof b) > 0)
                listed++;
            close(f);
        }
        usleep(300);
    }
    return NULL;
}

/* `only=` names the rows to run, all without it. */
static int want(const char *row)
{
    char *o = strstr(cmdline, "only="), *e, *f;
    size_t n = strlen(row);
    if (!o)
        return 1;
    e = o + strcspn(o, " \n");
    for (f = o + 5; f < e; f += strcspn(f, ", \n") + 1)
        if (!strncmp(f, row, n) && strchr(", \n", f[n]))
            return 1;
    return 0;
}

/* Timelines made, given fences and closed beside a read of sync/info. */
struct sw_fence {
    uint32_t value;
    char name[32];
    int32_t fence;
};
#define SW_CREATE _IOWR('W', 0, struct sw_fence)
#define SW_INC    _IOW('W', 1, uint32_t)
static void *timelines(void *a)
{
    unsigned i = (unsigned)(intptr_t)a, k;
    char b[4096];
    while (!quit) {
        if (i == 0 || i == 1) {
            int f = open("/sys/kernel/debug/sync/info", O_RDONLY);
            long n;
            if (f < 0) {
                __sync_fetch_and_add(&wrong, 1);
                return NULL;
            }
            while ((n = read(f, b, sizeof b)) > 0)
                for (k = 0; k < (unsigned)n; k++)
                    if ((unsigned char)b[k] > 126 || !b[k]) {
                        __sync_fetch_and_add(&wrong, 1);
                        break;
                    }
            close(f);
        } else {
            int t = open("/sys/kernel/debug/sync/sw_sync", O_RDWR), f[4];
            struct sw_fence c;
            uint32_t one = 1;
            struct pollfd p;
            if (t < 0) {
                __sync_fetch_and_add(&wrong, 1);
                return NULL;
            }
            for (k = 0; k < 4; k++) {
                memset(&c, 0, sizeof c);
                c.value = k + 1;
                strcpy(c.name, "race");
                c.fence = -1;
                if (ioctl(t, SW_CREATE, &c))
                    __sync_fetch_and_add(&wrong, 1);
                f[k] = c.fence;
            }
            ioctl(t, SW_INC, &one);
            p.fd = f[0];
            p.events = POLLIN;
            if (poll(&p, 1, 0) != 1)
                __sync_fetch_and_add(&wrong, 1);
            p.fd = f[1];
            if (poll(&p, 1, 0) != 0)
                __sync_fetch_and_add(&wrong, 1);
            if (k & 1)
                close(f[3]);
            close(t);
            p.fd = f[1];
            if (poll(&p, 1, 0) != 1)
                __sync_fetch_and_add(&wrong, 1);
            for (k = 0; k < 4; k++)
                close(f[k]);
        }
        __sync_fetch_and_add(&tries, 1);
    }
    return NULL;
}

/* One open of a debugfs text read by all: each read of its beginning finds the beginning. */
static int text_fd = -1;
static char text_head[24];
static void *text(void *a)
{
    char b[64];
    (void)a;
    while (!quit) {
        long n = pread(text_fd, b, 24, 0);
        if (n > 0 && memcmp(b, text_head, (size_t)n))
            __sync_fetch_and_add(&wrong, 1);
        __sync_fetch_and_add(&tries, 1);
    }
    return NULL;
}

/* Buffers in video memory keep their own pixels while others are made, shown and freed. */
static void *vram(void *a)
{
    uint32_t id = (uint32_t)(intptr_t)a + 1, n = 0;
    int fd = show;
    while (!quit) {
        uint32_t h = dumb(fd, 640, 480 + 64 * (n % 4)), w, k, size = pitch * (480 + 64 * (n % 4));
        struct drm_mode_map_dumb m;
        uint32_t *p;
        if (!h) {
            sched_yield();
            continue;
        }
        memset(&m, 0, sizeof m);
        m.handle = h;
        if (ioctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &m)) {
            __sync_fetch_and_add(&wrong, 1);
            continue;
        }
        size = 640 * 4 * 480;
        p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, m.offset);
        if (p == MAP_FAILED) {
            __sync_fetch_and_add(&wrong, 1);
            continue;
        }
        w = id << 24 | (++n & 0xffffff);
        for (k = 0; k < size / 4; k += 257)
            p[k] = w + k;
        sched_yield();
        for (k = 0; k < size / 4; k += 257)
            if (p[k] != w + k) {
                __sync_fetch_and_add(&wrong, 1);
                break;
            }
        munmap(p, size);
        closeHandle(fd, h);
        __sync_fetch_and_add(&tries, 1);
    }
    return NULL;
}

/* Copy a file to the console. */
static void copy(const char *path)
{
    char b[4096];
    int f = open(path, O_RDONLY);
    long n;
    if (f < 0)
        return;
    while ((n = read(f, b, sizeof b)) > 0)
        fwrite(b, 1, (size_t)n, stdout);
    close(f);
}

/* Run the races one after the other, then print what the lock checker reported. */
int main(int argc, char **argv)
{
    pthread_t l;
    int keep, bad = 0, init = getpid() == 1;

    (void)argv;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (init) {
        mount("dev", "/dev", "devtmpfs", 0, 0);
        mount("proc", "/proc", "proc", 0, 0);
        mount("sys", "/sys", "sysfs", 0, 0);
        mount("debug", "/sys/kernel/debug", "debugfs", 0, 0);
    }
    if (argc > 1 && atol(argv[1]))
        secs = atol(argv[1]);
    find();
    pthread_create(&l, NULL, list, NULL);
    {
        int c = open("/proc/cmdline", O_RDONLY);
        read(c, cmdline, sizeof cmdline - 1);
        close(c);
    }
    if (want("role")) {
        with(T, role);
        bad |= say("role", tries, wrong, "two masters at once");
    }
    keep = open(vkms_path, O_RDWR);
    if (ioctl(keep, DRM_IOCTL_SET_MASTER, 0))
        die("master");
    caps(keep);
    pthread_barrier_init(&start, 0, T);
    pthread_barrier_init(&end, 0, T);
    nmagic = T;
    if (want("magic")) {
        with(T, client);
        bad |= say("magic", tries, wrong, "one magic for two files");
    }
    if (want("lease")) {
        lessor = keep;
        with(T, lease);
        bad |= say("lease", tries, wrong, "a connector leased twice, or one id for two");
    }
    if (want("import")) {
        imp = open(vkms_path, O_RDWR);
        with(T, import);
        bad |= say("import", tries, wrong, "two handles for one buffer");
        close(imp);
    }
    show = keep;
    if (want("vram")) {
        with(T, vram);
        bad |= say("vram", tries, wrong, "a buffer's pixels were another's");
    }
    if (want("commits")) {
        light();
        with(4, commits);
        bad |= say("commits", tries, wrong, "a commit refused");
    }
    close(keep);
    if (want("lights")) {
        with(1, lights);
        bad |= say("lights", tries, wrong, "a mode refused or a master without the screen");
    }
    if (want("sync")) {
        with(T, timelines);
        bad |= say("sync", tries, wrong, "a timeline's text or fence");
    }
    if (want("text")) {
        text_fd = open("/sys/kernel/debug/dri/0/state", O_RDONLY);
        if (text_fd < 0 || pread(text_fd, text_head, 24, 0) < 8)
            die("text");
        with(T, text);
        bad |= say("text", tries, wrong, "another beginning");
        close(text_fd);
    }
    listing = 0;
    pthread_join(l, NULL);
    printf("ROW lists      %ld reads\n", listed);
    usleep(2500000);
    copy("/proc/lockdep_stats");
    printf("gfx: %s\n", bad ? "WRONG" : "OK");
    fflush(stdout);
    if (init) {
        sync();
        reboot(RB_POWER_OFF);
    }
    return bad;
}
