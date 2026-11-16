#include <errno.h>
#include <string.h>

#include "cubee_media.h"

int cubee_media_backend_open(const struct cubee_media_options *options,
                             struct cubee_media_backend *backend)
{
    if (options == NULL || backend == NULL) {
        return -EINVAL;
    }
    memset(backend, 0, sizeof(*backend));
    /* A stub is not a fake camera or a successful microphone/speaker probe. */
    return -ENOSYS;
}
