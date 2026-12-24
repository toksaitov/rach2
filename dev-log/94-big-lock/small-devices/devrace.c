/*
 * devrace.c: the init of a guest whose threads call the small devices at once
 * that run without the big lock: the radio switches, the software radios, the
 * clock's alarm, the refused frames, /fb's owners and pictures, an open of
 * /dev/dsp, the opens of several, the end of a drain, the mixer, a battery, and
 * last the end of the machine while it plays. A family whose device the guest
 * lacks says so and counts nothing. crew.h has the kernel's words `rounds=` and
 * `only=`.
 */
#define _GNU_SOURCE
#include "crew.h"
#include <net/if.h>
#include <sys/ioctl.h>

static int lacks(const char *path)
{
    if (access(path, F_OK) == 0) return 0;
    printf("site no %s\n", path);
    return 1;
}

/* Three threads set the radio's switch, two of them the one way: afterwards the interface
 * comes up when the switch says that the radio is free, and only then. */
#define SOFT "/sys/class/rfkill/rfkill0/soft"
static void f_radio(int me)
{
    int i, up, s = socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq r;
    char b[16];
    for (i = 0; i < rounds; i++) {
        meet(THREADS, 2 * i);
        if (me < 3) put(SOFT, me ? "1" : "0");
        for (up = 0; me < 3 && up < 4; up++) put(SOFT, me ? "1" : "0");
        meet(THREADS, 2 * i + 1);
        if (me != 0) continue;
        slurp(SOFT, b, sizeof(b));
        memset(&r, 0, sizeof(r));
        strcpy(r.ifr_name, "wlan0");
        r.ifr_flags = IFF_UP;
        up = ioctl(s, SIOCSIFFLAGS, &r) == 0;
        if (up == (b[0] == '1')) bad("the interface up, the switch's block", up, b[0] - '0');
        r.ifr_flags = 0;
        ioctl(s, SIOCSIFFLAGS, &r);
    }
    close(s);
}
static void r_radio(void) { if (!lacks(SOFT)) crew(f_radio); }

/* Four threads open /dev/wsim: each has a radio of its own. */
struct wsim_info { unsigned short radio, frequency; unsigned char rest[12]; };
#define WSIM_IOC_INFO 0x80107701u
static void f_medium(int me)
{
    int i, j, fd, n = rounds / 4 + 1;
    struct wsim_info w;
    for (i = 0; i < n; i++) {
        meet(THREADS, 3 * i);
        fd = open("/dev/wsim", O_RDWR | O_CLOEXEC);
        if (fd < 0) bad("an open of /dev/wsim", i, me);
        else if (ioctl(fd, WSIM_IOC_INFO, &w) != 0) bad("WSIM_IOC_INFO", i, me);
        sh->at[me] = fd < 0 ? -1 - me : w.radio;
        meet(THREADS, 3 * i + 1);
        for (j = 0; j < me; j++) if (sh->at[j] == sh->at[me]) bad("one radio for two opens", sh->at[me], i);
        meet(THREADS, 3 * i + 2);
        if (fd >= 0) close(fd);
    }
}
static void r_medium(void) { if (!lacks("/dev/wsim")) crew(f_medium); }

/* One thread sets the alarm to one time, enabled, one to another, disabled,
 * and two read: a reading is of the one setting or of the other. */
struct wkalrm { unsigned char enabled, pending; int t[9]; };
#define RTC_RD_TIME   0x80247009u
#define RTC_WKALM_SET 0x4028700Fu
#define RTC_WKALM_RD  0x80287010u
static struct wkalrm alarm_a, alarm_b;
static void f_alarm(int me)
{
    int i, fd = open("/dev/rtc0", O_RDONLY | O_CLOEXEC);
    for (i = 0; me < 2 ? i < rounds * 3 : sh->at[0] + sh->at[1] < 2; i++) {
        struct wkalrm w;
        if (me < 2) {
            if (ioctl(fd, RTC_WKALM_SET, me ? &alarm_b : &alarm_a) != 0) bad("RTC_WKALM_SET", i, me);
            if (i == rounds * 3 - 1) sh->at[me] = 1;
            continue;
        }
        if (ioctl(fd, RTC_WKALM_RD, &w) != 0) { bad("RTC_WKALM_RD", i, me); continue; }
        if (w.enabled ? w.t[1] != alarm_a.t[1] : w.t[1] != alarm_b.t[1])
            bad("the alarm's minute and whether it is on", w.t[1], w.enabled);
    }
    close(fd);
}
static void r_alarm(void)
{
    int fd = open("/dev/rtc0", O_RDONLY | O_CLOEXEC);
    if (fd < 0) { lacks("/dev/rtc0"); return; }
    memset(&alarm_a, 0, sizeof(alarm_a));
    if (ioctl(fd, RTC_RD_TIME, alarm_a.t) != 0) bad("RTC_RD_TIME", 0, 0);
    /* An hour on, within the day that the clock's alarm can hold. */
    alarm_a.t[2] = alarm_a.t[2] < 23 ? alarm_a.t[2] + 1 : 23;
    alarm_a.t[1] = alarm_a.t[2] < 23 ? 20 : 59;
    alarm_a.t[0] = 59;
    alarm_b = alarm_a;
    alarm_b.t[1] = 40 + (alarm_a.t[1] == 40);
    alarm_a.enabled = 1;
    ioctl(fd, RTC_WKALM_SET, &alarm_a);
    close(fd);
    crew(f_alarm);
}

/* One frame is to be refused and two threads take one each: at most one of
 * them is refused, and none after them. */
static void f_frames(int me)
{
    int i, fd;
    char name[32], page[4096];
    memset(page, 1, sizeof(page));
    for (i = 0; i < rounds; i++) {
        snprintf(name, sizeof(name), "/tmp/f%d", me);
        fd = open(name, O_RDWR | O_CREAT | O_TRUNC, 0600);
        meet(THREADS, 3 * i);
        if (me == 3) put("/dev/framefail", "1");
        meet(THREADS, 3 * i + 1);
        if (me < 2) sh->at[me] = write(fd, page, sizeof(page)) != sizeof(page);
        meet(THREADS, 3 * i + 2);
        if (me == 3) {
            put("/dev/framefail", "0");
            if (sh->at[0] && sh->at[1]) bad("two frames refused for one", i, 0);
        }
        close(fd);
    }
}
static void r_frames(void)
{
    if (put("/dev/framefail", "0") < 0) { printf("site no framefail\n"); return; }
    crew(f_frames);
}

/* Two processes take the screen and give it back, each with the keyboard in a
 * mode of its own: at the end the console's keyboard is as it was. */
#define KDGKBMODE 0x4B44
#define KDSKBMODE 0x4B45
static void take_screen(int turns, int mode)
{
    int i, fd, con = open("/dev/console", O_RDWR | O_CLOEXEC);
    for (i = 0; i < turns; i++) {
        fd = open("/fb", O_RDWR | O_CLOEXEC);
        if (fd < 0) { sched_yield(); i--; continue; }
        ioctl(con, KDSKBMODE, mode);
        close(fd);
    }
    _exit(0);
}
static void r_keys(void)
{
    int i, was = -1, now = -1, con = open("/dev/console", O_RDWR | O_CLOEXEC), n = rounds / 4 + 1;
    int fd = open("/fb", O_RDWR | O_CLOEXEC);
    if (fd < 0) { printf("site no /fb: errno %d\n", errno); return; }
    close(fd);
    ioctl(con, KDGKBMODE, &was);
    for (i = 0; i < n; i++) {
        pid_t a = fork(), b;
        if (a == 0) take_screen(8, 0);
        b = fork();
        if (b == 0) take_screen(8, 2);
        waitpid(a, NULL, 0); waitpid(b, NULL, 0);
        ioctl(con, KDGKBMODE, &now);
        if (now != was) { bad("the keyboard's mode after the last owner", now, was); ioctl(con, KDSKBMODE, was); }
    }
    close(con);
}

/* An owner draws pictures while a child of it takes the screen and gives it
 * back: the kernel tells of ten lines drawn on the child's. */
static void r_picture(void)
{
    static unsigned char picture[64000];
    int i, fd = open("/fb", O_RDWR | O_CLOEXEC), st;
    pid_t p;
    if (fd < 0) { printf("site no /fb: errno %d\n", errno); return; }
    p = fork();
    if (p == 0) {
        for (i = 0; i < rounds; i++) { int own = open("/fb", O_RDWR | O_CLOEXEC); if (own >= 0) close(own); usleep(300); }
        _exit(0);
    }
    memset(picture, 5, sizeof(picture));
    while (waitpid(p, &st, WNOHANG) == 0) write(fd, picture, sizeof(picture));
    close(fd);
}

#define DSP_SYNC       0x5001u
#define DSP_SPEED      0xC0045002u
#define DSP_GETBLKSIZE 0xC0045004u
#define DSP_SETFMT     0xC0045005u
#define DSP_CHANNELS   0xC0045006u
#define DSP_GETOPTR    0x800C5012u
#define DSP_GETODELAY  0x80045017u
static int dsp_open(void) { return open("/dev/dsp", O_WRONLY | O_CLOEXEC); }

/* Two threads set the rate and the format of one open: the period afterwards
 * is the one that an open of the same settings has alone. */
static int one_dsp;
static long period_of(int rate, int fmt)
{
    int fd = dsp_open(), v = rate, w = fmt, size = -1;
    if (fd < 0) { bad("an open of /dev/dsp", rate, fmt); return -1; }
    ioctl(fd, DSP_SETFMT, &w); ioctl(fd, DSP_SPEED, &v); ioctl(fd, DSP_GETBLKSIZE, &size);
    close(fd);
    return size;
}
static void f_layout(int me)
{
    static const int rates[2] = {8000, 48000}, fmts[2] = {8, 0x1000};
    static long want[2][2];
    int i, n = rounds / 2 + 1, r, f, size;
    if (me == 0) for (r = 0; r < 2; r++) for (f = 0; f < 2; f++) want[r][f] = period_of(rates[r], fmts[f]);
    for (i = 0; i < n; i++) {
        r = i & 1; f = i >> 1 & 1;
        meet(THREADS, 2 * i);
        if (me == 0) { int v = rates[r]; ioctl(one_dsp, DSP_SPEED, &v); }
        if (me == 1) { int v = fmts[f]; ioctl(one_dsp, DSP_SETFMT, &v); }
        meet(THREADS, 2 * i + 1);
        if (me != 0) continue;
        size = -1;
        ioctl(one_dsp, DSP_GETBLKSIZE, &size);
        if (size != want[r][f]) bad("the period and the one due", size, want[r][f]);
    }
}
static void r_layout(void)
{
    if (lacks("/dev/dsp")) return;
    one_dsp = dsp_open();
    crew(f_layout);
    close(one_dsp);
}

/* Four threads open /dev/dsp when none is open: every open has a channel. */
static void f_opens(int me)
{
    int i, fd;
    for (i = 0; i < rounds; i++) {
        meet(THREADS, 2 * i);
        fd = dsp_open();
        if (fd < 0) bad("an open of /dev/dsp", i, me);
        meet(THREADS, 2 * i + 1);
        if (fd >= 0) close(fd);
    }
}
static void r_opens(void) { if (!lacks("/dev/dsp")) crew(f_opens); }

/* A drain ends when all has played: the count of bytes played, the silence
 * among them, has reached the place of the last. */
static void f_drain(int me)
{
    static const int lens[THREADS] = {4800, 5000, 5200, 5400};
    int i, n = rounds / 40 + 2, info[3], ahead;
    char b[8192];
    memset(b, 0x80, sizeof(b));
    for (i = 0; i < n; i++) {
        int fd = dsp_open(), rate = 48000, len = lens[me] + i;
        if (fd < 0) { bad("an open of /dev/dsp", i, me); return; }
        ioctl(fd, DSP_SPEED, &rate);
        /* The first part plays out and silence follows it, so that at the drain
           the position is past the end of all the data taken until then. */
        if (write(fd, b, len) != len) bad("a write", i, len);
        usleep(260000);
        if (write(fd, b, 480) != 480) bad("a write", i, 480);
        memset(info, 0, sizeof(info));
        ahead = 0;
        ioctl(fd, DSP_GETOPTR, info);
        ioctl(fd, DSP_GETODELAY, &ahead);
        ahead += info[0];
        if (ioctl(fd, DSP_SYNC, 0) != 0) bad("SNDCTL_DSP_SYNC", i, me);
        memset(info, 0, sizeof(info));
        ioctl(fd, DSP_GETOPTR, info);
        if (info[0] < ahead) bad("the bytes played after a drain and those before its end", info[0], ahead);
        close(fd);
    }
}
static void r_drain(void) { if (!lacks("/dev/dsp")) crew(f_drain); }

/* Two threads set VOLUME: each is told the level it gave. */
static void f_mixer(int me)
{
    int i, fd = open("/dev/mixer", O_RDWR | O_CLOEXEC);
    if (me > 1) { close(fd); return; }
    for (i = 0; i < rounds * 5; i++) {
        int level = me ? 0x4646 : 0x2828, v = level;
        if (ioctl(fd, 0xC0044D00u, &v) != 0) bad("a write of VOLUME", i, me);
        else if (v != level) bad("the level told and the one given", v & 0xff, level & 0xff);
    }
    close(fd);
}
static void r_mixer(void) { if (!lacks("/dev/mixer")) crew(f_mixer); }

/* Pass about `us` microseconds awake, by the processor's counter: a sleeper
 * is woken, and the kernel's clock moved, by the processor whose window is
 * open, and so never inside it. */
static void busy(long us)
{
    unsigned lo, hi, first;
    __asm__ volatile("rdtsc" : "=a"(first), "=d"(hi));
    do __asm__ volatile("pause; rdtsc" : "=a"(lo), "=d"(hi));
    while (lo - first < us * 2500u);
}
/* Threads that start and stop short sounds: the card's interrupt comes beside
 * a stop, a close and another's start. */
static void f_play(int me)
{
    int i, n = rounds / 4 + 1;
    char b[16384];
    memset(b, 0x80, sizeof(b));
    for (i = 0; i < n; i++) {
        int fd = dsp_open(), rate = 44100;
        if (fd < 0) bad("an open of /dev/dsp", i, me);
        ioctl(fd, DSP_SPEED, &rate);
        fcntl(fd, F_SETFL, O_WRONLY | O_NONBLOCK);
        write(fd, b, sizeof(b));
        usleep(12000 + i * 997 % 12000);
        meet(THREADS, i);
        if (me == i % THREADS) busy(1000 + i * 997 % 12000); /* the last to close */
        close(fd);
    }
}
static void r_play(void) { if (!lacks("/dev/dsp")) crew(f_play); }

/* The guest's battery counts its own readings, so that a figure read after
 * another is never lower. */
#define NOW "/sys/class/power_supply/BAT0/charge_now"
static void f_battery(int me)
{
    long last = 0, v;
    int i;
    char b[32];
    for (i = 0; i < rounds; i++) {
        if (slurp(NOW, b, sizeof(b)) < 1) { bad("a read of the battery", i, me); return; }
        v = atol(b);
        if (v < last) bad("a figure and the one before it", v / 1000, last / 1000);
        last = v;
    }
}
static void r_battery(void) { if (!lacks(NOW)) crew(f_battery); }

/* The machine ends while a thread plays and moves the volume, which is an
 * operation of the card's driver; it is the last family, in the second pass
 * alone. */
static volatile int stopping;
static void *stop_play(void *arg)
{
    char b[16384];
    int i, mix = open("/dev/mixer", O_RDWR | O_CLOEXEC);
    pin(1);
    memset(b, 0x80, sizeof(b));
    for (;;) {
        int fd = open("/dev/dsp", O_WRONLY | O_NONBLOCK | O_CLOEXEC), rate = 48000;
        if (fd < 0) continue;
        ioctl(fd, DSP_SPEED, &rate);
        write(fd, b, sizeof(b));
        for (i = 0; i < 40; i++) {
            int v = (40 + i % 2 * 20) * 257;
            write(fd, b, 2048);
            ioctl(mix, 0xC0044D00u, &v);
            spin(20000);
        }
        ioctl(fd, 0x5000u, 0);
        close(fd);
    }
    return NULL;
}
static void r_stop(void)
{
    static int passes;
    pthread_t t;
    if (lacks("/dev/dsp") || passes++ == 0) return;
    pthread_create(&t, NULL, stop_play, NULL);
    pin(0);
    usleep(300000);
    printf("devrace: 0 wrong in all\nbegun the end of the machine\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
}

/* The machine ends while every other processor is in the firmware's _BST;
 * only a line that names the family runs it. */
static void *end_read(void *arg)
{
    char b[32];
    pin((int)(long)arg);
    for (;;) slurp(NOW, b, sizeof(b));
    return NULL;
}
static void r_end(void)
{
    pthread_t t;
    long i;
    if (lacks(NOW)) return;
    for (i = 1; i < THREADS; i++) pthread_create(&t, NULL, end_read, (void *)i);
    pin(0);
    usleep(50000);
    printf("devrace: 0 wrong in all\nbegun the end of the machine\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
}

static const struct row rows[] = {
    {"radio", r_radio}, {"medium", r_medium}, {"alarm", r_alarm}, {"frames", r_frames},
    {"keys", r_keys}, {"picture", r_picture}, {"layout", r_layout}, {"opens", r_opens},
    {"drain", r_drain}, {"mixer", r_mixer}, {"play", r_play}, {"battery", r_battery},
    {"stop", r_stop}, {"end", r_end},
};
int main(void) { return crew_main("devrace", rows, sizeof(rows) / sizeof(rows[0])); }
