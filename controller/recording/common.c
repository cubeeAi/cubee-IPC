// 所有文件操作经 storage 模块检查目录身份，持久文件不借用用户路径。
// 录像模块只消费文件描述符。
// 目录代际由存储模块检查。
// 共享帮助函数不依赖网络或硬件。
#include "private.h"
#include <mbedtls/sha256.h>
#include <sys/stat.h>
#include <fcntl.h>

// 多次写入时只重试中断，介质错误直接终止当前事务。
// 写者持有顺序文件位置。
// 完整写入后由上层决定同步点。
// 失败保留短尾供恢复截断。
int cubee_record_write(int fd, const void *data, size_t size)
{
    const uint8_t *p = data;
    // 媒体设备可能分次接受负载。
    // 零进展不能继续循环。
    while (size) {
        ssize_t n = write(fd,p,size);
        if (n < 0 && errno == EINTR) continue;
        // 负值保留真实错误。
        // 零写入按 I/O 故障处理。
        if (n <= 0) return n ? -errno : -EIO;
        size -= n;
        p += n;
    }
    return 0;
}

// pread 不修改其他读者的偏移，短文件始终不能通过摘要检查。
// offset 是已验证的分片偏移。
// 调用者提供完整目标缓冲。
// 读取结束仍由调用者关闭文件。
int cubee_record_read(int fd, void *data, size_t size, off_t offset)
{
    uint8_t *p = data;
    while (size) {
        // 重试沿用剩余长度和偏移。
        // 提前遇到 EOF 说明索引承诺不成立。
        ssize_t n = pread(fd,p,size,offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n ? -errno : -EBADMSG;
        p += n;
        size -= n;
        offset += n;
    }
    return 0;
}

// 先检查真实文件大小再分配，额外的 NUL 不计入 JSON 长度。
// 调用者通过 size 获取原始长度，不允许字符串截断绕过 JSON 校验。
// 仅用于索引和封面等有界对象。
// 媒体正文必须逐 GOP 读取。
// 失败不转交部分数据。
int cubee_read_file(struct cubee_directory *d, const char *name, size_t max, char **data, size_t *size)
{
    int fd = cubee_directory_open(d,name,false);
    if (fd < 0) return fd;
    // 先打开再检查描述符。
    // 避免按路径查询后对象被替换。
    struct stat st;
    int rc = fstat(fd,&st) ? -errno : 0;
    if (!rc && (st.st_size < 0 || (uint64_t)st.st_size > max)) rc = -EFBIG;
    // 空文件仍能返回可释放的指针。
    // 上层按业务协议决定是否允许空正文。
    char *p = NULL;
    if (!rc && !(p = malloc((size_t)st.st_size + 1))) rc = -ENOMEM;
    if (!rc) rc = cubee_record_read(fd,p,(size_t)st.st_size,0);
    // 读取和关闭可能分别失败。
    // 优先保留先前的读取错误。
    if (close(fd) && !rc) rc = -errno;
    if (rc) free(p);
    else {
        *data = p;
        *size = (size_t)st.st_size;
        p[*size] = 0;
    }
    return rc;
}

// 回收操作可在断电恢复后重复进入，不存在视为已清理。
// 只有缺失可以视为幂等成功。
// 权限错误和挂载失效继续向上传递。
int cubee_unlink(struct cubee_directory *d, const char *name)
{
    int rc = cubee_directory_remove(d,name);
    return rc == -ENOENT ? 0 : rc;
}

// 写入前保留旧版本。固定暂存名由同一写者串行使用。
// 内容和目录项分别刷盘，断电时只读者只看到新旧两个完整版本之一。
// replace 仅用于确实可替换的状态文件。
// 首次发布禁止覆盖其他身份的成品。
// 失败时不尝试回滚已成功的原子改名。
int cubee_save(struct cubee_directory *d, const char *name, const void *data, size_t size, bool replace)
{
    // 文件名上限包含临时后缀。
    // 拒绝过长路径可防止截断后重名。
    char tmp[129];
    if (snprintf(tmp,sizeof(tmp),"%s.tmp",name) >= (int)sizeof(tmp)) return -ENAMETOOLONG;
    // 只清理本次目标对应的临时文件。
    // 正式文件直到提交完成都可读取。
    int rc = cubee_unlink(d,tmp);
    if (rc) return rc;
    int fd = cubee_directory_open(d,tmp,true);
    if (fd < 0) return fd;
    rc = cubee_record_write(fd,data,size);
    // 先确保内容已提交。
    // 目录同步负责持久化名称变更。
    if (!rc && fsync(fd)) rc = -errno;
    if (close(fd) && !rc) rc = -errno;
    if (!rc) rc = cubee_directory_rename(d,tmp,name,replace);
    return rc ? rc : cubee_directory_sync(d);
}

// 随机身份和索引摘要都按小写十六进制写入旧协议。
// 输出区需为每个字节保留两个字符。
// 摘要必须与历史索引大小写一致。
static void cubee_hex(char *out, const uint8_t *p, unsigned n)
{
    const char digits[] = "0123456789abcdef";
    for (unsigned i = 0; i < n; ++i) {
        *out++ = digits[p[i] >> 4];
        *out++ = digits[p[i] & 15];
    }
    *out = 0;
}

// 内核随机源不可用时不得以有限精度时钟替代随机身份。
// 本机只需要八或十六个随机字节。
// 独立缓冲的硬上限也覆盖摘要长度。
int cubee_random_hex(char *out, unsigned size)
{
    uint8_t p[32];
    if (size > sizeof(p)) return -EINVAL;
    // 标准随机设备不能按普通文件大小读取。
    // 使用短读循环取得精确字节数。
    int fd = open("/dev/urandom",O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -errno;
    int rc = 0;
    for (unsigned i = 0; i < size;) {
        ssize_t n = read(fd,p+i,size-i);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { rc = n ? -errno : -EIO; break; }
        i += n;
    }
    if (close(fd) && !rc) rc = -errno;
    // 随机数据全部可用后才向调用方交付。
    if (!rc) cubee_hex(out,p,size);
    return rc;
}

// SHA256 是现有 TF 索引的完整性字段，覆盖原始 fMP4 字节。
// 使用已有摘要库的一次性接口。
// 输入由调用者持有，不在内部缓存。
// 错误不能退为全零摘要。
int cubee_digest(const void *data, size_t size, char dest[65])
{
    uint8_t sha[32];
    if (mbedtls_sha256(data,size,sha,0)) return -EIO;
    cubee_hex(dest,sha,32);
    return 0;
}

// 校验失败的分片禁止交给解码器或上传连接。
// expected 已由索引解码器校验。
// 这一检查覆盖内容完整性，不授予介质身份。
bool cubee_digest_equal(const void *p, size_t n, const char *expected)
{
    char sum[65];
    return !cubee_digest(p,n,sum) && EQ(expected,sum);
}

// 物理文件 ID 中的时间戳必须恰好二十位，其余后缀为随机数。
// 此函数只检查词法，读取索引时还要与 startUtcUs 交叉检查。
// 前缀和长度先于固定偏移访问。
// 区分数字时间和随机字段的分隔符位置固定。
bool cubee_physical(const char *id)
{
    return id && strlen(id) == 41 && !memcmp(id,"rec-",4) && strspn(id+4,"0123456789") == 20 &&
        id[24] == '-' && strspn(id+25,"0123456789abcdef") == 16;
}

// 业务 ID 用于平台消息和逻辑事件，不允许与物理 ID 混用。
// 逻辑身份没有时间字段。
// 查询必须通过本地索引解析到实际文件。
bool cubee_logical(const char *id)
{
    return id && strlen(id) == 36 && !memcmp(id,"rec-",4) && strspn(id+4,"0123456789abcdef") == 32;
}

// 规则和检测身份的字符集共用一个边界。
// 拒绝空身份及超长字符串。
// 仅接受能在协议与索引原样往返的字符。
bool cubee_rule_valid(const char *s)
{
    size_t n = strnlen(s,65);
    return n > 0 && n <= 64 && strspn(s,"0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ._-") == n;
}

// 采集到 UTC 的映射只在锚点计算，后续递增使用单调 PTS。
// 读取失败返回业务时钟范围之外的零。
// 建段时钟检查会拒绝错误值。
int64_t cubee_record_now(void)
{
    struct timespec time;
    if (clock_gettime(CLOCK_REALTIME,&time)) return 0;
    return (int64_t)time.tv_sec*US + time.tv_nsec/1000;
}

// 失败不会向固定数组写入被截断的字符串。可选字段缺省时保留初始值。
// 必选字段缺失直接失败。
// 显式空串是否合法由业务校验器决定。
bool cubee_read_text(yyjson_val *obj, const char *k, char *out, size_t cap, bool optional)
{
    if (!GET(obj,k)) return optional;
    const char *s = cubee_text(obj,k,cap-1);
    if (s) memcpy(out,s,strlen(s)+1);
    return s != NULL;
}

// 先按完整 64 位接收，值合法后再转换。
// 禁止指数和浮点输入。
// 负数也不能按无符号位模式解释。
bool cubee_uint(yyjson_val *obj, const char *k, uint64_t max, uint64_t *out, bool optional)
{
    yyjson_val *v = GET(obj,k);
    if (!v) return optional;
    if (!yyjson_is_uint(v) || yyjson_get_uint(v) > max) return false;
    *out = yyjson_get_uint(v);
    return true;
}

// 32 位 ARM 输入必须额外检查字段上限。
// 可选字段缺失时保留调用者给出的默认值。
// 所有调用者均先初始化目标。
bool cubee_unsigned(yyjson_val *obj, const char *k, unsigned max, unsigned *out, bool optional)
{
    uint64_t v = *out;
    if (!cubee_uint(obj,k,max,&v,optional)) return false;
    *out = (unsigned)v;
    return true;
}

// 严格布尔类型，显式 null 不能代表关闭。
// 缺失和错误类型走不同路径，以支持兼容默认值。
bool cubee_bool(yyjson_val *obj, const char *k, bool *out, bool optional)
{
    yyjson_val *v = GET(obj,k);
    if (!v) return optional;
    if (!yyjson_is_bool(v)) return false;
    *out = yyjson_get_bool(v);
    return true;
}

// 一次性构造根对象，后续任一字段分配失败都由同一个 DOM 释放。
// 正文节点归该文档的内存池。
// 分配失败不能继续向空文档追加字段。
yyjson_mut_doc *cubee_json_object(yyjson_mut_val **root)
{
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    if (!doc) return NULL;
    if (!(*root = yyjson_mut_obj(doc))) { yyjson_mut_doc_free(doc); return NULL; }
    yyjson_mut_doc_set_root(doc,*root);
    return doc;
}
