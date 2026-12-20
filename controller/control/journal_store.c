// control_state_file 的有界加载、版本兼容与原子替换。
// 仅在应用控制线程执行，网络回调和媒体线程都不访问状态文件。
#define _POSIX_C_SOURCE 200809L
#include "journal_internal.h"

#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

// cubee_array 兼容 Go 的空切片 null。缺省字段不能被错误类型代替。
static bool cubee_array(yyjson_val *root, const char *name, size_t max)
{
    yyjson_val *list = yyjson_obj_get(root, name);
    // 允许空切片是为了读取尚未处理过任何下行的设备。
    // 其他值须先确定是数组，不能让非数组因长度接口返回零而通过。
    return !list || yyjson_is_null(list) || (yyjson_is_arr(list) && yyjson_arr_size(list) <= max);
}

// cubee_ack_valid 只允许既有业务回执字段进入补发队列。
// 不从状态文件恢复可自由指定的 Topic、正文或错误详情。
static bool cubee_ack_valid(yyjson_val *ack, const char *expected)
{
    static const char *const fields[] = {"schemaVersion","reqId","ok","code","ts","message"};
    // 命令内的副本必须与其所属操作关联。
    // 独立发件箱只需验证身份本身有效。
    const char *id = cubee_text(ack, "reqId", 256);
    // 旧版允许省略 message，显式携带时只接受空串。
    // ts 由设备生成，日志中只能保存整数。
    if (!cubee_fields(ack, fields, 6) || !id || !*id || (expected && strcmp(expected, id)) ||
        !yyjson_is_bool(yyjson_obj_get(ack,"ok")) || !cubee_text(ack,"code",64) ||
        yyjson_get_uint(yyjson_obj_get(ack,"schemaVersion")) != 1 ||
        !yyjson_is_uint(yyjson_obj_get(ack,"ts")) || !cubee_seconds(ack) ||
        (yyjson_obj_get(ack,"message") && !yyjson_equals_str(yyjson_obj_get(ack,"message"),"")))
        return false;
    // 按实际编码字节限制回执，包含控制字符转义产生的开销。
    size_t n = 0;
    char *wire = yyjson_val_write(ack, 0, &n);
    // 序列化失败时停止加载，禁止跳过单条记录继续派发。
    if (!wire) return false;
    free(wire);
    return n && n <= CUBEE_ACK_LIMIT;
}

// cubee_validate_state 检查命令身份、旧版淘汰水位和预留队列容量。
// 两个历史列表合计最多 256 个身份，比较成本不随运行时长增长。
static int cubee_validate_state(yyjson_doc *doc)
{
    // 白名单包含所有权仍归存储模块的 formattedMount。
    // 控制事务保留这个字段，不尝试根据它选择卡或分区。
    static const char *const keys[] = {"schemaVersion","cameraAllowed","microphoneAllowed",
        "commands","closed","outbox","retiredThrough","legacyRetired","formattedMount"};
    static const char *const record[] = {"id","fingerprint","kind","session","pending",
        "issuedAt","updated","ack","deletion","format"};
    // 拒绝未知版本可以避免旧二进制覆盖未来固件的新字段。
    // 版本升级只在后续成功提交时发生。
    yyjson_val *root = yyjson_doc_get_root(doc);
    uint64_t version = yyjson_get_uint(yyjson_obj_get(root, "schemaVersion"));
    yyjson_val *cut = yyjson_obj_get(root, "retiredThrough");
    // 麦克风权限可缺省。
    // 这里不推导设备的实际拾音权限。
    yyjson_val *mic = yyjson_obj_get(root, "microphoneAllowed");
    // 延续相机隐私设置。无法解析时禁止使用默认打开状态。
    if (!cubee_fields(root, keys, 9) || version < 1 || version > 3 ||
        !yyjson_is_bool(yyjson_obj_get(root,"cameraAllowed")) ||
        (mic && !yyjson_is_bool(mic) && !yyjson_is_null(mic)) ||
        (cut && (!yyjson_is_uint(cut) || yyjson_get_uint(cut) > UINT64_C(253402300799))) ||
        !cubee_array(root,"closed",CUBEE_CLOSED_LIMIT) ||
        !cubee_array(root,"legacyRetired",CUBEE_COMMAND_LIMIT) ||
        !cubee_array(root,"commands",CUBEE_COMMAND_LIMIT) ||
        !cubee_array(root,"outbox",CUBEE_OUTBOX_LIMIT)) return -EBADMSG;
    // 容量检查先于下方固定长度数组的写入。
    // 身份表只保存指向当前文档的借用引用。
    size_t i, n, count = 0, legacy = 0, pending = 0;
    yyjson_val *v;
    const char *seen[2*CUBEE_COMMAND_LIMIT];
    // 已结束会话即使对应命令已经淘汰也必须保留。
    yyjson_arr_foreach(yyjson_obj_get(root,"closed"), i, n, v) {
        // 错误长度或内嵌零字节会使后续的 C 字符串比较失真。
        // 拒绝整个日志，不能悄悄丢弃一条会话禁用记录。
        if (!yyjson_is_str(v) || !yyjson_get_len(v) || yyjson_get_len(v) > 128 ||
            strlen(yyjson_get_str(v)) != yyjson_get_len(v)) return -EBADMSG;
    }
    // 旧版无 issuedAt 的操作只能保留原始 ID，不能猜测签发时间。
    yyjson_arr_foreach(yyjson_obj_get(root,"legacyRetired"), i, n, v) {
        const char *id = yyjson_get_str(v);
        if (!id || !*id || yyjson_get_len(v) > 256 || strlen(id) != yyjson_get_len(v))
            return -EBADMSG;
        // 同一个退役请求不能在后续命令表中再次成为可执行项。
        for (size_t k = 0; k < count; ++k) if (!strcmp(seen[k], id)) return -EBADMSG;
        seen[count++] = id;
        ++legacy;
    }
    // 设备上限为 128 条操作，包含已完成的缓存。
    // 队列中的多个阶段共用一条缓存记录。
    yyjson_arr_foreach(yyjson_obj_get(root,"commands"), i, n, v) {
        const char *id = cubee_text(v,"id",256), *fp = cubee_text(v,"fingerprint",64);
        yyjson_val *issued = yyjson_obj_get(v,"issuedAt");
        // 指纹必须是旧主控输出的小写十六进制。
        // 时间范围与平台秒数字段一致。
        if (!cubee_fields(v, record, 10) || !id || !*id || !fp ||
            strspn(fp,"0123456789abcdef") != 64 || !cubee_text(v,"kind",64) ||
            (yyjson_obj_get(v,"session") && !cubee_text(v,"session",128)) ||
            !yyjson_is_bool(yyjson_obj_get(v,"pending")) ||
            (issued && (!yyjson_is_uint(issued) || yyjson_get_uint(issued) > UINT64_C(253402300799))) ||
            !cubee_ack_valid(yyjson_obj_get(v,"ack"), id)) return -EBADMSG;
        // 无时间戳的历史命令在淘汰后会转入 legacyRetired。
        // 当前两组数量之和必须为将来的转移留足空间。
        if (!yyjson_get_uint(issued) && ++legacy > CUBEE_COMMAND_LIMIT) return -EBADMSG;
        if (yyjson_is_true(yyjson_obj_get(v,"pending"))) ++pending;
        // 重复请求在磁盘上只能出现一次。
        // 合法重投由发件箱保存，不能增加第二条命令。
        for (size_t k = 0; k < count; ++k) if (!strcmp(seen[k],id)) return -EBADMSG;
        seen[count++] = id;
    }
    // 每个进行中的动作还需要一个终态队列位置。
    yyjson_val *queue = yyjson_obj_get(root,"outbox");
    // 即使已经收到传输确认，未提交的出队也可能在重启时需要重放。
    // 检查失败时不会替应用自行丢弃旧结果。
    if (yyjson_arr_size(queue) + pending > CUBEE_OUTBOX_LIMIT) return -ENOSPC;
    yyjson_arr_foreach(queue, i, n, v) if (!cubee_ack_valid(v,NULL)) return -EBADMSG;
    // 作业验证最后进行，此时命令身份和基本结构已知有效。
    return cubee_jobs_valid(root) ? 0 : -EBADMSG;
}

// cubee_journal_close 回收快照和路径，不更改任何持久记录。
void cubee_journal_close(struct cubee_journal **journal)
{
    if (!journal || !*journal) return;
    // 关闭一个已经提交的日志不需要等待网络。
    // 没有确认的消息留给下次启动。
    yyjson_doc_free((*journal)->doc);
    free((*journal)->path);
    free(*journal);
    *journal = NULL;
}

// cubee_journal_open 区分第一次启动与已存在但损坏的状态。
// 文件缺失时只建立内存初始值，实际写入仍须经过第一次事务。
int cubee_journal_open(struct cubee_journal **out, const char *path)
{
    if (!out || *out || !path || path[0] != '/' || !path[1] || strlen(path) > 4095)
        return -EINVAL;
    // 初始摄像头设置与原主控首次运行行为一致。
    // 只有文件确实不存在时才能使用。
    static const char empty[] = "{\"schemaVersion\":3,\"cameraAllowed\":true}";
    yyjson_doc *doc = NULL;
    // 拒绝最终路径的软链接，防止把另一个文件内容当作隐私开关。
    // 非阻塞打开避免在检查类型前等待管道写端。
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        if (errno != ENOENT) return -errno;
        doc = yyjson_read(empty, sizeof(empty)-1, 0);
    } else {
        // 不读取 FIFO、设备节点或无界输入。
        // 多读一个字节用于检测检查长度后文件又被扩大的情况。
        struct stat st;
        int rc = fstat(fd, &st) < 0 ? -errno : 0;
        // st_size 仅作提前筛选，读入限制仍在循环中执行。
        if (!rc && (!S_ISREG(st.st_mode) || st.st_size > CUBEE_STATE_LIMIT)) rc = -EBADMSG;
        size_t used = 0;
        char *data = rc ? NULL : malloc(CUBEE_STATE_LIMIT+1);
        if (!rc && !data) rc = -ENOMEM;
        // 正常文件也可能发生短读或信号中断。
        // 只累加已确认交付的字节。
        while (!rc && used <= CUBEE_STATE_LIMIT) {
            ssize_t bytes = read(fd, data+used, CUBEE_STATE_LIMIT+1-used);
            if (bytes < 0 && errno == EINTR) continue;
            if (bytes < 0) rc = -errno;
            if (bytes <= 0) break;
            used += (size_t)bytes;
        }
        // 文件关闭失败同样不得交付不可信快照。
        if (close(fd) && !rc) rc = -errno;
        // 不启用原地解析。
        // 释放输入缓冲后，字符串仍由文档拥有。
        if (!rc && used <= CUBEE_STATE_LIMIT) doc = yyjson_read(data,used,0);
        free(data);
        if (rc) return rc;
    }
    // 在交付句柄前完成全部校验，失败路径不留下部分可用状态。
    int rc = cubee_validate_state(doc);
    if (!rc) {
        // 路径随句柄保存，配置解析器可在返回后立即释放原始字符串。
        struct cubee_journal *j = calloc(1, sizeof(*j));
        if (j && (j->path = strdup(path))) {
            j->doc = doc;
            *out = j;
            return 0;
        }
        // 只有完整成功路径转移文档所有权。
        // 内存不足时保持调用者句柄为空。
        free(j);
        rc = -ENOMEM;
    }
    yyjson_doc_free(doc);
    return rc;
}

// cubee_edit_array 将旧状态中的 null 升为独立空数组。
// 已经写入的数组由工作副本持有，不能借用原快照中的可变对象。
static yyjson_mut_val *cubee_edit_array(struct cubee_edit *e, const char *name)
{
    yyjson_mut_val *v = yyjson_mut_obj_get(e->root,name);
    // 已有的命令顺序与确认顺序是恢复协议的一部分。
    // 不得在复制时重新排列。
    if (yyjson_mut_is_arr(v)) return v;
    // 先移除旧键再添加，防止同名键同时包含 null 和有效数组。
    yyjson_mut_obj_remove_key(e->root,name);
    return yyjson_mut_obj_add_arr(e->doc,e->root,name);
}

// cubee_edit_begin 在同一线程创建候选状态，所有改动都发生在副本。
int cubee_edit_begin(struct cubee_journal *j, struct cubee_edit *e)
{
    if (!j || j->failed) return -EIO;
    // 可变副本拥有独立分配池。
    // 更新已提交文档前发生的分配失败不需要回滚。
    e->doc = yyjson_doc_mut_copy(j->doc,NULL);
    if (!e->doc) return -ENOMEM;
    e->root = yyjson_mut_doc_get_root(e->doc);
    // 发件箱和命令表分开维护。
    // 出队只影响前者，后续重复命令仍能找到缓存。
    e->commands = cubee_edit_array(e,"commands");
    e->outbox = cubee_edit_array(e,"outbox");
    e->closed = cubee_edit_array(e,"closed");
    e->legacy = cubee_edit_array(e,"legacyRetired");
    // 旧版未记录的签发时间不会在升级时补入。
    // 淘汰逻辑依赖这些时间的缺失状态。
    yyjson_mut_obj_remove_key(e->root,"schemaVersion");
    if (e->commands && e->outbox && e->closed && e->legacy &&
        yyjson_mut_obj_add_uint(e->doc,e->root,"schemaVersion",3)) return 0;
    // 创建不完整时由本函数回收。
    // 后续调用者只管理成功交付的工作副本。
    yyjson_mut_doc_free(e->doc);
    return -ENOMEM;
}

// cubee_store 在同一目录创建私有临时文件，落盘后用 rename 提交。
// 目录同步失败时磁盘可能已经更新，此时不再允许基于旧快照发起命令。
static int cubee_store(struct cubee_journal *j, const char *data, size_t len)
{
    char *dir = strdup(j->path);
    if (!dir) return -ENOMEM;
    // 打开时已检查绝对路径。
    // 保留末尾斜杠也支持根目录下的配置文件。
    char *slash = strrchr(dir,'/');
    slash[1] = 0;
    // 临时名由库以独占创建方式分配。
    // 目标和临时文件在同一个文件系统，重命名不会跨卷复制。
    size_t size = strlen(dir)+sizeof(".cubee-control-XXXXXX");
    char *temp = malloc(size);
    if (temp) snprintf(temp,size,"%s.cubee-control-XXXXXX",dir);
    // 在第一次写入前取得父目录句柄，确保后续有可供同步的目录。
    // 目录创建由设备启动层完成。
    int parent = open(dir,O_DIRECTORY | O_CLOEXEC | O_RDONLY);
    int rc = parent < 0 ? -errno : 0;
    free(dir);
    if (!temp) rc = -ENOMEM;
    // 临时文件创建失败时不能对模板路径执行清理。
    // 文件描述符是本次创建成功的依据。
    int fd = rc ? -1 : mkstemp(temp);
    if (!rc && fd < 0) rc = -errno;
    if (fd >= 0) {
        // mkstemp 默认仅允许所有者读写。
        // 明确设置权限，避免进程 umask 导致下次无法恢复。
        if (fchmod(fd,0600)) rc = -errno;
        // 短写只推进已落入内核的部分。
        // 零进度按失败处理，避免介质异常时控制线程无限重试。
        while (!rc && len) {
            ssize_t n = write(fd,data,len);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) {
                rc = n < 0 ? -errno : -EIO;
                break;
            }
            data += n;
            len -= (size_t)n;
        }
        // 先同步内容，再发布新目录项。
        // 任一步出错都停止后续提交。
        if (!rc && fsync(fd)) rc = -errno;
        if (close(fd) && !rc) rc = -errno;
        // 替换前仍然保留旧文件供掉电恢复。
        // 替换后以目录同步作为对外成功的条件。
        if (!rc && rename(temp,j->path)) rc = -errno;
        if (rc) {
            // 只清理本次事务创建且尚未发布的临时文件。
            if (unlink(temp) && errno != ENOENT) rc = -EIO;
        } else if (fsync(parent)) {
            // 此处重命名已完成，不能恢复成内存中的旧版本。
            j->failed = true;
            rc = -errno;
        }
    }
    // 如果目录关闭也报告写回错误，保守地要求重新加载磁盘状态。
    if (parent >= 0 && close(parent) && !rc) {
        j->failed = true;
        rc = -errno;
    }
    free(temp);
    return rc;
}

// cubee_edit_commit 按实际编码大小检查持久化预算。
// 新命令需额外预留两份终态 ACK 和关闭观看的空间。
// 执行已预留的完成或出队操作时不重复扣减这部分容量。
int cubee_edit_commit(struct cubee_journal *j, struct cubee_edit *e, bool reserve)
{
    size_t len = 0;
    // 序列化在打开临时文件之前完成。
    // 空间不足不能留下半条 JSON 记录。
    char *data = yyjson_mut_write(e->doc,0,&len);
    if (!data) return -ENOMEM;
    size_t extra = 0;
    if (reserve) {
        size_t i, n;
        yyjson_mut_val *v;
        // 额外保留一条最大回执，覆盖旧操作重发时的排队开销。
        extra = CUBEE_ACK_LIMIT;
        // 进行中状态需同时覆盖缓存替换和终态追加。
        // 会话标识中的引号和反斜杠可能在编码后加倍。
        yyjson_mut_arr_foreach(e->commands,i,n,v) {
            // 批量删除和格式化要为未产生的离线进度预留空间。
            // 已编码报文占用的字节已进入 len，不能重复计费。
            yyjson_mut_val *job = yyjson_mut_obj_get(v,"deletion");
            size_t budget = job ? 72*1024 : 6*1024;
            if (!job) job = yyjson_mut_obj_get(v,"format");
            if (job) {
                yyjson_mut_val *reports = yyjson_mut_obj_get(job,"reports");
                size_t used = 0;
                if (reports) {
                    char *text = yyjson_mut_val_write(reports,0,&used);
                    if (!text) {
                        free(data);
                        return -ENOMEM;
                    }
                    free(text);
                    if (used) used -= yyjson_mut_arr_size(reports)+1;
                }
                if (budget > used) extra += budget-used;
            }
            if (yyjson_mut_is_true(yyjson_mut_obj_get(v,"pending")))
                extra += 2*CUBEE_ACK_LIMIT+260;
            else {
                // 已完成发布仍可能占用观看槽。
                // 释放时只追加会话身份，不再生成接单回执。
                yyjson_mut_val *kind = yyjson_mut_obj_get(v,"kind");
                const char *session = yyjson_mut_get_str(yyjson_mut_obj_get(v,"session"));
                if ((yyjson_mut_equals_str(kind,"startLive") || yyjson_mut_equals_str(kind,"startPlayback")) &&
                    session && !cubee_session_closed(j,session)) extra += 260;
            }
        }
    }
    // 重新解析已编码快照，让内存读者和下次启动读取相同的内容。
    // 解析分配必须发生在文件提交之前，避免提交后因内存不足遗失状态。
    int rc = len + extra > CUBEE_STATE_LIMIT ? -ENOSPC : 0;
    yyjson_doc *next = rc ? NULL : yyjson_read(data,len,0);
    // 新快照也执行启动时的约束检查。
    // 这样无法产生自身在重启后拒绝读取的状态。
    if (!rc) rc = cubee_validate_state(next);
    if (!rc) rc = cubee_store(j,data,len);
    // 在成功边界之后才释放旧文档。
    // 调用者返回主循环时看到的是已经提交的完整状态。
    if (!rc) {
        yyjson_doc_free(j->doc);
        j->doc = next;
    } else yyjson_doc_free(next);
    free(data);
    return rc;
}
