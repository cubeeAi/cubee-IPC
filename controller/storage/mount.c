// 流式核对 Linux 挂载表；不保留无关条目，不执行 shell 命令。
#include "storage_internal.h"
#include <sys/sysmacros.h>

// mountinfo 中只有四种合法的路径转义。就地解码不会增长字符串。
// 挂载路径中的空格被内核转义，先解码再比较路径边界。
// 遇到未知转义时拒绝整表，避免遗漏真实覆盖关系。
static bool cubee_unescape(char *p)
{
    char *dst = p;
    while (*p) {
        if (*p != '\\') {
            *dst++ = *p++;
            continue;
        }
        // 转义必须刚好匹配内核的固定八进制形式，不能接受任意字符替换。
        // 路径解码失败必须使整条挂载记录失效，不能保留含歧义的名字。
        if (!strncmp(p,"\\040",4)) *dst++ = ' ';
        else if (!strncmp(p,"\\011",4)) *dst++ = '\t';
        else if (!strncmp(p,"\\012",4)) *dst++ = '\n';
        else if (!strncmp(p,"\\134",4)) *dst++ = '\\';
        else return false;
        p += 4;
    }
    *dst = 0;
    return true;
}

// 不把 errors=remount-ro 当作已经只读。按完整选项匹配。
// VFS 与超级块任一只读标志都使录像不可用。
// 完整逗号项比较，不把其他选项的子串当作 ro。
static bool cubee_option(const char *s, const char *name)
{
    size_t n = strlen(name);
    while (*s) {
        // 逗号分隔符不属于字段值。
        // 空项和近似名称不能满足权限要求。
        size_t len = strcspn(s,",");
        if (len == n && !memcmp(s,name,n)) return true;
        s += len;
        if (*s) ++s;
    }
    return false;
}

// CIFS 等挂载类型可能带重复选项。隔离掩码不允许按最后一个值覆盖。
// mountMask 按完整键和值解析八进制权限，兼容内核省略前导零。
// 重复或损坏值不能被当作合法私有权限，防止模糊的子串匹配。
static bool cubee_mask(const char *s, const char *key, unsigned expected)
{
    size_t n = strlen(key);
    bool seen = false;
    while (*s) {
        size_t len = strcspn(s,",");
        // 按完整键逐项读取，既不接受 fmask2 子串，也不选择重复键中的任意一个。
        // 八进制解析范围固定，空值及十进制伪装不能作为合法权限值。
        // 权限值不能包含尾部字符，数值相等而格式损坏仍需拒绝。
        // 重复键即使两个值相同也返回失败，避免依赖内核或用户工具的覆盖顺序。
        if (!strncmp(s,key,n)) {
            if (seen || len == n || strspn(s+n,"01234567") != len-n ||
                strtoul(s+n,NULL,8) != expected) return false;
            seen = true;
        }
        s += len;
        if (*s) ++s;
    }
    return seen;
}

// 自动挂载和格式化共用同一组隔离要求。
// 普通只读诊断保留对系统原有挂载的观察能力。
// 已有卷必须与自动创建卷使用相同隔离选项，不以 root 可以访问代替权限检查。
// noatime 限制读取造成的额外写入，其他三项阻止卡承载可执行/设备权限。
// FAT 的文件权限来自超级块掩码，不能只检查创建文件时传入了 0600。
// 已有挂载缺少私有掩码必须拒绝，不静默修改用户原挂载的权限语义。
// FAT 元数据错误应使卷转为只读，不能复用被配置为忽略错误继续写入的卷。
static bool cubee_isolated(const char *type, const char *vfs, const char *fs)
{
    return !strcmp(type,"vfat") && cubee_option(vfs,"nosuid") && cubee_option(vfs,"nodev") &&
           cubee_option(vfs,"noexec") && cubee_option(vfs,"noatime") &&
           cubee_option(fs,"errors=remount-ro") && cubee_mask(fs,"fmask=",0177) &&
           cubee_mask(fs,"dmask=",0077);
}

// 拒绝负数、溢出及错误的主次设备分隔符。
static bool cubee_number(const char *s, uint64_t max, uint64_t *value)
{
    if (!s || !*s || s[strspn(s,"0123456789")]) return false;
    errno = 0;
    *value = strtoull(s,NULL,10);
    return !errno && *value <= max;
}

// 只保存候选挂载点的必要证据。必须扫描到文件末尾才能排除重复和嵌套。
// 挂载源路径不参与身份判断，设备身份以内核 major:minor 校验。
// point 是解码后的挂载路径，root 是分区中被挂载的子树。
// kind 是实际挂载驱动名称，不能由引导签名推断代替。
struct cubee_target {
    unsigned matches;
    // 先排除分区另处挂载和目标下所有子挂载，不能以表面路径相同认为独占整个卷。
    // FAT 多挂载可能形成独立缓存，因此即使另一个入口来自同设备也不能接受。
    bool nested, elsewhere, isolated, readonly, subtree, wrong;
    uint64_t mount_id;
    char fs[64];
};

// mountinfo 的可选字段长度不固定，以独立的减号界定后半部分。
static int cubee_entry(char *line, const struct cubee_storage_options *o, uint64_t dev,
                        bool strict, struct cubee_target *t)
{
    char *rest = NULL, *f[6];
    // 根路径、挂载点和选项属于固定字段。
    // 传播属性等可选字段只影响分隔符的位置。
    const char *ws = " \t\r\n";
    for (size_t i = 0; i < 6; ++i) {
        f[i] = strtok_r(i ? NULL : line,ws,&rest);
        if (!f[i] || !strcmp(f[i],"-")) return -EBADMSG;
    }
    char *p;
    do p = strtok_r(NULL,ws,&rest); while (p && strcmp(p,"-"));
    if (!p) return -EBADMSG;
    // 分隔符之后至少需要文件系统、源和超级块选项。
    // 每行仅保留本次身份与容量检查所需字段。
    // mount source 和可选标签不会进入诊断输出。
    char *kind = strtok_r(NULL,ws,&rest);
    if (!kind || !strtok_r(NULL,ws,&rest)) return -EBADMSG;
    char *fs = strtok_r(NULL,ws,&rest), *minor_text = strchr(f[2],':');
    if (!fs || !minor_text || !cubee_unescape(f[3]) || !cubee_unescape(f[4]) ||
        *f[4] != '/') return -EBADMSG;
    // major:minor 必须由恰好两个十进制无符号数构成。
    // 不能把解析失败的设备号回退为根文件系统或零设备。
    *minor_text++ = 0;
    uint64_t a, b;
    if (!cubee_number(f[2],UINT32_MAX,&a) || !cubee_number(minor_text,UINT32_MAX,&b))
        return -EBADMSG;
    // 身份使用无符号内核设备号，避免 ARMv7 整数宽度截断。
    // 相同挂载点名称仍可能来自 U 盘或根分区，必须核对 major:minor。
    bool same = a == major(dev) && b == minor(dev);
    if (strcmp(o->mount_point,f[4])) {
        // 只读预检仅拒绝覆盖录像路径的子挂载。
        // 挂载维护要求整张卡独占，额外拒绝任何别处挂载和子挂载。
        // 只读预检的选择器随后核对根、设备号及可写性。
        // 严格模式也会核对与录像目录无交集的子挂载。
        // 格式化作用于整个分区。
        if (strict && same) t->elsewhere = true;
        if (cubee_beneath(f[4],o->mount_point) &&
            (strict || !strcmp(o->recording_root,f[4]) || cubee_beneath(o->recording_root,f[4])))
            t->nested = true;
        return 0;
    }
    // 挂载编号和文件系统名须完整保留。
    // 不能以截断的同名驱动通过自动挂载检查。
    if (!cubee_number(f[0],UINT64_MAX,&t->mount_id) || strlen(kind) >= sizeof(t->fs))
        return -EBADMSG;
    // 同名挂载多次出现时无法可靠判定可见层，保守拒绝。
    // 子目录覆盖即使来自同一设备，也可能改变应用数据归属。
    ++t->matches;
    t->wrong = !same;
    t->subtree = strcmp(f[3],"/") != 0;
    // 选项来源可能不同，例如 VFS 绑定只读而超级块可写。
    // 两个层面的限制都须生效。
    t->readonly = cubee_option(f[5],"ro") || cubee_option(fs,"ro");
    t->isolated = cubee_isolated(kind,f[5],fs);
    memcpy(t->fs,kind,strlen(kind)+1);
    return 0;
}

// 一行最多 64 KiB，整个命名空间最多 256 KiB。
// 超限或畸形记录直接返回错误，不能靠截断推断分区未挂载。
int cubee_mount_scan(FILE *input, const struct cubee_storage_options *o, uint64_t device,
                     bool strict, struct cubee_storage_report *r)
{
    struct cubee_target t = {0};
    // 多读取一个字节用于识别真正超限，而不是接受刚好被截断的清单。
    // 任何读取故障均中止本次诊断。
    // 空挂载表得到未挂载结果，不构造默认设备。
    char *line = malloc(65537);
    if (!line) return -ENOMEM;
    size_t bytes = 0;
    int rc = 0;
    while (!rc && fgets(line,65537,input)) {
        // fgets 在缓冲区用尽时仍有终止符。
        // 要求每个非末行带换行，避免把残缺记录拆成两次有效输入。
        size_t n = strlen(line);
        bytes += n;
        if (!n || n >= 65536 || bytes > 256*1024 || (line[n-1] != '\n' && !feof(input)))
            rc = -E2BIG;
        else rc = cubee_entry(line,o,device,strict,&t);
    }
    free(line);
    if (rc || ferror(input)) return rc ? rc : -EIO;
    // 顺序与设备现有诊断一致，多重异常时优先报告越界挂载。
    // selectMount 要求独立挂载点、整个分区和完全相符的块设备身份。
    // 对堆叠挂载、录像路径上的嵌套挂载或 bind 子树一律拒绝。
    // 缺少独立挂载是正常的未就绪状态，不尝试创建挂载目录。
    if (t.nested) r->reason = "nested_recording_mount";
    else if (t.elsewhere) r->reason = "partition_mounted_elsewhere";
    else if (!t.matches) r->reason = "device_not_mounted";
    else if (t.matches > 1) r->reason = "ambiguous_mount_point";
    else if (t.subtree) r->reason = "partition_subtree_mount";
    else if (t.wrong) r->reason = "wrong_mounted_device";
    else if (t.readonly) r->reason = "read_only_mount";
    else if (strict && !t.isolated) r->reason = "unsafe_mount_options";
    else {
        r->reason = "";
        // 只有独立挂载点与设备身份确认后才报告实际文件系统。
        // 未挂载时保留字段为空，不能把引导签名当作挂载成功。
        r->mount_id = t.mount_id;
        memcpy(r->filesystem,t.fs,sizeof(t.fs));
    }
    return 0;
}

// 失败不能视为没有其他挂载。每次重新读取当前进程命名空间。
int cubee_mount_status(const struct cubee_storage_options *o, uint64_t device, bool strict,
                       struct cubee_storage_report *r)
{
    // 不使用上次启动的标记文件作为“现在已挂载”的证据。
    // 不依赖外部 mount 程序或其文本输出。
    FILE *file = fopen("/proc/self/mountinfo","re");
    if (!file) return -errno;
    int rc = cubee_mount_scan(file,o,device,strict,r);
    return fclose(file) && !rc ? -errno : rc;
}

// mnt_id 能区分数值设备号相同的两次挂载，不能用 st_dev 替代。
int cubee_mount_id(int fd, uint64_t *id)
{
    // 不根据 /dev 路径推断，设备号复用也不能复用旧目录对象。
    // 使用当前进程 fdinfo，不访问其他进程描述符，也不依赖可替换的路径。
    // fd 数值只在对象寿命内使用，读取完成立即关闭 proc 文件。
    char path[64], data[4097];
    if (snprintf(path,sizeof(path),"/proc/self/fdinfo/%d",fd) < 0) return -EIO;
    FILE *file = fopen(path,"re");
    if (!file) return -errno;
    // 只读取小型固定格式字段，额外读取一字节用于确认没有截断大输入。
    // 挂载标识必须是完整十进制整数，解析失败不能退回猜测设备号。
    size_t n = fread(data,1,sizeof(data),file);
    int rc = ferror(file) || n == sizeof(data) ? -EIO : 0;
    if (fclose(file) && !rc) rc = -errno;
    if (rc) return rc;
    data[n] = 0;
    // 按行查找完整键，其他字段的数值不能作为挂载代际。
    // 缺失字段时停止后续文件操作。
    char *rest;
    for (char *p = strtok_r(data,"\n",&rest); p; p = strtok_r(NULL,"\n",&rest))
        if (!strncmp(p,"mnt_id:",7) && cubee_number(p+7+strspn(p+7," \t"),UINT64_MAX,id)) return 0;
    return -EBADMSG;
}
