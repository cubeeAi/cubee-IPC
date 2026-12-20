// 沿用 .cubee-history-v1 的 JSON 行格式，末尾保存全部前置行的 SHA256。
// 快照不包含媒体内容，不向业务层暴露文件路径或任何设备凭据。
#include "runner.h"
#include "history.h"
#include <mbedtls/sha256.h>

// 覆盖完整的文件大小和纳秒时间戳。
// FAT 的时间精度可能低于一秒，因此文件戳只用于发现必须重新读取的对象。
// 目录项必须仍存在并且大小和修改时间同时一致。
// 单靠文件名不能授权重用缓存。
static bool cubee_stamp_ok(struct cubee_directory *dir, const char *id, const char *suffix,
                            const struct cubee_file_stamp *expected)
{
    char path[64];
    snprintf(path,sizeof(path),"%s%s",id,suffix);
    struct cubee_file_stamp actual;
    return !cubee_directory_stamp(dir,path,&actual) && actual.size == expected->size &&
        actual.modified == expected->modified;
}

// 只有两份文件仍然对应同一版本时才可复用。
// ID 排序允许二分查找，不为每个键分配额外哈希表。
// 输入表来自已验证为严格递增的快照。
// 返回指针仅在整份快照存活时有效。
const struct cubee_history *cubee_history_match(struct cubee_directory *d, const char *id,
                                                const struct cubee_history *entries, size_t n)
{
    size_t first = 0;
    // 利用固定物理名称二分查找。
    // 已验证的不变成员无需重复解码 JSON。
    while (first < n) {
        size_t mid = first+(n-first)/2;
        const struct cubee_history *e = &entries[mid];
        int cmp = strcmp(id,e->id);
        if (cmp < 0) n = mid;
        else if (cmp > 0) first = mid+1;
        else if (cubee_stamp_ok(d,id,".idx",&e->index) && cubee_stamp_ok(d,id,".mp4",&e->media)) return e;
        else break;
    }
    return NULL;
}

// 当前索引已发布后读取实际文件长度，配额按媒体和真实索引长度合计。
// 正在写入时另外保留完整的下一检查点空间。
// 由一份完整索引生成可复制的历史摘要。
// 结构内不保留原始索引指针。
int cubee_history_make(struct cubee_directory *dir, const struct cubee_index *x, struct cubee_history *h)
{
    *h = (struct cubee_history){.start=x->start,.reports=!!x->reports,.event=EQ(x->mode,"events")};
    strcpy(h->id,x->id);
    strcpy(h->logical,x->logical);
    char name[64];
    snprintf(name,sizeof(name),"%s.idx",x->id);
    // 分别记录正式索引和媒体文件戳。
    // 任一目录项缺失都不能加入快照。
    int rc = cubee_directory_stamp(dir,name,&h->index);
    snprintf(name,sizeof(name),"%s.mp4",x->id);
    if (!rc) rc = cubee_directory_stamp(dir,name,&h->media);
    if (rc) return rc;
    // 卡上实际媒体长度必须等于提交边界。
    // 索引大小另计入回收额度。
    if (h->media.size != (int64_t)x->bytes || h->index.size < 1 || h->index.size > MAX_INDEX) return -ESTALE;
    h->bytes = x->bytes+h->index.size;
    // 只有跨成员事件需要缓存端点覆盖信息。
    // 连续文件仍然保留平台业务身份。
    if (!h->event) return 0;
    // 首尾可见区间用于跨物理段的回放范围扩展。
    // 连续成员不再读取其他文件的全部分片时钟。
    strcpy(h->volume,x->volume);
    strcpy(h->codec,x->codec);
    h->head_end = h->end = x->end;
    h->tail_start = x->start;
    // 每处断流都更新末尾连续区间。
    // 第一处断流决定首段连续区间的终点。
    for (unsigned i = 1; i < x->count; ++i) {
        const struct cubee_part *p = &x->parts[i];
        if (cubee_contiguous(p[-1].end,p->start)) continue;
        if (h->tail_start == x->start) h->head_end = x->start+p[-1].end;
        h->tail_start = x->start+p->start;
    }
    return 0;
}

// 引用的文件戳必须能用目标板的有符号 64 位类型表示。
// 新版和旧版均写出纳秒，不能在比较前降为秒。
// 修改时间以纳秒保存。
// 兼容原始文件戳对象的数字语义。
static bool cubee_read_stamp(yyjson_val *v, struct cubee_file_stamp *s)
{
    uint64_t size, mtime;
    // 拒绝超出允许文件大小的缓存项。
    // 未验证的长度不能进入配额统计。
    if (!FIELDS(v,"size","mtimeNs") || !cubee_uint(v,"size",MAX_FILE,&size,false) || !size ||
        !cubee_uint(v,"mtimeNs",INT64_MAX,&mtime,false)) return false;
    s->size = size;
    s->modified = mtime;
    return true;
}

// 单条摘要只接受本机协议的命名空间，正文不能包含未经校验的目录路径。
// 旧版没有业务身份的录像仍可以回收，但不能通过空身份建立回放映射。
// 按单行恢复一条历史记录。
// 解析不直接触碰对应的媒体文件。
static bool cubee_history_parse(yyjson_val *v, struct cubee_history *h)
{
    uint64_t start = 0;
    // 物理身份、业务身份和文件戳各自检查。
    // 错误记录使整份缓存退回正式扫描。
    if (!FIELDS(v,"id","key","start","bytes","report","index","media","event") ||
        !TEXT(v,"id",h->id) || !cubee_physical(h->id) || !OPT(v,"key",h->logical) ||
        (*h->logical && !cubee_logical(h->logical)) || !cubee_uint(v,"start",UTC_MAX-1,&start,false) ||
        start < UTC_MIN || strtoull(h->id+4,NULL,10) != start ||
        !cubee_uint(v,"bytes",MAX_FILE+MAX_INDEX,&h->bytes,false) ||
        !cubee_bool(v,"report",&h->reports,true) || !cubee_read_stamp(GET(v,"index"),&h->index) ||
        !cubee_read_stamp(GET(v,"media"),&h->media) || h->index.size > MAX_INDEX ||
        h->bytes < (uint64_t)h->media.size || h->bytes-h->media.size > MAX_INDEX) return false;
    h->start = start;
    yyjson_val *event = GET(v,"event");
    // 普通文件没有扩展事件字段。
    // 只有存在事件对象才解析分段覆盖元数据。
    if (!event) return true;
    // 只有完整事件成员才可以保存跨段区间。
    // 不允许用交换的首尾时钟或不可信的卷号扩大可播窗口。
    uint64_t end, head, tail;
    // 核对起止与首尾连续区间的相对顺序。
    // 缓存不能提供越界的回放窗口。
    if (!*h->logical || !FIELDS(event,"volume","codec","end","headEnd","tailStart") ||
        !OPT(event,"volume",h->volume) || !OPT(event,"codec",h->codec) ||
        (*h->volume && !cubee_volume_valid(h->volume)) ||
        (*h->codec && !EQ(h->codec,"h264") && !EQ(h->codec,"h265")) ||
        !cubee_uint(event,"end",UTC_MAX,&end,false) || end <= start ||
        !cubee_uint(event,"headEnd",end,&head,false) || head <= start ||
        !cubee_uint(event,"tailStart",end-1,&tail,false) || tail < start) return false;
    h->event = true;
    h->end = end;
    h->head_end = head;
    h->tail_start = tail;
    return true;
}

// 缓冲区包含换行和结尾 NUL。超过单行预算或缺少换行均视为快照未完成。
// 摘要覆盖磁盘上的原始行，避免序列化库之间字段顺序不同造成不兼容。
// 每次只保留一行和对应的解析文档。
// 超长行不能截断后当作完整记录。
static yyjson_doc *cubee_history_line(FILE *file, mbedtls_sha256_context *sha)
{
    char line[1025];
    // 必须能读到结尾换行。
    // 写入中断时任何未完成尾部都会使缓存失效。
    if (!fgets(line,sizeof(line),file)) return NULL;
    size_t size = strlen(line);
    // 摘要包含原始换行字节。
    // 解析结果相同但序列化不同的行不能替换。
    if (!size || line[size-1] != '\n' || mbedtls_sha256_update(sha,(const uint8_t *)line,size)) return NULL;
    return yyjson_read(line,size,0);
}

// 在所有行处理完成后计算固定长度的小写十六进制摘要。
// 转换为旧版使用的小写十六进制文本。
// 末尾换行属于摘要行自身。
static bool cubee_history_digest(mbedtls_sha256_context *sha, char hex[66])
{
    uint8_t digest[32];
    if (mbedtls_sha256_finish(sha,digest)) return false;
    // 每个字节输出两位。
    // 后续写入会覆盖上次格式化的临时零结尾。
    for (unsigned i = 0; i < 32; ++i) snprintf(hex+i*2,3,"%02x",digest[i]);
    hex[64] = '\n';
    hex[65] = 0;
    return true;
}

// 完整验证后再发布提示数组。卷号未知、换卡、缺页、重复或乱序均回退逐文件核验。
// 日志快照丢失不能阻止录像恢复，也不能掩盖真实 idx 损坏。
struct cubee_history *cubee_history_load(struct cubee_directory *dir, size_t *count)
{
    *count = 0;
    // 没有可核验卷号时关闭缓存路径。
    // 避免把不同卡上的历史误认成当前卷。
    if (!cubee_volume_valid(dir->volume_id)) return NULL;
    int fd = cubee_directory_open(dir,".cubee-history-v1",false);
    if (fd < 0) return NULL;
    // 流式读取接管文件描述符。
    // 建立流失败时仍须由本层关闭句柄。
    FILE *file = fdopen(fd,"r");
    if (!file) { close(fd); return NULL; }
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    // 头部和记录共享同一个摘要上下文。
    // 初始化失败只使可选缓存失效。
    bool ok = !mbedtls_sha256_starts(&sha,0);
    yyjson_doc *doc = ok ? cubee_history_line(file,&sha) : NULL;
    yyjson_val *header = doc ? yyjson_doc_get_root(doc) : NULL;
    char volume[9];
    // 读取数量之前先确认格式版本及本卷身份。
    // 限制条目数量后才允许分配。
    unsigned n = 0;
    ok = header && FIELDS(header,"version","volume","count") && yyjson_get_uint(GET(header,"version")) == 1 &&
        TEXT(header,"volume",volume) && !strcasecmp(volume,dir->volume_id) &&
        cubee_unsigned(header,"count",MAX_HISTORY+16,&n,false);
    yyjson_doc_free(doc);
    // 只为实际声明数量申请紧凑数组。
    // 空集合由正常目录枚举重新构建。
    struct cubee_history *entries = ok && n ? calloc(n,sizeof(*entries)) : NULL;
    if (!entries) ok = false;
    // 按严格递增顺序装入快照。
    // 重复名称和无序记录会破坏二分定位。
    for (unsigned i = 0; ok && i < n; ++i) {
        doc = cubee_history_line(file,&sha);
        ok = doc && cubee_history_parse(yyjson_doc_get_root(doc),&entries[i]) &&
            (!i || strcmp(entries[i-1].id,entries[i].id) < 0);
        yyjson_doc_free(doc);
    }
    char expected[66], actual[67];
    // 摘要行之后必须立即结束。
    // 截断、追加无关内容和底层读取错误均拒绝。
    if (ok) ok = cubee_history_digest(&sha,expected) && fgets(actual,sizeof(actual),file) &&
        EQ(actual,expected) && fgetc(file) == EOF && !ferror(file);
    mbedtls_sha256_free(&sha);
    // 流关闭时同步检查错误。
    // 只有全部通过才把数组交给调用者。
    if (fclose(file)) ok = false;
    if (!ok) { free(entries); return NULL; }
    *count = n;
    return entries;
}

// 每次只格式化一条已校验的记录，不需要在内存中同时保留整张卡的 JSON 快照。
// 文件名和卷号均已通过限定字符集校验，无自由文本可进入格式字符串。
// 存储使用逐行格式，避免同时构建整个历史的 JSON 树。
// 写入顺序与已排序的历史一致。
static int cubee_history_store(FILE *file, struct cubee_recorder *r)
{
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    bool ok = !mbedtls_sha256_starts(&sha,0);
    // 首行固定描述版本、当前卷和条目数。
    // 后续每行独立描述一个成员。
    for (size_t i = 0; ok && i <= r->size; ++i) {
        char line[1025];
        int size;
        if (!i) size = snprintf(line,sizeof(line),"{\"version\":1,\"volume\":\"%s\",\"count\":%zu}\n",
                                r->dir.volume_id,r->size);
        else {
            const struct cubee_history *h = &r->history[i-1];
            // 事件才有额外首尾可播范围。
            // 身份和编码均来自已经验证的索引。
            char event[256] = "";
            if (h->event) snprintf(event,sizeof(event),
                ",\"event\":{\"volume\":\"%s\",\"codec\":\"%s\",\"end\":%" PRId64
                ",\"headEnd\":%" PRId64 ",\"tailStart\":%" PRId64 "}",
                h->volume,h->codec,h->end,h->head_end,h->tail_start);
            // 保留旧版字段名和纳秒文件戳。
            // 每行末尾的换行也参与完整性校验。
            size = snprintf(line,sizeof(line),"{\"id\":\"%s\",\"key\":\"%s\",\"start\":%" PRId64
                ",\"bytes\":%" PRIu64 ",\"report\":%s,\"index\":{\"size\":%" PRId64
                ",\"mtimeNs\":%" PRId64 "},\"media\":{\"size\":%" PRId64 ",\"mtimeNs\":%" PRId64 "}%s}\n",
                h->id,h->logical,h->start,h->bytes,h->reports ? "true" : "false",h->index.size,
                h->index.modified,h->media.size,h->media.modified,event);
        }
        // 拒绝格式化截断，避免对不完整字符串计算摘要。
        // 短写后不能发布部分文件。
        ok = size > 0 && size <= 1024 && !mbedtls_sha256_update(&sha,(const uint8_t *)line,(size_t)size) &&
             fwrite(line,1,(size_t)size,file) == (size_t)size;
    }
    char hash[66];
    // 先结束正文摘要，再追加单独的校验行。
    // 摘要行不参与自身计算。
    if (ok) ok = cubee_history_digest(&sha,hash) && fputs(hash,file) >= 0;
    mbedtls_sha256_free(&sha);
    return ok ? 0 : -EIO;
}

// 使用固定临时文件和原子改名。任一步失败都保留原快照和未同步计数。
// 录像可以继续使用已经正式提交的媒体和索引。
void cubee_history_sync(struct cubee_recorder *r, bool force)
{
    // 累计变化达到阈值才进行全量写回。
    // 正常停录和恢复结束时可强制提交剩余变化。
    if (!r->changes || (!force && r->changes < 128) || !cubee_volume_valid(r->dir.volume_id)) return;
    const char *tmp = ".cubee-history-v1.tmp";
    // 锁内清理上次中断留下的临时副本。
    // 当前正式快照保留到替换成功。
    int rc = cubee_unlink(&r->dir,tmp);
    if (!rc) {
        int fd = cubee_directory_open(&r->dir,tmp,true);
        if (fd < 0) rc = fd;
        else {
            FILE *file = fdopen(fd,"w");
            if (!file) { rc = -errno; close(fd); }
            else {
                rc = cubee_history_store(file,r);
                if (!rc && (fflush(file) || fsync(fd))) rc = -errno;
                if (fclose(file) && !rc) rc = -errno;
            }
        }
    }
    // 文件自身刷盘后原子替换正式名称。
    // 目录同步使替换跨重启生效。
    if (!rc) rc = cubee_directory_rename(&r->dir,tmp,".cubee-history-v1",true);
    if (!rc) rc = cubee_directory_sync(&r->dir);
    // 失败保留变更计数，后续可再次生成。
    // 快照只是加速路径，正式索引不依赖它。
    if (!rc) r->changes = 0;
    else fprintf(stderr,"recording history snapshot unavailable (%d)\n",rc);
}
