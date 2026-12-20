// 自动挂载仅针对配置中明确绑定的卡。创建目录前确认所有权与独占性。
// 自动准备先核对完整的登记卡身份。设备的开机观察者和录像工作者共用启动检查。
// 准备事务只发生在取得存储写入对象之前，不与当前录像文件交错。
// 卡缺失或身份不符时返回诊断，由原有录像退避和存储观察者重新核对。
// 现有挂载只能安全复用或明确拒绝，不自动 remount 为可写。
// 新挂载使用固定分区和空挂载点描述符，禁止解析成其他绝对路径。
// 挂载成功后重新打开可见卷根，设备和权限核对通过才创建录像子目录。
// 所有权和挂载代际逐级确认，避免路径替换使文件写入回退到 NAND。
#include "fat.h"
#include <dirent.h>
#include <sys/mount.h>

// 仅当内核明确报告未挂载时才允许执行挂载。解析失败或权限异常都不能视为空闲。
int cubee_prepared(const struct cubee_storage_options *o, uint64_t device, bool *exists)
{
    // 独立设备身份、整个分区、只读及嵌套检查复用只读预检的规则。
    // 额外约束自动模式的文件系统和私有权限，不擅自 remount 现有卷。
    // 未挂载是可准备的状态，其他拒绝原因都保留为错误，不能混成同一个 false。
    // 调用者据此区分“允许新建挂载”和“必须停止以保护原状态”。
    struct cubee_storage_report r = {0};
    int rc = cubee_mount_status(o,device,true,&r);
    if (rc) return rc;
    if (*r.reason && strcmp(r.reason,"device_not_mounted")) return -EPERM;
    *exists = !*r.reason;
    return 0;
}

// 父目录必须已存在且不含软链接。仅允许创建最后一级挂载点。
// 已有目录不能对组或其他用户开放写入，不能遮蔽已有文件。
int cubee_empty_target(const char *path)
{
    // 返回目录 FD 的关闭职责转交调用者，挂载使用此 FD 而不是重解析字符串。
    // 仅最后一级可能新建，之前已经完成设备和卡身份校验。
    // 末级名字仍使用同一安全组件规则，不接受点目录或过长名称。
    if (!cubee_clean_path(path) || !cubee_leaf(strrchr(path,'/')+1)) return -EINVAL;
    char *base = strdup(path);
    if (!base) return -ENOMEM;
    char *last = strrchr(base,'/');
    if (last == base) last[1] = 0;
    else *last = 0;
    // 挂载点可能直接位于根目录下。
    // 此时父目录路径仍保留根分隔符。
    int parent = cubee_walk(base);
    free(base);
    if (parent < 0) return parent;
    const char *leaf = strrchr(path,'/')+1;
    // 新建挂载点的父目录也需提交，失败仍不执行 mount 或清空任何目录。
    // EEXIST 仅表示名字存在，仍需 NOFOLLOW 打开并验证类型、属主和可写权限。
    // 非空目录会在下面拒绝，不递归清理，也不通过隐藏旧文件换取挂载成功。
    if (mkdirat(parent,leaf,0700)) {
        if (errno != EEXIST) return cubee_done(parent,-errno);
    } else if (fsync(parent)) return cubee_done(parent,-errno);
    // 父 FD 的关闭失败须合并结果，若返回对象尚未移交，则连同对象一起释放。
    // 所有文件检查只读取刚打开的对象，不能用先前路径 stat 代替。
    int fd = openat(parent,leaf,CUBEE_DIR_FLAGS);
    int rc = cubee_done(parent,fd < 0 ? -errno : 0);
    if (rc) return fd < 0 ? rc : cubee_done(fd,rc);
    struct stat st;
    if (fstat(fd,&st)) return cubee_done(fd,-errno);
    // 目录属主必须是准备者，已有目录不能允许其他用户修改。
    // 父目录沿用厂家布局，固定描述符和后续设备校验防止路径被移动后转写 NAND。
    if (st.st_uid != geteuid() || (st.st_mode&0022)) return cubee_done(fd,-EPERM);
    int scan = openat(fd,".",CUBEE_DIR_FLAGS);
    if (scan < 0) return cubee_done(fd,-errno);
    // 只取一个条目即可确定非空，不能为此按目录全部文件数分配内存。
    // EOF 才表示确实空目录，其他读取错误一律保守拒绝。
    DIR *entries = fdopendir(scan);
    if (!entries) return cubee_done(fd,cubee_done(scan,-errno));
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(entries);
        if (!e) {
            rc = -errno;
            break;
        }
        if (strcmp(e->d_name,".") && strcmp(e->d_name,"..")) {
            rc = -ENOTEMPTY;
            break;
        }
    }
    if (closedir(entries) && !rc) rc = -errno;
    return rc ? cubee_done(fd,rc) : fd;
}

// 仅在设备号、私有权限和挂载编号全部满足时继续进入下一层。
static int cubee_private(int fd, uint64_t device, uint64_t *mount_id)
{
    struct stat st;
    if (fstat(fd,&st)) return -errno;
    // 同一设备号的绑定挂载仍可指向不同子树，必须同时固定本次挂载 ID。
    // 此 ID 在后续每一级对照，重新挂载或覆盖目录必须使旧准备失败。
    if ((uint64_t)st.st_dev != device || st.st_uid != geteuid() || (st.st_mode&0077)) return -EPERM;
    return cubee_mount_id(fd,mount_id);
}

// 相对于已固定的挂载目录逐层 mkdir，拒绝创建过程中插入的链接或子挂载。
// 每一级都同步父目录，使得断电后可从已完成的层次继续。
int cubee_prepare_tree(const struct cubee_storage_options *o, uint64_t device, const atomic_bool *stop)
{
    // 每级使用 NOFOLLOW、设备号及挂载代际校验，不修正现有可疑目录权限。
    // 根目录私有性先于第一个 mkdirat 检查，不能先写后发现权限不符。
    int fd = cubee_walk(o->mount_point);
    if (fd < 0) return fd;
    uint64_t id;
    int rc = cubee_private(fd,device,&id);
    // 路径校验已要求录像根严格位于挂载点下，剩余路径仅作为组件逐级处理。
    // 每个组件仍再次检查安全叶子名，不允许点号、路径分隔或控制字符逃逸。
    char *relative = strdup(o->recording_root+strlen(o->mount_point)+1);
    if (!relative) return cubee_done(fd,-ENOMEM);
    char *rest = NULL;
    for (char *p = strtok_r(relative,"/",&rest); p && !rc; p = strtok_r(NULL,"/",&rest)) {
        // 每层创建前检查取消，收口请求到来后不继续推进新的目录工作。
        // 目录已存在时保持原内容和权限，不能把 EEXIST 当作授权覆盖。
        if (stop && atomic_load(stop)) rc = -ECANCELED;
        else if (!cubee_leaf(p)) rc = -EINVAL;
        else if (mkdirat(fd,p,0700) && errno != EEXIST) rc = -errno;
        if (rc) break;
        // mkdirat 成功或 EEXIST 都不代表目录仍是刚刚看到的对象。
        // 只接受随后真正打开的普通目录，打开之后再核对设备、属主、掩码及挂载代际。
        int child = openat(fd,p,CUBEE_DIR_FLAGS);
        if (child < 0) {
            rc = -errno;
            break;
        }
        // 绑定挂载即使设备号相同也不能混用，私有目录不以 chmod 静默修正。
        // 目录项先同步再释放父句柄，卡错误必须作为准备失败返回。
        // 不会在错误后用绝对路径重新寻找并继续写入。
        uint64_t child_id;
        rc = cubee_private(child,device,&child_id);
        if (!rc && child_id != id) rc = -ESTALE;
        if (!rc && fsync(fd)) rc = -errno;
        rc = cubee_done(fd,rc);
        fd = child;
    }
    free(relative);
    // 最末级目录同步完成才算准备成功，文件写入器接下来另行取得排他锁。
    // 准备与写入的提交事实分开，尚无媒体时不能向用户报告已有可播放录像。
    if (!rc && fsync(fd)) rc = -errno;
    return cubee_done(fd,rc);
}

// 不使用可变化的设备路径作为 mount 的实际参数，使用已校验描述符。
// 目标空目录检查和 FAT 扫描之间可能发生热插拔，前后都需复核。
static int cubee_attach(int fd, uint64_t device, const struct cubee_storage_options *o,
                        const struct cubee_mount_identity *id, struct cubee_startup_check *check,
                        bool *mounted)
{
    // proc FD 路径引用已经打开的内核对象，采用标准 mount 系统调用。
    // 不运行 shell、mount 命令或隐式模块加载工具，不把配置字符串当作脚本执行。
    int target = cubee_empty_target(o->mount_point);
    if (target < 0) return target;
    bool exists;
    // 挂载前的二次读取排除已被其他管理进程抢占的路径。
    // 发现冲突时不主动卸载其他人的挂载。
    int rc = cubee_prepared(o,device,&exists);
    if (!rc && exists) rc = -EBUSY;
    if (!rc) rc = cubee_card_match(fd,o,device,id);
    // 启动检查可能持有独占写描述符，退出后复核身份。
    // 普通格式化后的验证不执行脏卷修复。
    if (!rc && check) {
        rc = cubee_startup_card(check,fd,device,o,id);
        if (!rc && check->stop && atomic_load(check->stop)) rc = -ECANCELED;
        if (!rc) rc = cubee_card_match(fd,o,device,id);
        if (!rc) rc = cubee_prepared(o,device,&exists);
        if (!rc && exists) rc = -EBUSY;
    }
    if (!rc) {
        // 挂载参数固定为无执行/设备/提权权限及私有 FAT 掩码，不接受任意选项注入。
        // 这些标志不依赖卡上可修改的配置文件，启动重试也不会逐步放宽限制。
        // 已登记身份失配时前面已经退出，不会借重试转向其他插槽或磁盘。
        // 系统调用成功只建立挂载，目录私有性与真实就绪仍由后置检查保证。
        char from[64], to[64];
        unsigned long flags = MS_NOSUID|MS_NODEV|MS_NOEXEC|MS_NOATIME;
        if (snprintf(from,sizeof(from),"/proc/self/fd/%d",fd) < 0 ||
            snprintf(to,sizeof(to),"/proc/self/fd/%d",target) < 0) rc = -EIO;
        else if (mount(from,to,"vfat",flags,"fmask=0177,dmask=0077,errors=remount-ro")) rc = -errno;
        // 这里只记录本次是否创建了挂载，后续身份、目录和容量仍可能失败。
        // 后置检查失败保留错误，不猜测哪一次管理员挂载可安全卸载。
        else *mounted = true;
    }
    return cubee_done(target,rc);
}

// 成功挂载后必须从新的挂载表和目录再次确认设备，不能仅依赖 mount 返回值。
static int cubee_prepare(const struct cubee_storage_options *o, const struct cubee_mount_identity *id,
                         struct cubee_startup_check *check, bool *mounted)
{
    // 卡缺失或身份不符时返回诊断，由原有录像退避和存储观察者重新核对。
    // 仅已登记身份可以尝试开机挂载，配置缺失时不读取备用插槽。
    if (!mounted || !id) return -EINVAL;
    *mounted = false;
    int rc = cubee_storage_validate(o,id);
    if (rc) return rc;
    const atomic_bool *stop = check ? check->stop : NULL;
    if (stop && atomic_load(stop)) return -ECANCELED;
    // 内核挂载和私有目录属主需要 root。
    // 权限不足时不使用外部程序提权。
    if (geteuid()) return -EPERM;
    int fd = open(o->device,CUBEE_PART_FLAGS);
    if (fd < 0) return -errno;
    struct stat st;
    if (fstat(fd,&st)) return cubee_done(fd,-errno);
    if (!S_ISBLK(st.st_mode)) return cubee_done(fd,-ENOTBLK);
    // FD 在整个准备事务内保持打开，sysfs 查询使用其实际 major:minor，而非同名猜测。
    // 最后读取同一描述符的 FAT 头，避免卡身份与另一分区内容混用。
    uint64_t device = st.st_rdev;
    bool exists;
    rc = cubee_card_match(fd,o,device,id);
    if (!rc) rc = cubee_prepared(o,device,&exists);
    if (!rc && !exists) rc = cubee_attach(fd,device,o,id,check,mounted);
    if (!rc) rc = cubee_prepared(o,device,&exists);
    // 卡在 mount 期间被移除或更换时，后置身份检查必须阻止进一步写入。
    // 错误保留真实挂载状态供管理员处理，程序不自动猜测可卸载哪个卷。
    if (!rc && !exists) rc = -ESTALE;
    if (!rc) rc = cubee_card_match(fd,o,device,id);
    // 目录树函数还会逐级检查上下文和固定 FD，只有确认处于卡内才创建。
    if (!rc) rc = cubee_prepare_tree(o,device,stop);
    if (!rc) {
        // 最终只读预检核对实际容量、路径与挂载状态，不能由 mount 返回零值推断全部就绪。
        // 无空间或目录改变仍返回真实错误，后续 录像存储不会在错误根目录启动。
        struct cubee_storage_report report;
        rc = cubee_storage_probe(o,&report);
        if (!rc && !report.ready) rc = -ENODEV;
    }
    return cubee_done(fd,rc);
}

// 普通准备不进入修复路径，格式化验证也使用该入口。
int cubee_storage_prepare(const struct cubee_storage_options *o,
                          const struct cubee_mount_identity *id, bool *mounted)
{
    return cubee_prepare(o,id,NULL,mounted);
}

// 启动检查共享一次失败记录，避免后台任务重复触发昂贵的全盘扫描。
int cubee_storage_startup(struct cubee_startup_check *check, const struct cubee_storage_options *o,
                          const struct cubee_mount_identity *id, bool *mounted)
{
    // 检查器在一个服务生命周期内复用。
    // 调用者在不同工作者之间串行化这个入口。
    if (!check) return -EINVAL;
    int rc = cubee_prepare(o,id,check,mounted);
    // 发现设备消失时下一次必须重新识别。
    // 未成功恢复前保留失败信息，避免重复执行相同修复。
    if (!rc || rc == -ENOENT) {
        check->reason = NULL;
        check->blocked = (struct cubee_mount_identity){0};
    }
    return rc;
}
