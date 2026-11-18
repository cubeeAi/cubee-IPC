// 主机 stub 只声明没有真实音频执行器，不能返回模拟采播成功。
#include "cubee_audio.h"
#include <errno.h>
// cubee_audio_device_create 的主机占位不打开硬件。
// NULL 表示没有真实执行器。
// 服务发现因此返回零能力。
// 不能用合成数据冒充真实采集。
struct cubee_audio_device *cubee_audio_device_create(cubee_frame_callback callback, void *user)
{
    (void)callback;
    (void)user;
    return NULL;
}
// cubee_audio_device_set 只允许幂等收口成功。
// 开启没有实现必须明确 ENOSYS。
// 代际存在不意味着硬件已经开启。
// 本函数没有任何平台授权副作用。
int cubee_audio_device_set(struct cubee_audio_device *s, unsigned direction, int enabled,
                           uint32_t generation)
{
    (void)s;
    (void)direction;
    (void)generation;
    return enabled ? -ENOSYS : 0;
}
// cubee_audio_device_play 不消费真实播放设备。
// 缺执行器不能回成功播放。
// 输入内容不会写到日志或文件。
int cubee_audio_device_play(struct cubee_audio_device *s, uint32_t generation,
                            const unsigned char *packet, size_t size, uint32_t duration)
{
    (void)s;
    (void)generation;
    (void)packet;
    (void)size;
    (void)duration;
    return -ENOSYS;
}
// cubee_audio_device_fault 没有采集线程可查询。
// 返回零仅表示无运行期故障事件。
// 它不能作为采集链路通过依据。
int cubee_audio_device_fault(struct cubee_audio_device *s, unsigned *direction, uint32_t *generation)
{
    (void)direction;
    (void)s;
    (void)generation;
    return 0;
}
// cubee_audio_device_reference 不安装虚构参考。
// 占位后端没有 AEC 能力。
// 明确错误便于上层降级。
int cubee_audio_device_reference(struct cubee_audio_device *s,
                                 cubee_audio_reference_callback callback, void *user)
{
    (void)s;
    (void)callback;
    (void)user;
    return -ENOSYS;
}
// cubee_audio_device_destroy 不拥有 SDK 资源。
// 空占位的清理可以重复调用。
// 不影响独立视频服务。
int cubee_audio_device_destroy(struct cubee_audio_device *s)
{
    (void)s;
    return 0;
}
