// 临时接收一个公开构建产物的受限 TCP 工具。
// 仅绑定显式本地 IPv4 并接纳指定来源地址，不提供长期服务。
// 传输本身不验证内容摘要，退出后仍须核对 SHA-256 才能使用。
// 不得通过此通道传递私有凭据或原始媒体。
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

/* One public build artifact only. Never send credentials or media here.
 * The caller must verify SHA-256 after this receiver has exited, before execution.
 */
// cubee_number 解析非零的端口或文件字节数。
// 拒绝符号、溢出及尾部字符，具体最大值由调用方给出。
static int cubee_number(const char *text, unsigned long max, unsigned long *value)
{
    char *end;
    if (*text < '0' || *text > '9') { return -1; }
    errno = 0;
    *value = strtoul(text, &end, 10);
    return errno || *end || *value == 0 || *value > max ? -1 : 0;
}

// main 在受限地址监听，接收指定字节数到全新私有文件。
// 总运行限制 45 秒，单次接收超时三秒，最大文件 64 MiB。
// 接收成功只代表字节到齐并 fsync，不代表文件可信或已经安装。
// 所有显式退出路径关闭已取得的文件与连接。
int main(int argc, char **argv)
{
    struct sockaddr_in local = {0}, allowed = {0}, remote;
    struct timeval timeout = {3, 0};
    unsigned char buffer[16384];
    unsigned long port, size, total = 0;
    int listener = -1, connection = -1, output = -1, result = 1;
    int reuse = 1;
    // 参数必须给定具体绑定地址、来源地址和绝对输出路径。
    // 拒绝 INADDR_ANY，避免默认暴露到所有网络接口。
    if (argc != 6 || cubee_number(argv[2], 65535, &port) != 0 ||
        cubee_number(argv[5], 64 * 1024 * 1024, &size) != 0 ||
        inet_pton(AF_INET, argv[1], &local.sin_addr) != 1 ||
        local.sin_addr.s_addr == INADDR_ANY ||
        inet_pton(AF_INET, argv[3], &allowed.sin_addr) != 1 || argv[4][0] != '/') {
        fprintf(stderr, "usage: %s BIND_IP PORT ALLOWED_PEER_IP NEW_ABSOLUTE_FILE BYTES\n", argv[0]);
        return 2;
    }
    // 进程级期限覆盖等待来源、接收和落盘的整体时间。
    // 调用方需要按工具退出结果处理可能残留的不完整文件。
    alarm(45);
    local.sin_family = AF_INET;
    // 端口通过范围校验后才转换网络字节序。
    local.sin_port = htons((unsigned short)port);
    listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listener < 0 || setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != 0 ||
        bind(listener, (struct sockaddr *)&local, sizeof(local)) != 0 || listen(listener, 1) != 0) {
        perror("artifact listen");
        goto cleanup;
    }
    // 只有实际 bind 与 listen 成功才输出 ready。
    printf("ready public_artifact_only=1 bytes=%lu\n", size);
    fflush(stdout);
    // 等待连接每次最多二十秒；总闹钟仍限制完整工具生命周期。
    // 不匹配的来源立即关闭，不把其数据写入产物。
    for (;;) {
        struct pollfd poller = {listener, POLLIN, 0};
        // 每次 accept 重新提供地址缓冲长度。
        socklen_t length = sizeof(remote);
        if (poll(&poller, 1, 20000) <= 0) { goto cleanup; }
        connection = accept4(listener, (struct sockaddr *)&remote, &length, SOCK_CLOEXEC);
        if (connection < 0) { if (errno == EINTR) { continue; } goto cleanup; }
        // 来源限制针对实际 TCP 对端，不信任载荷自报身份。
        if (remote.sin_addr.s_addr == allowed.sin_addr.s_addr) { break; }
        if (close(connection) != 0) { goto cleanup; }
        connection = -1;
    }
    // 接纳目标来源后立即关闭监听，不允许第二个发送者加入。
    if (close(listener) != 0) { listener = -1; goto cleanup; }
    listener = -1;
    if (setsockopt(connection, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0) { goto cleanup; }
    // O_EXCL 与 O_NOFOLLOW 阻止覆盖已有文件或跟随符号链接。
    // 输出权限为 0600；传输失败留下的文件不能当作有效产物。
    output = open(argv[4], O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (output < 0) { perror("artifact create"); goto cleanup; }
    // 每轮读取最多固定缓冲容量和剩余所需字节数。
    // 短读继续累计，提前 EOF 或超时表示产物不完整。
    while (total < size) {
        size_t wanted = size-total > sizeof(buffer) ? sizeof(buffer) : size-total;
        ssize_t count = read(connection, buffer, wanted);
        if (count < 0 && errno == EINTR) { continue; }
        // 提前 EOF 不能被当作文件成功。
        if (count <= 0) { fprintf(stderr, "artifact incomplete\n"); goto cleanup; }
        // 写入也可能部分完成，必须处理 EINTR 并循环写完本轮数据。
        // 只有整块写完才推进 total。
        ssize_t written = 0;
        while (written < count) {
            ssize_t part = write(output, buffer+written, (size_t)(count-written));
            if (part < 0 && errno == EINTR) { continue; }
            if (part <= 0) { perror("artifact write"); goto cleanup; }
            written += part;
        }
        // 已写入的实际字节才计入完成进度。
        total += (unsigned long)count;
    }
    // 内容先同步到文件，再报告接收成功。
    // 不在接收完成后自动执行程序或修改启动配置。
    if (fsync(output) != 0) { perror("artifact fsync"); goto cleanup; }
    printf("received bytes=%lu verify_sha256_before_use=1\n", total);
    // 内容同步成功后才标记接收完成。
    result = 0;
// 失败也关闭所有已获取描述符。
cleanup:
    // 关闭出错会撤销原成功返回。
    if (output >= 0 && close(output) != 0) { result = 1; }
    // 通信描述符与输出文件各自回收。
    if (connection >= 0 && close(connection) != 0) { result = 1; }
    if (listener >= 0 && close(listener) != 0) { result = 1; }
    // 调用者依据退出码决定是否允许后续摘要检查。
    return result;
}
