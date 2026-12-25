// 使用稀疏普通文件模拟 FAT32 元数据，绝不打开块设备。
// 示例包括一段两簇录像、一个未引用尾簇和一个坏簇。
// 固定几何保持 FAT32 簇数下限与两份镜像关系，全部偏移可以与生产校验路径对照。
// 通过保留的非零字节检查数据区没有被触碰，不用虚构的挂载结果替代实板验证。
// 测试在临时目录生成备份，故意中断的状态可供下一阶段真实从文件重读。
// 文件内容使用非零哨兵检测越界写入，与板上正常 FAT32 具备相同的头部结构。
// 不需要创建循环设备或设备节点。镜像只能覆盖 FAT32 头部校验，硬件身份仍须另行验证。
// 镜像大小满足最小 FAT32 卷，同时保持仅该场景相关的几个扇区分配磁盘空间。
// 簇布局有可重现的边界，重复运行不依赖默认格式化器选择。
#include "../fat.h"
#include <assert.h>
enum { FAT = 6, COPY = FAT+512, DATA = COPY+512, CLUSTERS = 65534 };
static const struct cubee_mount_identity id = {
    "0123456789abcdef0123456789abcdef","6B09D82E",2048,DATA+CLUSTERS
};

// 整扇区读写检查，模拟中断时也不放宽生产代码的长度要求。
static void cubee_write(int fd, uint32_t sector, const unsigned char *p)
{
    assert(pwrite(fd,p,512,(off_t)sector*512) == 512);
}
static void cubee_read(int fd, uint32_t sector, unsigned char *p)
{
    assert(pread(fd,p,512,(off_t)sector*512) == 512);
}

// 双份 FAT 必须一致；备份引导扇区保留未设置脏位的内容。
static void cubee_fixture(int fd)
{
    // 文件逻辑长度对应登记分区长度，验证形状边界与真实设备一致。
    // 测试使用两个表和备用引导，不依赖宿主机是否安装 FAT 驱动。
    // 主引导模拟异常卸载，备份保留创建时的清洁状态。
    // 引导的非标状态仍必须保留原卷号、序列签名和目录几何。
    // 空闲计数刻意包含旧分配，以验证更新不会借用不可信的计数字段。
    assert(!ftruncate(fd,0) && !ftruncate(fd,(off_t)id.sectors*512));
    cubee_sector b = {0}, info = {0}, fat = {0}, dir = {0};
    // 引导标识模拟正常格式化器输出，保障初检也覆盖签名约定。
    // 预先保存干净的备用引导，主引导单独带异常标记。
    // 卷标签中的下划线不会因为采取默认修复策略而被改写。
    b[12] = 2;
    b[13] = 1;
    b[14] = FAT;
    b[16] = 2;
    b[21] = 0xf8;
    b[44] = 2;
    b[48] = 1;
    b[50] = 3;
    b[66] = 0x29;
    b[510] = 0x55;
    b[511] = 0xaa;
    cubee_put(b+32,id.sectors);
    cubee_put(b+36,512);
    cubee_put(b+67,0x6b09d82e);
    memcpy(b+71,"CUBEE_REC  FAT32   ",19);
    cubee_write(fd,3,b);
    b[65] = 1;
    cubee_write(fd,0,b);
    // 空闲计数的定位取决于 FSInfo 签名。
    // 容量同时扣除根目录、两个录像簇、未释放尾簇及已标记坏簇。
    cubee_put(info,0x41615252);
    cubee_put(info+484,0x61417272);
    cubee_put(info+488,CLUSTERS-5);
    // 记录后续分配提示，修复只允许刷新统计值。
    // 检查器不能基于目录遍历顺序重排卡的分配策略。
    cubee_put(info+492,7);
    cubee_put(info+508,0xaa550000);
    cubee_write(fd,1,info);
    // 簇 2 是根目录，3→4 是录像，簇 5 是未引用的尾簇，6 是坏簇。
    // 介质描述符和 FAT 状态位与分配项使用同一个头部扇区。
    // 主引导触发慢扫，模拟 Linux `fat[1]` 仍干净但卷头为脏的情况。
    // 镜像的文件本身没有损坏，即允许修复的测试只涉及分配元数据。
    uint32_t entries[] = {CUBEE_END,CUBEE_MASK,CUBEE_MASK,4,CUBEE_MASK,CUBEE_MASK,CUBEE_BAD};
    for (unsigned i = 0; i < 7; ++i) cubee_put(fat+i*4,entries[i]);
    cubee_write(fd,FAT,fat);
    cubee_write(fd,COPY,fat);
    // 目录第一条文件记录的大小跨越两个簇，避免只校验起始簇的实现也能通过。
    // 文件数据可任意编码，FAT 检查不需要理解 MP4 容器内容。
    // 坏簇旁边的孤立尾簇是自动修复候选，坏簇本身在计数时应保留。
    // 三块数据哨兵也覆盖了两个文件簇及孤簇，验证没有读取后重写媒体内容。
    memcpy(dir,"CAM00001MP4",11);
    dir[11] = 0x20;
    dir[26] = 3;
    cubee_put(dir+28,523);
    cubee_write(fd,DATA,dir);
    for (int i = 1; i <= 3; ++i) {
        memset(dir,0x60+i,512);
        cubee_write(fd,DATA+i,dir);
    }
}

// 逐字节对比目录和数据区，确认只更改了获准的元数据。
static void cubee_preserve(struct cubee_disk *d, const char *path)
{
    int fd = d->fd;
    cubee_fixture(fd);
    // 捕获完整目录扇区，包含未使用内容和文件自己的条目。
    // 同一个测试同时确认允许的改动确实发生，避免无操作路径误通过。
    // 随后还会核对坏簇不增为可用空间。
    unsigned char before[2048], after[2048];
    assert(pread(fd,before,sizeof(before),DATA*512) == sizeof(before));
    assert(!cubee_fat_repair(d,&id,path,NULL));
    assert(pread(fd,after,sizeof(after),DATA*512) == sizeof(after));
    assert(!memcmp(before,after,sizeof(before)));
    // 恢复后重新用快速路径读取实值，检查再次开机无需进入慢扫。
    // 备份已删除意味着卷可以被挂载，不残留可被不必要重放的写计划。
    // 如果测试只检查返回值，很难发现主 boot 已更新而另一张 FAT 忘记写入。
    struct cubee_header h;
    assert(!cubee_fat_header(d,&id,&h) && !h.dirty);
    assert(cubee_le32(h.info+488) == CLUSTERS-4 && cubee_le32(h.info+492) == 7);
    // 元数据恢复不能改变用户在文件系统中可见的卷标。
    assert(!memcmp(h.boot+71,"CUBEE_REC  ",11));
    cubee_sector a, z;
    // 首簇仍需指向原有第二簇，禁止按文件长度臆造另一条链。
    // 孤簇的 FAT 项虽然可清除，原数据及目录本身均未改动。
    // 计数随可用簇变化，用户可见卷名仍保持实际原值。
    cubee_read(fd,FAT,a);
    cubee_read(fd,COPY,z);
    assert(!memcmp(a,z,512) && cubee_le32(a+12) == 4 && !cubee_le32(a+20) && cubee_le32(a+24) == CUBEE_BAD);
    assert(access(path,F_OK) && errno == ENOENT);
    // 干净卷不读取目录，截断模拟盘的数据区也不影响快速检查。
    // 正常关机的卷走不改动介质的路径，可以避免每次重启扫描完整目录。
    // 镜像在测试中故意移除数据区，若误入慢扫将由真实读错误揭示。
    // 取消检查单独验证设备初次访问就能收到停止意图。
    // 这个快速检查测试不会把只读设备文件模拟成实际挂载成功。
    assert(!ftruncate(fd,DATA*512));
    assert(!cubee_fat_repair(d,&id,path,NULL));
    atomic_bool canceled = true;
    d->stop = &canceled;
    assert(!strcmp(cubee_fat_repair(d,&id,path,NULL),"fat_check_canceled"));
    d->stop = NULL;
}

// 最后一簇丢 FAT 终止项时只补分配表：原目录声明和媒体数据不改。
// 第一轮覆盖实际故障的单簇索引文件形态，第二轮覆盖多簇链的最后一簇。
// 中间断链仍须拒绝，不能把零值误当作可安全补回的链尾。
static void cubee_missing_terminator(struct cubee_disk *d, const char *path)
{
    int fd=d->fd;
    cubee_sector dir,fat,copy,before,after;
    struct cubee_header h;
    // 单簇文件的目录项声明 length=12，FAT 首项却为零。
    // 修复应只把该簇标成链尾，并把原先多出来的空闲尾簇照常回收。
    cubee_fixture(fd);
    cubee_read(fd,DATA,dir);
    cubee_put(dir+28,12);
    cubee_write(fd,DATA,dir);
    cubee_read(fd,FAT,fat);
    cubee_put(fat+12,0);
    cubee_write(fd,FAT,fat);
    cubee_write(fd,COPY,fat);
    cubee_read(fd,DATA+1,before);
    assert(!cubee_fat_repair(d,&id,path,NULL));
    cubee_read(fd,FAT,fat);
    cubee_read(fd,COPY,copy);
    assert(!memcmp(fat,copy,512));
    assert(cubee_le32(fat+12)==CUBEE_END && !cubee_le32(fat+16));
    cubee_read(fd,DATA+1,after);
    assert(!memcmp(before,after,512));
    cubee_read(fd,DATA,after);
    assert(!memcmp(dir,after,512));
    assert(!cubee_fat_header(d,&id,&h) && !h.dirty);
    assert(cubee_le32(h.info+488)==CLUSTERS-3);
    assert(access(path,F_OK)&&errno==ENOENT);
    // 两个簇的文件只丢最后一簇的终止项，前一个链接必须保留。
    // 已解除静音以外，目录和两个数据簇的哨兵均不得被修复改动。
    cubee_fixture(fd);
    cubee_read(fd,FAT,fat);
    cubee_put(fat+16,0);
    cubee_write(fd,FAT,fat);
    cubee_write(fd,COPY,fat);
    cubee_read(fd,DATA,dir);
    cubee_read(fd,DATA+2,before);
    assert(!cubee_fat_repair(d,&id,path,NULL));
    cubee_read(fd,FAT,fat);
    cubee_read(fd,COPY,copy);
    assert(!memcmp(fat,copy,512));
    assert(cubee_le32(fat+12)==4 && cubee_le32(fat+16)==CUBEE_END);
    cubee_read(fd,DATA+2,after);
    assert(!memcmp(before,after,512));
    cubee_read(fd,DATA,after);
    assert(!memcmp(dir,after,512));
    assert(!cubee_fat_header(d,&id,&h) && !h.dirty);
    assert(cubee_le32(h.info+488)==CLUSTERS-4);
    assert(access(path,F_OK)&&errno==ENOENT);
    // 文件还声明两个簇而第一簇已经断链，无法证明后续簇归属，继续拒绝。
    cubee_fixture(fd);
    cubee_read(fd,FAT,fat);
    cubee_put(fat+12,0);
    cubee_write(fd,FAT,fat);
    cubee_write(fd,COPY,fat);
    assert(!strcmp(cubee_fat_repair(d,&id,path,NULL),"fat_file_truncation_required"));
    assert(access(path,F_OK)&&errno==ENOENT);
}

// 需要修改文件、目录或不一致副本时，必须在写出计划前停止。
static void cubee_refuse(struct cubee_disk *d, const char *path)
{
    // 每一种损坏都从独立镜像开始，前一子测试的写入不会污染后一项。
    // 具体原因交给遥测映射，文件路径、槽号和帧内容不属于协议字段。
    // 截短危险由目录规定的长度超过真实链模拟，跨链指向同一簇模拟共享簇。
    // 目录类型冲突和不明孤链同样必须保留，不因现有其它可修元数据而提交部分方案。
    const char *why[] = {"fat_file_truncation_required","fat_cluster_cross_link","fat_copies_differ",
                         "fat_directory_repair_required","fat_orphan_data_recovery_required"};
    for (int i = 0; i < 5; ++i) {
        cubee_fixture(d->fd);
        cubee_sector dir, fat;
        cubee_read(d->fd,DATA,dir);
        cubee_read(d->fd,FAT,fat);
        if (i == 0) cubee_put(dir+28,12);
        if (i == 1) memcpy(dir+32,dir,32);
        if (i == 2) cubee_put(fat+20,0);
        if (i == 3) dir[11] = 0x10;
        // 未引用的链可能是目录已脱落的历史文件，原样保留两张表。
        // 无论发现错误前已经拟定多少改动，都不允许发布写前备份。
        if (i == 4) cubee_put(fat+20,4);
        cubee_write(d->fd,DATA,dir);
        cubee_write(d->fd,FAT,fat);
        if (i != 2) cubee_write(d->fd,COPY,fat);
        // 拒绝阶段应发生在任何写计划持久提交之前。
        // 遗留日志会在下一次启动产生真实行为，不只是测试内部对象。
        const char *err = cubee_fat_repair(d,&id,path,NULL);
        assert(err && !strcmp(err,why[i]) && access(path,F_OK) && errno == ENOENT);
    }
}

// 写完第一扇区后模拟断电。从磁盘重新载入计划，区分正常恢复和被其他写者修改。
static void cubee_resume(struct cubee_disk *d, const char *path)
{
    // 第一轮模拟可识别的部分提交，第二轮再模拟一个无法解释的扇区修改。
    // 成功路径应重读计划并完成两份镜像，不能仅凭同卷身份强制重放。
    // 冲突路径原样保留备份，方便人工诊断中断位置。
    // 比较备用 FAT 的一个填充字节也应失败，因为日志回退以整扇区为边界。
    struct cubee_plan *plan = calloc(1,sizeof(*plan));
    assert(plan);
    cubee_fixture(d->fd);
    struct cubee_header h;
    assert(!cubee_fat_header(d,&id,&h));
    plan->id = id;
    assert(!cubee_fat_plan(d,&h,plan) && plan->count == 4);
    // 重启从真正的磁盘文件取计划，不保留先前栈上的指针。
    // 计划含两张 FAT、FSInfo 与引导的四个扇区，保持明确边界。
    // 第二套检查器只能凭当前设备读值与卡外计划确认安全。
    assert(!cubee_plan_save(path,plan));
    cubee_write(d->fd,plan->items[0].sector,plan->items[0].after);
    memset(plan,0,sizeof(*plan));
    assert(!cubee_plan_load(path,plan) && plan->count == 4);
    // 恢复不复用之前的内存所有权表或缓存扇区。
    // 所有内容取自当前卷和重新打开的卡外事务。
    // 部分完成时可以安全重放，未预期的更新仍然必须拒绝。
    struct cubee_mount_identity other = id;
    other.start_sector++;
    assert(!strcmp(cubee_fat_repair(d,&other,path,plan),"fat_repair_card_changed"));
    cubee_sector changed;
    cubee_read(d->fd,COPY,changed);
    // 失败原因必须与不匹配的原扇区绑定，不宣称是别的录像故障。
    // 这样平台错误信息可以区分一般断电和需要人工检查的修改。
    changed[511] ^= 1;
    cubee_write(d->fd,COPY,changed);
    assert(!strcmp(cubee_fat_repair(d,&id,path,plan),"fat_repair_sector_changed"));
    changed[511] ^= 1;
    cubee_write(d->fd,COPY,changed);
    assert(!cubee_fat_repair(d,&id,path,plan));
    assert(!cubee_fat_header(d,&id,&h) && !h.dirty && access(path,F_OK) && errno == ENOENT);
    free(plan);
}

// 长文件名和其短名的字节校验必须配对，不能跳过不完整的目录项。
static void cubee_long_name(struct cubee_disk *d, const char *path)
{
    cubee_fixture(d->fd);
    cubee_sector dir;
    cubee_read(d->fd,DATA,dir);
    memcpy(dir+32,dir,32);
    memset(dir,0,32);
    // 0x41 表示这条长名只含一个槽且是序列开端。
    // 0x0f 是 VFAT 长名属性。其它保留位仍用清零值。
    dir[0] = 0x41;
    dir[11] = 0x0f;
    // 长名槽中的 UTF-16 短文本以零终止，剩余位置以 0xffff 填充。
    unsigned pos[] = {1,3,5,7,9,14,16,18,20,22,24,28,30};
    for (unsigned i = 0; i < 13; ++i) {
        dir[pos[i]] = i <= 9 ? (unsigned char)"video.mp4"[i] : 255;
        dir[pos[i]+1] = i <= 9 ? 0 : 255;
    }
    unsigned char sum = 0;
    for (int k = 32; k < 43; ++k) sum = (unsigned char)(((sum>>1)|(sum<<7))+dir[k]);
    // 只注入关联校验值错误，使名称编码与 FAT 结构的其它内容保持有效。
    // 长名错配可能影响历史录像可定位性，所以禁止借修复接口删除条目。
    // 合法长名则走普通保守修复，目录扇区在两种情况下均原样保留。
    dir[13] = sum^1;
    cubee_write(d->fd,DATA,dir);
    const char *err = cubee_fat_repair(d,&id,path,NULL);
    assert(err && !strcmp(err,"fat_directory_repair_required"));
    dir[13] = sum;
    cubee_write(d->fd,DATA,dir);
    assert(!cubee_fat_repair(d,&id,path,NULL));
    cubee_sector after;
    cubee_read(d->fd,DATA,after);
    assert(!memcmp(dir,after,512));
}

// 稀疏镜像委托 tmpfile 回收，日志使用独立私有目录，结束后显式清理。
int main(void)
{
    char prefix[] = "/tmp/cubee-fat-XXXXXX", path[128];
    assert(mkdtemp(prefix));
    assert(snprintf(path,sizeof(path),"%s/repair",prefix) > 0);
    FILE *file = tmpfile();
    assert(file);
    struct cubee_disk d = {.fd=fileno(file)};
    cubee_preserve(&d,path);
    cubee_missing_terminator(&d,path);
    cubee_refuse(&d,path);
    cubee_resume(&d,path);
    cubee_long_name(&d,path);
    assert(!fclose(file) && !rmdir(prefix));
    return 0;
}
