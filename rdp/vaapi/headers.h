/* Check the Annex B headers that start an RDP H.264 stream. */

#ifndef RDP_H264_HEADERS_H
#define RDP_H264_HEADERS_H

#include <stddef.h>
#include <stdint.h>

const char *rdp_h264_header_error(const uint8_t *data, size_t size);

#endif
