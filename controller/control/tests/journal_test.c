// 使用独立私有目录模拟主控进程更替，不触碰设备真实状态。
// 每次重开都必须依赖磁盘内容，不能依靠上次测试遗留的内存。
#define _POSIX_C_SOURCE 200809L
#include "cubee_journal.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// cubee_file 只为测试构造旧版本或故障输入。
// 调用时没有打开的工作者，不能误将此方法用于正常日志更新。
static void cubee_file(const char *path, const char *text)
{
    FILE *f = fopen(path,"wb");
    assert(f && fputs(text,f) >= 0 && !fclose(f));
}

// cubee_input 验证原始转义、嵌套分隔符和字段排列的兼容性。
// 摘要对应既有控制器的紧凑拼接规则，测试授权为无效占位文本。
static struct cubee_command cubee_input(void)
{
    // 媒体字段特意排在正文之前，与指纹的拼接顺序相反。
    // 正文包含嵌套数组、对象和带空白的会话。
    static const uint8_t raw[] = "{ \"reqId\":\"first\",\"schemaVersion\":1,"
        "\"mediaConnection\": {\"token\":\"test-local\"}, \"type\":\"startLive\","
        "\"ts\":\"100\", \"payload\": { \"sessionId\": \"a b\", \"x\":[1,{\"t\":\"},:\"}]} }";
    // 直接使用接收层的非零传输包号，长度不含 C 字符串末尾零字节。
    struct cubee_message m = {.topic=CUBEE_COMMAND,.payload=raw,.size=sizeof(raw)-1,.packet=1};
    struct cubee_command cmd;
    assert(!cubee_command_read(&cmd,&m));
    assert(!strcmp(cmd.id,"first") && !strcmp(cmd.kind,"startLive") && cmd.issued == 100);
    // 固定预期值由独立实现生成，防止同一错误在写入和重放时互相抵消。
    assert(!strcmp(cmd.fingerprint,"89c228d7445a5ac19b27e5d26b8bcf9240b271e161257f718ea41290af13e2ea"));
    // 缺少报文尾部和错误主题都不能交付命令身份。
    --m.size;
    assert(cubee_command_read(&cmd,&m) == -EPROTO);
    ++m.size;
    // 即使信封内容合法，响应主题也不能产生控制操作。
    m.topic = CUBEE_RESPONSE;
    assert(cubee_command_read(&cmd,&m) == -EINVAL);
    return cmd;
}

// cubee_restart 模拟接单完成但尚未建轨时退出。
// 原请求下次到达只能读回终态，无法使用同一会话重新开播。
static void cubee_restart(const char *path, struct cubee_command cmd)
{
    struct cubee_journal *j = NULL;
    // 测试从空目录开始，验证缺失状态与加载异常走不同路径。
    assert(!cubee_journal_open(&j,path) && !cubee_journal_recover(j));
    assert(cubee_camera_allowed(j) && !cubee_session_closed(j,"a b"));
    assert(!cubee_journal_replay(j,&cmd));
    // 本次不运行任何真实媒体操作。
    // 手工制造一个断点处于接单已写入、工作者尚未开始的时刻。
    assert(!cubee_journal_record(j,&cmd,"a b",true,"ACCEPTED"));
    // 不能把其他主题的 PUBACK 当成业务结果的送达凭证。
    struct cubee_message unrelated = {.topic=CUBEE_REQUEST};
    assert(cubee_journal_confirm(j,&unrelated) == -EPROTO);
    cubee_journal_close(&j);
    // 模拟新的控制进程，第一次恢复生成终态。
    // 第二次恢复不得追加新结果。
    assert(!cubee_journal_open(&j,path) && !cubee_journal_recover(j));
    assert(cubee_session_closed(j,"a b") && !cubee_journal_recover(j));
    assert(cubee_journal_replay(j,&cmd) == 1);
    // 晚到的完成动作不能改变恢复结果。
    // 下一步再复用原请求号传入不同内容，必须被判为冲突。
    assert(!cubee_journal_finish(j,cmd.id,true,"DONE"));
    cmd.fingerprint[0] = '0';
    assert(cubee_journal_replay(j,&cmd) == -EEXIST);
    // 另一个请求也不能接管已经结束的会话。
    strcpy(cmd.id,"new");
    assert(cubee_journal_record(j,&cmd,"a b",true,"ACCEPTED") == -EACCES);
    cubee_journal_close(&j);
    // 文件权限检查覆盖创建和恢复之后的第二次替换。
    // 不能让初次安全创建掩盖后续替换放宽权限的问题。
    struct stat st;
    assert(!stat(path,&st) && (st.st_mode & 0777) == 0600);
    // 检查实际文件中的授权隐私和结果顺序，不把文件内容写入日志。
    FILE *f = fopen(path,"rb");
    char data[4096] = {0};
    // 只读取单条命令的受控样例。
    // 读取字节数必须与当前文件长度一致。
    assert(f && fread(data,1,sizeof(data)-1,f) == (size_t)st.st_size && !fclose(f));
    assert(!strstr(data,"test-local") && !strstr(data,"mediaConnection"));
    // 仅在发件箱范围检查阶段顺序。
    // 命令缓存中也有终态，不能将它误判为已经入队。
    char *queue = strstr(data,"\"outbox\":");
    assert(queue && strstr(queue,"ACCEPTED") && strstr(queue,"SESSION_ENDED"));
    assert(strstr(queue,"ACCEPTED") < strstr(queue,"SESSION_ENDED") && !strstr(data,"DONE"));
}

// cubee_limits 检查受限队列是否为每一条异步操作预留终态。
// 网络离线时不能为了多接单而挤占先前结果的存储空间。
static void cubee_limits(const char *path, struct cubee_command cmd)
{
    struct cubee_journal *j = NULL;
    // 旧版 null 切片与首次运行生成的空集合含义一致。
    // 第一次更新时才会写成现行版本。
    cubee_file(path,"{\"schemaVersion\":1,\"cameraAllowed\":true,\"commands\":null}");
    assert(!cubee_journal_open(&j,path));
    // 每个接单先占一个发送槽，再保留一个终态位置。
    // 这里用不同请求号模拟多个正在等待工作者的命令。
    for (unsigned i = 0; i < 32; ++i) {
        assert(snprintf(cmd.id,sizeof(cmd.id),"job%u",i) > 0);
        assert(!cubee_journal_record(j,&cmd,"watch",true,"ACCEPTED"));
    }
    // 拒绝第 33 个新操作后，前面的 32 个仍应全部能够结束。
    strcpy(cmd.id,"overflow");
    assert(cubee_journal_record(j,&cmd,"watch",true,"ACCEPTED") == -ENOSPC);
    // 失败事务不允许在当前进程中留下可重放记录。
    assert(!cubee_journal_replay(j,&cmd));
    assert(!cubee_journal_recover(j) && cubee_session_closed(j,"watch"));
    cubee_journal_close(&j);
    // 再次打开时发件箱已满，但所有命令均已完成。
    // 恢复不应为它们再分配位置。
    assert(!cubee_journal_open(&j,path));
    assert(!cubee_journal_recover(j));
    cubee_journal_close(&j);
}

// main 先验证命令再创建临时目录，结束时只移除本例自己创建的文件。
int main(void)
{
    struct cubee_command cmd = cubee_input();
    char dir[] = "/tmp/cubee-journal-XXXXXX", path[128];
    assert(mkdtemp(dir) && snprintf(path,sizeof(path),"%s/control.json",dir) > 0);
    cubee_restart(path,cmd);
    cubee_limits(path,cmd);
    // 升级前已关闭的摄像头必须保持关闭。
    // 未知版本和损坏文件不允许覆盖成默认状态。
    struct cubee_journal *j = NULL;
    cubee_file(path,"{\"schemaVersion\":2,\"cameraAllowed\":false,\"closed\":null}");
    assert(!cubee_journal_open(&j,path) && !cubee_camera_allowed(j));
    assert(cubee_journal_record(j,&cmd,"watch",true,"ACCEPTED") == -EACCES);
    cubee_journal_close(&j);
    // 未知版本不能解释为首次开机。
    // 截断的 JSON 也必须保持句柄为空。
    cubee_file(path,"{\"schemaVersion\":4,\"cameraAllowed\":true}");
    assert(cubee_journal_open(&j,path) == -EBADMSG && !j);
    cubee_file(path,"{");
    assert(cubee_journal_open(&j,path) == -EBADMSG && !j);
    assert(!unlink(path) && !rmdir(dir));
    return 0;
}
