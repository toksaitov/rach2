/* Check the first Annex B packet for parameter sets RDP clients can read. */

#include "headers.h"

/** Find a start code followed by a NAL header, or return end. */
static const uint8_t *next_nal(const uint8_t *p, const uint8_t *end, size_t *prefix)
{
    for (; end - p >= 4; p++) {
        if (p[0] || p[1])
            continue;
        if (end - p >= 5 && !p[2] && p[3] == 1) {
            *prefix = 4;
            return p;
        }
        if (p[2] == 1) {
            *prefix = 3;
            return p;
        }
    }
    return end;
}

/**
 * Return NULL if the first packet has the parameter sets and start codes
 * Windows App 11.4.5 for macOS needs, or a diagnostic for the encoder log.
 */
const char *rdp_h264_header_error(const uint8_t *data, size_t size)
{
    const uint8_t *end = data + size, *sps, *pps, *next;
    size_t prefix;

    for (sps = next_nal(data, end, &prefix); sps != end;
         sps = next_nal(sps + prefix + 1, end, &prefix)) {
        unsigned type = sps[prefix] & 31;

        if (type == 7)
            break;
        if (type >= 1 && type <= 5)
            return "h.264 picture precedes sps";
    }
    if (sps == end || prefix != 4)
        return "h.264 sps requires a four-byte start code";
    pps = next_nal(sps + prefix + 1, end, &prefix);
    if (pps == end || prefix != 4 || (pps[prefix] & 31) != 8)
        return "h.264 sps must be followed by pps with a four-byte start code";
    if (pps - sps > 39)
        return "h.264 sps exceeds 39 bytes";
    next = next_nal(pps + prefix + 1, end, &prefix);
    if (next == end)
        return "h.264 pps has no following start code";
    if (next - pps > 29)
        return "h.264 pps exceeds 29 bytes";
    return NULL;
}
