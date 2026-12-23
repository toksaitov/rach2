/*
 * hdmi_audio_hosttest.c: Haswell's display audio (audio/hda_hdmi.c) against
 * a model of the controller and of the HDMI codec 8086:2807, bound through
 * the audio component to a display side that gives IGT's ELD on port B.
 *
 * host-deps: rach2/sys/lib/kstring.c tests/host/compat/mutex_none.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/kirq_none.c
 * host-deps: rach2/sys/lib/kctypes.c tests/host/compat/hrtimer_host.c
 *
 * The rows: the bind, which resets the link, finds the codec's three
 * converters and three HDMI pins of three device entries each, sets the
 * vendor bits and the BCLK, and reads each entry's ELD; /proc/asound's
 * cards, id and eld#0.N in Linux's text, which IGT's kms_hdmi_inject
 * inject-audio reads for monitor_present, eld_valid and monitor_name; a
 * stream opened, granted, started and served from the tick, with the pin's
 * converter selected, the display's clocks set for the rate, the stereo
 * infoframe and channel slots, IEC958 on and the stream's tag and format;
 * a wide format and a narrow one at a rate the sink lacks granted as asked,
 * the DMA playing 24 bits where the sink takes them and the sink's nearest
 * rate; a monitor that comes while a stream plays given the stream; a
 * second monitor's PCM, which plays beside the first, and a third's, all
 * three playing at once; surround, its channels limited by the sink and
 * given Linux's channel allocations, slots and infoframes; more channels
 * than HDMI's eight granted, the DMA playing the first of each frame, and
 * 128 at 192 kHz kept at their rate and served by the tick, the ring always
 * 40 ms of the stream ahead of the DMA; and the close, which gives the
 * display's power back. The DMA buffers come through the driver's own
 * allocation from a model of the frame allocator whose frames are never
 * adjacent: each PCM's 64 frames, above 4 GiB with GCAP's 64OK and below
 * it without, the descriptor entries split at each frame's end, and a bind
 * whose frames or window run out part way giving back what it took and
 * offering only the PCMs with a buffer.
 *
 * Returns 0 when every row passes, 1 otherwise.
 */

#include "audio/hda_hdmi.c"
#include "audio/acomp.c"
#include "audio/asound.c"
#include "compat/hrtimer_host.h"

extern int printf(const char *format, ...);
extern int memcmp(const void *a, const void *b, unsigned long n);
extern char *strstr(const char *text, const char *needle);

static int failures;

/* The first PCM, /dev/dsp1's, the second, /dev/adsp1's, and the third,
 * /dev/dsp2's. */
#define M0 (&hh_pcms[0])
#define M1 (&hh_pcms[1])
#define M2 (&hh_pcms[2])

/* The timers' clock, which `serve` moves; the ticks have their own. */
static int64_t now_ns = 1000000000;

/** Let the time of the driver's timer come, and run it. */
static void serve(void)
{
    if (hrtimer_left(&hh_timer) > 0) {
        now_ns += hrtimer_left(&hh_timer);
    }
    (void)hrtimers_pass();
}

/** Whether the driver's timer, once its time has come, is not started
 * again. */
static int timer_rests(void)
{
    serve();
    return hrtimer_left(&hh_timer) == -1;
}

/** Count a failed row and name it. */
static void check(int ok, const char *what)
{
    if (!ok) {
        printf("hdmi-audio-test: FAIL: %s\n", what);
        failures++;
    }
}

/* ---- the controller ---- */

static uint8_t mmio[HH_MMIO_SIZE];

/** The register at `off`, `bits` wide, from the model's bytes. */
static uint32_t mm_get(uint32_t off, int bits)
{
    uint32_t v = 0;
    int i;

    for (i = 0; i < bits / 8; i++) {
        v |= (uint32_t)mmio[off + (uint32_t)i] << (8 * i);
    }
    return v;
}

/** Store `v` in the register at `off`, `bits` wide. */
static void mm_put(uint32_t off, uint32_t v, int bits)
{
    int i;

    for (i = 0; i < bits / 8; i++) {
        mmio[off + (uint32_t)i] = (uint8_t)(v >> (8 * i));
    }
}

/** The driver's register read, from the model. */
uint32_t hdmi_test_read(uint32_t offset, int bits)
{
    return mm_get(offset, bits);
}

/** The driver's register write: STATESTS clears the bits written, leaving
 * reset finds the codec, and the ring pointers' resets read back. */
void hdmi_test_write(uint32_t offset, uint32_t value, int bits)
{
    if (offset == HDA_STATESTS) {
        mm_put(offset, mm_get(offset, 16) & ~value, 16);
        return;
    }
    if (offset == HDA_GCTL && (value & HDA_GCTL_CRST) && !(mm_get(HDA_GCTL, 32) & 1)) {
        mm_put(HDA_STATESTS, 1, 16); /* the codec at address 0 answers */
    }
    if (offset == HDA_RIRBWP || offset == HDA_CORBRP) {
        /* The read pointer's reset reads back while it is asserted. */
        mm_put(offset, offset == HDA_CORBRP ? value : 0, 16);
        return;
    }
    mm_put(offset, value, bits);
}

/* ---- the codec ---- */

#define NODES 9

static uint32_t vendor_bits;
static uint8_t power[NODES];
static uint8_t conn_sel[NODES];
static uint8_t pin_ctl[NODES];
static uint16_t amp[NODES];
static uint8_t streamid[NODES];
static uint16_t format[NODES];
static uint8_t chan_cnt[NODES];
static uint8_t digi1[NODES], digi2[NODES];
static uint8_t slots[NODES][8];
static int nslots[NODES];
static uint8_t dip[NODES][16];
static int dip_at[NODES];
static uint8_t dip_xmit[NODES];
static int verbs;

/** The codec's parameter `p` of node `nid`: the root, the audio function
 * at 1, converters 2 to 4, HDMI pins 5 to 7, and the vendor widget 8. */
static uint32_t model_param(int nid, uint32_t p)
{
    if (nid == 0) {
        return p == P_VENDOR ? 0x80862807u : p == P_SUBNODES ? 0x00010001u : 0;
    }
    if (nid == 1) {
        return p == P_FG_TYPE ? 1 : p == P_SUBNODES ? 0x00020007u : 0;
    }
    if (nid >= 2 && nid <= 4) {
        return p == P_WCAPS ? 0x00006601u : p == P_PCM ? 0x000e07f0u : 0;
    }
    if (nid >= 5 && nid <= 7) {
        return p == P_WCAPS ? 0x00400705u : p == P_PINCAP ? 0x01000090u : p == P_CONN_LEN ? 3u : 0;
    }
    return p == P_WCAPS ? 0x00f00000u : 0;
}

/** The codec's answer to the command word `cmd`, keeping what it sets. */
uint32_t hdmi_test_verb(uint32_t cmd)
{
    int nid = (int)((cmd >> 20) & 0xff);
    uint32_t verb = (cmd >> 8) & 0xfff, parm = cmd & 0xff;

    verbs++;
    if (nid >= NODES || (cmd >> 28) != 0) {
        return ~0u;
    }
    if ((cmd & 0xf0000) == 0x20000) { /* Set Converter Format */
        format[nid] = (uint16_t)(cmd & 0xffff);
        return 0;
    }
    if ((cmd & 0xf0000) == 0x30000) { /* Set Amplifier Gain/Mute */
        amp[nid] = (uint16_t)(cmd & 0xffff);
        return 0;
    }
    switch (verb) {
    case V_GET_PARAM:
        return model_param(nid, parm);
    case V_GET_CONN_LIST:
        return 0x00040302u;
    case V_GET_CONN_SEL:
        return conn_sel[nid];
    case V_GET_CONFIG:
        return 0x18560010u;
    case V_GET_POWER:
        return (uint32_t)power[nid] << 4 | power[nid];
    case V_SET_POWER:
        power[nid] = (uint8_t)parm;
        return 0;
    case V_SET_CONN_SEL:
        conn_sel[nid] = (uint8_t)parm;
        return 0;
    case V_SET_PIN_CTL:
        pin_ctl[nid] = (uint8_t)parm;
        return 0;
    case V_SET_STREAMID:
        streamid[nid] = (uint8_t)parm;
        return 0;
    case V_SET_CHAN_CNT:
        chan_cnt[nid] = (uint8_t)parm;
        return 0;
    case V_SET_DIGI1:
        digi1[nid] = (uint8_t)parm;
        return 0;
    case V_SET_DIGI2:
        digi2[nid] = (uint8_t)parm;
        return 0;
    case V_SET_CHAN_SLOT:
        if (nslots[nid] < 8) {
            slots[nid][nslots[nid]++] = (uint8_t)parm;
        }
        return 0;
    case V_SET_DIP_INDEX:
        dip_at[nid] = 0;
        return 0;
    case V_SET_DIP_DATA:
        dip[nid][dip_at[nid]++ & 15] = (uint8_t)parm;
        return 0;
    case V_GET_DIP_DATA:
        return dip[nid][dip_at[nid]++ & 15];
    case V_SET_DIP_XMIT:
        dip_xmit[nid] = (uint8_t)parm;
        return 0;
    case V_GET_DIP_XMIT:
        return dip_xmit[nid];
    case V_INTEL_GET:
        return vendor_bits;
    case V_INTEL_SET:
        vendor_bits = parm;
        return vendor_bits;
    default:
        return 0;
    }
}

/* ---- the display ---- */

/* IGT's ELD as drm_edid_to_eld makes it from igt_audio_edid.h: version 2,
 * six words of baseline, the name IGT, CEA-861-B, one LPCM SAD of two
 * channels at 32 to 48 kHz in 16 to 24 bits, and FLC/FRC. */
static const uint8_t igt_eld[28] = {0x10, 0x00, 0x06, 0x00, 0x63, 0x10, 0x00, 0x20, 0x00, 0x00,
                                    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x24, 0xf4, 0x00, 0x00,
                                    'I',  'G',  'T',  0x09, 0x07, 0x07, 0x00, 0x00};

static int display_power, display_powers;
static int sink_on = 1; /* the display plays audio on port B */
static int sink2_on;    /* and on port C */
static int sink3_on;    /* and on port D */
static int rate_port, rate_set;

/** The display's get_power. */
static int32_t d_get_power(void *dev)
{
    (void)dev;
    display_power++;
    display_powers++;
    return 0;
}

/** The display's put_power. */
static void d_put_power(void *dev)
{
    (void)dev;
    display_power--;
}

/** The display's CD clock. */
static int32_t d_cdclk(void *dev)
{
    (void)dev;
    return 450000;
}

/** The display's sync_audio_rate: kept. */
static int32_t d_rate(void *dev, int port, int pipe, int rate)
{
    (void)dev;
    (void)pipe;
    rate_port = port;
    rate_set = rate;
    return 0;
}

/** The display's get_eld: IGT's on entry 0 of ports B, C and D, while it
 * plays audio there. */
static int32_t d_eld(void *dev, int port, int pipe, int *enabled, uint8_t *buf, int max)
{
    (void)dev;
    *enabled = 0;
    if (pipe > 0 || !(port == 1 ? sink_on : port == 2 ? sink2_on : port == 3 ? sink3_on : 0)) {
        return -EINVAL;
    }
    *enabled = 1;
    k_memcpy(buf, igt_eld, (uint32_t)(max < 28 ? max : 28));
    return 28;
}

static const struct acomp_ops disp_ops = {d_get_power, d_put_power, d_cdclk, d_rate, d_eld};
static int disp_dev;

/* ---- the kernel ---- */

static int transfers, periods;
static uint32_t last_size;

/* The clock, in ticks, which a row may move. */
static uint64_t now_ticks;

/** The stream's transfer: fill with a byte the count names. */
static void s_transfer(audio_stream_t *s, uint8_t *buf, size_t size)
{
    (void)s;
    k_memset(buf, (uint8_t)transfers, size);
    transfers++;
    last_size = (uint32_t)size;
}

/** The stream's period. */
static void s_period(audio_stream_t *s)
{
    (void)s;
    periods++;
}

/** A stream asking for `rate`, `fmt` and a period of `pb` bytes. */
static void stream_init(audio_stream_t *s, uint32_t rate, audio_format_t fmt, uint32_t pb)
{
    k_memset(s, 0, sizeof(*s));
    s->dir = AUDIO_PLAYBACK;
    s->rate = rate;
    s->format = fmt;
    s->channels = 2;
    s->period_bytes = pb;
    s->periods = 4;
    s->transfer = s_transfer;
    s->period = s_period;
}

/** The text of /proc/asound's file `file`. */
static const char *proc(int file)
{
    static char buf[2048];
    int n = asound_text(file, buf, (int)sizeof(buf) - 1);

    buf[n < 0 ? 0 : n] = '\0';
    return buf;
}

/* ---- the rows ---- */

/** The bind: the link reset and the codec found, its vendor bits, the
 * BCLK of a 450 MHz CD clock, the pins up and the ELDs read, and the
 * display's power back. */
static void row_bind(void)
{
    mm_put(HDA_GCAP, 0x4401, 16); /* four output streams after four input */
    hdmi_audio_init();
    check(hh_found && !hdmi_audio_present(), "bind: the controller found, nothing up yet");
    check(acomp_register_display(&disp_ops, &disp_dev) == 0 && hdmi_audio_present(),
          "bind: the display's registration brings the card up");
    check(hh_ncvts == 3 && hh_npins == 9 && hdmi_audio_eld_count() == 9 && hh_out_sd == 4 &&
              hh_cvts[0].nid == 2 && hh_pins[0].nid == 5 && hh_pins[8].nid == 7 &&
              hh_pins[8].dev == 2 && hh_pins[3].nmux == 3 && hh_pins[3].mux[2] == 4,
          "bind: three converters, three pins of three entries, each selecting the three");
    check(vendor_bits == (INTEL_EN_ALL_PIN_CVTS | INTEL_EN_DP12),
          "bind: all pins and converters shown, DP 1.2 on");
    check(mm_get(HH_EM4, 16) == 4 && mm_get(HH_EM5, 16) == 75,
          "bind: the BCLK divided 4/75 from 450 MHz");
    check(pin_ctl[5] == PIN_OUT && pin_ctl[7] == PIN_OUT && amp[6] == AMP_OUT_UNMUTE &&
              power[1] == 0,
          "bind: the pins' outputs on and unmuted");
    check(hh_pins[0].eld_valid && hh_pins[0].monitor_present && !hh_pins[1].eld_valid &&
              !hh_pins[3].eld_valid && display_power == 0 && display_powers == 1,
          "bind: port B's entry 0 valid, the others not, the display's power given back");
}

/** /proc/asound in Linux's text. */
static void row_proc(void)
{
    static const char eld0[] = "monitor_present\t\t1\n"
                               "eld_valid\t\t1\n"
                               "codec_pin_nid\t\t0x5\n"
                               "codec_dev_id\t\t0x0\n"
                               "codec_cvt_nid\t\t0x0\n"
                               "monitor_name\t\tIGT\n"
                               "connection_type\t\tHDMI\n"
                               "eld_version\t\t[0x2] CEA-861D or below\n"
                               "edid_version\t\t[0x3] CEA-861-B, C or D\n"
                               "manufacture_id\t\t0xf424\n"
                               "product_id\t\t0x0\n"
                               "port_id\t\t\t0x0\n"
                               "support_hdcp\t\t0\n"
                               "support_ai\t\t0\n"
                               "audio_sync_delay\t0\n"
                               "speakers\t\t[0x20] FLC/FRC\n"
                               "sad_count\t\t1\n"
                               "sad0_coding_type\t[0x1] LPCM\n"
                               "sad0_channels\t\t2\n"
                               "sad0_rates\t\t[0xe0] 32000 44100 48000\n"
                               "sad0_bits\t\t[0xe0000] 16 20 24\n";
    static const char eld4[] = "monitor_present\t\t0\n"
                               "eld_valid\t\t0\n"
                               "codec_pin_nid\t\t0x6\n"
                               "codec_dev_id\t\t0x1\n"
                               "codec_cvt_nid\t\t0x0\n";

    check(strstr(proc(0), " 0 [HDMI           ]: HDA-Intel - HDA Intel HDMI\n"
                          "                      HDA Intel HDMI at 0xf7e34000 irq 11\n") == proc(0),
          "proc: cards names the card as Linux does");
    check(memcmp(proc(1), "HDMI\n", 6) == 0, "proc: the card's id");
    check(memcmp(proc(2), eld0, sizeof(eld0)) == 0, "proc: eld#0.0, IGT's monitor, as Linux's");
    check(memcmp(proc(6), eld4, sizeof(eld4)) == 0, "proc: eld#0.4, pin 6's entry 1, empty");
    check(asound_text(11, NULL, 0) == -ENOENT && asound_text(2, NULL, 0) == (int)sizeof(eld0) - 1,
          "proc: no eld#0.9; a length measured without a buffer");
}

/* ---- the frame allocator and the MMIO region ---- */

/* The frame allocator: `alloc_frame` gives frames from 6 GiB up and
 * `alloc_frame_below` from 256 MiB up, each two pages after the last, so
 * that no two are adjacent, as on a machine whose free memory is scattered.
 * A call past `frames_left`, unless it is -1, fails. `frames_held` counts
 * the frames taken and not given back, `frames_low` those taken below. */
static uint64_t frame_high = 0x180000000ull, frame_low = 0x10000000ull;
static long frames_left = -1, frames_held, frames_low;

/** The next frame from `*next`, or 0 when `frames_left` is spent. */
static uintptr_t frame_take_model(uint64_t *next)
{
    uintptr_t f;

    if (frames_left == 0) {
        return 0;
    }
    frames_left -= frames_left > 0;
    f = (uintptr_t)*next;
    *next += 2u * PAGE_SIZE;
    frames_held++;
    return f;
}

uintptr_t alloc_frame(void)
{
    return frame_take_model(&frame_high);
}

uintptr_t alloc_frame_below(uint64_t limit)
{
    uintptr_t f = frame_take_model(&frame_low);

    frames_low += f != 0;
    check(f == 0 || (uint64_t)f + PAGE_SIZE <= limit, "dma: a frame below the limit asked for");
    return f;
}

void free_frame(uintptr_t phys)
{
    (void)phys;
    frames_held--;
}

/* The windows `mmio_map_frames` gives, host memory the driver writes the
 * samples into; none while `map_fails` is set. */
static uint8_t window_mem[3 * HH_MAX_PCMS][HH_DMA_MAX] __attribute__((aligned(128)));
static int windows, map_fails;

uintptr_t mmio_map_frames(const uintptr_t *frames, uintptr_t count, pte_t cache)
{
    (void)frames;
    (void)cache;
    if (map_fails || count * PAGE_SIZE > HH_DMA_MAX ||
        windows == (int)(sizeof(window_mem) / sizeof(window_mem[0]))) {
        return 0;
    }
    return (uintptr_t)window_mem[windows++];
}

/** Whether PCM `m`'s descriptor list covers its buffer in order, an entry
 * within one of its frames at a time, in `entries` entries. */
static int bdl_ok(const struct hh_pcm *m, uint32_t entries)
{
    const volatile hda_bdl_entry_t *b = hh_bdl[m - hh_pcms];
    const uintptr_t *f = hh_dma_frames[m - hh_pcms];
    uint32_t i, at = 0;
    uint64_t addr;

    if (mm_get(hh_sd(m, HDA_SD_LVI), 16) != entries - 1u) {
        return 0;
    }
    for (i = 0; i < entries; i++) {
        addr = (uint64_t)b[i].addr_high << 32 | b[i].addr_low;
        if (addr != (uint64_t)f[at / PAGE_SIZE] + at % PAGE_SIZE ||
            at % PAGE_SIZE + b[i].length > PAGE_SIZE || b[i].length % 128u != 0) {
            return 0;
        }
        at += b[i].length;
    }
    return at == mm_get(hh_sd(m, HDA_SD_CBL), 32) && at == m->n * m->pb;
}

/** Whether PCM `k`'s frames lie on the side of 4 GiB `high` names, no two
 * adjacent. */
static int frames_ok(int k, int high)
{
    const uintptr_t *f = hh_dma_frames[k];
    uint32_t i;

    for (i = 0; i < HH_DMA_PAGES; i++) {
        if (f[i] == 0 || ((uint64_t)f[i] >= 0x100000000ull) != high ||
            (i > 0 && f[i] == f[i - 1] + PAGE_SIZE)) {
            return 0;
        }
    }
    return 1;
}

static audio_stream_t played; /* the stream of row_stream and row_play */

/** A stream at 44.1 kHz in 16 bits: granted as asked, port B's converter
 * selected, its clocks set, the infoframe and slots sent, IEC958 on, and
 * the stream's tag and format. */
static void row_stream(void)
{
    static const uint8_t ai[9] = {0x84, 0x01, 0x0a, 0x70, 0x01, 0, 0, 0, 0};
    static const uint8_t slot[8] = {0x00, 0x11, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7};
    audio_stream_t *sp = &played;
    uint32_t ctl;

    stream_init(sp, 44100, AUDIO_S16LE, 4096);
    check(hh_open0(sp) == 0 && display_power == 1 && M0->pin == 0 && hh_pins[0].cvt == 2 &&
              conn_sel[5] == 0,
          "stream: open holds the display's power and gives port B the first converter");
    check(digi1[2] == 0x81 && digi2[2] == 0x02, "stream: IEC958 on, original PCM");
    check(hh_stream_setup(sp) == 0 && sp->rate == 44100 && sp->format == AUDIO_S16LE &&
              sp->channels == 2 && sp->period_bytes == 4096 && sp->device_periods == 2 &&
              M0->fmt == 0x4011,
          "stream: 44.1 kHz, 16 bits, stereo, two periods of 4096 bytes");
    transfers = 0;
    check(hh_stream_start(sp) == 0 && transfers == 2 && last_size == 4096,
          "stream: start fills both periods");
    ctl = mm_get(hh_sd(M0, HDA_SD_CTL), 32);
    check((ctl & HDA_SD_CTL_RUN) && (ctl >> 20) == M0->tag &&
              mm_get(hh_sd(M0, HDA_SD_FORMAT), 16) == 0x4011 &&
              mm_get(hh_sd(M0, HDA_SD_CBL), 32) == 8192 && mm_get(hh_sd(M0, HDA_SD_LVI), 16) == 1 &&
              hh_bdl[0][1].length == 4096 && bdl_ok(M0, 2),
          "stream: the descriptor runs with tag 1, the format and two periods");
    check(rate_port == 1 && rate_set == 44100, "stream: the display's clocks set for 44.1 kHz");
    check(chan_cnt[2] == 1 && nslots[5] == 8 && memcmp(slots[5], slot, 8) == 0,
          "stream: two channels counted, channel allocation 0's slots");
    check(memcmp(dip[5], ai, 9) == 0 && dip_xmit[5] == DIPXMIT_BEST,
          "stream: HDMI's stereo audio infoframe, sent at best effort");
    check(streamid[2] == M0->tag << 4 && format[2] == 0x4011,
          "stream: the converter has the tag and the format");
    check(strstr(proc(2), "codec_cvt_nid\t\t0x2\n") != NULL,
          "stream: eld#0.0 names the converter while it plays");
}

/** row_stream's stream served from the tick round its buffer, stopped and
 * closed. */
static void row_play(void)
{
    audio_stream_t *sp = &played;
    uint32_t pf = 4096 / 4;

    periods = 0;
    mm_put(hh_sd(M0, HDA_SD_LPIB), 4096 + 2048, 32);
    serve();
    check(periods == 1 && transfers == 3 && hh_stream_position(sp) == pf + pf / 2 &&
              hh_stream_delay(sp) == pf + pf / 2 && hrtimer_left(&hh_timer) >= 0,
          "stream: the timer refills the period played and counts it");
    check(hrtimer_left(&hh_timer) == 11609000,
          "stream: the timer waits for the half period left, 512 frames at 44.1 kHz");
    mm_put(hh_sd(M0, HDA_SD_LPIB), 1024, 32);
    serve();
    check(periods == 2 && hh_stream_position(sp) == 2 * pf + 256,
          "stream: the position goes on round the buffer");
    mm_put(hh_sd(M0, HDA_SD_LPIB), 4096 - 8, 32);
    serve();
    check(periods == 2 && hrtimer_left(&hh_timer) == 1000000,
          "stream: a period's last frames are waited for a millisecond");
    hh_stream_stop(sp);
    check(!(mm_get(hh_sd(M0, HDA_SD_CTL), 8) & HDA_SD_CTL_RUN) && streamid[2] == 0 && timer_rests(),
          "stream: stop halts the descriptor and clears the converter's tag");
    hh_stream_close(sp);
    check(display_power == 0 && !M0->stream && !hh_cvts[0].assigned,
          "stream: close gives the converter and the display's power back");
}

/** Formats granted as asked: a wide one played in 24 bits in 32 at 48 kHz,
 * since the sink's LPCM takes 24, and unsigned 8-bit at 22050 Hz played in
 * 16 bits at the sink's nearest rate, 32 kHz, the refill converting. */
static void row_wide(void)
{
    audio_stream_t s;

    stream_init(&s, 48000, AUDIO_S24LE, 16384);
    check(hh_open0(&s) == 0 && hh_stream_setup(&s) == 0 && s.format == AUDIO_S24LE &&
              s.rate == 48000 && M0->fmt == 0x0031 && s.period_bytes == 16384 && M0->pb == 16384 &&
              M0->n == 2 && !M0->copy && s.device_periods == 3,
          "wide: S24LE granted, the DMA in 24 bits at 48 kHz, two periods of 16384 bytes");
    hh_stream_close(&s);
    stream_init(&s, 22050, AUDIO_U8, 128);
    check(hh_open0(&s) == 0 && hh_stream_setup(&s) == 0 && s.format == AUDIO_U8 &&
              s.rate == 22050 && s.channels == 2 && s.period_bytes == 128 && M0->rate == 32000 &&
              M0->fmt == 0x0a11 && M0->pb == 384 && M0->n == 14 && s.device_periods == 15,
          "wide: U8 at 22050 Hz granted, the DMA in 16 bits at the sink's nearest, 32 kHz");
    hh_stream_close(&s);
}

/** A monitor that comes while a stream plays on no pin is given it: the
 * converter selected, the clocks and infoframe sent, as update_eld does. */
static void row_notify(void)
{
    audio_stream_t s;

    sink_on = 0;
    acomp_eld_notify(1, -1);
    check(!hh_pins[0].eld_valid && strstr(proc(2), "eld_valid\t\t0\n") != NULL,
          "notify: the display's disable empties port B's ELD");
    stream_init(&s, 48000, AUDIO_S16LE, 4096);
    check(hh_open0(&s) == 0 && M0->pin < 0 && hh_stream_setup(&s) == 0 && hh_stream_start(&s) == 0,
          "notify: a stream plays on no pin");
    k_memset(dip[5], 0, sizeof(dip[5]));
    rate_set = 0;
    conn_sel[5] = 1;
    sink_on = 1;
    acomp_eld_notify(1, -1);
    check(M0->pin == 0 && hh_pins[0].eld_valid && conn_sel[5] == 0 && rate_set == 48000 &&
              dip[5][0] == 0x84 && hh_pins[0].setup,
          "notify: the monitor's coming gives it the stream");
    hh_stream_close(&s);
    check(display_power == 0 && hh_pins[0].cvt == 0, "notify: the close leaves nothing held");
}

/* The streams of row_two's monitors, port B's and port C's. */
static audio_stream_t two_b, two_c;

/** A second monitor, on port C, attached to the second PCM: both PCMs open
 * at once, each on a converter of its own, which its pin selects. */
static void row_two(void)
{
    sink2_on = 1;
    acomp_eld_notify(2, -1);
    check(hh_npcms == 3 && hh_pins[3].eld_valid && hh_pins[3].pcm == 1 && M1->pin == 3 &&
              M0->pin == 0,
          "two: port C's monitor attached to the second PCM");
    stream_init(&two_b, 48000, AUDIO_S16LE, 4096);
    stream_init(&two_c, 44100, AUDIO_S16LE, 4096);
    check(hh_open0(&two_b) == 0 && hh_open1(&two_c) == 0 && display_power == 1,
          "two: both PCMs open");
    check(hh_pins[0].cvt == 2 && hh_pins[3].cvt == 3 && conn_sel[5] == 0 && conn_sel[6] == 1,
          "two: each PCM takes a converter of its own, which its pin selects");
    check(hh_open1(&two_b) == -EBUSY, "two: a PCM's second open is refused");
}

/** row_two's PCMs play at once, each on a stream descriptor and tag of its
 * own, as Linux's HDMI 0 and HDMI 1 do. */
static void row_two_play(void)
{
    uint32_t ctl0, ctl1;

    check(hh_stream_setup(&two_b) == 0 && hh_stream_setup(&two_c) == 0 &&
              hh_stream_start(&two_b) == 0 && hh_stream_start(&two_c) == 0,
          "two: both start");
    check(rate_port == 2 && rate_set == 44100, "two: port C's clocks set for 44.1 kHz");
    ctl0 = mm_get(hh_sd(M0, HDA_SD_CTL), 32);
    ctl1 = mm_get(hh_sd(M1, HDA_SD_CTL), 32);
    check(M0->sd == 4 && M1->sd == 5 && (ctl0 & HDA_SD_CTL_RUN) && (ctl1 & HDA_SD_CTL_RUN) &&
              ctl0 >> 20 == 1 && ctl1 >> 20 == 2,
          "two: descriptors 4 and 5 run with tags 1 and 2");
    check(streamid[2] == 0x10 && streamid[3] == 0x20 && format[2] == 0x0011 && format[3] == 0x4011,
          "two: each converter has its PCM's tag and format");
    periods = 0;
    mm_put(hh_sd(M0, HDA_SD_LPIB), 4096 + 2048, 32);
    mm_put(hh_sd(M1, HDA_SD_LPIB), 4096 + 2048, 32);
    serve();
    check(periods == 2 && hh_stream_position(&two_b) == 1536 && hh_stream_position(&two_c) == 1536,
          "two: the timer serves both");
    mm_put(hh_sd(M0, HDA_SD_LPIB), 4096 + 2048 + 512, 32);
    serve();
    check(hh_wait_us(M0) != hh_wait_us(M1) &&
              hrtimer_left(&hh_timer) ==
                  (int64_t)(hh_wait_us(M0) < hh_wait_us(M1) ? hh_wait_us(M0) : hh_wait_us(M1)) *
                      1000,
          "two: and waits for the first of them");
}

/** The wait of a PCM just served: to the end of its stream's period or of
 * its DMA's, whichever comes first, and a millisecond at the least; and the
 * timer's, for the first of two PCMs. */
static void row_wait(void)
{
    static struct hh_pcm m;
    static audio_stream_t s;

    s.rate = 44100;
    s.period_bytes = 4096;
    m.stream = &s;
    m.sframe = m.frame = 4;
    m.rate = 48000;
    m.pb = 16384;
    m.last_lpib = 16384 + 4096;
    check(hh_wait_us(&m) == 23219, "wait: 1024 of the stream's frames at 44.1 kHz");
    m.mark = 5000;
    m.pos = 5000 + 882;
    check(hh_wait_us(&m) == 3219, "wait: 142 after 882 of them");
    m.last_lpib = 16384 - 4 * 96;
    check(hh_wait_us(&m) == 2000, "wait: 96 of the DMA's at 48 kHz, which come sooner");
    m.last_lpib = 16384 - 4;
    check(hh_wait_us(&m) == HH_POLL_US, "wait: a millisecond for one");
}

/** row_two's PCMs closed in turn, and port C's monitor going. */
static void row_two_close(void)
{
    hh_stream_close(&two_b);
    check(!M0->stream && hh_stream_position(&two_c) == 1536 && hrtimer_left(&hh_timer) >= 0,
          "two: one's close leaves the other playing");
    check(!hh_cvts[0].assigned && hh_cvts[1].assigned && display_power == 1,
          "two: one's close gives back its converter alone");
    hh_stream_close(&two_c);
    sink2_on = 0;
    acomp_eld_notify(2, -1);
    check(display_power == 0 && hh_pins[3].pcm < 0 && M1->pin < 0 && timer_rests(),
          "two: the monitor's going detaches its PCM");
}

/* The streams of row_three's monitors, port B's, C's and D's. */
static audio_stream_t three_b, three_c, three_d;

/** A third monitor, on port D, attached to the third PCM, whose device is
 * /dev/dsp2, though no stream is open: three PCMs, one for each converter,
 * as Linux makes them on Haswell, open at once, and no fourth. */
static void row_three(void)
{
    sink2_on = 1;
    sink3_on = 1;
    acomp_eld_notify(2, -1);
    acomp_eld_notify(3, -1);
    check(hh_npcms == 3 && hh_dsp_registered[2] && hh_pins[6].eld_valid && hh_pins[6].pcm == 2 &&
              M2->pin == 6 && M1->pin == 3 && M0->pin == 0,
          "three: port D's monitor attached to the third PCM, whose device is there");
    stream_init(&three_b, 48000, AUDIO_S16LE, 4096);
    stream_init(&three_c, 48000, AUDIO_S16LE, 4096);
    stream_init(&three_d, 44100, AUDIO_S16LE, 4096);
    check(hh_open0(&three_b) == 0 && hh_open1(&three_c) == 0 && hh_open2(&three_d) == 0,
          "three: the three PCMs open");
    check(hh_open3(&three_d) == -ENODEV, "three: there is no fourth");
    check(hh_pins[0].cvt == 2 && hh_pins[3].cvt == 3 && hh_pins[6].cvt == 4,
          "three: each PCM takes a converter of its own");
    check(conn_sel[5] == 0 && conn_sel[6] == 1 && conn_sel[7] == 2,
          "three: each pin selects its PCM's converter");
}

/** row_three's PCMs play at once, the third on a descriptor and tag of its
 * own, and close. */
static void row_three_play(void)
{
    check(hh_stream_setup(&three_b) == 0 && hh_stream_setup(&three_c) == 0 &&
              hh_stream_setup(&three_d) == 0,
          "three: all three set up");
    check(hh_stream_start(&three_b) == 0 && hh_stream_start(&three_c) == 0 &&
              hh_stream_start(&three_d) == 0,
          "three: all three start");
    check(M2->sd == 6 && (mm_get(hh_sd(M2, HDA_SD_CTL), 32) >> 20) == 3,
          "three: the third runs on descriptor 6 with tag 3");
    check(streamid[4] == 0x30 && format[4] == 0x4011 && rate_port == 3 && rate_set == 44100,
          "three: its converter has its tag and format, port D's clocks set");
    hh_stream_close(&three_b);
    hh_stream_close(&three_c);
    hh_stream_close(&three_d);
    sink2_on = 0;
    sink3_on = 0;
    acomp_eld_notify(2, -1);
    acomp_eld_notify(3, -1);
    check(display_power == 0 && M1->pin < 0 && M2->pin < 0 && timer_rests(),
          "three: the closes and the monitors' going leave nothing held");
}

/* The bytes fill_transfer gives. */
static uint8_t fill_byte;

/** A transfer of `fill_byte`. */
static void fill_transfer(audio_stream_t *s, uint8_t *buf, size_t size)
{
    (void)s;
    k_memset(buf, fill_byte, size);
}

/** The 16-bit sample `i` of the first PCM's DMA buffer. */
static int dma0(uint32_t i)
{
    return (int16_t)((uint16_t)hh_dma[0][2 * i] | (uint16_t)hh_dma[0][2 * i + 1] << 8);
}

/** A stream of `channels` at 48 kHz in 16 bits, of periods of 256 frames,
 * opened and granted on the first PCM: 1 when both succeed. */
static int open_channels(audio_stream_t *s, int channels)
{
    stream_init(s, 48000, AUDIO_S16LE, (uint32_t)channels * 2u * 256u);
    s->channels = channels;
    return hh_open0(s) == 0 && hh_stream_setup(s) == 0;
}

/** Surround on a converter of eight channels and IGT's sink of two: six
 * asked for are granted and played as two. */
static void row_surround(void)
{
    audio_stream_t s;

    check(open_channels(&s, 6) && M0->chmax == 2 && s.channels == 6 && M0->ch == 2,
          "surround: six asked of a sink of two granted");
    check(!M0->copy && M0->fmt == 0x0011, "surround: the DMA in two");
    hh_stream_close(&s);
}

/* The stream frames many_transfer has given. */
static uint32_t many_frame;

/** A transfer of frames of 128 channels of 32 bits whose sample of channel
 * c in frame f holds, in its top 24 bits, (f % 32768) * 256 + c. */
static void many_transfer(audio_stream_t *s, uint8_t *buf, size_t size)
{
    uint32_t i, c, v;

    (void)s;
    for (i = 0; i + 512u <= (uint32_t)size; i += 512u, many_frame++) {
        for (c = 0; c < 128u; c++) {
            v = (many_frame & 0x7fffu) << 8 | c;
            buf[i + 4u * c] = 0;
            buf[i + 4u * c + 1u] = (uint8_t)v;
            buf[i + 4u * c + 2u] = (uint8_t)(v >> 8);
            buf[i + 4u * c + 3u] = (uint8_t)(v >> 16);
        }
    }
}

/** The 32-bit sample `i` of the first PCM's DMA buffer. */
static uint32_t dma0_32(uint32_t i)
{
    const uint8_t *p = hh_dma[0] + 4u * i;

    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/** Whether the first PCM's ring holds DMA frames `from` to `from` + 1920 of
 * many_transfer's stream at four times their rate: frame g, at g % 1920,
 * holds the first two channels of stream frame 4g. */
static int many_ring_holds(uint32_t from)
{
    uint32_t g, c, at;

    for (g = from; g < from + 1920u; g++) {
        at = g % 1920u;
        for (c = 0; c < 2u; c++) {
            if (dma0_32(2u * at + c) != (((4u * g) & 0x7fffu) << 8 | c) << 8) {
                return 0;
            }
        }
    }
    return 1;
}

/** 128 channels of 32 bits at 192 kHz on IGT's sink, whose LPCM is stereo
 * at 48 kHz at most: the channels and the rate granted, as Linux's OSS
 * layer keeps them, two channels played at 48 kHz in a ring of 40 ms whose
 * stream bytes the caller's buffer is to hold. Served by the tick every
 * 4 ms over two and a half laps of the ring, the DMA has ahead of its place
 * the next 40 ms of the stream in order, each fourth frame's first two
 * channels, so that it never comes round to a period not refilled. */
static void row_many(void)
{
    audio_stream_t s;
    uint32_t k, lpib = 0;
    int ok = 1;

    stream_init(&s, 192000, AUDIO_S32LE, 16384);
    s.channels = 128;
    s.transfer = many_transfer;
    check(hh_open0(&s) == 0 && hh_stream_setup(&s) == 0 && s.channels == 128 && M0->ch == 2 &&
              M0->fmt == 0x0031,
          "many: 128 channels granted, the DMA in two of 24 bits");
    check(s.rate == 192000 && M0->rate == 48000 && s.period_bytes == 16384 && M0->pb == 128 &&
              M0->n == 120 && s.device_periods == 241,
          "many: 192 kHz kept, the DMA at 48 kHz in 120 periods of 128 bytes, 40 ms");
    check((M0->n - 1u) * M0->pb >= 5u * 1536u,
          "many: the periods after the one playing hold five ticks");
    many_frame = 0;
    periods = 0;
    now_ticks = 5000;
    mm_put(hh_sd(M0, HDA_SD_LPIB), 0, 32);
    check(hh_stream_start(&s) == 0 && mm_get(hh_sd(M0, HDA_SD_CBL), 32) == 15360 &&
              many_frame == 7678 && many_ring_holds(0),
          "many: the start fills the ring from the stream's first 7678 frames");
    for (k = 1; k <= 25; k++) {
        now_ticks++;
        lpib = (lpib + 1536u) % 15360u;
        mm_put(hh_sd(M0, HDA_SD_LPIB), lpib, 32);
        serve();
        ok = ok && many_ring_holds(192u * k);
    }
    check(ok, "many: each tick leaves the next 40 ms of the stream ahead of the DMA, in order");
    check(periods == 24 * 25 - 1 && many_frame == 7678 + 25u * 768u,
          "many: the stream's periods told as its frames play");
    hh_stream_close(&s);
    check(display_power == 0, "many: the close leaves nothing held");
}

/* The channels of the frames chan_transfer gives, and the stream bytes it
 * has given. */
static int pat_channels;
static uint32_t pat_off;

/** A transfer of 16-bit frames of `pat_channels` whose sample of channel c
 * in frame f is c * 256 + f % 256. */
static void chan_transfer(audio_stream_t *s, uint8_t *buf, size_t size)
{
    uint32_t i, sample, v;

    (void)s;
    for (i = 0; i < (uint32_t)size; i++, pat_off++) {
        sample = pat_off / 2u;
        v = (sample % (uint32_t)pat_channels) << 8 | (sample / (uint32_t)pat_channels & 0xffu);
        buf[i] = (uint8_t)(pat_off & 1u ? v >> 8 : v);
    }
}

/** On a sink of 7.1 LPCM, as root's write to its ELD file makes it, six
 * channels play as six with 5.1's allocation 0x0b, its slots and its
 * infoframe, as Linux's hdmi_chmap.c gives them. */
static void row_surround_six(void)
{
    static const uint8_t slot51[8] = {0x00, 0x11, 0x24, 0x35, 0x43, 0x52, 0xf6, 0xf7};
    static const uint8_t ai51[9] = {0x84, 0x01, 0x0a, 0x61, 0x05, 0, 0, 0x0b, 0};
    static const char text[] = "sad0_channels 8\nspeakers 4f\n";
    audio_stream_t s;

    check(asound_write(ASOUND_FILE(0, ASOUND_ELD), text, (int)sizeof(text) - 1) == 0 &&
              hh_pins[0].info.sad[0].channels == 8,
          "surround: port B's sink made one of 7.1 LPCM");
    check(open_channels(&s, 6) && M0->chmax == 8 && s.channels == 6 && M0->ch == 6,
          "surround: six channels played as six");
    check(M0->copy && M0->fmt == 0x0015 && M0->pb == 3072, "surround: in periods of whole frames");
    nslots[5] = 0;
    check(hh_stream_start(&s) == 0 && chan_cnt[2] == 5 && memcmp(slots[5], slot51, 8) == 0,
          "surround: six channels counted, 5.1's slots");
    check(memcmp(dip[5], ai51, 9) == 0 && format[2] == 0x0015 &&
              mm_get(hh_sd(M0, HDA_SD_FORMAT), 16) == 0x0015,
          "surround: 5.1's infoframe and the format of six channels");
    check(M0->n == 8 && bdl_ok(M0, 12),
          "surround: eight periods of 3072 bytes in twelve entries, split at four frames' ends");
    hh_stream_close(&s);
}

/** On row_surround_six's sink, three channels play as four, the fourth
 * silent, as Linux's route plugin leaves it, and eight with 7.1's
 * allocation 0x13 and its slots. */
static void row_surround_odd(void)
{
    static const uint8_t slot71[8] = {0x00, 0x11, 0x26, 0x37, 0x43, 0x52, 0x64, 0x75};
    audio_stream_t s;

    fill_byte = 0x40;
    check(open_channels(&s, 3) && s.channels == 3 && M0->ch == 4 && !M0->copy && M0->fmt == 0x0013,
          "surround: three channels played as four");
    s.transfer = fill_transfer;
    check(hh_stream_start(&s) == 0 && dma0(0) == 0x4040 && dma0(2) == 0x4040 && dma0(3) == 0,
          "surround: the three in order, the fourth silent");
    hh_stream_close(&s);
    nslots[5] = 0;
    check(open_channels(&s, 8) && M0->ch == 8 && M0->copy && hh_stream_start(&s) == 0,
          "surround: eight channels played as eight");
    check(chan_cnt[2] == 7 && memcmp(slots[5], slot71, 8) == 0 && dip[5][4] == 7 &&
              dip[5][7] == 0x13,
          "surround: 7.1's allocation, slots and infoframe");
    hh_stream_close(&s);
    check(display_power == 0, "surround: the closes leave nothing held");
}

/** On row_surround_six's sink, sixteen channels are granted and played as
 * eight: of each frame the first eight, the other eight dropped whole, as
 * Linux's route plugin drops them. */
static void row_many_eight(void)
{
    audio_stream_t s;
    uint32_t f, c;
    int ok = 1;

    check(open_channels(&s, 16) && s.channels == 16 && M0->ch == 8 && !M0->copy &&
              M0->fmt == 0x0017,
          "many: sixteen channels granted, eight played");
    s.transfer = chan_transfer;
    pat_channels = 16;
    pat_off = 0;
    check(hh_stream_start(&s) == 0, "many: sixteen channels start");
    for (f = 0; f < 4; f++) {
        for (c = 0; c < 8; c++) {
            ok = ok && dma0(f * 8u + c) == (int)(c << 8 | f);
        }
    }
    check(ok, "many: each DMA frame holds its stream frame's first eight channels");
    hh_stream_close(&s);
    check(display_power == 0, "many: the close leaves nothing held");
}

/** Each PCM's buffer, made at the bind, is 64 scattered frames above 4 GiB
 * on this controller, whose GCAP has 64OK, mapped as one window. */
static void row_dma(void)
{
    check(hh_npcms == 3 && frames_held == 3 * HH_DMA_PAGES && frames_low == 0 && frames_ok(0, 1) &&
              frames_ok(1, 1) && frames_ok(2, 1) && hh_dma[2] != NULL,
          "dma: three buffers of 64 frames, scattered above 4 GiB");
}

/** Forget the buffers the bind made, as a fresh boot has none, and bind
 * again with GCAP `gcap`: the PCMs offered. */
static int rebind(uint32_t gcap)
{
    int k;

    acomp_unregister_display(&disp_dev);
    for (k = 0; k < HH_MAX_PCMS; k++) {
        hh_dma[k] = NULL;
        k_memset(hh_dma_frames[k], 0, sizeof(hh_dma_frames[k]));
    }
    frames_held = 0;
    frames_low = 0;
    windows = 0;
    mm_put(HDA_GCAP, gcap, 16);
    check(acomp_register_display(&disp_ops, &disp_dev) == 0 && hdmi_audio_present(),
          "dma: the display binds again");
    return hh_npcms;
}

/** Without GCAP's 64OK the frames come from below 4 GiB; a bind whose
 * frames run out part way through the second PCM's buffer, or whose window
 * cannot be mapped, gives back what it took and offers only the PCMs that
 * have a buffer. */
static void row_dma_limits(void)
{
    audio_stream_t s;

    check(rebind(0x4400) == 3 && frames_low == 3 * HH_DMA_PAGES && frames_ok(0, 0) &&
              frames_ok(1, 0) && frames_ok(2, 0),
          "dma: without 64OK every frame lies below 4 GiB");
    stream_init(&s, 48000, AUDIO_S16LE, 4096);
    check(hh_open0(&s) == 0 && hh_stream_setup(&s) == 0 && hh_stream_start(&s) == 0 &&
              bdl_ok(M0, M0->n) && mm_get(hh_sd(M0, HDA_SD_BDPU), 32) == 0 &&
              hh_bdl[0][0].addr_high == 0,
          "dma: and the descriptor list points below it");
    hh_stream_close(&s);
    frames_left = HH_DMA_PAGES + 36;
    check(rebind(0x4401) == 1 && frames_held == HH_DMA_PAGES && hh_dma[0] && !hh_dma[1] &&
              hh_dma_frames[1][0] == 0,
          "dma: frames gone part way: one PCM, the second's 36 frames given back");
    frames_left = -1;
    map_fails = 1;
    check(rebind(0x4401) == 0 && frames_held == 0 && !hh_dma[0],
          "dma: no window: no PCM, every frame given back");
    map_fails = 0;
    check(rebind(0x4401) == 3 && frames_held == 3 * HH_DMA_PAGES,
          "dma: memory back: the three PCMs again");
}

/** The display going unbinds the card. */
static void row_unbind(void)
{
    acomp_unregister_display(&disp_dev);
    check(!hdmi_audio_present() && hdmi_audio_eld_count() == 0 &&
              asound_text(1, NULL, 0) == -ENOENT && asound_card_count() == 0 &&
              strstr(proc(0), "no soundcards") != NULL,
          "unbind: the card goes with the display");
}

int main(void)
{
    row_bind();
    row_proc();
    row_stream();
    row_play();
    row_wide();
    row_notify();
    row_two();
    row_two_play();
    row_two_close();
    row_wait();
    row_three();
    row_three_play();
    row_surround();
    row_many();
    row_surround_six();
    row_surround_odd();
    row_many_eight();
    row_dma();
    row_dma_limits();
    row_unbind();
    if (failures == 0) {
        printf("hdmi-audio-test: ok\n");
    }
    return failures != 0;
}

/* ---- the kernel's functions the driver calls ---- */

void klog(int level, const char *component, const char *fmt, ...)
{
    (void)level;
    (void)component;
    (void)fmt;
}

void k_udelay(uint32_t us)
{
    (void)us;
}

void arch_dma_flush(const volatile void *p, size_t len)
{
    (void)p;
    (void)len;
}

uint64_t rtc_ticks_now(void)
{
    return now_ticks;
}

int64_t rtc_monotonic_ns(void)
{
    return now_ns;
}

uint64_t arch_cycles(void)
{
    return 0;
}

uint64_t bkl_tick_charge(int part, uint64_t start)
{
    (void)part;
    return start;
}

uint8_t pci_read_config8(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset)
{
    (void)bus;
    (void)device;
    (void)function;
    return offset == HH_PCI_TCSEL ? 0x07 : 0;
}

uint16_t pci_read_config16(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset)
{
    (void)bus;
    (void)device;
    (void)function;
    return offset == HH_PCI_DEVC ? HH_DEVC_NOSNOOP : 0;
}

static uint8_t tcsel = 0xff;
static uint16_t devc = 0xffff;

void pci_write_config8(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset, uint8_t value)
{
    (void)bus;
    (void)device;
    (void)function;
    if (offset == HH_PCI_TCSEL) {
        tcsel = value;
    }
}

void pci_write_config16(uint8_t bus, uint8_t device, uint8_t function, uint8_t offset,
                        uint16_t value)
{
    (void)bus;
    (void)device;
    (void)function;
    if (offset == HH_PCI_DEVC) {
        devc = value;
    }
}

bool pci_find_device_skip(uint8_t class_code, uint8_t subclass, pci_device_t *skip_dev,
                          pci_device_t *out)
{
    (void)class_code;
    (void)subclass;
    if (skip_dev) {
        return false;
    }
    k_memset(out, 0, sizeof(*out));
    out->vendor_id = 0x8086;
    out->device_id = 0x0c0c;
    out->device = 3;
    out->irq = 11;
    return true;
}

/* The analog card hda.c drives, NULL for none, as most rows have it. */
static const pci_device_t *analog_card;

/** The analog card, as hda.c gives it to /proc/asound. */
int hda_card(pci_device_t *out)
{
    if (analog_card && out) {
        *out = *analog_card;
    }
    return analog_card != NULL;
}

/** BAR0 of the display's controller, 00:03.0, or of the PCH's, 00:1b.0. */
uint64_t pci_bar_address64(const pci_device_t *dev, int i)
{
    (void)i;
    return dev->device == 0x1b ? 0xf7e30000u : 0xf7e34000u;
}

/* The function's power state, D0 unless a row sets the firmware's D3hot;
 * whether its header was saved before a change of state and written back
 * after; and the decodes enabled while it was not in D0. */
static int pci_d_state;
static int pci_saved, pci_restored, pci_enabled_asleep;

int pci_power_state(const pci_device_t *dev)
{
    (void)dev;
    return pci_d_state;
}

int pci_set_power_state(const pci_device_t *dev, int state)
{
    (void)dev;
    pci_d_state = state;
    return 0;
}

void pci_save_state(const pci_device_t *dev, struct pci_saved_state *st)
{
    (void)dev;
    (void)st;
    pci_saved = pci_d_state != PCI_D0;
}

void pci_restore_state(const pci_device_t *dev, const struct pci_saved_state *st)
{
    (void)dev;
    (void)st;
    pci_restored = pci_saved && pci_d_state == PCI_D0;
}

void pci_enable_memory_space(pci_device_t *dev)
{
    (void)dev;
    pci_enabled_asleep += pci_d_state != PCI_D0;
}

void pci_enable_bus_master(pci_device_t *dev)
{
    (void)dev;
    pci_enabled_asleep += pci_d_state != PCI_D0;
}

int32_t devfs_node_register(struct devfs_node *node)
{
    (void)node;
    return 0;
}

void devfs_node_unregister(struct devfs_node *node)
{
    (void)node;
}

int32_t dspdev_open_driver(fd_entry_t *e, int flags, struct audio_driver *drv)
{
    (void)e;
    (void)flags;
    (void)drv;
    return 0;
}

int32_t dspdev_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    (void)e;
    (void)buf;
    (void)count;
    return 0;
}

int32_t dspdev_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    (void)e;
    (void)buf;
    (void)count;
    return 0;
}

short dspdev_poll(fd_entry_t *e, short events, struct wait_queue **wq)
{
    (void)e;
    (void)events;
    (void)wq;
    return 0;
}

int32_t dspdev_ioctl(fd_entry_t *e, uint32_t request, uintptr_t arg)
{
    (void)e;
    (void)request;
    (void)arg;
    return 0;
}

void dspdev_close(fd_entry_t *e)
{
    (void)e;
}
