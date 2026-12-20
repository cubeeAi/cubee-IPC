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
// 本测试不验证日期或图像字模，相关输入约束由 osd 回归直接覆盖。
// 它专门验证新的操作编号已经穿过生产服务而没有改变旧编号的错误语义。
// 等待有截止时间，服务或客户端异常不能把整个测试流程永久挂起。
// 所有路径由 mkdtemp 派生，外部平台输入不会参与文件路径构造。
// 后端上下文与线程生命周期配对，关闭后才检查 socket 是否已释放。
// 测试中无设备凭据，失败输出也不会打印请求或媒体内容。
#define _POSIX_C_SOURCE 200809L
#include "cubee_device_control.h"
#include <errno.h>
#include <fcntl.h>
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
    // 使用生产主控相同的非阻塞连接，监听队列满时要立即暴露 EAGAIN。
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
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
    // 传输仍使用下方的两秒接收超时，避免收到响应前抢读空端点。
    if (fcntl(fd, F_SETFL, 0)) {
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

// 同一时刻到达的四个连接必须都能入队，硬件处理依旧串行。
// 在所有连接就绪前不给首个连接发包，确保测试确实覆盖积压场景。
static int cubee_test_control_backlog(const char *path)
{
    int clients[4];
    unsigned n = 0;
    int rc = -1;
    // 服务无法接受下一条连接时，之前取得的描述符仍归测试方负责。
    while (n < 4) {
        int fd = connect_control(path);
        if (fd < 0) goto cleanup;
        clients[n++] = fd;
    }
    // 空后端收到三个封面和一次采样都必须报未实现。
    // 成功排队不代表执行成功，每个连接都须收到各自完整的响应。
    for (unsigned i = 0; i < n; ++i) {
        unsigned char request[12] = {'C','C','P','1', i == 3 ? CUBEE_DEVICE_DETECT : CUBEE_DEVICE_SNAPSHOT};
        unsigned char reply[8];
        if (send(clients[i], request, sizeof(request), MSG_NOSIGNAL) != (ssize_t)sizeof(request) ||
            receive_all(clients[i], reply, sizeof(reply))) goto cleanup;
        // 状态字段使用小端序，不能把无响应或截断误判为空图片。
        uint32_t status = (uint32_t)reply[0] | (uint32_t)reply[1] << 8 |
                          (uint32_t)reply[2] << 16 | (uint32_t)reply[3] << 24;
        if ((int32_t)status != -ENOSYS || reply[4] || reply[5] || reply[6] || reply[7]) goto cleanup;
    }
    rc = 0;
cleanup:
    while (n) if (close(clients[--n])) rc = -1;
    return rc;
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
    struct cubee_media_backend backend = {0}; // 故意没有注册控制处理器，测试仅检查传输和明确的占位错误。
    struct cubee_device_service *service = NULL;
    if (cubee_device_service_open(video, &backend, &service)) {
        return 1;
    }
    if (cubee_test_control_backlog(path)) return 1;
    // 操作号 4 已用于取真实 NPU 观察，5 用于释放资源。无 SDK 时这两项必须返回错误包。
    // 覆盖的编号都是已分配的本地命令，空后端必须显式返回未实现。
    // 新增六号之后不能继续将四号检测错误地当作未知操作测试。
    // OSD 在此没有真实执行器，不能凭零载荷产生一个成功的关闭事实。
    const unsigned char operations[] = {CUBEE_DEVICE_SNAPSHOT, CUBEE_DEVICE_DETECT,
                                        CUBEE_DEVICE_DETECT_STOP, CUBEE_DEVICE_OSD};
    unsigned char request[12] = {'C', 'C', 'P', '1', 0, 0, 0, 0, 0, 0, 0, 0};
    // 回包头固定八字节，即使后端失败仍能区分错误码和有效载荷长度。
    // 缓冲每次由完整响应覆盖，不把旧响应里的零值当作本次返回。
    unsigned char reply[8]; // 零长度错误包仍须包含完整状态和长度字段。
    // 数组元素是一字节，sizeof 就是已登记操作个数，不包含请求长度字段。
    // 每项使用独立连接，服务关闭连接的行为也属于本地 RPC 协议。
    for (size_t i = 0; i < sizeof(operations); i++) {
        int fd = connect_control(path); // 每个 CCP1 连接只表示一次调用。
        if (fd < 0) {
            return 1;
        }
        // 服务层只检查外层版本、操作和长度，具体载荷约束由真实后端负责。
        // 缺少后端时任何已知命令都必须先得到 ENOSYS，而非伪造业务状态。
        request[4] = operations[i]; // 这组均无请求体，避免 fixture 依赖媒体硬件。
        // 发出十二字节完整头，未分配操作才应该直接被服务器拒绝连接。
        // 这里实际读取生产服务线程返回的字节，没有直接调用内部函数。
        if (send(fd, request, sizeof(request), MSG_NOSIGNAL) != (ssize_t)sizeof(request) ||
            receive_all(fd, reply, sizeof(reply))) {
            return 1;
        }
        // 占位错误是小端有符号值；返回空检测成功会使上层把硬件故障当成空场。
        // 四字节错误码按小端逐字节组合，不能依赖主机原生 int 表示。
        // 回包长度必须同时为零，不能将出错前残留的图像发给调用者。
        uint32_t code = (uint32_t)reply[0] | (uint32_t)reply[1] << 8 | (uint32_t)reply[2] << 16 |
                        (uint32_t)reply[3] << 24;
        if ((int32_t)code != -ENOSYS || reply[4] || reply[5] || reply[6] || reply[7] || close(fd)) {
            return 1;
        }
    }
    // 未分配的编号与已分配但缺少后端的编号有不同语义，前者直接拒绝这个请求。
    int fd = connect_control(path);
    if (fd < 0) {
        return 1;
    }
    // 使用未分配的 255 与新增 OSD 的六号明确区分，避免扩展后误报回归。
    // 无效操作不携带任何体，不需要用半包超时来间接模拟拒绝。
    request[4] = 255; // 使用不与当前操作表重合的保留编号。
    if (send(fd, request, sizeof(request), MSG_NOSIGNAL) != (ssize_t)sizeof(request)) {
        return 1;
    }
    if (recv(fd, reply, sizeof(reply), 0) != 0) { // 拒绝协议头时直接 EOF，与无硬件的八字节响应区分。
        return 1;
    }
    if (close(fd)) {
        return 1;
    }
    // 先关闭客户端再等待服务线程，清理不能依赖仍有请求占用的连接。
    // 当前服务关闭只释放它自己的监听路径，不回收测试目录之外对象。
    cubee_device_service_close(service); // 先等串行服务线程返回，再核对监听路径释放。
    if (access(path, F_OK) == 0 || errno != ENOENT) {
        return 1;
    }
    // 目录必须已经没有服务遗留文件，rmdir 失败说明清理边界存在问题。
    // 不使用递归删除来隐藏遗留 socket 或其他意外产物。
    if (rmdir(directory)) {
        return 1;
    }
    return 0;
}
