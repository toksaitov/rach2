/*
 * sound.c: the desktop's sound to the client ([MS-RDPEA]) and, when the
 * user's credential has the permission, the client's microphone to the
 * desktop ([MS-RDPEAI]). Both carry PCM at 48 kHz in 16 bits.
 */

#define _GNU_SOURCE
#include <string.h>

#include <freerdp/channels/rdpsnd.h>
#include <freerdp/codec/audio.h>
#include <winpr/stream.h>

#include "conn.h"

/* The desktop's sound: two channels. */
static const AUDIO_FORMAT play_format = {
    .wFormatTag = WAVE_FORMAT_PCM,
    .nChannels = 2,
    .nSamplesPerSec = 48000,
    .nAvgBytesPerSec = 48000 * 4,
    .nBlockAlign = 4,
    .wBitsPerSample = 16,
};

/* The microphone: one channel. */
static const AUDIO_FORMAT mic_format = {
    .wFormatTag = WAVE_FORMAT_PCM,
    .nChannels = 1,
    .nSamplesPerSec = 48000,
    .nAvgBytesPerSec = 48000 * 2,
    .nBlockAlign = 2,
    .wBitsPerSample = 16,
};

/** The client listed its formats: choose the desktop's, if it plays it. */
static void on_snd_activated(RdpsndServerContext *snd)
{
    struct conn *c = snd->data;
    UINT16 i;

    for (i = 0; i < snd->num_client_formats; i++) {
        const AUDIO_FORMAT *f = &snd->client_formats[i];

        if (f->wFormatTag == WAVE_FORMAT_PCM && f->nChannels == 2 && f->nSamplesPerSec == 48000 &&
            f->wBitsPerSample == 16) {
            if (snd->SelectFormat(snd, i) == CHANNEL_RC_OK) {
                c->sound.snd_format = i;
                c->sound.snd_ready = 1;
            }
            return;
        }
    }
    conn_log(c, "the client plays no 48 kHz PCM; no sound");
}

/** Samples from the client's microphone, on the channel's own thread. */
static UINT on_mic_data(audin_server_context *audin, const SNDIN_DATA *data)
{
    struct conn *c = audin->userdata;
    size_t len = Stream_GetRemainingLength(data->Data);

    c->sound.mic_bytes += len;
    if (len)
        conn_send_session(c, RDP_MSG_MIC, Stream_ConstPointer(data->Data), len);
    return CHANNEL_RC_OK;
}

/** Make the channels' contexts; the microphone's only with the permission. */
int sound_init(struct conn *c)
{
    RdpsndServerContext *snd = rdpsnd_server_context_new(c->vcm);

    if (!snd)
        return -1;
    snd->rdpcontext = &c->ctx;
    snd->data = c;
    /* The context frees its formats. */
    snd->server_formats = audio_formats_new(1);
    if (!snd->server_formats || !audio_format_copy(&play_format, &snd->server_formats[0])) {
        rdpsnd_server_context_free(snd);
        return -1;
    }
    snd->num_server_formats = 1;
    snd->src_format = &snd->server_formats[0];
    snd->latency = RDP_AUDIO_BLOCK_MS;
    snd->Activated = on_snd_activated;
    c->sound.snd = snd;
    return 0;
}

/**
 * Open the sound once the client joined its channel, and the microphone
 * once the client's dynamic channels are ready and the user may use it.
 */
int sound_open(struct conn *c)
{
    struct sound *s = &c->sound;

    if (s->snd && !s->snd_opened &&
        WTSVirtualChannelManagerIsChannelJoined(c->vcm, RDPSND_CHANNEL_NAME)) {
        if (s->snd->Initialize(s->snd, FALSE) != CHANNEL_RC_OK) {
            conn_log(c, "the sound channel does not open");
            rdpsnd_server_context_free(s->snd);
            s->snd = NULL;
        } else {
            s->snd_opened = 1;
        }
    }
    if ((c->perms & RDP_PERM_MICROPHONE) && !s->audin_opened &&
        WTSVirtualChannelManagerGetDrdynvcState(c->vcm) == DRDYNVC_STATE_READY) {
        if (!s->audin) {
            s->audin = audin_server_context_new(c->vcm);
            if (!s->audin)
                return -1;
            s->audin->userdata = c;
            s->audin->rdpcontext = &c->ctx;
            s->audin->Data = on_mic_data;
            if (!audin_server_set_formats(s->audin, 1, &mic_format)) {
                audin_server_context_free(s->audin);
                s->audin = NULL;
                return -1;
            }
        }
        s->audin_opened = 1; /* one try: a client without a microphone refuses */
        if (!s->audin->Open(s->audin))
            conn_log(c, "the client's microphone does not open");
        else
            conn_log(c, "the client's microphone is open");
    }
    return 0;
}

/** The sound channel's event, set when the client sent on it. */
HANDLE sound_event(struct conn *c)
{
    return c->sound.snd_opened ? rdpsnd_server_get_event_handle(c->sound.snd) : NULL;
}

/** Read what the client sent on the sound channel. */
int sound_poll(struct conn *c)
{
    HANDLE ev = sound_event(c);
    UINT rc;

    if (!ev || WaitForSingleObject(ev, 0) != WAIT_OBJECT_0)
        return 0;
    rc = rdpsnd_server_handle_messages(c->sound.snd);
    if (rc != CHANNEL_RC_OK && rc != ERROR_NO_DATA) {
        conn_log(c, "the sound channel failed; no sound");
        c->sound.snd_ready = 0;
    }
    return 0;
}

/** Play the session's PCM, `len` bytes, on the client. */
int sound_play(struct conn *c, const void *pcm, size_t len)
{
    struct sound *s = &c->sound;
    UINT rc;

    if (!s->snd_ready || len < 4)
        return 0;
    rc = s->snd->SendSamples(s->snd, pcm, len / 4, s->timestamp);
    s->timestamp = (uint16_t)(s->timestamp + len / 4 / 48);
    return rc == CHANNEL_RC_OK ? 0 : -1;
}

/** Close both channels. */
void sound_free(struct conn *c)
{
    struct sound *s = &c->sound;

    if (s->audin) {
        if (s->audin_opened && s->audin->IsOpen(s->audin))
            (void)!s->audin->Close(s->audin);
        audin_server_context_free(s->audin);
    }
    if (s->snd) {
        if (s->snd_opened)
            (void)s->snd->Stop(s->snd);
        rdpsnd_server_context_free(s->snd);
    }
    memset(s, 0, sizeof(*s));
}
