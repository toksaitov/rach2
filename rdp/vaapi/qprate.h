/* The quantizer of each picture for an encoder that sets it itself, from the
 * rate and what its pictures have cost. */

#ifndef RDP_QPRATE_H
#define RDP_QPRATE_H

#include <stdint.h>

/* The coarsest quantizer chosen: 25 steps above RDP_SHARP_QP, the most that
 * one macroblock's quantizer may differ from the slice's or the last
 * macroblock's (H.264 7.4.5, mb_qp_delta), so that an encoder whose slices
 * stand at RDP_SHARP_QP reaches every quantizer between them. */
#define RDP_QPRATE_MAX 49

/* How soon, in ns, a change after the last is part of the same motion:
 * longer than the gap between the pictures of a motion that its client
 * decodes slowly, some 170 ms at 2992x1692 on the Lenovo's two cores. */
#define RDP_QPRATE_MOTION_NS 300000000ULL

/** What the choice has learned of the pictures and the line. */
struct rdp_qprate {
    /* Bytes that 4096 pixels of change cost at RDP_SHARP_QP, times 16:
     * [0] in a predicted picture, [1] in an IDR. */
    uint64_t cost[2];
    uint64_t level; /* bytes coded beyond what the rate has carried since */
    uint64_t at_ns; /* when level was last brought up to date, or 0 */
    uint64_t change_ns; /* when the last change was coded, or 0 */
};

/** Start with no pictures coded and the line empty. */
void rdp_qprate_init(struct rdp_qprate *r);

/**
 * The quantizer, from RDP_SHARP_QP to RDP_QPRATE_MAX, at which a change of
 * `area` pixels, an IDR when `key`, is expected to fit what `bitrate` bits a
 * second leave for it at `now_ns`: half a second of the rate less what the
 * pictures before it still hold of that, and no less than a frame's share at
 * `fps` frames a second. A change that follows the last within
 * RDP_QPRATE_MOTION_NS is part of a motion and has a frame's share alone, as
 * a constant bit rate gives it, however slowly the pictures come: a client
 * that decodes them slowly would otherwise get bigger pictures the slower it
 * is. Each quantizer six steps coarser halves the bytes.
 */
int rdp_qprate_pick(const struct rdp_qprate *r, uint32_t bitrate, uint32_t fps, uint64_t area,
                    int key, uint64_t now_ns);

/**
 * Count a picture of `bytes` coded at `now_ns`, and learn its cost when it
 * was a change of `area` pixels, an IDR when `key`, coded at `qp`; a
 * refinement, `area` 0, teaches nothing and starts no motion.
 */
void rdp_qprate_coded(struct rdp_qprate *r, uint32_t bitrate, int qp, uint64_t area,
                      uint64_t bytes, int key, uint64_t now_ns);

#endif
