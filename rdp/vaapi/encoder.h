/* Measurements kept by the capture library's H.264 encoders. */

#ifndef RDP_H264_ENCODER_H
#define RDP_H264_ENCODER_H

#include "capture.h"

struct rdp_encode_time {
    uint64_t converted_ns; /* CLOCK_MONOTONIC at completion of conversion and upload */
    uint64_t encoded_ns;   /* CLOCK_MONOTONIC at completion of both bitstreams */
    uint64_t downloaded;   /* bytes read back from a tiled picture */
    uint64_t copied;       /* bytes of converted pixels uploaded by the CPU */
};

/** Read the most recent successful encode's measurements. */
int rdp_encode_time(const struct rdp_encoder *encoder, struct rdp_encode_time *time);

#endif
