// 卡外修复日志兼容已有 Identity、Patches 和扇区字节数组。
// 日志从不作为任意写入授权，重启后必须基于原始视图重新推导完整计划。
// 开机自检沿用当前已登记卡配置和唯一存储介质的约束。
// 检查与网络和录像写入解耦，摄像头关闭时也可准备回看所需的介质。
// 只有启动检查能建立 FAT 修复事务，格式化验证仍使用原有挂载入口。
// 先只读判定健康状态，再为可能写入的操作获取块设备排他权限。
// 断电日志位于设备控制状态旁，格式仅服务于未完成的同卷修复。
// 写前和写后的校验基于实际卡内容，旧成功记录不作为新一轮写入许可。
#include "fat.h"
#include "json_fields.h"
#include <inttypes.h>

// 读取上限覆盖最坏的 JSON 扇区编码，而非由介质声明决定内存规模。
// 日志中只含分区身份和受限的元数据字节，不保存录像数据。
// 如果格式不能解析，则保留现场，既不采用日志也不写回默认状态。
enum { CUBEE_BACKUP_LIMIT = 768*1024 };

// 每一项必须是完整扇区，禁止用零补全截断的备份。
static bool cubee_decode_sector(yyjson_val *arr, unsigned char *p)
{
    // 空计划没有事务意义，也无从判断曾写过哪些值。
    // 每个字节最多四个字符的最坏 JSON 编码受记录数和文件长度双重限制。
    // 恢复只依赖边界内的正式记录和当前介质，不使用进程中的旧引用。
    if (!yyjson_is_arr(arr) || yyjson_arr_size(arr) != 512) return false;
    size_t i, n;
    yyjson_val *v;
    yyjson_arr_foreach(arr,i,n,v) {
        if (!yyjson_is_uint(v) || yyjson_get_uint(v) > 255) return false;
        p[i] = (unsigned char)yyjson_get_uint(v);
    }
    return true;
}

// 读取旧日志中的小写卡属性、首字母大写补丁字段。
static int cubee_decode_plan(yyjson_val *root, struct cubee_plan *plan)
{
    // Identity 同时绑定 CID、容量和卷序列，换卡不会继承旧修复授权。
    // Patches 按验证后的提交顺序存放整扇区，便于续接和回读。
    // 结构不存挂载路径、用户媒体数据或采集状态。
    static const char *const fields[] = {"Identity","Patches"};
    static const char *const keys[] = {"card_cid","volume_id","start_sector","sectors"};
    static const char *const patch[] = {"Sector","Before","After"};
    yyjson_val *id = yyjson_obj_get(root,"Identity"), *items = yyjson_obj_get(root,"Patches");
    const char *cid = cubee_text(id,"card_cid",32), *volume = cubee_text(id,"volume_id",8);
    if (!cubee_fields(root,fields,2) || !cubee_fields(id,keys,4) || !cid || !volume ||
        !yyjson_is_uint(yyjson_obj_get(id,"start_sector")) || !yyjson_is_uint(yyjson_obj_get(id,"sectors")) ||
        !yyjson_arr_size(items) || yyjson_arr_size(items) > CUBEE_PATCHES) return -EBADMSG;
    memcpy(plan->id.card_cid,cid,strlen(cid)+1);
    memcpy(plan->id.volume_id,volume,strlen(volume)+1);
    plan->id.start_sector = yyjson_get_uint(yyjson_obj_get(id,"start_sector"));
    plan->id.sectors = yyjson_get_uint(yyjson_obj_get(id,"sectors"));
    size_t i, n;
    yyjson_val *item;
    yyjson_arr_foreach(items,i,n,item) {
        struct cubee_patch *p = &plan->items[i];
        yyjson_val *number = yyjson_obj_get(item,"Sector");
        if (!cubee_fields(item,patch,3) || !yyjson_is_uint(number) || yyjson_get_uint(number) > UINT32_MAX ||
            !cubee_decode_sector(yyjson_obj_get(item,"Before"),p->before) ||
            !cubee_decode_sector(yyjson_obj_get(item,"After"),p->after)) return -EBADMSG;
        p->sector = (uint32_t)yyjson_get_uint(number);
    }
    plan->count = (unsigned)yyjson_arr_size(items);
    return 0;
}

// 不存在表示全新检查。其他错误一律阻止打开写端。
int cubee_plan_load(const char *path, struct cubee_plan *plan)
{
    plan->count = 0;
    int fd = open(path,CUBEE_PART_FLAGS);
    // 权限和介质错误不得解释为无日志。
    // 启动后仍保留原备份供人工检查。
    if (fd < 0) return errno == ENOENT ? 0 : -errno;
    struct stat st;
    if (fstat(fd,&st)) return cubee_done(fd,-errno);
    if (!S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > CUBEE_BACKUP_LIMIT)
        return cubee_done(fd,-EBADMSG);
    // 有界读取额外检测一个字节，文件增长和截断均视为异常。
    // 原地解析借用临时内存，解码后只保留补丁数值。
    size_t size = (size_t)st.st_size;
    char *data = malloc(size+YYJSON_PADDING_SIZE);
    if (!data) return cubee_done(fd,-ENOMEM);
    // 只接受上面取得的完整快照，不解析部分正文。
    size_t used = 0;
    int rc = 0;
    while (used <= size) {
        ssize_t got = read(fd,data+used,size+1-used);
        if (got < 0 && errno == EINTR) continue;
        if (got < 0) rc = -errno;
        if (got <= 0) break;
        used += (size_t)got;
    }
    // 读取中收到信号时可以重试，实际长度改变则拒绝恢复计划。
    // yyjson 原地解析要求正文后保留零填充，额外探测的长度不属于正文。
    if (!rc && used != size) rc = -EIO;
    rc = cubee_done(fd,rc);
    memset(data+size,0,YYJSON_PADDING_SIZE);
    yyjson_doc *doc = rc ? NULL : yyjson_read(data,size,YYJSON_READ_INSITU);
    if (!rc) rc = doc ? cubee_decode_plan(yyjson_doc_get_root(doc),plan) : -EBADMSG;
    yyjson_doc_free(doc);
    free(data);
    return rc;
}

// 流式编码字节数组，避免在内存中再构建十多万个 JSON 节点。
static bool cubee_encode_sector(FILE *f, const unsigned char *p)
{
    if (fputc('[',f) == EOF) return false;
    for (unsigned i = 0; i < 512; ++i)
        if (fprintf(f,"%s%u",i ? "," : "",(unsigned)p[i]) < 0) return false;
    return fputc(']',f) != EOF;
}

// 串行写入同目录临时文件，内容同步成功后原子改名并同步父目录。
// 只接收经过校验的十六进制卡标识，无需转义任意外部文本。
int cubee_plan_save(const char *path, const struct cubee_plan *plan)
{
    const struct cubee_mount_identity *id = &plan->id;
    // FAT 的首次扇区写入必须晚于备份的持久提交。
    // 临时文件的缺省权限是 0600，创建在最终文件同目录以便原子替换。
    // 当同步或重命名失败时，仅清理本次临时文件。
    // 恢复前只认可已同步到磁盘目录的正式日志文件。
    // 成功修复删除日志之前，断电均能重新读取原值与目标值。
    if (!cubee_clean_path(path) || !plan->count || plan->count > CUBEE_PATCHES ||
        !cubee_volume_valid(id->volume_id) || strlen(id->card_cid) != 32 ||
        strspn(id->card_cid,"0123456789abcdefABCDEF") != 32) return -EINVAL;
    char *dir = strdup(path), *name = NULL;
    if (!dir) return -ENOMEM;
    strrchr(dir,'/')[1] = 0;
    int parent = open(dir,CUBEE_DIR_FLAGS);
    int rc = parent < 0 ? -errno : 0;
    if (!rc && asprintf(&name,"%s.cubee-fat-repair-XXXXXX",dir) < 0) rc = -ENOMEM;
    free(dir);
    if (rc) return parent < 0 ? rc : cubee_done(parent,rc);
    // 临时文件与正式日志位于同一目录，确保 rename 无跨设备问题。
    // 失败清理只针对当前创建的临时文件。
    int fd = mkostemp(name,O_CLOEXEC);
    if (fd < 0) rc = -errno;
    FILE *f = rc ? NULL : fdopen(fd,"w");
    if (fd >= 0 && !f) rc = cubee_done(fd,-errno);
    if (f) {
        if (fprintf(f,"{\"Identity\":{\"card_cid\":\"%s\",\"volume_id\":\"%s\","
                    "\"start_sector\":%" PRIu64 ",\"sectors\":%" PRIu64 "},\"Patches\":[",
                    id->card_cid,id->volume_id,id->start_sector,id->sectors) < 0) rc = -EIO;
        for (unsigned i = 0; !rc && i < plan->count; ++i) {
            const struct cubee_patch *p = &plan->items[i];
            if (fprintf(f,"%s{\"Sector\":%" PRIu32 ",\"Before\":",i ? "," : "",p->sector) < 0 ||
                !cubee_encode_sector(f,p->before) || fputs(",\"After\":",f) == EOF ||
                !cubee_encode_sector(f,p->after) || fputc('}',f) == EOF) rc = -EIO;
        }
        // 临时文件先写完并同步，避免进程中断把已保存的备份替换成半段 JSON。
        // 关闭时还能捕获普通写入未及时反馈的错误。
        // 父目录成功同步之后才拥有发生断电时可查找的副本。
        if (!rc && (fputs("]}\n",f) == EOF || fflush(f) || fsync(fd))) rc = -EIO;
        if (fclose(f) && !rc) rc = -errno;
    }
    // 同步的对象是卡外事务目录，保证重命名后的路径可以跨重启查找。
    // 删除事务也要同步目录，避免完成后正常挂载又拾取过时日志。
    // 不依靠卷内任何路径承载这一步。
    if (!rc && rename(name,path)) rc = -errno;
    if (fd >= 0 && rc && unlink(name) && errno != ENOENT) rc = -EIO;
    if (!rc && fsync(parent)) rc = -errno;
    free(name);
    return cubee_done(parent,rc);
}

// 精确匹配原身份，几何信息不变仍不能跨卷复用修复计划。
static bool cubee_same(const struct cubee_mount_identity *a, const struct cubee_mount_identity *b)
{
    return !strcmp(a->card_cid,b->card_cid) && !strcmp(a->volume_id,b->volume_id) &&
           a->start_sector == b->start_sector && a->sectors == b->sectors;
}

// 重启时扇区只允许两种状态，其他值可能来自重新插卡或其他文件系统写者。
static const char *cubee_restore(struct cubee_disk *d, const struct cubee_mount_identity *id,
                                  const struct cubee_plan *pending)
{
    // 设备节点名未变时仍可能已换卡或格式化，因此必须先确认完整登记身份。
    // 待恢复日志只能在其绑定的卷继续生效，不根据当前路径临时改写。
    // 不同身份的日志保持原状以供排查。
    if (!cubee_same(id,&pending->id)) return "fat_repair_card_changed";
    for (unsigned i = 0; i < pending->count; ++i) {
        const struct cubee_patch *p = &pending->items[i];
        // 恢复中的每个原值必须可与现在的扇区状态参照。
        // 不允许相同位置在日志内有两个互相冲突的版本。
        // 位置受已重新核实的分区长度约束，先验限制不取代后续重新生成计划。
        // 任何一个扇区不匹配都可能是撕裂写或外部修复，宁可保留备份供人工检查。
        if (p->sector >= id->sectors) return "fat_repair_backup_invalid";
        for (unsigned k = 0; k < i; ++k)
            if (pending->items[k].sector == p->sector) return "fat_repair_backup_invalid";
        cubee_sector current;
        const char *err = cubee_fat_read(d,p->sector,current,512);
        if (err) return err;
        if (memcmp(current,p->before,512) && memcmp(current,p->after,512)) return "fat_repair_sector_changed";
    }
    // 已经逐扇区验证当前介质内容。
    // 调用者只能用这个视图推导计划，不允许将备份直接写回。
    d->overlay = pending;
    return NULL;
}

// 再次比较原内容，已经写完的扇区可以跳过。清除引导标记前先同步其余表项。
// 写阶段不主动中断；断电后仍能依据卡外日志重试。
static const char *cubee_apply(int fd, const struct cubee_plan *plan)
{
    // 提交面对可能已经写过一部分的介质，每个位置按原值、目标值或冲突区分。
    // 已是目标值的扇区跳过，以保持重启续接幂等。
    // 单扇区写入失败后仍保留原始备份，避免盲目继续写后续扇区。
    // 主引导在计划末尾，切换清洁标记前同步此前 FAT 更新。
    // 结束时硬件同步和逐项读取均通过才返回，保持成功状态与真实磁盘一致。
    struct cubee_disk raw = {.fd=fd};
    cubee_sector current;
    for (unsigned i = 0; i < plan->count; ++i) {
        const struct cubee_patch *p = &plan->items[i];
        if (cubee_fat_read(&raw,p->sector,current,512)) return "fat_io_error";
        // 续接已完成的扇区不用重复刷卡，只有原值匹配时才写入。
        // 另一种值代表已出现未知修改或撕裂写，必须留下日志和原卡可供确认。
        // 保护按整扇区比较，同时涵盖不准备主动改变的周围字节。
        if (!memcmp(current,p->after,512)) continue;
        if (memcmp(current,p->before,512)) return "fat_repair_sector_changed";
        if ((!p->sector && fsync(fd)) || pwrite(fd,p->after,512,(off_t)p->sector*512) != 512)
            return "fat_io_error";
    }
    // 有或没有主引导补丁都必须同步 FAT 及计数扇区。
    // 每个位置的最终字节需要从设备回读，不能用提交内存中的值替代。
    // 读回的确认与随后第二次所有权扫描是互补的验证。
    if (fsync(fd)) return "fat_io_error";
    for (unsigned i = 0; i < plan->count; ++i) {
        const struct cubee_patch *p = &plan->items[i];
        if (cubee_fat_read(&raw,p->sector,current,512) || memcmp(current,p->after,512))
            return "fat_repair_verify_failed";
    }
    return NULL;
}

// 备份只有在写后全盘核验通过时才允许清理。同步目录失败也不能宣告完成。
// 只删除卡外固定路径中的已结束记录，不处置 TF 卡内容。
// 清理或目录同步失败阻止本轮挂载，以便后续检查真实事务状态。
static const char *cubee_retire(const char *path)
{
    char *dir = strdup(path);
    if (!dir) return "fat_repair_backup_unavailable";
    strrchr(dir,'/')[1] = 0;
    int fd = open(dir,CUBEE_DIR_FLAGS);
    free(dir);
    if (fd < 0 || cubee_done(fd,unlink(path) || fsync(fd) ? -EIO : 0))
        return "fat_repair_backup_unavailable";
    return NULL;
}

// 空计划和正常卷均无写入。重启路径要求补丁数量、顺序和全部内容完全一致。
const char *cubee_fat_repair(struct cubee_disk *disk, const struct cubee_mount_identity *id,
                             const char *path, const struct cubee_plan *pending)
{
    struct cubee_header h;
    // 写入后即使中途失败，也保留卡外备份供下次启动安全续接。
    // 新事务以实际卡为只读计划来源，恢复事务以真实卡加原值覆盖为来源。
    // 两条路径统一验证头部和所有权，使恢复也执行与首次写入相同的规则。
    // 正常关机留下干净标志时，健康路径不扫描目录或读取全部 FAT。
    // 所有实际写入都发生在计划生成及备份成功之后。
    struct cubee_disk source = *disk;
    const char *err = pending ? cubee_restore(&source,id,pending) : NULL;
    if (!err) err = cubee_fat_header(&source,id,&h);
    // 没有异常标记也没有事务时无需全扫。
    // 有未完成记录时，即使当前标志已经变干净，也要从原始视图验证先前计划。
    // 这覆盖了已完成主引导写入但尚未来得及确认整个结果的掉电场景。
    if (err || (!pending && !h.dirty)) return err;
    struct cubee_plan *plan = calloc(1,sizeof(*plan));
    if (!plan) return "fat_check_limit";
    plan->id = *id;
    // 无计划且没有前次事务表示完整扫描未发现需要更新的状态。
    // 已经有备份的场景必须精确匹配原计划，不认为空计划可以丢弃备份。
    // 任何文件影响已在计划前报告，未生成补丁绝不能用于模拟执行成功。
    // 计划再验证包括补丁顺序、原值和最终值，任何区别都不猜测如何合并。
    // 保存成功但写前取消留下日志，下一次启动可用同一原值重新推导。
    // 计划只存在于卡外文件和当前进程，用户在 TF 卡放同名文件不会被加载。
    err = cubee_fat_plan(&source,&h,plan);
    if (!err && !pending && plan->count && cubee_plan_save(path,plan)) err = "fat_repair_backup_unavailable";
    if (!err && pending && (pending->count != plan->count ||
        memcmp(pending->items,plan->items,plan->count*sizeof(*plan->items)))) err = "fat_repair_plan_changed";
    if (!err && plan->count) {
        // 计划落盘后仍允许在首次写入前取消；后续检查会接管同一份备份。
        if (disk->stop && atomic_load(disk->stop)) err = "fat_check_canceled";
        if (!err) err = cubee_apply(disk->fd,plan);
        // 回读实际修复后的头部，不能取修复计划内的预计数据代替观察。
        // 第二次全扫确认此刻没有剩余的元数据修复，也没有文件链异常。
        // 核对完成前的断电或 I/O 错误保留日志，普通挂载不得越过待验证状态。
        // 仅验证通过并同步日志删除后才允许上层尝试挂载。
        if (!err) err = cubee_fat_header(disk,id,&h);
        if (!err) err = cubee_fat_plan(disk,&h,plan);
        if (!err && (h.dirty || plan->count)) err = "fat_repair_verify_failed";
        if (!err) err = cubee_retire(path);
    }
    free(plan);
    return err;
}

// 启动检查仅在未挂载且身份验证通过后进入。正常卷无需打开写端。
// 同一张失败的卡不反复自动修复，拔卡或准备成功后释放阻塞记录。
int cubee_startup_card(struct cubee_startup_check *check, int fd, uint64_t device,
                       const struct cubee_storage_options *o, const struct cubee_mount_identity *id)
{
    // 检查回调已通过内核设备身份校验，缓存无法给不同的卡制造匹配。
    // 短路已经确认的问题是为了避免同一坏卡继续全量扫描。
    // 正常可写挂载无需此回调，观察者直接使用当前内核事实。
    // 扫描时间预算覆盖两次全扫，控制与观看无需等待这段 I/O。
    if (check->reason && cubee_same(&check->blocked,id)) return -EIO;
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC,&now)) return -errno;
    struct cubee_disk d = {.fd=fd,.deadline=now.tv_sec+120,.stop=check->stop};
    struct cubee_plan *pending = calloc(1,sizeof(*pending));
    if (!pending) return -ENOMEM;
    int rc = 0;
    const char *err = NULL;
    // 备份不能写到需要修复的卷。此处以设备既有控制状态路径锚定卡外位置。
    // 先检查有无未结束事务，再决定是否走健康快检。
    // 否则上次掉电如果恰好已经写入清洁位，可能把仍需验证的卷直接挂载。
    // 读取日志失败要明确阻止继续准备，不能把不可读记录当成未开始。
    if (!cubee_clean_path(check->path) || !strcmp(check->path,o->mount_point) ||
        cubee_beneath(check->path,o->mount_point) || cubee_plan_load(check->path,pending))
        err = "fat_repair_backup_unavailable";
    struct cubee_header h = {0};
    // 常见路径只读固定头部，无需打开写句柄或查看目录内容。
    // 有持久日志意味着先前可能已开始写入，仍须判定实际扇区状态。
    // 快检通过后由外层再核对身份和挂载点，然后才能正常挂载。
    if (!err && !pending->count) err = cubee_fat_header(&d,id,&h);
    if (!err && (pending->count || h.dirty)) {
        // O_EXCL 由内核阻止已挂载的块设备并发裸写。
        // 只读描述符通过验证只代表检查目标，读写前须确认重新打开的是同一设备。
        // 打开期间不能依赖用户可变的路径或分区号推断卡身份。
        // 外部装置等在验证后已经占用卷时交回普通准备流程处理竞争。
        // 已并发挂载时允许上层稍后复查，不记为卡损坏。
        d.fd = open(o->device,O_RDWR|O_EXCL|O_CLOEXEC|O_NONBLOCK|O_NOFOLLOW);
        if (d.fd < 0) {
            if (errno == EBUSY) rc = -EBUSY;
            else err = "fat_repair_write_unavailable";
        } else {
            struct stat st;
            // 内核设备号与文件类型用刚打开的描述符检查，不信任路径元数据。
            // 原先的 CID、分区边界及卷序列全部仍需匹配。
            // 即使分区节点下次启动得到相同编号也不能继承另一个卷的写授权。
            // 本函数拥有设备描述符直到所有读写完成，关闭后才允许正常挂载。
            if (fstat(d.fd,&st) || !S_ISBLK(st.st_mode) || (uint64_t)st.st_rdev != device ||
                cubee_card_match(d.fd,o,device,id)) err = "fat_device_changed";
            if (!err) err = cubee_fat_repair(&d,id,check->path,pending->count ? pending : NULL);
            rc = cubee_done(d.fd,0);
        }
    }
    free(pending);
    if (!err) return rc;
    if (!strcmp(err,"fat_check_canceled")) return -ECANCELED;
    // 父上下文取消属于工作者回收，不将它记作介质损坏或永久拒绝。
    // 若是自检自身耗尽预算，报告固定原因并保留实际卡状态供人工处理。
    // 错误缓存是内存状态。经观察确认为缺卡后允许同一登记卡重新检查。
    // 只缓存有明确原因的检查结果，挂载竞争等临时错误仍可以重试。
    check->blocked = *id;
    check->reason = err;
    return -EIO;
}
