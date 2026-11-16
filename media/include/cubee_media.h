#ifndef CUBEE_MEDIA_H
#define CUBEE_MEDIA_H

#include "cubee_frame.h"

struct cubee_media_options {
    const char *board_config_path;
    const char *socket_path;
};

struct cubee_media_backend {
    void *context;
    int (*start)(void *context, cubee_frame_callback on_frame, void *user);
    int (*play_opus)(void *context, const struct cubee_frame *frame);
    int (*request_keyframe)(void *context);
    void (*stop)(void *context);
    void (*destroy)(void *context);
};

/* Returns zero only after real resources have been acquired successfully. */
int cubee_media_backend_open(const struct cubee_media_options *options,
                             struct cubee_media_backend *backend);

#endif
