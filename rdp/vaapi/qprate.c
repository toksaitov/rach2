/* Choose each picture's quantizer for the rate, from what the last ones cost. */

#include "capture.h"
#include "qprate.h"

/* A first guess of the cost of change, 0.12 bytes a pixel at RDP_SHARP_QP,
 * as an IDR of a desktop's text costs; the first picture corrects it. */
#define COST_START 8000u
/* The bounds of a cost, 1 byte to 4 bytes a pixel in 4096. */
#define COST_MIN 16u
#define COST_MAX (16u * 4096u * 4u)
/* The least change whose cost is learned: below it a picture's headers and
 * the macroblocks around the change count for more than the change. */
#define LEARN_AREA 16384u

/** Start with the first guess of the cost and the line empty. */
void rdp_qprate_init(struct rdp_qprate *r)
{
    r->cost[0] = r->cost[1] = COST_START;
    r->level = 0;
    r->at_ns = 0;
    r->change_ns = 0;
}

/**
 * The bytes the line still holds at `now_ns`, at `bitrate` bits a second,
 * of those counted by rdp_qprate_coded().
 */
static uint64_t held(const struct rdp_qprate *r, uint32_t bitrate, uint64_t now_ns)
{
    uint64_t gone;

    if (!r->at_ns || now_ns <= r->at_ns)
        return r->level;
    if (now_ns - r->at_ns > 10000000000ULL)
        return 0;
    gone = (now_ns - r->at_ns) / 1000 * (bitrate / 8) / 1000000;
    return r->level > gone ? r->level - gone : 0;
}

/** The quantizer that fits a change to what the line has left, as qprate.h says. */
int rdp_qprate_pick(const struct rdp_qprate *r, uint32_t bitrate, uint32_t fps, uint64_t area,
                    int key, uint64_t now_ns)
{
    uint64_t share = bitrate / 8 / (fps ? fps : 30), buffer = bitrate / 8 / 2;
    uint64_t level = held(r, bitrate, now_ns), budget = level < buffer ? buffer - level : 0;
    uint64_t bytes = area * r->cost[!!key] / 4096 / 16;
    int qp = RDP_SHARP_QP;

    if (budget < share || (!key && r->change_ns && now_ns - r->change_ns < RDP_QPRATE_MOTION_NS))
        budget = share;
    /* 57/64 is 2 to the -1/6 within a thousandth. */
    for (; bytes > budget && qp < RDP_QPRATE_MAX; qp++)
        bytes = bytes * 57 / 64;
    return qp;
}

/**
 * Count a coded picture on the line, and learn its cost at RDP_SHARP_QP,
 * half from it and half from the cost before, as qprate.h says.
 */
void rdp_qprate_coded(struct rdp_qprate *r, uint32_t bitrate, int qp, uint64_t area,
                      uint64_t bytes, int key, uint64_t now_ns)
{
    uint64_t cost = bytes * 4096 * 16;

    r->level = held(r, bitrate, now_ns) + bytes;
    r->at_ns = now_ns;
    if (area || key)
        r->change_ns = now_ns;
    if (area < LEARN_AREA)
        return;
    for (; qp > RDP_SHARP_QP; qp--)
        cost = cost * 64 / 57;
    cost /= area;
    cost = cost < COST_MIN ? COST_MIN : cost > COST_MAX ? COST_MAX : cost;
    r->cost[!!key] = (r->cost[!!key] + cost) / 2;
}
