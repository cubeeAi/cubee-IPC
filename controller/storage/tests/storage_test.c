// 使用临时目录与内存挂载表。测试进程不调用真实挂载或格式化命令。
// 本文件验证录像预检的拒绝边界，不生成模拟硬件成功结论。
// 测试卷只由内存挂载表和临时目录组成，不访问真实 TF 卡。
// 不调用 mount、格式化或读取主机真实块设备，主机结果不代表实卡挂载验收。
// 身份匹配测试不向产品注入假数据，也没有能从配置启用的测试后端。
// 挂载清单来自字符串，用于验证拒绝决策，不能当作已挂载卷的硬件证据。
#include "../fat.h"
#include <assert.h>
#include <sys/sysmacros.h>

// 使用完整设备编号模拟同分区、其他分区和重复挂载。
// 这些值不绑定用户板卡，生产配置不会从测试中取得默认身份。
// 有效参数不等同于设备存在，测试不会真正打开这个设备名称。
// 路径满足原有绝对路径和严格子目录规则，本文件没有按此路径创建文件。
// 后续负例仅改变某个字段，确保错误来自待验证的约束。
static const struct cubee_storage_options options = {
    "/dev/mmcblk0p1","/mnt/card","/mnt/card/cubee/recordings"
};
#define MOUNT "19 3 179:1 / /mnt/card rw,nosuid,nodev,noexec,noatime - vfat source rw,fmask=0177,dmask=0077,errors=remount-ro\n"

// 输入由测试内存提供，解析与筛选复用生产路径。
static void cubee_case(const char *data, bool strict, const char *expected)
{
    FILE *f = fmemopen((void *)data,strlen(data),"r");
    assert(f);
    struct cubee_storage_report r = {0};
    int rc = cubee_mount_scan(f,&options,makedev(179,1),strict,&r);
    assert(!fclose(f));
    if (expected) assert(!rc && !strcmp(expected,r.reason));
    else assert(rc < 0);
}

// 指定不存在的普通文件确认诊断不创建路径。
static void cubee_paths(void)
{
    // 非法路径必须在介质读取之前拒绝，不能隐式规范化为另一个目标。
    // 正常路径只表示格式合法，尚未证明设备存在。
    // 录像目录不能等于整个挂载点，以免与其他卡内用途混淆。
    // 正常样例的目录严格位于独立挂载点之下。
    // 三项位置全部为绝对路径，不依赖测试的当前目录。
    assert(!cubee_storage_validate(&options,NULL));
    // 下列每种输入都可能把录像导向非预期存储。
    // 即使字符串前缀相同，也不能视为合法路径包含关系。
    // 挂载点名字的相似前缀不能越过目录边界。
    // 应用路径不能直接接管整个卷根。
    // 点号组件不能被静默清理后接受。
    // 失败应在纯参数阶段出现，不依赖真实介质才能发现路径越界。
    const char *bad[] = {"","abc","/mnt/card/","/mnt/card","/mnt/card//a","/mnt/card/a/..",
                         "/mnt/card/x/./y","/mnt/card2/app","/mnt/card/a\nx","/mnt/card/a\177"};
    struct cubee_storage_options o = options;
    for (size_t i = 0; i < sizeof(bad)/sizeof(*bad); ++i) {
        o.recording_root = bad[i];
        assert(cubee_storage_validate(&o,NULL));
    }
    // 身份值刻意与用户卡不同，避免测试默认配置成为另一条生产授权路径。
    // 起点和大小仅表达一个合法范围，不能据此宣称介质存在或容量已测量。
    // 容量字段小于最小合法分区时，错误不能拖到实际 mount 才被发现。
    struct cubee_mount_identity id = {"0123456789abcdef0123456789abcdef","ABcd0123",1,65536};
    assert(!cubee_storage_validate(&options,&id));
    id.sectors = 65535;
    assert(cubee_storage_validate(&options,&id));
    id.sectors = 65536;
    o = options;
    // 只有 MMC 分区可取得自动权限，整卡和 U 盘不得作为便利替代。
    // 路径别名即使清洗后能指向同一节点，也必须在纯参数阶段明确失败。
    // 即使普通路径或 U 盘格式合法，也不能获得自动挂载授权。
    o.device = "/dev/mmcblk0";
    assert(cubee_storage_validate(&o,&id));
    o.device = "/dev/mmcblk0p01";
    assert(cubee_storage_validate(&o,&id));
    assert(!cubee_leaf("..") && !cubee_leaf("a/b") && cubee_leaf("event-2_1.partial"));
    assert(!cubee_volume_valid("1234567x"));
}

// 测试挂载权限、转义、设备号和嵌套优先级。
static void cubee_mounts(void)
{
    // 即使路径名称相同，设备号不符也必须拒绝。
    // 堆叠或子树挂载不能被当作整个预期分区。
    // 所有失败分支使用明确原因，不允许回退根分区。
    // 比较明确的失败原因，避免错误路径被另一条拒绝偶然掩盖。
    // 相同设备另处挂载及嵌套挂载都拒绝，避免 FAT 出现多写视图。
    // 基线包含整个分区根、正确设备号和固定隔离选项，表示允许安全复用的内存状态。
    // 设备未挂载与挂错设备有不同结果，调用者不能把所有 false 都当成允许 mount。
    // 正常清单含全部私有掩码和错误转只读策略，避免正例缺省偷偷放宽条件。
    // 实际挂载对象不在主机创建，选择器只处理这份解析后的独立记录。
    cubee_case(MOUNT,true,"");
    cubee_case(MOUNT MOUNT,false,"ambiguous_mount_point");
    cubee_case("2 3 179:1 / /mnt/card ro - vfat src rw\n",false,"read_only_mount");
    cubee_case("2 3 179:1 / /mnt/card rw - vfat src ro\n",false,"read_only_mount");
    cubee_case("2 3 179:1 / /mnt/card rw - vfat src rw\n",true,"unsafe_mount_options");
    cubee_case("2 3 179:1 /dir /mnt/card rw - vfat src rw\n",false,"partition_subtree_mount");
    cubee_case("2 3 179:2 / /mnt/card rw - vfat src rw\n",false,"wrong_mounted_device");
    cubee_case(MOUNT "2 3 179:2 / /mnt/card/cubee rw - vfat src rw\n",false,"nested_recording_mount");
    cubee_case(MOUNT "2 3 179:2 / /mnt/card/other rw - vfat src rw\n",false,"");
    cubee_case(MOUNT "2 3 179:1 / /mnt/other rw - vfat src rw\n",true,"partition_mounted_elsewhere");
    cubee_case("2 3 179:1 / /mnt\\040card rw - vfat src rw\n",false,"device_not_mounted");
    cubee_case("2 3 179:1 / /mnt\\004card rw - vfat src rw\n",false,NULL);
    cubee_case("2 3 179:1 / /mnt/card rw vfat src rw\n",false,NULL);
    // 超限清单必须整体失败，不能保留可误判的前半部分。
    // 非法设备号和缺失字段也不能自动补全。
    char *too_long = malloc(65540);
    assert(too_long);
    memset(too_long,'x',65539);
    too_long[65539] = 0;
    cubee_case(too_long,false,NULL);
    free(too_long);
}

// 对临时目录做真实的逐级打开和私有路径创建；不依赖宿主机 TF 设备。
static void cubee_directories(void)
{
    char tmp[] = "/tmp/cubee-directory-XXXXXX", path[256], root[256], link[256];
    assert(mkdtemp(tmp));
    assert(snprintf(path,sizeof(path),"%s/mnt",tmp)>0);
    int fd = cubee_empty_target(path);
    assert(fd >= 0);
    struct stat st;
    assert(!fstat(fd,&st));
    assert(snprintf(root,sizeof(root),"%s/mnt/files",tmp)>0);
    struct cubee_storage_options o = {root,path,root};
    struct cubee_storage_report r;
    assert(cubee_storage_probe(&o,&r) == -ENOENT && !strcmp(r.reason,"device_unavailable"));
    // 错误设备必须在第一层 mkdir 前失败，防止未挂载时在 NAND 造目录。
    // 错误设备号与真实临时根只差一位，保证路径本身仍有效可访问。
    // 错误必须来自身份约束，不能被路径缺失掩盖。
    assert(cubee_prepare_tree(&o,st.st_dev+1,NULL) < 0);
    assert(!cubee_prepare_tree(&o,st.st_dev,NULL));
    assert(!cubee_prepare_tree(&o,st.st_dev,NULL));
    assert(cubee_empty_target(path) == -ENOTEMPTY);
    // 权限变化后再次准备不能覆盖原目录。
    // 即使真实设备编号保持不变也必须拒绝访问。
    assert(!chmod(root,0755));
    assert(cubee_prepare_tree(&o,st.st_dev,NULL) == -EPERM);
    assert(!chmod(root,0700));
    assert(!cubee_storage_probe(&o,&r) && !r.ready && !strcmp(r.reason,"not_block_device"));
    {
        // 本测试把普通空文件作为错误设备输入，不模拟硬件帧或存储成功。
        // 普通文件即使可以打开，也必须在读取签名前拒绝。
        int sentinel = openat(fd,"plain",O_CREAT|O_EXCL|O_WRONLY,0600);
        assert(sentinel >= 0 && !close(sentinel));
        char ordinary[256];
        assert(snprintf(ordinary,sizeof(ordinary),"%s/mnt/plain",tmp)>0);
        o.device = ordinary;
        assert(!cubee_storage_probe(&o,&r) && !strcmp(r.reason,"not_block_device"));
        o.device = root;
        assert(!unlinkat(fd,"plain",0));
    }
    // 祖先软链接即使指向同一文件系统也必须拒绝，不允许改走其他应用目录。
    // 链接与目标同属一个文件系统，故只检查 st_dev 的实现仍可能错误放行。
    // NOFOLLOW 与固定挂载 ID 必须共同保护每一级组件。
    assert(!symlinkat("files",fd,"alias"));
    assert(snprintf(link,sizeof(link),"%s/mnt/alias/nested",tmp)>0);
    o.recording_root = link;
    assert(cubee_prepare_tree(&o,st.st_dev,NULL) < 0 && cubee_walk(link) < 0);
    assert(!unlinkat(fd,"alias",0));
    assert(!close(fd) && !rmdir(root) && !rmdir(path) && !rmdir(tmp));
}

// 无法验证卡身份时，禁止暴露未经核实的卷号。
int main(void)
{
    cubee_paths();
    cubee_mounts();
    cubee_directories();
    // 类型提示不等于文件系统损坏检查，也不意味着可以写入。
    // 测试用人工扇区，无用户数据。
    // 报告只保留预定义类型，不能包含卷标、路径或扇区其他数据。
    unsigned char p[512] = {0};
    char volume[9];
    memcpy(p+54,"FAT16   ",8);
    assert(!strcmp(cubee_signature(p),"fat16") && cubee_fat_serial(p,volume));
    p[510] = 0x55;
    p[511] = 0xaa;
    p[38] = 0x29;
    cubee_put(p+39,0xabc12345);
    assert(!cubee_fat_serial(p,volume) && !strcmp(volume,"ABC12345"));
    memcpy(p+3,"EXFAT   ",8);
    assert(!strcmp(cubee_signature(p),"exfat"));
    return 0;
}
