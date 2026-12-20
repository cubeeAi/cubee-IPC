// 属性与系统时区的持久化共用原子替换操作。
// 文件路径只来自本地设备配置或系统固定位置。
#include "state.h"
#include "cubee_zone.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

// 临时文件与目标同目录，先同步文件，再改名并同步父目录。
// 删除范围限于本次创建、尚未成功提交的临时文件。
static int cubee_atomic_file(const char *path, const void *data, size_t len, mode_t mode)
{
    if (!path || !*path) return -EINVAL;
    // 路径副本用于拆出父目录，原始路径保留给最终的改名操作。
    // 临时文件必须位于同一文件系统，以满足原子改名条件。
    char *dir = strdup(path), *tmp = NULL;
    if (!dir) return -ENOMEM;
    char *slash = strrchr(dir,'/');
    // 根目录下的目标保留第一个斜杠，相对文件名则使用当前目录。
    // 不能让空路径代替父目录。
    if (slash) slash[slash==dir] = 0;
    else strcpy(dir,".");
    // 先取得可以同步的目录描述符，失败时不写入任何文件。
    // 负描述符同时表示尚未拥有临时文件。
    int fd = -1, parent = open(dir,O_DIRECTORY|O_CLOEXEC|O_RDONLY);
    int rc = parent < 0 ? -errno : 0;
    if (!rc && asprintf(&tmp,"%s/.cubee-property-XXXXXX",dir)<0) rc = -ENOMEM;
    if (!rc && (fd=mkstemp(tmp)) < 0) rc = -errno;
    // 属性文件和系统时区文件读权限不同。
    // 通过当前描述符设置权限，避免按名称重新打开临时文件。
    if (!rc && fchmod(fd,mode)) rc = -errno;
    // 写入被信号打断时从当前偏移继续，不能把短写当作完整提交。
    for (size_t off = 0; !rc && off < len;) {
        ssize_t n = write(fd,(const uint8_t *)data+off,len-off);
        if (n < 0 && errno == EINTR) continue;
        // 写入零字节无法推进偏移，必须停止循环并向上层报告错误。
        if (n <= 0) rc = n < 0 ? -errno : -EIO;
        else off += (size_t)n;
    }
    // 先确认数据已经写入，再让读者看到新文件。
    // 关闭时报告的延迟写入错误同样会阻止改名。
    if (!rc && fsync(fd)) rc = -errno;
    if (fd >= 0 && close(fd) && !rc) rc = -errno;
    if (!rc && rename(tmp,path)) rc = -errno;
    if (rc && fd >= 0) unlink(tmp);
    // 改名后若同步目录失败，文件可能已经可见但无法保证断电恢复。
    // 此时不能尝试删除目标或报告成功。
    if (!rc && fsync(parent)) rc = -errno;
    if (parent >= 0 && close(parent) && !rc) rc = -errno;
    free(tmp);
    free(dir);
    return rc;
}

// 对应控制日志旁的 .properties，访问权限只授予所属用户。
int cubee_properties_save(const char *path, const struct cubee_properties *p)
{
    // 本地重启需要还原配置，使用持久化字段集。
    // 写入内容只包含 JSON 字节，不含 C 字符串结尾。
    char *data = cubee_properties_json(p,false);
    if (!data) return -ENOMEM;
    int rc = cubee_atomic_file(path,data,strlen(data),0600);
    free(data);
    return rc;
}

// 已有相同的 TZif 时跳过写入，避免每次重启都擦写闪存。
// 平台只能选择已验证的 IANA 名称，不能指定写入文件或提交任意字节。
int cubee_zone_install(const char *path, const char *name)
{
    size_t size;
    // 转换数据借用构建时的时区表。
    // 二进制规则包含零字节，比较和写入使用显式长度。
    const uint8_t *data = cubee_zone_data(name,&size);
    if (!data) return -EINVAL;
    FILE *f = fopen(path,"rb");
    if (f) {
        // 多读一字节，防止文件开头相同、末尾规则不同被误判为一致。
        uint8_t *old = malloc(size+1);
        bool same = old && fread(old,1,size+1,f)==size && !ferror(f) && !memcmp(old,data,size);
        free(old);
        if (fclose(f)) return -EIO;
        if (same) return 0;
    } else if (errno != ENOENT) return -errno;
    // 首次安装允许路径不存在。
    // 系统内的其他进程也需要读取时区规则。
    return cubee_atomic_file(path,data,size,0644);
}
