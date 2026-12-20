// 只解析本机支持的 ISO BMFF 字段。所有子盒在父盒界内定位。
// 磁盘字节不按本机指针对齐或字节序解释。
#include "mp4.h"

// body 指向去掉八字节头的有效区，长度不包含兄弟盒。
// 查看对象不持有独立内存。
// 所有后代都借用原始数据块。
struct cubee_box_view { const uint8_t *body; unsigned n; };

// 只在调用者已确认长度时读取多字节值。
// 高位字节先转无符号三十二位。
// 避免左移最高位进入有符号数符号位。
static uint32_t cubee_be(const uint8_t *p)
{
    return ((uint32_t)p[0]<<24) | ((uint32_t)p[1]<<16) | ((uint32_t)p[2]<<8) | p[3];
}

// 查找第 ordinal 个同名子盒。异常长度使本次检索失败。
// skip 用于跳过固定的 FullBox 或样本说明字段。
// ordinal 从零开始，用于同一父盒内重复出现的轨道。
static struct cubee_box_view cubee_find(struct cubee_box_view b, unsigned skip, const char *name, unsigned ordinal)
{
    // 按剩余长度判断下一个盒头是否完整。
    // 所有偏移都以父盒起点为基准。
    while (skip <= b.n && b.n-skip >= 8) {
        const uint8_t *p = b.body+skip;
        unsigned len = cubee_be(p);
        // 本协议不产生零长度或六十四位扩展大小。
        // 无法确认下一边界时不能继续查找。
        if (len < 8 || len > b.n-skip) break;
        if (!memcmp(p+4,name,4) && ordinal-- == 0) return (struct cubee_box_view){p+8,len-8};
        skip += len;
    }
    return (struct cubee_box_view){0};
}

// 从 avcC 或 hvcC 提取恢复参数，忽略额外合法的 HEVC 参数数组。
// 四字节 NAL 长度是后续就地转换 Annex B 的必要条件。
// 参数集按固定槽位保存。
// 每个槽位的实际长度和类型需要同时满足要求。
static bool cubee_sets(struct cubee_box_view v, struct cubee_parameters *p, bool hevc)
{
    // HEVC 在保留字段后给出数组个数。
    // AVC 按格式规定先读 SPS 再读 PPS。
    unsigned offset = hevc ? 23 : 5;
    if (v.n <= offset || v.body[0] != 1 || (v.body[hevc ? 21 : 4]&3) != 3) return false;
    unsigned n = hevc ? v.body[22] : 2;
    for (unsigned i = 0; i < n; ++i) {
        if (v.n-offset < (hevc ? 3u : 1u)) return false;
        // 非参数集类型的 HEVC 数组仅检查长度。
        // 无符号差值超出槽位时不会作为数组下标。
        unsigned slot = hevc ? (v.body[offset]&63)-32u : i+1;
        unsigned count = hevc ? 256u*v.body[offset+1]+v.body[offset+2] : v.body[offset]&31;
        offset += hevc ? 3 : 1;
        for (unsigned j = 0; j < count; ++j) {
            if (v.n-offset < 2) return false;
            // 每个长度字段本身占两字节。
            // 从剩余范围中扣除长度字段后再验证载荷。
            unsigned size = 256u*v.body[offset]+v.body[offset+1];
            offset += 2;
            if (size > v.n-offset || size < (hevc ? 3u : 2u) || size > 4096) return false;
            // 不能仅依赖数组标签。
            // NAL 头部类型也必须匹配当前参数槽位。
            if (slot < 3) {
                unsigned type = hevc ? ((v.body[offset]>>1)&63) : (v.body[offset]&31);
                if (type != slot+(hevc ? 32 : 6)) return false;
                memcpy(p->data[slot],v.body+offset,size);
                p->len[slot] = size;
            }
            offset += size;
        }
    }
    return p->len[1] && p->len[2] && (!hevc || p->len[0]);
}

// MPEG-4 ES 描述符允许一至四字节可变长度。只接受本机 AAC-LC 配置。
// 解码配置由 ES 描述符携带。
// 兼容历史实现使用的多字节长度编码。
static bool cubee_esds(struct cubee_box_view esds)
{
    for (unsigned i = 4; i < esds.n; ++i) {
        if (esds.body[i] != 5) continue;
        // 最多跳过三个高位扩展字节。
        // 最终长度和两个配置字节必须同时存在。
        unsigned j = i+1;
        while (j < esds.n && j <= i+3 && esds.body[j] == 128) ++j;
        if (esds.n-j >= 3 && esds.body[j] == 2 && esds.body[j+1] == 0x14 &&
            esds.body[j+2] == 8) return true;
    }
    return false;
}

// 轨号、时间尺度和视频编码与索引交叉核实。
// 切换文件或配置后必须重新调用，不能延用前一文件的参数集。
// 结果只在所有轨道匹配后使用。
// 缺少必要参数集时返回编码不支持。
// 容器层错误单独返回损坏。
int cubee_parse_init(const uint8_t *p, unsigned n, uint8_t kind, bool audio, struct cubee_parameters *params)
{
    struct cubee_box_view file = {p,n}, moov = cubee_find(file,0,"moov",0);
    // 初始化区必须具备文件类型和影片描述。
    // 未声明的额外音视频轨不能进入回放。
    if (!moov.n || !cubee_find(file,0,"ftyp",0).n || cubee_find(moov,0,"trak",1+audio).body) return -EBADMSG;
    memset(params,0,sizeof(*params));
    params->kind = kind;
    bool hevc = kind == CUBEE_FRAME_H265;
    // 每条轨道单独读取参数。
    // 检查 tkhd 中的轨号和 mdhd 中的时间尺度。
    for (unsigned i = 0; i <= (unsigned)audio; ++i) {
        struct cubee_box_view trak = cubee_find(moov,0,"trak",i), tk = cubee_find(trak,0,"tkhd",0);
        struct cubee_box_view mdia = cubee_find(trak,0,"mdia",0), md = cubee_find(mdia,0,"mdhd",0);
        struct cubee_box_view minf = cubee_find(mdia,0,"minf",0), stbl = cubee_find(minf,0,"stbl",0);
        struct cubee_box_view stsd = cubee_find(stbl,0,"stsd",0);
        // 固定偏移只对应本机使用的版本零。
        // 版本字段不同意味着后续字节布局不同。
        if (tk.n < 16 || tk.body[0] || cubee_be(tk.body+12) != i+1 || md.n < 16 || md.body[0] ||
            cubee_be(md.body+12) != (i ? 16000 : US) || stsd.n < 8 || cubee_be(stsd.body+4) != 1) return -EBADMSG;
        // 第二条轨道只接受 MPEG-4 AAC 描述。
        // 不存在音轨时不会进入该分支。
        if (i) {
            struct cubee_box_view mp4a = cubee_find(stsd,8,"mp4a",0);
            if (!cubee_esds(cubee_find(mp4a,28,"esds",0))) return -EBADMSG;
        } else {
            struct cubee_box_view video = cubee_find(stsd,8,hevc ? "hvc1" : "avc1",0);
            // 旧 HEVC 文件可使用另一种样本描述名称。
            // 两种形式都必须具备完整解码配置。
            if (!video.n && hevc) video = cubee_find(stsd,8,"hev1",0);
            if (video.n < 78 || !cubee_sets(cubee_find(video,78,hevc ? "hvcC" : "avcC",0),params,hevc)) return -ENOTSUP;
            params->width = (uint16_t)(video.body[24]*256+video.body[25]);
            params->height = (uint16_t)(video.body[26]*256+video.body[27]);
            if (cubee_parameters_check(params)) return -ENOTSUP;
        }
    }
    return 0;
}

// 从 trun 提取一条轨道。只接受明确给出数据偏移、大小、持续时间的布局。
// 样本借用完整分片的内存，下一次装载前不可释放分片。
// 轨号决定样本个数和时钟约束。
// 传入的 offset 指向上一条轨道之后的首个字节。
static int cubee_samples(struct cubee_box_view traf, unsigned id, uint8_t *buf, unsigned size,
                         unsigned *offset, struct cubee_gop *g)
{
    struct cubee_box_view h = cubee_find(traf,0,"tfhd",0), t = cubee_find(traf,0,"tfdt",0);
    struct cubee_box_view r = cubee_find(traf,0,"trun",0);
    // 本地 tfdt 始终使用 64 位版本。
    // 缺失高半部分不能擅自按短格式解释。
    if (h.n < 8 || cubee_be(h.body+4) != id || t.n != 12 || t.body[0] != 1 || r.n < 12) return -EBADMSG;
    uint64_t base = ((uint64_t)cubee_be(t.body+4)<<32)+cubee_be(t.body+8);
    // 只允许明确描述时长和大小的标志。
    // 允许旧文件省略全同步轨道的样本标志。
    uint32_t flags = cubee_be(r.body)&0xffffff, count = cubee_be(r.body+4);
    bool video = id == 1;
    if (!count || count > (video ? MAX_SAMPLES : 40) || (flags&0x301) != 0x301 ||
        (flags&~0xf01u) || cubee_be(r.body+8) != *offset) return -EBADMSG;
    // 可选列决定每条样本记录长度。
    // 表体必须恰好容纳这些记录。
    unsigned stride = 8+!!(flags&1024)*4+!!(flags&2048)*4;
    if (r.n != 12+count*stride) return -EBADMSG;
    if (video) { g->count = count; g->pts = base; }
    else { g->audio_count = count; g->audio_pts = base; }
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *p = r.body+12+i*stride;
        struct cubee_sample *s = video ? &g->video[i] : &g->audio[i];
        // 先解析元数据，再形成指向原始 mdat 的视图。
        // 零长度样本不能形成有效媒体时间。
        s->duration = cubee_be(p);
        s->size = cubee_be(p+4);
        // 同步标志按 non-sync 位的反义读取。
        // 存在组合时间时只接受零偏移。
        s->key = !(flags&1024) || !(cubee_be(p+8)&65536);
        if (!s->duration || !s->size || s->size > size-*offset ||
            (video ? (s->size > 524288 || (!i && !s->key)) : (s->size > 768 || s->duration != 1024)) ||
            ((flags&2048) && cubee_be(p+stride-4))) return -EBADMSG;
        // 所有样本首尾相接，不能引用同一载荷两次。
        // 视频长度按原始微秒累加，音轨单独使用采样点。
        s->data = buf+*offset;
        *offset += s->size;
        if (video) g->duration += s->duration;
    }
    return 0;
}

// 恢复和回放复用同一分片验证，空音轨必须在索引显式标注。
// 音频允许相对视频首帧偏移不超过一个 AAC 帧。
// 一次输入只允许一组 moof 和 mdat。
// 序号从一开始，与持久分片序号对应。
int cubee_demux(uint8_t *buf, unsigned size, unsigned number, const struct cubee_part *part,
                bool audio, struct cubee_gop *g)
{
    struct cubee_box_view file = {buf,size}, moof = cubee_find(file,0,"moof",0);
    struct cubee_box_view mfhd = cubee_find(moof,0,"mfhd",0), mdat = cubee_find(file,0,"mdat",0);
    // 使用媒体盒真实起点交叉验证 trun 的数据偏移。
    // 多余盒子会改变总字节数，应当拒绝。
    if (!moof.n || !mdat.n || mfhd.n != 8 || cubee_be(mfhd.body+4) != number ||
        moof.n+mdat.n+16 != size || moof.body != buf+8 || cubee_find(moof,0,"traf",1+audio).body) return -EBADMSG;
    memset(g,0,sizeof(*g));
    unsigned offset = (unsigned)(mdat.body-buf);
    for (unsigned i = 0; i <= (unsigned)audio; ++i) {
        int rc = cubee_samples(cubee_find(moof,0,"traf",i),i+1,buf,size,&offset,g);
        if (rc) return rc;
    }
    // 最后的样本必须刚好消耗完媒体区。
    // 音频末端允许覆盖到视频尾帧之后，但不能提前中断。
    if (offset != size || g->count != part->samples || g->pts != part->start ||
        g->duration != part->end-part->start || (audio && (g->audio_pts < g->pts*16/1000 ||
        g->audio_pts > (g->pts+64000)*16/1000 || g->audio_pts+1024*g->audio_count < part->end*16/1000))) return -EBADMSG;
    return 0;
}

// 原地更新固定长度字段。调用者只传入独占、已经校验摘要的缓冲区。
// 仅覆盖原有字节，不改变任何盒长度。
// 调用前已经验证目标字段宽度。
static void cubee_rewrite(uint8_t *p, unsigned n, uint64_t value)
{
    while (n) { p[--n] = (uint8_t)value; value >>= 8; }
}

// 逻辑事件拼接仅重排分片序号和解码基准，mdat 保持逐字节不变。
// 音频基准独立换算到 16 kHz，禁止时间下溢。
// 只在导出缓冲区修改解码时钟。
// 分片序号由发送顺序决定。
int cubee_rebase(uint8_t *bytes, unsigned len, unsigned number, int64_t delta)
{
    struct cubee_box_view file = {bytes,len}, moof = cubee_find(file,0,"moof",0);
    struct cubee_box_view mfhd = cubee_find(moof,0,"mfhd",0);
    if (mfhd.n != 8 || !cubee_find(moof,0,"traf",0).body) return -ENOTSUP;
    cubee_rewrite((uint8_t *)mfhd.body+4,4,number);
    for (unsigned i = 0; i < 3; ++i) {
        struct cubee_box_view traf = cubee_find(moof,0,"traf",i);
        if (!traf.body) break;
        struct cubee_box_view h = cubee_find(traf,0,"tfhd",0), t = cubee_find(traf,0,"tfdt",0);
        if (i >= 2 || h.n < 8 || cubee_be(h.body+4) != i+1 || t.n != 12 || t.body[0] != 1) return -ENOTSUP;
        uint64_t base = ((uint64_t)cubee_be(t.body+4)<<32)+cubee_be(t.body+8);
        // 媒体从中途起播时差值可能为负。
        // 必须先保证结果非负，再按无符号数写入。
        int64_t shift = i ? delta*16/1000 : delta;
        if (base > 902*US || (int64_t)base+shift < 0) return -ENOTSUP;
        cubee_rewrite((uint8_t *)t.body+4,8,base+shift);
    }
    return 0;
}

// 文件校验完成才移交分片。索引长度限定后再分配，避免整段载入。
// 任何短读都让整份分片失效。
// 失败时释放本次申请的内存。
// 未验证的数据不能交给上层。
int cubee_read_chunk(int fd, uint64_t offset, unsigned length, const char *sha, uint8_t **out)
{
    if (length > MAX_GOP+65536 || !length) return -EFBIG;
    uint8_t *data = malloc(length);
    if (!data) return -ENOMEM;
    int rc = cubee_record_read(fd,data,length,(off_t)offset);
    if (!rc && !cubee_digest_equal(data,length,sha)) rc = -EBADMSG;
    if (rc) free(data);
    else *out = data;
    return rc;
}
