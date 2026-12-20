// 存储层只依赖 Linux 文件和挂载语义，不自行决定录像回收或 MQTT 操作。
#ifndef CUBEE_STORAGE_H
#define CUBEE_STORAGE_H
#include <stdint.h>
#include <stdbool.h>

// 路径借用设备配置，必须保持至相关句柄关闭。
// 三个路径必须是规范绝对路径，录像目录必须严格位于挂载点之下。
// Device 只能指向真实块设备，拒绝字符设备及末端符号链接。
// MountPoint 必须是该分区的独立挂载点，不能使用根分区。
// RecordingRoot 不接受通过软链接或嵌套挂载切换到其他目录。
struct cubee_storage_options {
    const char *device, *mount_point, *recording_root;
};

// 分区号从 device 提取；自动挂载要求卡、分区几何和文件系统卷号同时一致。
struct cubee_mount_identity {
    char card_cid[33], volume_id[9];
    uint64_t start_sector, sectors;
};

// 读取失败仍保留已取得的证据。reason、signature 借用静态文本。
// mount_id 只供同一次挂载核验，禁止作为跨重启的卡身份持久化。
// Filesystem 来自实际挂载表，未挂载时保持为空。
// TotalBytes 和 AvailableBytes 使用实际块大小，后者扣除了保留块。
struct cubee_storage_report {
    bool ready;
    const char *reason, *signature;
    char filesystem[64], volume_id[9];
    uint64_t mount_id, used_bytes, total_bytes, available_bytes;
};

// fd 固定目录；identity 区分目录替换，volume_id 区分卡上的录像归属。
// 缺失目录保持缺失，调用者不能通过此函数绕过介质准备。
// 返回对象只属于当前挂载，重新插卡必须重新打开。
struct cubee_directory {
    int fd;
    struct cubee_storage_options options;
    char volume_id[9], identity[128];
    uint64_t mount_id, device;
};

// modified 对应原快照 mtimeNs。文件大小按字节计。
struct cubee_file_stamp { int64_t size, modified; };

// 所有 int 函数失败返回负 errno。validate 不访问文件系统。
// 未启用自动挂载时传空 identity，仍须校验挂载边界。
bool cubee_volume_valid(const char *volume);
int cubee_storage_validate(const struct cubee_storage_options *o,
                           const struct cubee_mount_identity *id);
int cubee_storage_probe(const struct cubee_storage_options *o, struct cubee_storage_report *out);
// mounted 只标识本次是否实际执行挂载。目录就绪还须检查返回码。
int cubee_storage_prepare(const struct cubee_storage_options *o,
                          const struct cubee_mount_identity *id, bool *mounted);
// 仅删除路径允许可用空间为零。打开成功后必须调用 close。
int cubee_storage_open(const struct cubee_storage_options *o, bool allow_full,
                       struct cubee_directory *out);
int cubee_directory_check(struct cubee_directory *d);
// 下面三项成功返回描述符，所有权转交调用者；锁随关闭释放。
// open 创建使用排他标志，writable 仅允许恢复 .partial。
int cubee_directory_open(struct cubee_directory *d, const char *name, bool create);
int cubee_directory_writable(struct cubee_directory *d, const char *name);
int cubee_directory_lock(struct cubee_directory *d);
// 修改项均相对固定的目录 fd 执行，同一目录内改名可要求原子拒绝覆盖。
int cubee_directory_rename(struct cubee_directory *d, const char *old, const char *name, bool replace);
int cubee_directory_remove(struct cubee_directory *d, const char *name);
// 文件名仅在回调期间有效，回调返回非零值时立即结束并传递该值。
int cubee_directory_names(struct cubee_directory *d, int (*visit)(const char *, void *), void *ctx);
int cubee_directory_stamp(struct cubee_directory *d, const char *name, struct cubee_file_stamp *stamp);
int cubee_directory_capacity(struct cubee_directory *d, uint64_t *total, uint64_t *available);
// 索引提交后显式同步目录，关闭本身不承诺持久化。
int cubee_directory_sync(struct cubee_directory *d);
int cubee_directory_close(struct cubee_directory *d);
#endif
