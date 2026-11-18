// 主机占位后端仅用于接口与构建验证。
// 它不生成视频、音频或伪造硬件可用状态。
#include <errno.h>
#include <string.h>

#include "cubee_media.h"

// cubee_media_backend_open 校验参数并清空输出接口。
// 返回 -ENOSYS 明确表示当前构建没有硬件实现。
// 调用方不得继续解引用未初始化的后端操作。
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
