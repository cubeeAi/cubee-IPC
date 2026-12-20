// 接单确认之前收到停止操作，不能留下准备中的发布者。
// 只使用直播模块的公开头，不依赖 Broker 和实际媒体源。
#define _POSIX_C_SOURCE 200809L
#include "cubee_view.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// cubee_expect 读取持久队列中的下一阶段，核对身份和原始编码。
// 首条消息同时模拟一次断开和重投，期间不能删除队头或改写时间。
static void cubee_expect(struct cubee_journal *j, const char *id, const char *code, bool retry)
{
    // 读取的字节由测试调用者负责释放。
    // 只有持久层可以改变下一次读到的队头。
    char *data = NULL, *next = NULL;
    size_t n, count;
    assert(cubee_journal_next(j,&data,&n) == 1);
    // 同一时间只能有一个回执在途。
    // 首条消息在没有确认时关闭连接。
    // 重连后必须保留完全相同的编码长度。
    assert(cubee_journal_next(j,&next,&count) == -EALREADY);
    assert(strstr(data,id) && strstr(data,code));
    if (retry) {
        // 断开不会使先前交付的独立正文失效。
        cubee_journal_disconnect(j);
        assert(cubee_journal_next(j,&next,&count) == 1);
        assert(n == count && !memcmp(data,next,n));
        free(next);
    }
    free(data);
    // 由控制线程传入相应上行消息的传输确认。
    struct cubee_message confirm = {.topic=CUBEE_ACK};
    assert(!cubee_journal_confirm(j,&confirm));
}

// main 模拟控制消息的真实顺序，使用私有路径和无效的本地测试标记。
// 无需创建房间，任何意外的提前开播都会阻止同步释放槽位。
int main(void)
{
    // 这两个路径共享本次测试的私有目录。
    // 实际只会在提交日志时创建状态文件。
    char tmp[] = "/tmp/cubee-view-XXXXXX", path[128], socket[128];
    assert(mkdtemp(tmp));
    assert(snprintf(path,sizeof(path),"%s/state",tmp) > 0);
    assert(snprintf(socket,sizeof(socket),"%s/media",tmp) > 0);
    struct cubee_journal *j = NULL;
    assert(!cubee_journal_open(&j,path));
    // 模拟短时授权的时间窗口，不能使用永不过期的设备配置。
    // 本例只验证格式，地址为本机，标记没有任何实际签发权限。
    time_t expiry = time(NULL)+90;
    // 通过 UTC 构建时间字符串，不能受运行主机当前时区影响。
    struct tm utc;
    char date[32], body[1024];
    assert(gmtime_r(&expiry,&utc));
    assert(strftime(date,sizeof(date),"%Y-%m-%dT%H:%M:%SZ",&utc));
    int n = snprintf(body,sizeof(body),
        "{\"schemaVersion\":1,\"ts\":1,\"reqId\":\"open1\",\"type\":\"startLive\","
        "\"payload\":{\"sessionId\":\"early\"},\"mediaConnection\":{\"sessionId\":\"early\","
        "\"identity\":\"device:demo\",\"room\":\"ipc/demo/early\",\"token\":\"a.b.c\","
        // 构造收到的完整命令，不使用测试专用的绕过授权入口。
        "\"expiresAt\":\"%s\",\"livekitUrl\":\"wss://localhost\"}}",date);
    assert(n > 0 && (size_t)n < sizeof(body));
    // 会话身份来自命令，档位和本机端点只来自控制端。
    struct cubee_message msg = {.topic=CUBEE_COMMAND,.packet=1,
        .payload=(const uint8_t *)body,.size=(size_t)n};
    // 使用正常的 720p 档位，禁止依赖未初始化的默认参数。
    struct cubee_view_options o = {.device="demo",.socket_path=socket,
        .quality=CUBEE_LIVE_STANDARD,.duration_us=33333};
    struct cubee_view *slot = NULL;
    // 启动意愿仍开启但设备自检失败时不得建房，且不占用观看槽。
    // 此次失败使用独立请求号，避免影响后续重投检查。
    o.camera_unavailable=true;
    char *rid=strstr(body,"open1");
    assert(rid);
    rid[4]='0';
    assert(!cubee_view_command(&slot,j,&o,&msg) && !slot);
    cubee_expect(j,"open0","CAMERA_DISABLED",false);
    // 恢复正常请求后必须仍能接单，拒绝一次不应永久占用会话。
    rid[4]='1';
    o.camera_unavailable=false;
    assert(!cubee_view_command(&slot,j,&o,&msg) && slot);
    assert(cubee_journal_waiting(j,"open1"));
    // 即使调度多次也没有接单确认，槽位只能等待。
    // 同一时刻不能让另一个请求借用这份入房凭据。
    // 重投同一命令不能创建第二个工作者或插入额外的 ACK。
    for (unsigned i = 0; i < 4; ++i) assert(!cubee_view_poll(&slot,j) && slot);
    assert(!cubee_view_command(&slot,j,&o,&msg));
    // 在任何一条接单回执送达之前停止。
    // 未创建工作者的路径应当在本次调度就完成回收。
    static const uint8_t stop[] = "{\"schemaVersion\":1,\"ts\":2,\"reqId\":\"close1\","
        "\"type\":\"stopLive\",\"payload\":{\"sessionId\":\"early\"}}";
    // 停止消息独立编号，关联的是同一 session 而非启动命令的 reqId。
    msg = (struct cubee_message){.topic=CUBEE_COMMAND,.packet=2,
        .payload=stop,.size=sizeof(stop)-1};
    assert(!cubee_view_command(&slot,j,&o,&msg));
    assert(!cubee_view_poll(&slot,j) && !slot);
    // 旧会话已经关闭，启动请求收到会话结束，停止请求则应成功。
    // 前两个阶段的时间和顺序必须保留到最终确认。
    assert(cubee_session_closed(j,"early"));
    // 即使发生一次连接断开，最终两条回执仍须各自占用一个位置。
    cubee_expect(j,"open1","ACCEPTED",true);
    cubee_expect(j,"close1","ACCEPTED",false);
    cubee_expect(j,"open1","SESSION_ENDED",false);
    cubee_expect(j,"close1","DONE",false);
    // 确认退出时没有重复回执。
    char *wire = NULL;
    size_t size;
    // 此时旧阶段和终态都已完成传输确认。
    assert(cubee_journal_next(j,&wire,&size) == 0);
    // 仅清理本轮模拟状态，系统和仓库的控制文件保持不变。
    cubee_journal_close(&j);
    assert(!unlink(path) && !rmdir(tmp));
    return 0;
}
