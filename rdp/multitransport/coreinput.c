/*
 * coreinput.c: the Core Input channel ([MS-RDPECI]), by which a client sends
 * the keyboard and the pointer on a dynamic channel, and so through the UDP
 * tunnel, in place of the main connection.
 *
 * A client that has the channel asks for it once it is open, and sends its
 * input there from the server's answer on. Its events are those of the fast
 * path ([MS-RDPBCGR] 2.2.8.1.2.2), and go to the same callbacks.
 */

#define _GNU_SOURCE
#include <string.h>

#include <freerdp/input.h>
#include <winpr/wtsapi.h>

#include "conn.h"

#define CHANNEL_NAME "Microsoft::Windows::RDS::CoreInput"

/* RDP_CORE_INPUT_HEADER, 2.2.2.1: the signature, the type, the number of
 * events and a byte of padding. */
#define HEADER       4
#define SIGNATURE    0x03
#define INIT_REQUEST 0x01
#define INIT_ANSWER  0x02
#define INPUT        0x03

/* The event's type, in the high three bits of its first byte. */
enum { EVENT_SCANCODE, EVENT_MOUSE, EVENT_MOUSEX, EVENT_SYNC, EVENT_UNICODE, EVENT_RELATIVE,
       EVENT_TIMESTAMP };

#define KEY_UP        0x01
#define KEY_EXTENDED  0x02
#define KEY_EXTENDED1 0x04

/** A 16-bit field; this protocol is little-endian. */
static UINT16 le16(const uint8_t *p)
{
    return (UINT16)(p[0] | p[1] << 8);
}

/** The main connection's flags of a key event, from this channel's. */
static UINT16 key_flags(unsigned f)
{
    return (UINT16)((f & KEY_UP ? KBD_FLAGS_RELEASE : 0) |
                    (f & KEY_EXTENDED ? KBD_FLAGS_EXTENDED : 0) |
                    (f & KEY_EXTENDED1 ? KBD_FLAGS_EXTENDED1 : 0));
}

/** A position moved by a relative event, kept on the desktop. */
static UINT16 moved(int32_t at, const uint8_t *delta, uint32_t size)
{
    int32_t v = at + (int16_t)le16(delta), last = size ? (int32_t)size - 1 : 0;

    return (UINT16)(v < 0 ? 0 : v > last ? last : v);
}

/** Hand `count` events to the connection's input callbacks; the message ends
 * at the first that is not whole or not known. */
static void take_events(struct conn *c, const uint8_t *p, size_t len, unsigned count)
{
    static const uint8_t sizes[] = {1, 6, 6, 0, 2, 6, 4};
    rdpInput *in = c->ctx.input;

    while (count-- && len) {
        unsigned type = p[0] >> 5, flags = p[0] & 0x1f;
        const uint8_t *b = p + 1;

        if (type >= sizeof(sizes) || len < 1u + sizes[type]) {
            conn_log(c, "Core Input: an event of type %u cut short", type);
            return;
        }
        switch (type) {
        case EVENT_SCANCODE:
            in->KeyboardEvent(in, key_flags(flags), b[0]);
            break;
        case EVENT_UNICODE:
            in->UnicodeKeyboardEvent(in, key_flags(flags), le16(b));
            break;
        case EVENT_MOUSE:
            in->MouseEvent(in, le16(b), le16(b + 2), le16(b + 4));
            break;
        case EVENT_MOUSEX:
            in->ExtendedMouseEvent(in, le16(b), le16(b + 2), le16(b + 4));
            break;
        case EVENT_RELATIVE:
            in->MouseEvent(in, le16(b), moved(c->client_x, b + 2, c->graphics.width),
                           moved(c->client_y, b + 4, c->graphics.height));
            break;
        case EVENT_SYNC:
            in->SynchronizeEvent(in, flags);
            break;
        default: /* a time stamp, which says nothing here */
            break;
        }
        p += 1 + sizes[type];
        len -= 1u + sizes[type];
    }
}

/** Open the channel; a client without it goes on as before. */
void coreinput_open(struct conn *c)
{
    struct coreinput *ci = &c->coreinput;
    DWORD *id = NULL, session, n = 0;
    void *buf = NULL;

    ci->tried = 1;
    if (!WTSQuerySessionInformationA(c->vcm, WTS_CURRENT_SESSION, WTSSessionId, (LPSTR *)&id, &n))
        return;
    session = *id;
    WTSFreeMemory(id);
    ci->channel = WTSVirtualChannelOpenEx(session, (LPSTR)CHANNEL_NAME, WTS_CHANNEL_OPTION_DYNAMIC);
    if (!ci->channel)
        return;
    ci->id = WTSChannelGetIdByHandle(ci->channel);
    if (WTSVirtualChannelQuery(ci->channel, WTSVirtualEventHandle, &buf, &n) &&
        n == sizeof(HANDLE))
        memcpy(&ci->event, buf, sizeof(ci->event));
    WTSFreeMemory(buf);
    if (!ci->event)
        coreinput_close(c);
}

/** Close the channel. */
void coreinput_close(struct conn *c)
{
    if (c->coreinput.channel)
        (void)!WTSVirtualChannelClose(c->coreinput.channel);
    c->coreinput.channel = NULL;
    c->coreinput.event = NULL;
}

/** The channel's event, set while it holds a message, or NULL. */
HANDLE coreinput_event(struct conn *c)
{
    return c->coreinput.event;
}

/** Answer the client's request and take its input, whatever has come. */
void coreinput_poll(struct conn *c)
{
    struct coreinput *ci = &c->coreinput;
    uint8_t buf[HEADER + 255 * 7];
    ULONG n = 0;

    while (ci->channel && WaitForSingleObject(ci->event, 0) == WAIT_OBJECT_0) {
        /* The length first; with nothing there the event is only late. */
        if (!WTSVirtualChannelRead(ci->channel, 0, NULL, 0, &n)) {
            if (GetLastError() != ERROR_NO_DATA)
                coreinput_close(c);
            return;
        }
        if (n > sizeof(buf) || !WTSVirtualChannelRead(ci->channel, 0, (PCHAR)buf, sizeof(buf), &n)) {
            conn_log(c, "Core Input: a message of %lu bytes; the channel closes", (unsigned long)n);
            coreinput_close(c);
            return;
        }
        c->link.way = link_heard(c, ci->id) ? LINK_CORE_UDP : LINK_CORE_TCP;
        if (n >= HEADER && buf[0] == SIGNATURE) {
            if (buf[1] == INIT_REQUEST && !ci->ready) {
                /* One capability set, the version 1.0, and 8 reserved bytes. */
                static const uint8_t answer[16] = {SIGNATURE, INIT_ANSWER, 0, 0, 0, 1, 0, 1};
                ULONG sent;

                ci->ready = WTSVirtualChannelWrite(ci->channel, (PCHAR)(uintptr_t)answer,
                                                   sizeof(answer), &sent);
                conn_log(c, "Core Input: the client sends its input there");
            } else if (buf[1] == INPUT && ci->ready) {
                take_events(c, buf + HEADER, n - HEADER, buf[2]);
            }
        }
        c->link.way = LINK_MAIN;
    }
}
