// MAIN 只管理应用卷内的两个候选位置，首刷版本始终保留在原路径。
#ifndef CUBEE_OTA_H
#define CUBEE_OTA_H
#include "../session.h"
#include <stdatomic.h>
#include <pthread.h>

#define CUBEE_PRODUCT "RNHLKVOHWCHQ"
#define CUBEE_MODEL "CB-CAM-001"
#define CUBEE_MAX_PACKAGE (8u * 1024 * 1024)
#define CUBEE_BASE 2
// 前六项可直接用作正常升级序号，内部状态永远不作为平台阶段发送。
enum cubee_stage {
    CUBEE_ACCEPTED, CUBEE_DOWNLOAD, CUBEE_OTA_VERIFY, CUBEE_INSTALL, CUBEE_REBOOT,
    CUBEE_SUCCESS, CUBEE_FAILED, CUBEE_REVERT, CUBEE_RESTORED,
    CUBEE_ARMED, CUBEE_TRIAL, CUBEE_DONE
};

// 版本一的磁盘记录只使用小端定宽整数与定长字符数组。
// 主控和首刷监督器跨版本共用布局。禁止在记录中存储下载授权。
// active 只在新程序得到配置响应后切换，试运行期间仍指向已确认版本。
struct cubee_ota_record {
    uint32_t magic, active, stage, seq, attempt, bytes;
    int64_t accepted, reported, expires;
    // 原计划信息用于核对重投、回滚基线与验签结果。
    char req[101], task[20], device_task[20], package[20];
    char source[32], target[32], hash[65], operation[12];
    // 报告只保存固定错误类别，不记录网络响应或证书内容。
    char error[40];
    // 摘要防止损坏的记录被监督器解释为切换指令，不代替包签名。
    unsigned char checksum[32];
};

// 工作线程只消费一份命令，结束后通过原子变量把文件结果交还主循环。
struct cubee_ota {
    struct cubee_ota_record state;
    const struct cubee_config *cfg;
    // 安装目录来自受信任的本机启动配置，传输字段不参与拼接路径。
    char root[4096], url[4097], version[32], installed[65];
    bool sending, running, replay;
    pthread_t thread;
    atomic_int result;
    atomic_bool cancel;
};

// 接口由单线程主循环调用，断线只撤销发送标志。
int cubee_ota_run(struct cubee_config *, char **);
int cubee_ota_open(struct cubee_runtime *);
int cubee_ota_command(struct cubee_runtime *, yyjson_val *, const struct cubee_command *);
int cubee_ota_poll(struct cubee_runtime *);
int cubee_ota_confirm(struct cubee_runtime *);
bool cubee_ota_busy(const struct cubee_runtime *);
void cubee_ota_close(struct cubee_runtime *);

// 监督器和安装器共用持久化、校验与候选槽选择逻辑。
int cubee_ota_read(struct cubee_ota *);
int cubee_ota_save(struct cubee_ota *, unsigned);
const char *cubee_ota_validate(struct cubee_ota *, yyjson_val *, struct cubee_ota_record *);
void *cubee_ota_worker(void *);
void cubee_ota_hex(const unsigned char *, char *);
static inline unsigned cubee_candidate(unsigned active)
{
    // 第一份升级落到零号槽，后续交替使用，永不覆盖当前程序。
    return active == 0 ? 1 : 0;
}
#endif
