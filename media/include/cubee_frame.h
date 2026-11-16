#ifndef CUBEE_FRAME_H
#define CUBEE_FRAME_H

#include <stddef.h>
#include <stdint.h>

enum cubee_frame_kind {
    CUBEE_FRAME_H264 = 1,
    CUBEE_FRAME_OPUS_UPLINK = 2,
    CUBEE_FRAME_OPUS_DOWNLINK = 3,
    CUBEE_FRAME_REQUEST_KEYFRAME = 4
};

enum {
    CUBEE_FRAME_HEADER_SIZE = 32,
    CUBEE_FRAME_VERSION = 1,
    CUBEE_FRAME_FLAG_KEYFRAME = 1,
    CUBEE_FRAME_MAX_PAYLOAD = 2 * 1024 * 1024
};

/* Native view only: never memcpy this struct as a wire header. */
/* Payload is borrowed until the callback returns; the receiver copies if needed. */
struct cubee_frame {
    uint8_t kind;
    uint16_t flags;
    uint64_t timestamp_us;
    uint32_t duration_us;
    uint16_t width;
    uint16_t height;
    const uint8_t *payload;
    size_t payload_size;
};

typedef int (*cubee_frame_callback)(const struct cubee_frame *frame, void *user);

#endif
