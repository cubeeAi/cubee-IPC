// 主机通过真实 Unix 字节流验证 C 服务，不启用真实 AI/AO 或视频。
// stub 必须明确报告无能力，不能把控制收包当成驱动开启成功。
#define _POSIX_C_SOURCE 200809L
#include "cubee_audio.h"
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
// cubee_test_connect 只连接临时私有目录，有限读写等待用于发现服务线程未回收。
// cubee_test_connect 不打开 TCP 监听。
// 临时目录由系统生成唯一名称。
// 路径只属于当前测试。
// 读等待超时能暴露半帧处理错误。
// 没有真实设备身份或密码。
// 描述符由用例显式关闭。
static int cubee_test_connect(const char *path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    assert(strlen(path) < sizeof(a.sun_path));
    strcpy(a.sun_path, path);
    struct timeval timeout = {.tv_sec = 2};
    assert(!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)));
    assert(!connect(fd, (struct sockaddr *)&a, sizeof(a)));
    return fd;
}
// cubee_test_request 用固定偏移发送一个控制，不依赖 C 结构体的填充布局。
// cubee_test_request 手工写入固定偏移。
// 这样可发现两端结构体对齐误用。
// 小块读取故意跨越流分帧边界。
// 无执行器时能力必须为零。
// 开启必须返回显式错误。
// 停止只允许幂等成功。
// 不把命令收包当作硬件完成。
// 每条回复都核对原方向。
static void cubee_test_request(int fd, unsigned op, unsigned enabled, uint32_t generation)
{
    unsigned char p[44] = {'C', 'I', 'P', 'C', 1, 5};
    p[20] = 12;
    p[32] = 1;
    p[40] = (unsigned char)op;
    p[41] = (unsigned char)enabled;
    for (unsigned i = 0; i < 4; i++) {
        p[36 + i] = (unsigned char)(generation >> (8 * i));
    }
    assert(send(fd, p, sizeof(p), 0) == sizeof(p));
    // 故意逐小块读入完整回复，验证发送侧没有假设单次读取就是一帧。
    unsigned char reply[48];
    size_t count = 0;
    while (count < sizeof(reply)) {
        ssize_t got = recv(fd, reply + count, 3, 0);
        assert(got > 0);
        count += (size_t)got;
    }
    assert(!memcmp(reply, "CIPC", 4) && reply[5] == 6 && reply[20] == 16);
    assert(reply[40] == op && reply[42] == 0 && reply[43] == 0);
    int32_t code = (int32_t)((uint32_t)reply[44] | (uint32_t)reply[45] << 8 |
                             (uint32_t)reply[46] << 16 | (uint32_t)reply[47] << 24);
    // 缺硬件能力时开启必须失败，幂等停止仍可成功。
    assert(code == (enabled ? -ENOSYS : 0));
    assert(reply[41] == 0);
}
// main 覆盖发现、明确拒绝、半头超时和清理后 socket 路径删除。
// 本用例只构建 stub 服务。
// 测试不接触海思驱动。
// 发现失败不会产生假硬件数据。
// 半头发送后等待服务主动收口。
// EOF 证明该损坏连接已结束。
// 关闭后 socket 路径必须消失。
// 临时目录为空才能正常删除。
// 进程完成前服务线程必须 join。
// 不会修改正在挂测的板端实例。
int main(void)
{
    char directory[] = "/tmp/cubee-audio-test-XXXXXX";
    assert(mkdtemp(directory));
    char path[108], audio_path[108];
    assert(snprintf(path, sizeof(path), "%s/media", directory) > 0);
    assert(snprintf(audio_path, sizeof(audio_path), "%s.audio", path) > 0);
    struct cubee_audio_service *service = NULL;
    assert(!cubee_audio_service_open(path, &service));
    int fd = cubee_test_connect(audio_path);
    cubee_test_request(fd, 0, 0, 0);
    cubee_test_request(fd, 1, 1, 1);
    cubee_test_request(fd, 1, 0, 2);
    // 半头不能被当作空控制继续执行，应在有界等待后关闭这一连接。
    assert(send(fd, "CIPC", 4, 0) == 4);
    char byte;
    assert(recv(fd, &byte, 1, 0) == 0);
    assert(!close(fd));
    cubee_audio_service_close(service);
    assert(access(audio_path, F_OK) < 0 && errno == ENOENT);
    assert(!rmdir(directory));
    puts("audio IPC stub: capabilities, errors, partial frame and cleanup passed");
    return 0;
}