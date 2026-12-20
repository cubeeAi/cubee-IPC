// 配置阶段只看字面路径，启动和格式化再从内核核实实际分区。
// 本文件核对自动挂载所需的实卡身份，不负责挂载、格式化或修复。
// 路径和设备号只标识插槽，CID、卷序列与分区边界共同绑定已准备的专用卡。
// 本层不依赖 MQTT、网络或媒体 SDK，核对失败不会启动传感器。
// CID 标识卡，卷序列标识格式化代际，分区起点和长度约束介质上的确切范围。
// 四项必须同时匹配，避免同一插槽换卡或旧配置指向新文件系统。
// 识别时不向日志输出原始引导扇区、文件内容或完整配置。
// FAT32 BPB 的隐藏扇区字段不用于推断起点，实际起点读取内核 sysfs。
#include "storage_internal.h"
#include <limits.h>
#include <sys/sysmacros.h>

// 只接受单段文件名。保留隐藏锁文件和 .partial 后缀需要的点号。
bool cubee_leaf(const char *name)
{
    // 文件名不接受路径组件、控制字符和特殊点号目录。
    // 允许的 ASCII 字符同时适用于 FAT 名称及日志标识。
    // 拒绝斜杠和反斜杠，名称清洗会改变身份，因此选择明确拒绝。
    const char *alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_.";
    return name && *name && strlen(name) <= 128 && strcmp(name,".") && strcmp(name,"..") &&
           !name[strspn(name,alphabet)];
}

// 不改写路径来“修正”配置，否则比较和最终打开的目录可能不同。
// 根目录本身可以参与逐级遍历，但不能作为 TF 卡的挂载点。
bool cubee_clean_path(const char *path)
{
    // 路径不做自动清洗，以免拼写错误静默改变写入目标。
    // 控制字符也不能进入结构化诊断和后续 shell 参数。
    if (!path || path[0] != '/') return false;
    for (const unsigned char *p = (const unsigned char *)path; *p; ++p) {
        if (*p < 32 || *p == 127) return false;
        if (*p == '/' && (p[1] == '/' || (!p[1] && p != (const unsigned char *)path))) return false;
    }
    return !strstr(path,"/./") && !strstr(path,"/../") && strcmp(strrchr(path,'/'),"/.") &&
           strcmp(strrchr(path,'/'),"/..");
}

// 比较完整路径段，防止相同前缀的其他分区被误认为子目录。
bool cubee_beneath(const char *path, const char *parent)
{
    // beneath 按路径分隔符比较，避免 /card-old 通过 /card 的前缀检查。
    // 调用者须先完成规范路径校验。
    size_t n = strlen(parent);
    return !strncmp(path,parent,n) && path[n] == '/';
}

// 固定长度十六进制，不允许数值截断、符号或前导空白。
static bool cubee_hex(const char *s, size_t n)
{
    // 上界包含一个结束字节。
    // 定长数组即使缺失结束符也不会被当作合法标识。
    return s && strnlen(s,n+1) == n && strspn(s,"abcdefABCDEF0123456789") == n;
}

// 未获得内核认可的卷号不能用于录像删除。
bool cubee_volume_valid(const char *volume) { return cubee_hex(volume,8); }

// 自动挂载和格式化只支持明确编号的 MMC 分区，禁止裸盘。
static const char *cubee_partition(const char *device)
{
    // 对 mmcblk 后的控制器号和 p 后的分区号分别检查。
    // 分区号必须以非零数字开头，避免别名绕过分区比对。
    if (strncmp(device,"/dev/mmcblk",11) || strlen(device) > 128) return NULL;
    const char *p = device + 11;
    size_t n = strspn(p,"0123456789");
    if (!n || p[n] != 'p') return NULL;
    p += n + 1;
    return *p >= '1' && *p <= '9' && !p[strspn(p,"0123456789")] ? p : NULL;
}

// 验证配置边界，普通探测允许非 MMC 设备。
// 会执行写操作的挂载流程另外要求路径分量、卡身份和几何信息有效。
int cubee_storage_validate(const struct cubee_storage_options *o,
                           const struct cubee_mount_identity *id)
{
    // 严格子目录保证录像和介质挂载的职责分开。
    // 根分区不能作为介质丢失时的替代目标。
    if (!o || !cubee_clean_path(o->device) || !cubee_clean_path(o->mount_point) ||
        !cubee_clean_path(o->recording_root) || !o->mount_point[1] ||
        !cubee_beneath(o->recording_root,o->mount_point)) return -EINVAL;
    // 所有身份字段必须完整，不允许只凭卷标或 /dev 名称启用自动挂载。
    // 自动挂载只支持明确的 MMC 分区，普通只读诊断仍可保留自身通用设备检查。
    // 路径保持原样校验，不把 ../ 或符号别名清洗成另一个写入目标。
    // 上限覆盖正常 TF 容量，同时保证与 512 相乘及边界求和不会溢出 uint64。
    // 这里不要求重分区，也不依据这个配置写入分区表。
    if (!id) return 0;
    if (!cubee_partition(o->device) || !cubee_leaf(strrchr(o->mount_point,'/')+1) ||
        !cubee_hex(id->card_cid,32) || !cubee_volume_valid(id->volume_id) ||
        !id->start_sector || id->start_sector > (UINT64_C(1)<<41) ||
        id->sectors < 65536 || id->sectors > UINT32_MAX) return -EINVAL;
    // 每段独立限长，避免递归创建越过已核验的设备边界。
    // 自动目录组件与写入者使用相同叶子名约束，配置错误须在任何 mkdir 之前发现。
    // 录像根只能由安全叶子组件构成，避免挂载成功后才发现最后一级名字非法。
    // 已经存在的只读查询路径规则不因此扩展或自动清洗。
    const char *p = o->recording_root + strlen(o->mount_point);
    while (*p) {
        char part[129];
        size_t n = strcspn(++p,"/");
        if (n >= sizeof(part)) return -EINVAL;
        memcpy(part,p,n);
        part[n] = 0;
        if (!cubee_leaf(part)) return -EINVAL;
        p += n;
    }
    return 0;
}

// 类型签名与是否允许读写分开。未知签名不会被当作空白卡。
const char *cubee_signature(const unsigned char *p)
{
    // 访问固定偏移之前检查整扇区长度，拒绝短输入。
    // 所有分支都只返回预定义类型名，不返回任何扇区原文。
    if (!memcmp(p+3,"EXFAT   ",8)) return "exfat";
    if (!memcmp(p+82,"FAT32   ",8)) return "fat32";
    if (!memcmp(p+54,"FAT16   ",8)) return "fat16";
    return "unknown";
}

// FAT12/16 与 FAT32 的扩展启动记录位置不同。
// 只有扩展标记明确存在才能读取相邻的序列号。
int cubee_fat_serial(const unsigned char *p, char out[9])
{
    // 扇区或扩展签名缺失时归属未知，不能上报未确认的四字节值。
    // FAT 序列按小端读取后转为规范十六进制数值，避免把字节显示顺序误当序列。
    if (p[510] != 0x55 || p[511] != 0xaa) return -EINVAL;
    const char *type = cubee_signature(p);
    int off = !strcmp(type,"fat32") ? 67 :
              (!strcmp(type,"fat16") || !memcmp(p+54,"FAT12   ",8)) ? 39 : 0;
    if (!off || p[off-1] != 0x29) return -EINVAL;
    return snprintf(out,9,"%08X",cubee_le32(p+off)) == 8 ? 0 : -EIO;
}

// 只自动挂载已准备的 FAT32。元数据大小使用 64 位计算。
// 拒绝 FAT16 的保留字段、未知版本和占满整个分区的异常 FAT 表。
int cubee_fat_verify(const unsigned char *p, const struct cubee_mount_identity *id)
{
    char volume[9];
    // BPB 的总扇区必须与实际分区吻合，损坏或旧格式保持原状并返回错误。
    // 此检查不代替 FAT 一致性检查，也不承诺脏卷在断电后仍能正常挂载。
    // FAT32 不使用 FAT16 的根目录项数和 FAT 长度字段，版本只接受当前标准零版本。
    // 簇大小需为非零的二次幂，文件系统元数据不允许超出分区边界。
    // 总扇区是 FAT32 的 32 位字段，配置的扇区上限与此一致。
    unsigned cluster = p[13];
    if (cubee_fat_serial(p,volume) || strcmp(cubee_signature(p),"fat32") ||
        strcasecmp(id->volume_id,volume) || cubee_le32(p+32) != id->sectors ||
        cubee_le16(p+11) != 512 || !cluster || cluster > 128 || (cluster & (cluster-1)) ||
        !cubee_le16(p+14) || p[16] < 1 || p[16] > 2 || cubee_le16(p+17) || cubee_le16(p+19) ||
        cubee_le16(p+22) || !cubee_le32(p+36) || cubee_le16(p+42) || cubee_le32(p+44) < 2 ||
        cubee_le16(p+14) + (uint64_t)p[16]*cubee_le32(p+36) >= id->sectors) return -EINVAL;
    return 0;
}

// sysfs 属性由内核提供，限定 256 字节并去掉换行符。
static int cubee_attribute(const char *base, const char *key, char out[257])
{
    // 路径由可信内核设备号构造，不接受卡内文件或平台下发的任意路径。
    // 多读一字节可识别真正超限，不能把截断结果误认为完整内核属性。
    // 关闭错误同样导致本次核对失败，不把旧值或空字符串作为有效身份。
    char path[PATH_MAX];
    int n = snprintf(path,sizeof(path),"%s/%s",base,key);
    if (n < 0 || (size_t)n >= sizeof(path)) return -ENAMETOOLONG;
    int fd = open(path,O_RDONLY|O_CLOEXEC);
    if (fd < 0) return -errno;
    ssize_t size = read(fd,out,257);
    int rc = cubee_done(fd,size < 0 ? -errno : 0);
    if (rc) return rc;
    if (size <= 0 || size > 256 || memchr(out,0,(size_t)size)) return -EINVAL;
    out[size] = 0;
    while (size && strchr(" \r\n\t",out[size-1])) out[--size] = 0;
    return 0;
}

// 起始扇区和容量都可能超过 32 位主机 long 范围。
static int cubee_numeric(const char *base, const char *key, uint64_t *out)
{
    // 字符串解析失败与数值不匹配都拒绝，错误不泄露卡标识本身。
    // 错误文本只说明是哪类约束失败，不打印卡内数据或假设容量。
    char value[257];
    int rc = cubee_attribute(base,key,value);
    if (rc) return rc;
    if (!*value || value[strspn(value,"0123456789")]) return -EINVAL;
    errno = 0;
    *out = strtoull(value,NULL,10);
    return -errno;
}

// 用打开描述符的主次设备号查 sysfs，不能信任设备节点的文件名。
// 同时核实父卡名、分区名和内核报告的分区号。
int cubee_card_read(const struct cubee_storage_options *o, uint64_t device,
                    const char *volume, struct cubee_mount_identity *out)
{
    // major:minor 来自已打开对象的 st_rdev，不能用设备节点所在的 st_dev 替代。
    // 只解析 sysfs 的受信内核链接，不跟随卡内提供的路径。
    // 设备号复用仍需后面的 CID、边界和卷序列再次确认。
    char link[64], actual[PATH_MAX], field[257];
    const char *part = cubee_partition(o->device);
    if (!part || !cubee_volume_valid(volume)) return -EINVAL;
    if (snprintf(link,sizeof(link),"/sys/dev/block/%u:%u",major(device),minor(device)) < 0) return -EIO;
    if (!realpath(link,actual)) return -errno;
    // 路径末级名称、真实父块设备和登记分区号都必须一致。
    // 这也排除 loop、U 盘或手工创建同名设备节点映射到其他块对象的情况。
    // 属性均来自已解析的内核对象，不能从 /dev/ 的字符串拼出另一个磁盘路径。
    char *leaf = strrchr(actual,'/');
    if (!leaf || strcmp(leaf+1,o->device+5)) return -ESTALE;
    int rc = cubee_attribute(actual,"partition",field);
    if (rc || strcmp(part,field)) return rc ? rc : -ESTALE;
    rc = cubee_numeric(actual,"start",&out->start_sector);
    if (!rc) rc = cubee_numeric(actual,"size",&out->sectors);
    if (rc) return rc;
    // CID 属于父卡，不能用分区名替代卡的硬件身份。
    *leaf = 0;
    leaf = strrchr(actual,'/');
    // 从分区号起点扣除 /dev/ 和前面的 p。
    // 控制器名称长度和内容必须同时匹配。
    size_t n = (size_t)(part - o->device) - 6;
    if (!leaf || strlen(leaf+1) != n || memcmp(leaf+1,o->device+5,n)) return -ESTALE;
    rc = cubee_attribute(actual,"device/cid",field);
    if (rc || !cubee_hex(field,32)) return rc ? rc : -EINVAL;
    memcpy(out->card_cid,field,33);
    memcpy(out->volume_id,volume,9);
    return cubee_storage_validate(o,out);
}

// 每次切换操作阶段都需重新核实同一张卡，以发现热插拔。
int cubee_card_match(int fd, const struct cubee_storage_options *o, uint64_t device,
                     const struct cubee_mount_identity *id)
{
    // FD 在整个准备事务内保持打开，sysfs 查询使用其实际 major:minor，而非同名猜测。
    // 最后读取同一描述符的 FAT 头，避免卡身份与另一分区内容混用。
    struct cubee_mount_identity actual;
    int rc = cubee_card_read(o,device,id->volume_id,&actual);
    if (rc) return rc;
    if (strcasecmp(id->card_cid,actual.card_cid) || id->start_sector != actual.start_sector ||
        id->sectors != actual.sectors) return -ESTALE;
    // 只读取已打开分区的首扇区，内容只用于校验，不把原始引导数据写日志。
    // 首扇区校验不会改变脏卷标记，也不会写回 FSInfo 或引导备份。
    // 错误格式必须交由明确的介质维护流程处理，不自动转换成支持的类型。
    unsigned char sector[512];
    ssize_t n = pread(fd,sector,sizeof(sector),0);
    if (n != 512) return n < 0 ? -errno : -EIO;
    return cubee_fat_verify(sector,id);
}
