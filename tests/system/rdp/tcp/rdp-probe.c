/*
 * rdp-probe.c: a client of Rach2's RDP server for its tests: FreeRDP's
 * client library with its standard command line, a screen in memory, a
 * sound card and a microphone of its own, and a script of actions and
 * checks.
 *
 * Usage: rdp-probe [-p] [-c] [-e COMMAND]... [--] FREERDP-OPTIONS...
 *
 * With -c the client has the Core Input channel, which FreeRDP's client does
 * not, and sends its keyboard and pointer there once the server takes it, as
 * Windows' client does.
 *
 * The commands run in order once the client is connected; rdp-probe exits
 * 0 when every check passed, 1 at the first that failed, 2 when the
 * connection failed, with FreeRDP's name of the error on stderr, and 3 for
 * a bad command line. Times are milliseconds. With -p a check waits for
 * what it names until the connection ends, whatever time it is given, so
 * that a busy host fails none; `wait` and `nomic` keep theirs. The commands:
 *
 *   frame [MS]             wait for the next frame drawn
 *   wait MS                go on serving the connection for MS
 *   key CODE...            press and release keys by scan code, hexadecimal,
 *                          e0 before a code for its extended form (e0x48)
 *   press CODE, release CODE  one half of a key, for a modifier
 *   chord CODE...          press the keys in order and release them in
 *                          reverse, as Ctrl+C is 1d 2e
 *   unicode TEXT           type TEXT by its characters' codes
 *   move X Y               move the pointer
 *   click X Y [BUTTON]     click left, right or middle at (X, Y)
 *   clicks N X Y DX        click N times from (X, Y), DX further right each
 *                          time, serving nothing between, so that frames
 *                          pile up at the server
 *   wheel N                turn the wheel N notches, down when positive
 *   clip TEXT              copy TEXT on the client
 *   clip-read              wait until the server asked for the client's text
 *   expect-clip TEXT [MS]  wait until the server's clipboard reached TEXT
 *   pixel X Y RRGGBB [MS]  wait until the screen has that colour there,
 *                          each channel within 24
 *   size W H [MS]          wait until the desktop is W by H
 *   resize W H             ask for a new size, as a window does
 *   sound [MS]             wait until the server's sound plays
 *   mic [MS]               wait until the server opened the microphone
 *                          and took a second of it
 *   nomic MS               fail if the server opens the microphone in MS
 *   save FILE              write the screen as a PPM
 *   like FILE              fail unless the screen shows what the picture in
 *                          FILE, one that save wrote, does: in each square
 *                          of 16 pixels at most 16 stray by more than 96,
 *                          which a lost letter or mark exceeds
 *   until FILE TEXT        wait until a line of FILE, a log, holds TEXT
 *   run COMMAND            run a shell command and fail when it fails
 *   core-input [MS]        wait until the server took the Core Input channel
 *   reconnected [MS]       wait until the client reconnected by itself
 *   end [ERRINFO] [MS]     wait until the server ends the connection,
 *                          with that reason when given
 */

#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <freerdp/addin.h>
#include <freerdp/channels/channels.h>
#include <freerdp/client/audin.h>
#include <freerdp/client/channels.h>
#include <freerdp/client/cliprdr.h>
#include <freerdp/client/cmdline.h>
#include <freerdp/client/disp.h>
#include <freerdp/client/rdpsnd.h>
#include <freerdp/dvc.h>
#include <freerdp/freerdp.h>
#include <freerdp/gdi/gdi.h>
#include <freerdp/scancode.h>
#include <winpr/string.h>
#include <winpr/synch.h>
#include <winpr/user.h>

#define MAX_COMMANDS 256
#define DEFAULT_MS   10000
#define PIXEL_SLACK  24 /* the difference a channel of a pixel may have */
#define LIKE_SIDE    16 /* the squares that `like` compares, */
#define LIKE_SLACK   96 /* the difference past which a pixel of one strays, */
#define LIKE_PIXELS  16 /* and how many may, at the edges of coded text */

/** The client's state, FreeRDP's client context first. */
struct probe {
    rdpClientContext common;
    CliprdrClientContext *clip;
    DispClientContext *disp;
    char *clip_out;  /* the client's clipboard, UTF-8 */
    char *clip_in;   /* the server's, as last fetched */
    int clip_ready;  /* the server's channel said it is ready */
    int clip_read;   /* the server fetched the text of the last copy */
    uint64_t frames; /* frames drawn */
    uint64_t reconnects;
    int ended; /* the server ended the connection */
};

/* Counted on the channels' threads. */
static uint64_t sound_bytes;
static int mic_open;
static uint64_t mic_bytes;

static struct probe *probe;
static const char *cmds[MAX_COMMANDS];
static int ncmds;
static int patient;    /* -p: the checks have no time limit */
static int core_input; /* -c: the client has the Core Input channel */

/** Milliseconds of the monotonic clock. */
static uint64_t now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/** Report a failed check and exit 1. */
static void fail(const char *fmt, ...)
{
    va_list ap;

    fprintf(stderr, "rdp-probe: fail: ");
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(1);
}

/* The sound card: it counts the bytes the server plays. */

/** Every PCM format plays here. */
static BOOL snd_format_supported(rdpsndDevicePlugin *d, const AUDIO_FORMAT *f)
{
    (void)d;
    return f->wFormatTag == WAVE_FORMAT_PCM;
}

/** Open the card in any format; nothing is played aloud. */
static BOOL snd_open(rdpsndDevicePlugin *d, const AUDIO_FORMAT *f, UINT32 latency)
{
    (void)d;
    (void)f;
    (void)latency;
    return TRUE;
}

/** Take any volume. */
static BOOL snd_set_volume(rdpsndDevicePlugin *d, UINT32 v)
{
    (void)d;
    (void)v;
    return TRUE;
}

/** Count audio packets that carry samples other than silence. */
static UINT snd_play(rdpsndDevicePlugin *d, const BYTE *data, size_t size)
{
    size_t i;

    (void)d;
    for (i = 0; i < size; i++)
        if (data[i]) {
            __atomic_add_fetch(&sound_bytes, size, __ATOMIC_SEQ_CST);
            break;
        }
    return CHANNEL_RC_OK;
}

/** Close the card; it holds nothing. */
static void snd_close(rdpsndDevicePlugin *d)
{
    (void)d;
}

/** Free the card. */
static void snd_free(rdpsndDevicePlugin *d)
{
    free(d);
}

/** The sound card's entry, for /sound:sys:probe. */
static UINT VCAPITYPE snd_entry(PFREERDP_RDPSND_DEVICE_ENTRY_POINTS ep)
{
    rdpsndDevicePlugin *d = calloc(1, sizeof(*d));

    if (!d)
        return CHANNEL_RC_NO_MEMORY;
    d->FormatSupported = snd_format_supported;
    d->Open = snd_open;
    d->SetVolume = snd_set_volume;
    d->Play = snd_play;
    d->Close = snd_close;
    d->Free = snd_free;
    ep->pRegisterRdpsndDevice(ep->rdpsnd, d);
    return CHANNEL_RC_OK;
}

/* The microphone: a 440 Hz tone, 20 ms a packet, while the server has it
 * open. */

/** The microphone, FreeRDP's device first. */
struct mic {
    IAudinDevice dev;
    AudinReceive receive;
    void *user;
    AUDIO_FORMAT format;
    pthread_t thread;
    int running;
};

/** Send the tone, a packet every 20 ms, until the server closes. */
static void *mic_thread(void *arg)
{
    struct mic *m = arg;
    int16_t pcm[960 * 2];
    unsigned phase = 0, i;

    while (__atomic_load_n(&m->running, __ATOMIC_SEQ_CST)) {
        unsigned ch = m->format.nChannels ? m->format.nChannels : 1;
        unsigned frames = m->format.nSamplesPerSec / 50, n = frames * ch;

        if (n > sizeof(pcm) / sizeof(pcm[0]))
            n = sizeof(pcm) / sizeof(pcm[0]);
        for (i = 0; i < n; i++)
            pcm[i] = (int16_t)(((phase++ / ch) % 109) < 54 ? 4000 : -4000);
        if (m->receive(&m->format, (const BYTE *)pcm, n * 2, m->user) == CHANNEL_RC_OK)
            __atomic_add_fetch(&mic_bytes, n * 2, __ATOMIC_SEQ_CST);
        usleep(20000);
    }
    return NULL;
}

/** Start the tone when the server opens the microphone. */
static UINT mic_open_dev(IAudinDevice *dev, AudinReceive receive, void *user)
{
    struct mic *m = (struct mic *)dev;

    m->receive = receive;
    m->user = user;
    m->running = 1;
    __atomic_store_n(&mic_open, 1, __ATOMIC_SEQ_CST);
    return pthread_create(&m->thread, NULL, mic_thread, m) == 0 ? CHANNEL_RC_OK
                                                                : ERROR_INTERNAL_ERROR;
}

/** 16-bit PCM is what this microphone makes. */
static BOOL mic_format_supported(IAudinDevice *dev, const AUDIO_FORMAT *f)
{
    (void)dev;
    return f->wFormatTag == WAVE_FORMAT_PCM && f->wBitsPerSample == 16;
}

/** Keep the format the server chose. */
static UINT mic_set_format(IAudinDevice *dev, const AUDIO_FORMAT *f, UINT32 frames)
{
    struct mic *m = (struct mic *)dev;

    (void)frames;
    m->format = *f;
    return CHANNEL_RC_OK;
}

/** Stop the tone. */
static UINT mic_close(IAudinDevice *dev)
{
    struct mic *m = (struct mic *)dev;

    if (__atomic_exchange_n(&m->running, 0, __ATOMIC_SEQ_CST))
        pthread_join(m->thread, NULL);
    return CHANNEL_RC_OK;
}

/** Stop the tone and free the device. */
static UINT mic_free(IAudinDevice *dev)
{
    mic_close(dev);
    free(dev);
    return CHANNEL_RC_OK;
}

/** The microphone's entry, for /microphone:sys:probe. */
static UINT VCAPITYPE mic_entry(PFREERDP_AUDIN_DEVICE_ENTRY_POINTS ep)
{
    struct mic *m = calloc(1, sizeof(*m));

    if (!m)
        return CHANNEL_RC_NO_MEMORY;
    m->dev.Open = mic_open_dev;
    m->dev.FormatSupported = mic_format_supported;
    m->dev.SetFormat = mic_set_format;
    m->dev.Close = mic_close;
    m->dev.Free = mic_free;
    return ep->pRegisterAudinDevice(ep->plugin, &m->dev);
}

/* The Core Input channel ([MS-RDPECI]): once the server answered, the events
 * that FreeRDP's client would send on the main connection go there. */

#define CORE_INPUT "Microsoft::Windows::RDS::CoreInput"

/** The channel's plug-in, the interfaces that FreeRDP calls first. */
static struct core {
    IWTSPlugin plugin;
    IWTSListenerCallback listener;
    IWTSVirtualChannelCallback callback;
    IWTSVirtualChannel *channel;
    rdpInput saved; /* the main connection's way, for when the channel goes */
    int ready;
} core;

/** Send one event: its type and flags in a byte, then its fields. */
static BOOL core_send(unsigned type, unsigned flags, const void *fields, size_t len)
{
    BYTE m[16] = {0x03, 0x03, 1, 0};

    m[4] = (BYTE)(type << 5 | flags);
    memcpy(m + 5, fields, len);
    return core.channel->Write(core.channel, (ULONG)(5 + len), m, NULL) == CHANNEL_RC_OK;
}

/** The channel's flags of a key, from the main connection's. */
static unsigned core_flags(UINT16 f)
{
    return (f & KBD_FLAGS_RELEASE ? 1u : 0) | (f & KBD_FLAGS_EXTENDED ? 2u : 0) |
           (f & KBD_FLAGS_EXTENDED1 ? 4u : 0);
}

/** Send a key by its scan code. */
static BOOL core_key(rdpInput *in, UINT16 flags, UINT8 code)
{
    (void)in;
    return core_send(0, core_flags(flags), &code, 1);
}

/** Send a key by its character. */
static BOOL core_unicode(rdpInput *in, UINT16 flags, UINT16 code)
{
    (void)in;
    return core_send(4, core_flags(flags), &code, 2);
}

/** Send a pointer's event. */
static BOOL core_mouse(rdpInput *in, UINT16 flags, UINT16 x, UINT16 y)
{
    UINT16 f[3] = {flags, x, y};

    (void)in;
    return core_send(1, 0, f, sizeof(f));
}

/** The server's answer: from now on the input goes by the channel. */
static UINT core_received(IWTSVirtualChannelCallback *cb, wStream *s)
{
    rdpInput *in = probe->common.context.input;
    const BYTE *p = Stream_ConstPointer(s);

    (void)cb;
    if (Stream_GetRemainingLength(s) < 4 || p[0] != 0x03 || p[1] != 0x02 || core.ready)
        return CHANNEL_RC_OK;
    core.saved = *in;
    in->KeyboardEvent = core_key;
    in->UnicodeKeyboardEvent = core_unicode;
    in->MouseEvent = core_mouse;
    __atomic_store_n(&core.ready, 1, __ATOMIC_SEQ_CST);
    return CHANNEL_RC_OK;
}

/** The channel is open: ask the server to take input there. */
static UINT core_open(IWTSVirtualChannelCallback *cb)
{
    static const BYTE request[16] = {0x03, 0x01, 0, 0, 0, 1, 0, 1};

    (void)cb;
    return core.channel->Write(core.channel, sizeof(request), request, NULL);
}

/** The channel went: the input goes by the main connection again. */
static UINT core_closed(IWTSVirtualChannelCallback *cb)
{
    rdpInput *in = probe->common.context.input;

    (void)cb;
    if (__atomic_exchange_n(&core.ready, 0, __ATOMIC_SEQ_CST)) {
        in->KeyboardEvent = core.saved.KeyboardEvent;
        in->UnicodeKeyboardEvent = core.saved.UnicodeKeyboardEvent;
        in->MouseEvent = core.saved.MouseEvent;
    }
    core.channel = NULL;
    return CHANNEL_RC_OK;
}

/** The server opens the channel: take it. */
static UINT core_accept(IWTSListenerCallback *l, IWTSVirtualChannel *channel, BYTE *data,
                        BOOL *accept, IWTSVirtualChannelCallback **cb)
{
    (void)l;
    (void)data;
    core.channel = channel;
    core.callback.OnDataReceived = core_received;
    core.callback.OnOpen = core_open;
    core.callback.OnClose = core_closed;
    *accept = TRUE;
    *cb = &core.callback;
    return CHANNEL_RC_OK;
}

/** Listen for the server's opening of the channel. */
static UINT core_initialize(IWTSPlugin *plugin, IWTSVirtualChannelManager *m)
{
    IWTSListener *listener = NULL;

    (void)plugin;
    core.listener.OnNewChannelConnection = core_accept;
    return m->CreateListener(m, CORE_INPUT, 0, &core.listener, &listener);
}

/** The end of the plug-in, which is static. */
static UINT core_terminated(IWTSPlugin *plugin)
{
    (void)plugin;
    return CHANNEL_RC_OK;
}

/** The channel's entry, named by main() among the dynamic channels. */
static UINT VCAPITYPE core_entry(IDRDYNVC_ENTRY_POINTS *ep)
{
    core.plugin.Initialize = core_initialize;
    core.plugin.Terminated = core_terminated;
    return ep->RegisterPlugin(ep, "coreinput", &core.plugin);
}

/** FreeRDP's lookup of add-ins: the probe's devices, then the built-in ones. */
static PVIRTUALCHANNELENTRY addins(LPCSTR name, LPCSTR subsystem, LPCSTR type, DWORD flags)
{
    if (strcmp(name, "coreinput") == 0)
        return (PVIRTUALCHANNELENTRY)core_entry;
    if (subsystem && strcmp(subsystem, "probe") == 0) {
        if (strcmp(name, "rdpsnd") == 0)
            return (PVIRTUALCHANNELENTRY)snd_entry;
        if (strcmp(name, "audin") == 0)
            return (PVIRTUALCHANNELENTRY)mic_entry;
    }
    return freerdp_channels_load_static_addin_entry(name, subsystem, type, flags);
}

/* The clipboard: text in both directions. */

/** Offer the client's clipboard, text when it has some. */
static UINT clip_send_list(CliprdrClientContext *clip)
{
    CLIPRDR_FORMAT format = {.formatId = CF_UNICODETEXT};
    CLIPRDR_FORMAT_LIST list;

    memset(&list, 0, sizeof(list));
    list.common.msgType = CB_FORMAT_LIST;
    list.numFormats = probe->clip_out ? 1 : 0;
    list.formats = &format;
    return clip->ClientFormatList(clip, &list);
}

/** The server's channel is ready: say what this client has. */
static UINT clip_monitor_ready(CliprdrClientContext *clip, const CLIPRDR_MONITOR_READY *r)
{
    CLIPRDR_GENERAL_CAPABILITY_SET general;
    CLIPRDR_CAPABILITIES caps;
    UINT rc;

    (void)r;
    memset(&general, 0, sizeof(general));
    general.capabilitySetType = CB_CAPSTYPE_GENERAL;
    general.capabilitySetLength = 12;
    general.version = CB_CAPS_VERSION_2;
    general.generalFlags = CB_USE_LONG_FORMAT_NAMES;
    memset(&caps, 0, sizeof(caps));
    caps.cCapabilitiesSets = 1;
    caps.capabilitySets = (CLIPRDR_CAPABILITY_SET *)&general;
    rc = clip->ClientCapabilities(clip, &caps);
    if (rc != CHANNEL_RC_OK)
        return rc;
    probe->clip_ready = 1;
    return clip_send_list(clip);
}

/** The server's clipboard capabilities; text needs none. */
static UINT clip_server_caps(CliprdrClientContext *clip, const CLIPRDR_CAPABILITIES *caps)
{
    (void)clip;
    (void)caps;
    return CHANNEL_RC_OK;
}

/** The server copied: fetch its text at once. */
static UINT clip_server_list(CliprdrClientContext *clip, const CLIPRDR_FORMAT_LIST *list)
{
    CLIPRDR_FORMAT_LIST_RESPONSE r;
    CLIPRDR_FORMAT_DATA_REQUEST q;
    UINT32 i;
    UINT rc;

    memset(&r, 0, sizeof(r));
    r.common.msgType = CB_FORMAT_LIST_RESPONSE;
    r.common.msgFlags = CB_RESPONSE_OK;
    rc = clip->ClientFormatListResponse(clip, &r);
    if (rc != CHANNEL_RC_OK)
        return rc;
    for (i = 0; i < list->numFormats; i++)
        if (list->formats[i].formatId == CF_UNICODETEXT) {
            memset(&q, 0, sizeof(q));
            q.common.msgType = CB_FORMAT_DATA_REQUEST;
            q.requestedFormatId = CF_UNICODETEXT;
            return clip->ClientFormatDataRequest(clip, &q);
        }
    return CHANNEL_RC_OK;
}

/** The server took this client's list. */
static UINT clip_list_response(CliprdrClientContext *clip, const CLIPRDR_FORMAT_LIST_RESPONSE *r)
{
    (void)clip;
    (void)r;
    return CHANNEL_RC_OK;
}

/** The server's text came. */
static UINT clip_server_data(CliprdrClientContext *clip, const CLIPRDR_FORMAT_DATA_RESPONSE *r)
{
    size_t wlen = r->common.dataLen / sizeof(WCHAR), len = 0;

    (void)clip;
    if (r->common.msgFlags != CB_RESPONSE_OK || !r->requestedFormatData)
        return CHANNEL_RC_OK;
    while (wlen && ((const WCHAR *)r->requestedFormatData)[wlen - 1] == 0)
        wlen--;
    free(probe->clip_in);
    probe->clip_in =
        wlen ? ConvertWCharNToUtf8Alloc((const WCHAR *)r->requestedFormatData, wlen, &len)
             : strdup("");
    return CHANNEL_RC_OK;
}

/** The server pastes this client's text. */
static UINT clip_server_request(CliprdrClientContext *clip, const CLIPRDR_FORMAT_DATA_REQUEST *q)
{
    CLIPRDR_FORMAT_DATA_RESPONSE r;
    WCHAR *w = NULL;
    size_t wlen = 0;
    UINT rc;

    memset(&r, 0, sizeof(r));
    r.common.msgType = CB_FORMAT_DATA_RESPONSE;
    r.common.msgFlags = CB_RESPONSE_FAIL;
    if (q->requestedFormatId == CF_UNICODETEXT && probe->clip_out) {
        w = ConvertUtf8ToWCharAlloc(probe->clip_out, &wlen);
        if (w) {
            r.common.msgFlags = CB_RESPONSE_OK;
            r.common.dataLen = (UINT32)((wlen + 1) * sizeof(WCHAR));
            r.requestedFormatData = (const BYTE *)w;
        }
    }
    rc = clip->ClientFormatDataResponse(clip, &r);
    if (w && rc == CHANNEL_RC_OK)
        probe->clip_read = 1;
    free(w);
    return rc;
}

/** A channel connected: keep the clipboard and the display, and let
 * FreeRDP's client code take the rest, the graphics pipeline among them. */
static void on_channel_connected(void *ctx, const ChannelConnectedEventArgs *e)
{
    if (strcmp(e->name, CLIPRDR_SVC_CHANNEL_NAME) == 0) {
        CliprdrClientContext *clip = e->pInterface;

        clip->custom = ctx;
        clip->MonitorReady = clip_monitor_ready;
        clip->ServerCapabilities = clip_server_caps;
        clip->ServerFormatList = clip_server_list;
        clip->ServerFormatListResponse = clip_list_response;
        clip->ServerFormatDataResponse = clip_server_data;
        clip->ServerFormatDataRequest = clip_server_request;
        probe->clip = clip;
        return;
    }
    if (strcmp(e->name, DISP_DVC_CHANNEL_NAME) == 0)
        probe->disp = e->pInterface;
    freerdp_client_OnChannelConnectedEventHandler(ctx, e);
}

/** A channel went: forget the clipboard and the display. */
static void on_channel_disconnected(void *ctx, const ChannelDisconnectedEventArgs *e)
{
    if (strcmp(e->name, CLIPRDR_SVC_CHANNEL_NAME) == 0) {
        probe->clip = NULL;
        return;
    }
    if (strcmp(e->name, DISP_DVC_CHANNEL_NAME) == 0)
        probe->disp = NULL;
    freerdp_client_OnChannelDisconnectedEventHandler(ctx, e);
}

/** Count a frame drawn. */
static BOOL on_end_paint(rdpContext *ctx)
{
    (void)ctx;
    probe->frames++;
    return TRUE;
}

/** The desktop changed size. */
static BOOL on_desktop_resize(rdpContext *ctx)
{
    return gdi_resize(ctx->gdi, freerdp_settings_get_uint32(ctx->settings, FreeRDP_DesktopWidth),
                      freerdp_settings_get_uint32(ctx->settings, FreeRDP_DesktopHeight));
}

/** Before connecting: watch the channels as they connect. */
static BOOL on_pre_connect(freerdp *instance)
{
    rdpContext *ctx = instance->context;

    if (PubSub_SubscribeChannelConnected(ctx->pubSub, on_channel_connected) < 0 ||
        PubSub_SubscribeChannelDisconnected(ctx->pubSub, on_channel_disconnected) < 0)
        return FALSE;
    return TRUE;
}

/** Once connected: a screen in memory, and count its frames. */
static BOOL on_post_connect(freerdp *instance)
{
    rdpContext *ctx = instance->context;

    if (!gdi_init(instance, PIXEL_FORMAT_BGRX32))
        return FALSE;
    ctx->update->EndPaint = on_end_paint;
    ctx->update->DesktopResize = on_desktop_resize;
    return TRUE;
}

/** Free the screen. */
static void on_post_disconnect(freerdp *instance)
{
    gdi_free(instance);
}

/** Accept the certificate when the command line said to; else FreeRDP's
 * own rules, /cert:ignore and the fingerprints, decide before this. */
static DWORD on_verify(freerdp *instance, const char *host, UINT16 port, const char *cn,
                       const char *subject, const char *issuer, const char *fingerprint,
                       DWORD flags)
{
    (void)instance;
    (void)port;
    (void)cn;
    (void)subject;
    (void)issuer;
    (void)fingerprint;
    (void)flags;
    fprintf(stderr, "rdp-probe: %s: the certificate is not trusted\n", host);
    return 0;
}

/** Set the instance's callbacks. */
static BOOL probe_new(freerdp *instance, rdpContext *ctx)
{
    (void)ctx;
    instance->PreConnect = on_pre_connect;
    instance->PostConnect = on_post_connect;
    instance->PostDisconnect = on_post_disconnect;
    instance->VerifyCertificateEx = on_verify;
    return TRUE;
}

/** Free the client; the context holds nothing of its own yet. */
static void probe_free(freerdp *instance, rdpContext *ctx)
{
    (void)instance;
    (void)ctx;
}

/** Start the client; main() connects. */
static int probe_start(rdpContext *ctx)
{
    (void)ctx;
    return 0;
}

/** Stop the client. */
static int probe_stop(rdpContext *ctx)
{
    (void)ctx;
    return 0;
}

/**
 * Serve the connection until `done` says so or `ms` pass. Returns 1 when
 * done, 0 at the time, -1 when the connection ended.
 */
static int pump(int (*done)(const void *), const void *arg, uint64_t ms)
{
    freerdp *instance = probe->common.context.instance;
    rdpContext *ctx = &probe->common.context;
    uint64_t end = now_ms() + ms;

    for (;;) {
        HANDLE h[MAXIMUM_WAIT_OBJECTS];
        DWORD n;
        uint64_t now = now_ms();

        if (done && done(arg))
            return 1;
        if (now >= end)
            return 0;
        if (freerdp_shall_disconnect_context(ctx)) {
            probe->ended = 1;
            return -1;
        }
        n = freerdp_get_event_handles(ctx, h, MAXIMUM_WAIT_OBJECTS);
        if (n == 0)
            return -1;
        WaitForMultipleObjects(n, h, FALSE, (DWORD)(end - now < 50 ? end - now : 50));
        if (!freerdp_check_event_handles(ctx)) {
            if (freerdp_settings_get_bool(ctx->settings, FreeRDP_AutoReconnectionEnabled) &&
                client_auto_reconnect_ex(instance, NULL)) {
                probe->reconnects++;
                continue;
            }
            probe->ended = 1;
            return -1;
        }
    }
}

/** Whether a frame was drawn past the count in `arg`. */
static int frames_past(const void *arg)
{
    return probe->frames > *(const uint64_t *)arg;
}

/** Whether sound came past the count in `arg`. */
static int bytes_past(const void *arg)
{
    return __atomic_load_n(&sound_bytes, __ATOMIC_SEQ_CST) > *(const uint64_t *)arg;
}

/** Whether the server opened the microphone and took a second of it. */
static int mic_taken(const void *arg)
{
    (void)arg;
    return __atomic_load_n(&mic_open, __ATOMIC_SEQ_CST) &&
           __atomic_load_n(&mic_bytes, __ATOMIC_SEQ_CST) >= 96000;
}

/** Whether the server opened the microphone. */
static int mic_opened(const void *arg)
{
    (void)arg;
    return __atomic_load_n(&mic_open, __ATOMIC_SEQ_CST);
}

/** Whether the server's clipboard holds the text `arg`. */
static int clip_is(const void *arg)
{
    return probe->clip_in && strcmp(probe->clip_in, arg) == 0;
}

/** Whether the server took the text the client offered. */
static int clip_was_read(const void *arg)
{
    (void)arg;
    return probe->clip_read;
}

/** Whether the server took the Core Input channel. */
static int core_ready(const void *arg)
{
    (void)arg;
    return __atomic_load_n(&core.ready, __ATOMIC_SEQ_CST);
}

/** Whether the client reconnected past the count in `arg`. */
static int reconnected(const void *arg)
{
    return probe->reconnects > *(const uint64_t *)arg;
}

/** A pixel of the screen, as 0xRRGGBB, or -1 outside it. */
static long pixel_at(int x, int y)
{
    rdpGdi *gdi = probe->common.context.gdi;
    const BYTE *p;

    if (!gdi || x < 0 || y < 0 || x >= (int)gdi->width || y >= (int)gdi->height)
        return -1;
    p = gdi->primary_buffer + (size_t)y * gdi->stride + (size_t)x * 4;
    return (long)p[2] << 16 | (long)p[1] << 8 | p[0];
}

/** A colour wanted at a place of the screen. */
struct pixel_want {
    int x, y;
    long rgb;
};

/** Whether the screen has about the colour `arg` wants. */
static int pixel_is(const void *arg)
{
    const struct pixel_want *w = arg;
    long got = pixel_at(w->x, w->y);
    int shift;

    if (got < 0)
        return 0;
    /* H.264 and Progressive are lossy; a channel may stray a little. */
    for (shift = 0; shift < 24; shift += 8)
        if (labs(((got >> shift) & 0xff) - ((w->rgb >> shift) & 0xff)) > PIXEL_SLACK)
            return 0;
    return 1;
}

/** Whether the screen has the size `arg`, two ints, wants. */
static int size_is(const void *arg)
{
    const int *wh = arg;
    rdpGdi *gdi = probe->common.context.gdi;

    return gdi && (int)gdi->width == wh[0] && (int)gdi->height == wh[1];
}

/** Write the screen as a binary PPM. */
static void save_ppm(const char *path)
{
    rdpGdi *gdi = probe->common.context.gdi;
    FILE *fp = fopen(path, "wb");
    INT32 x, y;

    if (!fp || !gdi)
        fail("save %s: %s", path, fp ? "no screen" : strerror(errno));
    fprintf(fp, "P6\n%d %d\n255\n", gdi->width, gdi->height);
    for (y = 0; y < gdi->height; y++)
        for (x = 0; x < gdi->width; x++) {
            const BYTE *p = gdi->primary_buffer + (size_t)y * gdi->stride + (size_t)x * 4;

            fputc(p[2], fp);
            fputc(p[1], fp);
            fputc(p[0], fp);
        }
    if (fclose(fp) != 0)
        fail("save %s: %s", path, strerror(errno));
}

/** Send a key by its scan code, "0x1e" or "e0x48". */
static void send_key(const char *code, int down)
{
    rdpInput *input = probe->common.context.input;
    int ext = strncmp(code, "e0", 2) == 0 && code[2] == 'x';
    unsigned long sc = strtoul(ext ? code + 1 : code, NULL, 16);

    if (sc == 0 || sc > 0xff)
        fail("key %s: not a scan code", code);
    freerdp_input_send_keyboard_event_ex(input, down, FALSE, MAKE_RDP_SCANCODE(sc, ext));
}

/** Click a button at (x, y). */
static void click(int x, int y, const char *button)
{
    rdpInput *input = probe->common.context.input;
    UINT16 b = PTR_FLAGS_BUTTON1;

    if (button && strcmp(button, "right") == 0)
        b = PTR_FLAGS_BUTTON2;
    else if (button && strcmp(button, "middle") == 0)
        b = PTR_FLAGS_BUTTON3;
    freerdp_input_send_mouse_event(input, PTR_FLAGS_MOVE, (UINT16)x, (UINT16)y);
    freerdp_input_send_mouse_event(input, b | PTR_FLAGS_DOWN, (UINT16)x, (UINT16)y);
    freerdp_input_send_mouse_event(input, b, (UINT16)x, (UINT16)y);
}

/** Split a command into its words; the rest of the line after `nfixed`
 * words is one word, so that a text may hold blanks. */
static int split(char *line, char **w, int max, int nfixed)
{
    int n = 0;

    while (*line && n < max) {
        while (*line == ' ')
            line++;
        if (!*line)
            break;
        w[n++] = line;
        if (n == nfixed + 1 && nfixed >= 0)
            break;
        while (*line && *line != ' ')
            line++;
        if (*line)
            *line++ = '\0';
    }
    return n;
}

/** The time a command gives, its argument `i` or the default. */
static uint64_t ms_arg(char **w, int n, int i)
{
    return i < n ? strtoull(w[i], NULL, 10) : DEFAULT_MS;
}

/** The time a check gives what it waits for: as ms_arg, or ever with -p. */
static uint64_t limit(char **w, int n, int i)
{
    return patient ? UINT64_MAX / 2 : ms_arg(w, n, i);
}

/** frame [MS]: wait for the next frame drawn. */
static void cmd_frame(char **w, int n)
{
    uint64_t seen = probe->frames;

    if (pump(frames_past, &seen, limit(w, n, 1)) != 1)
        fail("no frame");
}

/** wait MS: go on serving the connection. */
static void cmd_wait(char **w, int n)
{
    if (pump(NULL, NULL, ms_arg(w, n, 1)) < 0)
        fail("the connection ended");
}

/** key CODE...: press and release each key. */
static void cmd_key(char **w, int n)
{
    int i;

    for (i = 1; i < n; i++) {
        send_key(w[i], 1);
        send_key(w[i], 0);
    }
}

/** chord CODE...: press the keys in order, then release them in reverse. */
static void cmd_chord(char **w, int n)
{
    int i;

    for (i = 1; i < n; i++)
        send_key(w[i], 1);
    for (i = n - 1; i >= 1; i--)
        send_key(w[i], 0);
}

/** press CODE: hold a key down. */
static void cmd_press(char **w, int n)
{
    (void)n;
    send_key(w[1], 1);
}

/** release CODE: let a key go. */
static void cmd_release(char **w, int n)
{
    (void)n;
    send_key(w[1], 0);
}

/** unicode TEXT: type the text by its characters' codes. */
static void cmd_unicode(char **w, int n)
{
    rdpInput *input = probe->common.context.input;
    size_t wlen = 0, k;
    WCHAR *text = ConvertUtf8ToWCharAlloc(w[1], &wlen);

    (void)n;
    for (k = 0; text && k < wlen; k++) {
        freerdp_input_send_unicode_keyboard_event(input, 0, text[k]);
        freerdp_input_send_unicode_keyboard_event(input, KBD_FLAGS_RELEASE, text[k]);
    }
    free(text);
}

/** move X Y: move the pointer. */
static void cmd_move(char **w, int n)
{
    (void)n;
    freerdp_input_send_mouse_event(probe->common.context.input, PTR_FLAGS_MOVE, (UINT16)atoi(w[1]),
                                   (UINT16)atoi(w[2]));
}

/** click X Y [BUTTON]: click a button there. */
static void cmd_click(char **w, int n)
{
    click(atoi(w[1]), atoi(w[2]), n == 4 ? w[3] : NULL);
}

/** clicks N X Y DX: click N times along a row without serving the
 * connection, so that the server's frames pile up behind the input. */
static void cmd_clicks(char **w, int n)
{
    int count = atoi(w[1]), x = atoi(w[2]), y = atoi(w[3]), dx = atoi(w[4]), i;

    (void)n;
    for (i = 0; i < count; i++)
        click(x + i * dx, y, NULL);
}

/** wheel N: turn the wheel N notches, down when positive. */
static void cmd_wheel(char **w, int n)
{
    int notches = atoi(w[1]), i;
    UINT16 f = PTR_FLAGS_WHEEL | 0x78;

    (void)n;
    /* Down, toward the user, is negative on the wire. */
    if (notches > 0)
        f = PTR_FLAGS_WHEEL | PTR_FLAGS_WHEEL_NEGATIVE | (0x100 - 0x78);
    for (i = 0; i < abs(notches); i++)
        freerdp_input_send_mouse_event(probe->common.context.input, f, 0, 0);
}

/** clip TEXT: copy the text on the client. */
static void cmd_clip(char **w, int n)
{
    (void)n;
    if (pump(NULL, NULL, 1) < 0 || !probe->clip || !probe->clip_ready)
        fail("clip: the clipboard channel is not ready");
    free(probe->clip_out);
    probe->clip_out = strdup(w[1]);
    probe->clip_read = 0;
    clip_send_list(probe->clip);
}

/** clip-read: wait for the server to fetch the client's clipboard text. */
static void cmd_clip_read(char **w, int n)
{
    if (pump(clip_was_read, NULL, limit(w, n, 1)) != 1)
        fail("the server did not read the clipboard");
}

/** expect-clip TEXT [MS]: wait for the server's clipboard; a last word of
 * digits is the time. */
static void cmd_expect_clip(char **w, int n)
{
    char *text = w[1], *last = strrchr(text, ' ');
    uint64_t ms = DEFAULT_MS;

    (void)n;
    if (last && last[1] && strspn(last + 1, "0123456789") == strlen(last + 1)) {
        ms = strtoull(last + 1, NULL, 10);
        *last = '\0';
    }
    if (pump(clip_is, text, patient ? UINT64_MAX / 2 : ms) != 1)
        fail("expect-clip: the server's clipboard is \"%s\"",
             probe->clip_in ? probe->clip_in : "(none)");
}

/** pixel X Y RRGGBB [MS]: wait until the screen has that colour there. */
static void cmd_pixel(char **w, int n)
{
    struct pixel_want want = {atoi(w[1]), atoi(w[2]), strtol(w[3], NULL, 16)};

    if (pump(pixel_is, &want, limit(w, n, 4)) != 1)
        fail("pixel %d %d is %06lx", want.x, want.y, pixel_at(want.x, want.y));
}

/** size W H [MS]: wait until the desktop has that size. */
static void cmd_size(char **w, int n)
{
    rdpGdi *gdi = probe->common.context.gdi;
    int wh[2] = {atoi(w[1]), atoi(w[2])};

    if (pump(size_is, wh, limit(w, n, 3)) != 1)
        fail("size is %dx%d", gdi ? gdi->width : 0, gdi ? gdi->height : 0);
}

/** resize W H: ask for a new size by the display channel, as a window does. */
static void cmd_resize(char **w, int n)
{
    DISPLAY_CONTROL_MONITOR_LAYOUT m;

    (void)n;
    if (!probe->disp)
        fail("resize: no display channel");
    memset(&m, 0, sizeof(m));
    m.Flags = DISPLAY_CONTROL_MONITOR_PRIMARY;
    m.Width = (UINT32)atoi(w[1]);
    m.Height = (UINT32)atoi(w[2]);
    m.DesktopScaleFactor = 100;
    m.DeviceScaleFactor = 100;
    if (probe->disp->SendMonitorLayout(probe->disp, 1, &m) != CHANNEL_RC_OK)
        fail("resize: the layout was not sent");
}

/** sound [MS]: wait until the server plays something. */
static void cmd_sound(char **w, int n)
{
    uint64_t seen = __atomic_load_n(&sound_bytes, __ATOMIC_SEQ_CST);

    if (pump(bytes_past, &seen, limit(w, n, 1)) != 1)
        fail("no sound");
}

/** mic [MS]: wait until the server opened the microphone and took a second
 * of it. */
static void cmd_mic(char **w, int n)
{
    if (pump(mic_taken, NULL, limit(w, n, 1)) != 1)
        fail("the microphone was %s", mic_open ? "opened but not taken" : "not opened");
}

/** nomic MS: fail if the server opens the microphone meanwhile. */
static void cmd_nomic(char **w, int n)
{
    if (pump(mic_opened, NULL, ms_arg(w, n, 1)) == 1)
        fail("the server opened the microphone");
}

/** save FILE: write the screen as a PPM. */
static void cmd_save(char **w, int n)
{
    (void)n;
    save_ppm(w[1]);
}

/** How many pixels of the square at (X, Y) of a picture stray on the screen. */
static int strays(const uint8_t *rgb, int w, int h, int x0, int y0)
{
    int x, y, c, n = 0;

    for (y = y0; y < h && y < y0 + LIKE_SIDE; y++)
        for (x = x0; x < w && x < x0 + LIKE_SIDE; x++) {
            const uint8_t *want = rgb + ((size_t)y * (size_t)w + (size_t)x) * 3;
            long got = pixel_at(x, y);

            for (c = 0; c < 3; c++)
                if (got < 0 || labs(((got >> (16 - 8 * c)) & 0xff) - want[c]) > LIKE_SLACK) {
                    n++;
                    break;
                }
        }
    return n;
}

/** like FILE: compare the screen with a picture that save_ppm() wrote. */
static void cmd_like(char **w, int n)
{
    int pw = 0, ph = 0, x, y;
    size_t size;
    uint8_t *rgb;
    FILE *f = fopen(w[1], "rb");

    (void)n;
    if (!f || fscanf(f, "P6 %d %d 255", &pw, &ph) != 2 || fgetc(f) != '\n' || pw <= 0 || ph <= 0 ||
        pw > 8192 || ph > 8192)
        fail("like: %s is not a picture", w[1]);
    size = (size_t)pw * (size_t)ph * 3;
    rgb = malloc(size);
    if (!rgb || fread(rgb, 1, size, f) != size)
        fail("like: %s is short", w[1]);
    fclose(f);
    for (y = 0; y < ph; y += LIKE_SIDE)
        for (x = 0; x < pw; x += LIKE_SIDE)
            if (strays(rgb, pw, ph, x, y) > LIKE_PIXELS)
                fail("like: the screen at %d %d is not that of %s", x, y, w[1]);
    free(rgb);
}

/** Whether a line of the file holds the text; `arg` is the two names. */
static int file_says(const void *arg)
{
    char *const *w = arg;
    char line[1024];
    FILE *f = fopen(w[0], "r");
    int found = 0;

    while (f && !found && fgets(line, sizeof(line), f))
        found = strstr(line, w[1]) != NULL;
    if (f)
        fclose(f);
    return found;
}

/** until FILE TEXT: serve the connection until the log says it. */
static void cmd_until(char **w, int n)
{
    (void)n;
    if (pump(file_says, w + 1, limit(w, 0, 0)) != 1)
        fail("until: %s does not say %s", w[1], w[2]);
}

/** run COMMAND: run a shell command, and fail when it fails. */
static void cmd_run(char **w, int n)
{
    int rc = system(w[1]);

    (void)n;
    if (rc != 0)
        fail("run: exit %d", rc);
}

/** core-input [MS]: wait until the input goes by the Core Input channel. */
static void cmd_core_input(char **w, int n)
{
    if (pump(core_ready, NULL, limit(w, n, 1)) != 1)
        fail("the server did not take Core Input");
}

/** reconnected [MS]: wait until the client reconnected by itself. */
static void cmd_reconnected(char **w, int n)
{
    uint64_t seen = probe->reconnects;

    if (pump(reconnected, &seen, limit(w, n, 1)) != 1)
        fail("no reconnection");
}

/** end [ERRINFO] [MS]: wait until the server ends the connection, with
 * that reason when given. */
static void cmd_end(char **w, int n)
{
    const char *want = n >= 2 && (w[1][0] < '0' || w[1][0] > '9') ? w[1] : NULL;
    const char *name;

    if (pump(NULL, NULL, limit(w, n, want ? 2 : 1)) >= 0)
        fail("the connection did not end");
    name = freerdp_get_error_info_name(freerdp_error_info(probe->common.context.instance));
    fprintf(stderr, "rdp-probe: the server ended it: %s\n", name);
    if (want && strcmp(name, want) != 0)
        fail("the reason is %s", name);
}

/** A command of the script. */
struct command {
    const char *name;
    int nfixed;   /* words before the rest of the line, which is one; -1 none */
    int min, max; /* the words it takes, its name among them */
    void (*fn)(char **w, int n);
};

static const struct command commands[] = {
    {"frame", -1, 1, 2, cmd_frame},
    {"wait", -1, 2, 2, cmd_wait},
    {"key", -1, 2, 64, cmd_key},
    {"chord", -1, 2, 8, cmd_chord},
    {"press", -1, 2, 2, cmd_press},
    {"release", -1, 2, 2, cmd_release},
    {"unicode", 1, 2, 2, cmd_unicode},
    {"move", -1, 3, 3, cmd_move},
    {"click", -1, 3, 4, cmd_click},
    {"clicks", -1, 5, 5, cmd_clicks},
    {"wheel", -1, 2, 2, cmd_wheel},
    {"clip", 1, 2, 2, cmd_clip},
    {"clip-read", -1, 1, 1, cmd_clip_read},
    {"expect-clip", 1, 2, 2, cmd_expect_clip},
    {"pixel", -1, 4, 5, cmd_pixel},
    {"size", -1, 3, 4, cmd_size},
    {"resize", -1, 3, 3, cmd_resize},
    {"sound", -1, 1, 2, cmd_sound},
    {"mic", -1, 1, 2, cmd_mic},
    {"nomic", -1, 2, 2, cmd_nomic},
    {"save", -1, 2, 2, cmd_save},
    {"like", -1, 2, 2, cmd_like},
    {"until", 2, 3, 3, cmd_until},
    {"run", 1, 2, 2, cmd_run},
    {"core-input", -1, 1, 2, cmd_core_input},
    {"reconnected", -1, 1, 2, cmd_reconnected},
    {"end", -1, 1, 3, cmd_end},
};

/** Run one command; a failed check exits 1, a command not in the table 3. */
static void run(const char *cmd)
{
    char line[4096], *w[64];
    const struct command *c = NULL;
    size_t i;
    int n;

    snprintf(line, sizeof(line), "%s", cmd);
    n = split(line, w, 64, -1);
    for (i = 0; n > 0 && i < sizeof(commands) / sizeof(commands[0]); i++)
        if (strcmp(w[0], commands[i].name) == 0)
            c = &commands[i];
    if (c) {
        snprintf(line, sizeof(line), "%s", cmd);
        n = split(line, w, 64, c->nfixed);
    }
    if (!c || n < c->min || n > c->max) {
        fprintf(stderr, "rdp-probe: %s: not a command\n", cmd);
        exit(3);
    }
    fprintf(stderr, "rdp-probe: %s\n", cmd);
    c->fn(w, n);
}

/** Print the usage and exit 3. */
static void usage(void)
{
    fprintf(stderr, "usage: rdp-probe [-p] [-c] [-e COMMAND]... [--] FREERDP-OPTIONS...\n");
    exit(3);
}

/** rdp-probe [-p] [-c] [-e COMMAND]... [--] FREERDP-OPTIONS... */
int main(int argc, char **argv)
{
    RDP_CLIENT_ENTRY_POINTS ep;
    rdpContext *ctx;
    freerdp *instance;
    int i = 1, status, fargc;
    char **fargv;

    if (i < argc && strcmp(argv[i], "-p") == 0) {
        patient = 1;
        i++;
    }
    if (i < argc && strcmp(argv[i], "-c") == 0) {
        core_input = 1;
        i++;
    }
    for (; i < argc && strcmp(argv[i], "-e") == 0; i += 2) {
        if (i + 1 >= argc || ncmds >= MAX_COMMANDS)
            usage();
        cmds[ncmds++] = argv[i + 1];
    }
    if (i < argc && strcmp(argv[i], "--") == 0)
        i++;
    if (i >= argc)
        usage();
    /* FreeRDP's parser takes its own argv[0]. */
    fargc = argc - i + 1;
    fargv = argv + i - 1;
    fargv[0] = "rdp-probe";
    setvbuf(stderr, NULL, _IOLBF, 0);

    memset(&ep, 0, sizeof(ep));
    ep.Size = sizeof(ep);
    ep.Version = RDP_CLIENT_INTERFACE_VERSION;
    ep.ContextSize = sizeof(struct probe);
    ep.ClientNew = probe_new;
    ep.ClientFree = probe_free;
    ep.ClientStart = probe_start;
    ep.ClientStop = probe_stop;
    ctx = freerdp_client_context_new(&ep);
    if (!ctx)
        return 2;
    probe = (struct probe *)ctx;
    instance = ctx->instance;
    freerdp_register_addin_provider(addins, 0);
    status = freerdp_client_settings_parse_command_line(ctx->settings, fargc, fargv, FALSE);
    if (status) {
        freerdp_client_settings_command_line_status_print(ctx->settings, status, fargc, fargv);
        return 3;
    }
    if (core_input) {
        static const char *const channel[] = {"coreinput"};

        if (!freerdp_client_add_dynamic_channel(ctx->settings, 1, channel))
            return 2;
    }
    if (freerdp_client_start(ctx) != 0)
        return 2;
    if (!freerdp_connect(instance)) {
        UINT32 err = freerdp_get_last_error(ctx);

        fprintf(stderr, "rdp-probe: connect: %s\n", freerdp_get_last_error_name(err));
        freerdp_client_stop(ctx);
        freerdp_client_context_free(ctx);
        return 2;
    }
    fprintf(stderr, "rdp-probe: connected\n");
    for (i = 0; i < ncmds; i++)
        run(cmds[i]);
    if (!probe->ended)
        freerdp_disconnect(instance);
    freerdp_client_stop(ctx);
    free(probe->clip_out);
    free(probe->clip_in);
    freerdp_client_context_free(ctx);
    return 0;
}
