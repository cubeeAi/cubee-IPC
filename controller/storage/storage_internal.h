// 仅由存储实现与本模块测试使用。外部业务不能直接发起扇区修复。
#ifndef CUBEE_STORAGE_INTERNAL_H
#define CUBEE_STORAGE_INTERNAL_H
#include "cubee_storage.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

// 文件系统扇区恒为 512 字节，字段可能未对齐，禁止直接转换整数指针。
// 扇区整块读入后才允许按固定偏移访问。
// 返回无符号数以免高位字节在移位前发生符号扩展。
static inline uint32_t cubee_le16(const unsigned char *p) { return p[0] | p[1] << 8; }
static inline uint32_t cubee_le32(const unsigned char *p) { return cubee_le16(p) | cubee_le16(p+2) << 16; }

// 关闭失败时只覆盖原本成功的状态，保留第一个导致事务终止的错误。
static inline int cubee_done(int fd, int rc)
{
    return close(fd) && !rc ? -errno : rc;
}
// 从根目录逐级钉住父目录，避免中间软链接。
// 逐层 O_NOFOLLOW 打开目录，拒绝任意祖先目录中的软链接。
// 描述符固定已核对的目录，随后容量查询不重新解析路径。
#define CUBEE_DIR_FLAGS (O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW)
#define CUBEE_PART_FLAGS (O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)
bool cubee_leaf(const char *name);
bool cubee_clean_path(const char *path);
bool cubee_beneath(const char *path, const char *parent);
int cubee_walk(const char *path);
int cubee_mount_id(int fd, uint64_t *id);
// strict 用于自动挂载和格式化，需要专属分区、文件权限及错误重挂保护。
// 否则只检查录制路径，允许同挂载点下无关目录独立挂载。
// 挂载源路径不参与身份判断，设备身份以内核 major:minor 校验。
// point 是解码后的挂载路径，root 是分区中被挂载的子树。
// kind 是实际挂载驱动名称，不能由引导签名推断代替。
int cubee_mount_scan(FILE *input, const struct cubee_storage_options *o, uint64_t device,
                     bool strict, struct cubee_storage_report *r);
// 使用当前进程的挂载命名空间，不能借用另一个进程的挂载结论。
// 读取过程不调用 mount，也不会产生自动挂载的写入副作用。
int cubee_mount_status(const struct cubee_storage_options *o, uint64_t device, bool strict,
                       struct cubee_storage_report *r);
int cubee_capacity(int fd, const unsigned char *sector, struct cubee_storage_report *r);
// 分区首扇区签名只用于诊断，取得卷身份还必须校验扩展标记和内核设备。
const char *cubee_signature(const unsigned char *p);
int cubee_fat_serial(const unsigned char *p, char out[9]);
int cubee_fat_verify(const unsigned char *p, const struct cubee_mount_identity *id);
int cubee_card_read(const struct cubee_storage_options *o, uint64_t device,
                    const char *volume, struct cubee_mount_identity *out);
// 设备身份和文件系统身份各自独立。
// 核对 CID 后还需验证卷号，不能只凭分区名放行。
int cubee_card_match(int fd, const struct cubee_storage_options *o, uint64_t device,
                     const struct cubee_mount_identity *id);
#endif
