// 设备控制回归通过真实 Unix stream 请求生产服务，不打开 SDK。
// 验证输入边界、未实现错误和资源释放，不模拟实际抓图成功。
// 测试目录仅存在于主机临时空间，不接触板端目录。
// 后端控制函数为空，任何有效操作都必须明确返回 ENOSYS。
// 这能防止占位能力被误描述成属性已生效。
// 无效操作必须关闭该连接，不能继续猜测下一帧边界。
// 响应检查实际传输字节，不直接调用服务内部回调。
// 测试未包含真实图片、签名 URL 或设备凭据。
// 每个客户端设置有限接收超时，协议挂起会使测试失败。
// 服务关闭之后必须删除自己创建的 socket。
// 同目录其他对象不属于服务的清理范围。
// 该测试不证明 MPP Region、JPEG 或红外硬件可用。
#define _POSIX_C_SOURCE 200809L
#include "cubee_device_control.h"
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

// connect_control 只连接本测试已创建的私有监听路径。
// 调用者必须关闭返回描述符，失败不遗留半个连接。
static int connect_control(const char *path)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    struct sockaddr_un address = {0};
    address.sun_family = AF_UNIX;
    memcpy(address.sun_path, path, strlen(path) + 1);
    if (connect(fd, (struct sockaddr *)&address, sizeof(address))) {
        close(fd);
        return -1;
    }
    struct timeval timeout = {.tv_sec = 2};
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout))) {
        close(fd);
        return -1;
    }
    return fd;
}

// receive_all 对短读进行完整组装，EOF 不当成有效响应。
// 该函数只读取固定八字节，不按外部数据分配内存。
static int receive_all(int fd, unsigned char *p, size_t n)
{
    while (n) {
        ssize_t got = recv(fd, p, n, 0);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            return -1;
        }
        p += got;
        n -= (size_t)got;
    }
    return 0;
}

// main 使用真正的服务线程验证协议方向和生命周期。
// 空后端必须失败，非法操作不得产生任何有效响应。
// 结束先关闭所有客户端，再 join 服务线程和检查监听路径。
int main(void)
{
    char directory[] = "/tmp/cubee-device-test-XXXXXX";
    if (!mkdtemp(directory)) {
        return 1;
    }
    char video[108], path[108];
    if (snprintf(video, sizeof(video), "%s/video", directory) < 0 ||
        snprintf(path, sizeof(path), "%s/video.control", directory) < 0) {
        return 1;
    }
    struct cubee_media_backend backend = {0};
    struct cubee_device_service *service = NULL;
    if (cubee_device_service_open(video, &backend, &service)) {
        return 1;
    }
    int fd = connect_control(path);
    if (fd < 0) {
        return 1;
    }
    unsigned char request[12] = {'C', 'C', 'P', '1', CUBEE_DEVICE_SNAPSHOT, 0, 0, 0, 0, 0, 0, 0};
    if (send(fd, request, sizeof(request), MSG_NOSIGNAL) != (ssize_t)sizeof(request)) {
        return 1;
    }
    unsigned char reply[8];
    if (receive_all(fd, reply, sizeof(reply))) {
        return 1;
    }
    uint32_t code = (uint32_t)reply[0] | (uint32_t)reply[1] << 8 | (uint32_t)reply[2] << 16 |
                    (uint32_t)reply[3] << 24;
    if ((int32_t)code != -ENOSYS || reply[4] || reply[5] || reply[6] || reply[7]) {
        return 1;
    }
    if (close(fd)) {
        return 1;
    }
    // 新连接不会继承上一次的结果或请求头。
    fd = connect_control(path);
    if (fd < 0) {
        return 1;
    }
    request[4] = 4;
    if (send(fd, request, sizeof(request), MSG_NOSIGNAL) != (ssize_t)sizeof(request)) {
        return 1;
    }
    if (recv(fd, reply, sizeof(reply), 0) != 0) {
        return 1;
    }
    if (close(fd)) {
        return 1;
    }
    cubee_device_service_close(service);
    if (access(path, F_OK) == 0 || errno != ENOENT) {
        return 1;
    }
    if (rmdir(directory)) {
        return 1;
    }
    return 0;
}
