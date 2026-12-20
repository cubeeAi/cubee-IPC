// 重启读取已有存储日志时，验证进度身份、顺序和负载边界。
// 未知阶段拒绝整份日志，避免错误地重新排队删除或执行格式化。
#define _GNU_SOURCE
// 存储任务跨越两次独立确认，接单完成不保证操作完成。
// 校验区分命令的 pending 字段和任务内部的 processed 游标。
// 已发出的部分进度从队列头部消失，剩余包必须仍然连续。
// 已确认的终态只保留最后回执，无需重复执行。
// 拒绝无法解码的任务，避免将日志损坏解释成新的格式化请求。
#include "jobs.h"
#include <stdio.h>
#include <mbedtls/sha256.h>

// yyjson 已检查 UTF-8 结构；这里按 Unicode 码点计数，拒绝控制符和全空白。
// 不依赖设备镜像是否安装区域设置。
bool cubee_storage_text(yyjson_val *v, size_t max)
{
    // JSON 解码后再验证字段，嵌入的换行或其它控制字符不能进入日志。
    // 同一个校验用于下行标识和磁盘中恢复出来的失败原因。
    const unsigned char *s = (const unsigned char *)yyjson_get_str(v);
    if (!s || yyjson_get_len(v) > 4*max || strlen((const char *)s) != yyjson_get_len(v)) return false;
    bool nonempty = false;
    while (*s) {
        // 每个 UTF-8 首字节计一次，后续字节归并到同一码点。
        // 长度限制按平台字符数，内存预算按实际字节数。
        if (!max--) return false;
        unsigned c = *s++;
        if (c >= 128) {
            c &= c < 224 ? 31 : c < 240 ? 15 : 7;
            while ((*s&192) == 128) c = (c<<6) | (*s++&63);
        }
        // 排除 C0、删除字符和 C1 控制区。
        // 空白字符可以存在于合法文本中，但不能独立组成身份。
        if (c < 32 || (c >= 127 && c <= 159)) return false;
        if (c != 32 && c != 160 && c != 0x1680 && (c < 0x2000 || c > 0x200a) &&
            c != 0x2028 && c != 0x2029 && c != 0x202f && c != 0x205f && c != 0x3000) nonempty = true;
    }
    return nonempty;
}

// 格式化只接收存储标识；删除清单必须在一张卡上且身份唯一。
bool cubee_job_payload(yyjson_val *p, bool deletion)
{
    // storageId 表示协议中的物理槽位，设备只处理本机 sd0。
    // volumeId 是确切 FAT 卷序列，大小写无论如何都须通过同一卷验证。
    // recordingIds 按下发顺序保存。恢复进度水位以此数组为准。
    // 所有范围验证先于队列 admission。
    // 空清单不能安排一个没有实际目标的成功操作。
    // 数组上限同时约束后续恢复预算，和完整报文字节上限分别核对。
    static const char *const keys[] = {"storageId","volumeId","recordingIds"};
    if (!cubee_fields(p,keys,deletion ? 3 : 1) || !cubee_storage_text(yyjson_obj_get(p,"storageId"),32))
        return false;
    if (!deletion) return true;
    yyjson_val *ids = yyjson_obj_get(p,"recordingIds");
    if (!cubee_volume_valid(cubee_text(p,"volumeId",8)) || !yyjson_arr_size(ids) ||
        yyjson_arr_size(ids) > 128) return false;
    size_t i, n;
    yyjson_val *v;
    // 校验唯一性同时保留原顺序，让每个结果包能对应清单的一段连续位置。
    // 平台可以在 ID 中使用 UTF-8，数组规模与每个 ID 的字数分别限制。
    // 磁盘层只比较业务身份，由原有索引提供所有受信的物理文件名。
    const char *seen[128];
    yyjson_arr_foreach(ids,i,n,v) {
        if (!cubee_storage_text(v,64)) return false;
        for (size_t k = 0; k < i; ++k) if (!strcmp(seen[k],yyjson_get_str(v))) return false;
        seen[i] = yyjson_get_str(v);
    }
    return true;
}

// 新卷身份必须能用于真实挂载。不能仅凭卷号覆盖不同卡的预设身份。
bool cubee_job_mount(yyjson_val *v, struct cubee_mount_identity *id)
{
    static const char *const keys[] = {"card_cid","volume_id","start_sector","sectors"};
    // 持久日志来自卡外存储，仍需按外部输入检查。
    // 将实际硬件身份的最终比对保留在挂载和格式化阶段。
    const char *cid = cubee_text(v,"card_cid",32), *volume = cubee_text(v,"volume_id",8);
    if (!cubee_fields(v,keys,4) || !cid || strspn(cid,"abcdefABCDEF0123456789") != 32 ||
        !cubee_volume_valid(volume)) return false;
    memcpy(id->card_cid,cid,33);
    memcpy(id->volume_id,volume,9);
    // start_sector 与 sectors 使用 sysfs 约定的 512 字节扇区，不以容量估算替代。
    // 上限覆盖正常 TF 容量，同时保证与 512 相乘及边界求和不会溢出 uint64。
    // 这里不要求重分区，也不依据这个配置写入分区表。
    id->start_sector = yyjson_get_uint(yyjson_obj_get(v,"start_sector"));
    id->sectors = yyjson_get_uint(yyjson_obj_get(v,"sectors"));
    return id->start_sector && id->start_sector <= (UINT64_C(1)<<41) &&
           id->sectors >= 65536 && id->sectors <= UINT32_MAX;
}

// 已完成任务仍保留待确认进度，最后一个 PUBACK 到达后才回收任务对象。
bool cubee_job_done(yyjson_val *job, bool format)
{
    // 作业终态决定是否释放介质操作限制。未确认的终态包仍留在日志。
    // 终态和确认状态不是同一个条件。
    // 发送方可能尚未拿到最后一包的网络确认。
    if (format) {
        yyjson_val *stage = yyjson_obj_get(job,"stage");
        return yyjson_equals_str(stage,"succeeded") || yyjson_equals_str(stage,"failed");
    }
    // Processed 同时统计成功与失败，只有对应结果包已提交到日志才推进。
    // Processed 是包含本包在内的已处理 ID 总数。
    // Reports 按已生成顺序保留网络未确认的完整字节，发布后只移除首项。
    yyjson_val *ids = yyjson_obj_get(yyjson_obj_get(job,"payload"),"recordingIds");
    return yyjson_get_uint(yyjson_obj_get(job,"processed")) >= yyjson_arr_size(ids);
}

// 业务事件 ID 与旧设备保持一致，重投使用原请求身份以及阶段或累计位置。
int cubee_progress_id(char out[96], const char *id, const char *stage, unsigned processed)
{
    // 请求 ID 允许长文本和多字节字符，用十六进制摘要保持事件标识长度恒定。
    // 同一请求的每个进度包累计水位严格增加，后缀区分这些同源结果。
    unsigned char digest[32];
    if (mbedtls_sha256((const unsigned char *)id,strlen(id),digest,0)) return -EIO;
    // 摘要按二进制输入进行，输出小写十六进制文本。
    // 消息身份不使用可变的系统时钟。
    char hex[65];
    for (unsigned i = 0; i < 32; ++i)
        if (snprintf(hex+2*i,3,"%02x",(unsigned)digest[i]) != 2) return -EIO;
    int n = stage ? snprintf(out,96,"format-%s:%s",hex,stage) : snprintf(out,96,"delete-%s:%u",hex,processed);
    return n > 0 && n < 96 ? 0 : -EOVERFLOW;
}

// 进度消息只能在规定主题下发送，禁止转发损坏日志中的未知消息。
static yyjson_val *cubee_params(yyjson_val *v, const char *id, const char *stage, unsigned count)
{
    static const char *const keys[] = {"eventId","messageId","eventType","timestamp","params"};
    // 事件类型按作业区分为 recordingDeletionProgress 或 storageFormatProgress。
    // MessageID 使用独立于 MQTT 包号的身份，断开后继续沿用。
    // Type 使用产品模型声明的 info。
    // Timestamp 是生成进度的 Unix 毫秒时间，重发时不刷新。
    // Params 将命令关联、累计计数和本次实际增量放在同一信封。
    char expected[96];
    if (!cubee_fields(v,keys,5) || cubee_progress_id(expected,id,stage,count) ||
        !yyjson_equals_str(yyjson_obj_get(v,"eventId"),stage ? "storageFormatProgress" : "recordingDeletionProgress") ||
        !yyjson_equals_str(yyjson_obj_get(v,"messageId"),expected) ||
        !yyjson_equals_str(yyjson_obj_get(v,"eventType"),"info") || !yyjson_get_uint(yyjson_obj_get(v,"timestamp")))
        return NULL;
    size_t n;
    // 按实际序列化长度判断单包能否进入 MQTT 发送队列。
    // 恢复不能引入设备此版无法在网络上生成的新字段。
    char *raw = yyjson_val_write(v,0,&n);
    if (!raw) return NULL;
    free(raw);
    return n <= (stage ? 1536 : 16384) ? yyjson_obj_get(v,"params") : NULL;
}

// 从末包向前验证，已经得到确认的起始若干包可以不存在。
// 每一包恰好覆盖对应清单区间，成功与失败列表不能重复同一条目。
static bool cubee_deletion_valid(yyjson_val *job, const char *id, bool pending)
{
    // 单段或尚未预检成功的多段任务不应存在进度包。
    // 已完成但尚有未确认报文的多段任务可以合法停在清单尾部。
    // 从最后一次持久提交向前核对。
    // 发送完成只能从队列头移除，剩余原包构成截至当前水位的连续后缀。
    // 未确认结果由平台以同一个 messageId 去重。
    static const char *const fields[] = {"payload","processed","reports"};
    static const char *const keys[] = {"commandReqId","stage","totalCount","processedCount","deletedIds","failures"};
    static const char *const failure[] = {"recordingId","reason"};
    yyjson_val *p = yyjson_obj_get(job,"payload"), *processed = yyjson_obj_get(job,"processed");
    yyjson_val *ids = yyjson_obj_get(p,"recordingIds"), *reports = yyjson_obj_get(job,"reports");
    size_t count = yyjson_arr_size(ids), packets = yyjson_arr_size(reports);
    if (!cubee_fields(job,fields,3) || !cubee_job_payload(p,true) || !yyjson_equals_str(yyjson_obj_get(p,"storageId"),"sd0") ||
        !yyjson_is_uint(processed) || yyjson_get_uint(processed) > count || packets > (count+15)/16 ||
        (reports && !yyjson_is_arr(reports))) return false;
    unsigned end = (unsigned)yyjson_get_uint(processed);
    if ((pending || count == 1) && (end || packets)) return false;
    // 从尾部验证允许早期已发包已从本文件摘除。
    // 仍使用剩余原报文来确定每项的实际处理结果。
    // 使用两类结果的元素总数定位该包对应的清单位置。
    // 只有这一包到达目标总数时允许 finished，防止提前结束平台任务。
    while (packets) {
        yyjson_val *v = cubee_params(yyjson_arr_get(reports,--packets),id,NULL,end);
        yyjson_val *ok = yyjson_obj_get(v,"deletedIds"), *bad = yyjson_obj_get(v,"failures");
        size_t n = yyjson_arr_size(ok)+yyjson_arr_size(bad);
        if (!cubee_fields(v,keys,6) || !yyjson_equals_str(yyjson_obj_get(v,"commandReqId"),id) ||
            !yyjson_equals_str(yyjson_obj_get(v,"stage"),end == count ? "finished" : "running") ||
            yyjson_get_uint(yyjson_obj_get(v,"totalCount")) != count ||
            yyjson_get_uint(yyjson_obj_get(v,"processedCount")) != end || !yyjson_is_arr(ok) ||
            !yyjson_is_arr(bad) || !n || n > 16 || n > end) return false;
        // 合并后的结果必须覆盖原数组的每个位置。
        // 清单元素已保证互异，所以任何重复项都会造成目标缺失。
        // 失败原因同时校验非空、长度和控制字符。
        unsigned seen = 0;
        for (size_t i = 0; i < n; ++i) {
            yyjson_val *item = yyjson_arr_get(ok,i);
            if (!item) {
                item = yyjson_arr_get(bad,i-yyjson_arr_size(ok));
                if (!cubee_fields(item,failure,2) || !cubee_storage_text(yyjson_obj_get(item,"reason"),128)) return false;
                item = yyjson_obj_get(item,"recordingId");
            }
            for (size_t k = 0; k < n; ++k)
                if (yyjson_equals(item,yyjson_arr_get(ids,end-n+k))) seen |= 1u<<k;
        }
        if (seen != (1u<<n)-1) return false;
        // 移动到上一个报告的累计位置，重启不会改变下一个可分配的消息身份。
        end -= (unsigned)n;
    }
    return true;
}

// 原卷号和格式化截止时间同时出现。将日期规范化后比较以排除不存在的日期。
static bool cubee_cutoff(const char *s)
{
    if (!s || strlen(s) != 24 || s[19] != '.' || strspn(s+20,"0123456789") != 3 || s[23] != 'Z') return false;
    // 毫秒部分在进入日历转换前单独检查。
    // 日期回写后逐字节匹配可排除闰年和月末越界。
    struct tm tm = {0};
    if (strptime(s,"%Y-%m-%dT%H:%M:%S",&tm) != s+19) return false;
    char expected[20];
    timegm(&tm);
    return strftime(expected,sizeof(expected),"%Y-%m-%dT%H:%M:%S",&tm) == 19 && !memcmp(s,expected,19);
}

// 重启恢复只识别四种已提交阶段。验证阶段及成功阶段必须包含新卷。
static int cubee_rank(const char *stage)
{
    // 没有阶段和格式化中断不同。
    // 只有空对象允许作为尚未开始的格式化任务。
    if (!stage) return -1;
    if (!strcmp(stage,"formatting")) return 1;
    if (!strcmp(stage,"verifying")) return 2;
    if (!strcmp(stage,"succeeded") || !strcmp(stage,"failed")) return 3;
    return -1;
}

// 无任务阶段只允许首次接单或尚未开始的中断状态；中断后不重复擦卡。
static bool cubee_format_valid(yyjson_val *job, const char *id, bool pending)
{
    // 格式化事件总数含开始、验证和终态三项。
    // 首阶段失败时可以直接产生失败事件，不要求伪造旧卷号。
    static const char *const fields[] = {"stage","oldVolumeId","formatCutoffAt","newMount","reports"};
    static const char *const keys[] = {"operationId","storageId","stage","oldVolumeId","newVolumeId","failureReason","formatCutoffAt"};
    yyjson_val *reports = yyjson_obj_get(job,"reports"), *fresh = yyjson_obj_get(job,"newMount");
    const char *stage = cubee_text(job,"stage",16), *old = cubee_text(job,"oldVolumeId",8);
    const char *cutoff = cubee_text(job,"formatCutoffAt",24);
    // 一次合法的已提交擦除拥有时间和旧卷两项证据。
    // 缺少其中任一项都不能恢复为成功状态。
    struct cubee_mount_identity next;
    if (!cubee_fields(job,fields,5) || (reports && !yyjson_is_arr(reports)) || yyjson_arr_size(reports) > 3 ||
        (!!old != !!cutoff) || (old && (!cubee_volume_valid(old) || !cubee_cutoff(cutoff))) ||
        (fresh && !cubee_job_mount(fresh,&next))) return false;
    if (!stage) return !yyjson_obj_size(job);
    if (pending || cubee_rank(stage) < 0 || (strcmp(stage,"failed") && !old) ||
        (!strcmp(stage,"formatting") && fresh) ||
        ((!strcmp(stage,"succeeded") || !strcmp(stage,"verifying")) && !fresh)) return false;
    size_t i, n;
    // 进度头部可能已被确认。
    // 剩余报告只要求顺序递增，但最后一项必须与当前阶段一致。
    int last = 0;
    yyjson_val *v;
    yyjson_arr_foreach(reports,i,n,v) {
        const char *name = cubee_text(yyjson_obj_get(v,"params"),"stage",16);
        int rank = cubee_rank(name);
        if (rank <= last || (i+1 == n && strcmp(stage,name))) return false;
        yyjson_val *p = cubee_params(v,id,name,0);
        if (!cubee_fields(p,keys,7) || !yyjson_equals_str(yyjson_obj_get(p,"operationId"),id) ||
            !yyjson_equals_str(yyjson_obj_get(p,"storageId"),"sd0") ||
            (old ? !yyjson_equals_str(yyjson_obj_get(p,"oldVolumeId"),old) : yyjson_obj_get(p,"oldVolumeId") != NULL))
            return false;
        // 只有成功可以发布新卷号和原有录像时间边界。
        // 失败或执行中的事件不能清除平台历史记录。
        if (!strcmp(name,"succeeded")) {
            if (!fresh || !yyjson_equals_str(yyjson_obj_get(p,"newVolumeId"),next.volume_id) ||
                !yyjson_equals_str(yyjson_obj_get(p,"formatCutoffAt"),cutoff)) return false;
        } else if (yyjson_obj_get(p,"newVolumeId") || yyjson_obj_get(p,"formatCutoffAt")) return false;
        // 错误原因与删除批次使用相同控制字符规则。
        // 拒绝把磁盘上的任意文本注入后续日志。
        if (!strcmp(name,"failed")) {
            if (!cubee_storage_text(yyjson_obj_get(p,"failureReason"),128)) return false;
        } else if (yyjson_obj_get(p,"failureReason")) return false;
        last = rank;
    }
    return true;
}

// 同一文件最多有两项删除和一项格式化。仅对应的命令允许携带作业内容。
bool cubee_jobs_valid(yyjson_val *root)
{
    size_t i, n;
    yyjson_val *cmd;
    // 外层日志已校验状态版本和原 ACK。还需核对独立删除任务的数据结构。
    // 历史已结算记录可以只保留最新回执，在途任务则必须重新验证原始清单。
    // 开机期间发现损坏或超限直接交给设备持久状态错误路径。
    // 删除日志读取时同时限制未完成工作和未确认进度，不受消息重投次数影响。
    // 一次仅恢复至多两个任务，设备可以处理同一次选择产生的跨 128 上限尾包。
    unsigned deletions = 0, formats = 0;
    yyjson_arr_foreach(yyjson_obj_get(root,"commands"),i,n,cmd) {
        yyjson_val *d = yyjson_obj_get(cmd,"deletion"), *f = yyjson_obj_get(cmd,"format");
        const char *id = cubee_text(cmd,"id",256);
        bool pending = yyjson_is_true(yyjson_obj_get(cmd,"pending"));
        // 每种工作者只处理自己负责的命令类型。
        // 互斥命令不能在同一身份下共存。
        if (d && (!yyjson_equals_str(yyjson_obj_get(cmd,"kind"),"deleteRecording") ||
            ++deletions > 2 || !cubee_deletion_valid(d,id,pending))) return false;
        if (f && (!yyjson_equals_str(yyjson_obj_get(cmd,"kind"),"formatStorage") ||
            ++formats > 1 || !cubee_format_valid(f,id,pending))) return false;
    }
    return true;
}
