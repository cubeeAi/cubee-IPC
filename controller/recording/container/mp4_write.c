// 有界 fMP4 写入器。每个 GOP 由一个 moof 和一个 mdat 组成。
// 不使用文件指针回退，完整构造成功后才交给媒体写者。
#include "mp4.h"

// 子盒结束时只回填四字节长度，不在内存增长时保留裸指针。
// 当前位置始终是已经成功构造的字节数。
// 容量在入口确定，后续不再扩展。
// 错误位只会从假变为真。
struct cubee_boxes { uint8_t *p; unsigned n, cap; bool failed; };

// 首次越界后锁定错误状态，后续字段不得再修改缓冲区。
// 空指针表示显式保留的填零区域。
// 不读取源数据的填充字节，避免写出未初始化内存。
static void cubee_bytes(struct cubee_boxes *b, const void *p, unsigned n)
{
    // 先检查剩余空间，再执行复制。
    // 错误状态下不会推进后续盒子的偏移。
    if (b->failed || n > b->cap-b->n) { b->failed = true; return; }
    if (p) memcpy(b->p+b->n,p,n);
    else memset(b->p+b->n,0,n);
    b->n += n;
}

// ISO BMFF 的整数全部使用大端顺序，不能直接写入宿主结构。
// 调用方仅请求固定一至八字节。
// 低位先截断，输出顺序按容器要求排列。
static void cubee_put(struct cubee_boxes *b, uint64_t value, unsigned n)
{
    if (b->failed || n > b->cap-b->n) { b->failed = true; return; }
    for (unsigned i = n; i; --i) b->p[b->n++] = (uint8_t)(value >> (8*(i-1)));
}

// 长度包含自身和类型，共用 32 位尺寸足以覆盖本机上限。
// 返回头部的原始偏移用于最后回填。
// 四字符标签不包含字符串尾部零字节。
static unsigned cubee_box(struct cubee_boxes *b, const char *type)
{
    unsigned start = b->n;
    cubee_put(b,0,4);
    cubee_bytes(b,type,4);
    return start;
}

// 只在预留空间回填固定四字节，不改变已写入尾部。
// where 必须已经在有效区中占据四字节。
// 此入口也用于写入延迟确定的样本数据位置。
static void cubee_patch(struct cubee_boxes *b, unsigned where, unsigned value)
{
    if (b->failed || where > b->n || b->n-where < 4) { b->failed = true; return; }
    for (unsigned i = 0; i < 4; ++i) b->p[where+i] = (uint8_t)(value >> (24-i*8));
}

// 子盒关闭后，父盒的下一字段从当前尾部继续。
// 关闭顺序与创建顺序相反。
// 当前尾部包含该盒所有已完成子项。
static void cubee_end(struct cubee_boxes *b, unsigned where)
{
    cubee_patch(b,where,b->n-where);
}

// tkhd 与 mvhd 均使用单位变换矩阵。
// 前两个对角项采用十六位小数。
// 最后一个对角项采用三十位小数。
static void cubee_matrix(struct cubee_boxes *b)
{
    for (int i = 0; i < 9; ++i) cubee_put(b,i == 8 ? 0x40000000 : i%4 == 0 ? 65536 : 0,4);
}

// 只写四字节 NAL 长度的样本描述。参数集进入初始化块，恢复时再插回。
// HEVC 参数信息从 SPS 去掉防竞争字节后的 profile_tier_level 复制。
// 样本入口宽高来自已经解码的 SPS。
// 以保守档位表示本机硬编实际提供的参数。
static void cubee_visual(struct cubee_boxes *b, const struct cubee_parameters *p)
{
    bool h = p->kind == CUBEE_FRAME_H265;
    unsigned entry = cubee_box(b,h ? "hvc1" : "avc1");
    // 数据引用索引固定为一。
    // 保留区显式清零，不混用压缩格式的私有字段。
    cubee_put(b,1,8);
    cubee_bytes(b,NULL,16);
    // 两个尺寸以像素为单位，各占十六位。
    // 水平和垂直分辨率字段使用相同默认值。
    cubee_put(b,p->width,2); cubee_put(b,p->height,2);
    cubee_put(b,0x00480000,4); cubee_put(b,0x00480000,4);
    cubee_put(b,1,6);
    cubee_bytes(b,NULL,32);
    cubee_put(b,0x0018ffff,4);
    // avcC 与 hvcC 的长度和参数集表示方式不同。
    // 只有配置版本号在两种记录中具有相同位置。
    unsigned config = cubee_box(b,h ? "hvcC" : "avcC");
    cubee_put(b,1,1);
    if (h) {
        // profile_tier_level 处于 SPS 的初始固定区间。
        // 防竞争字节不是有效约束位。
        uint8_t profile[12] = {0};
        unsigned j = 0;
        for (unsigned i = 3; i < p->len[1] && j < 12; ++i) {
            if (p->data[1][i] == 3 && !p->data[1][i-1] && !p->data[1][i-2]) continue;
            profile[j++] = p->data[1][i];
        }
        // 缺失约束或档位不合格不能发布初始化块。
        // 完整的色度和位深由 SPS 校验入口检查。
        if (j < 12 || (profile[0]&31) != 1) b->failed = true;
        cubee_bytes(b,profile,12);
        // 保留位、色度、位深、平均帧率、单时间层与三个参数集合。
        cubee_bytes(b,"\xf0\x00\xfc\xfd\xf8\xf8\x00\x00\x0f\x03",10);
    } else {
        // AVC 描述前缀来自当前关键帧的参数集。
        // 禁止借用前一段无法确认的 profile。
        if (p->len[1] < 4 || p->data[1][1] != 66) b->failed = true;
        cubee_bytes(b,p->data[1]+1,3);
        cubee_put(b,255,1);
    }
    // 使用本机固定的参数集顺序。
    // 长度只覆盖实际 NAL，不含起始码。
    for (int i = h ? 0 : 1; i < 3; ++i) {
        if (h) { cubee_put(b,0xa0+i,1); cubee_put(b,1,2); }
        else cubee_put(b,i == 1 ? 0xe1 : 1,1);
        cubee_put(b,p->len[i],2);
        cubee_bytes(b,p->data[i],p->len[i]);
    }
    cubee_end(b,config);
    cubee_end(b,entry);
}

// AudioSpecificConfig 为 AAC-LC，采样率索引 8，单声道。
// mdat 只包含裸访问单元，不保留 ADTS 头。
// 固定的采样率、位深与声道数属于本机录音约定。
// 变更硬件编码时需同步修改这里和读回校验。
static void cubee_aac(struct cubee_boxes *b)
{
    unsigned entry = cubee_box(b,"mp4a");
    cubee_put(b,1,8);
    cubee_put(b,0,8);
    cubee_put(b,0x00010010,4);
    cubee_put(b,0,4);
    cubee_put(b,16000u<<16,4);
    // ES 描述符指定音频对象和解码所需的配置。
    // 未提供比特率信息的字段预留为零。
    unsigned esds = cubee_box(b,"esds");
    cubee_put(b,0,4);
    cubee_bytes(b,"\x03\x19\x00\x02\x00\x04\x11\x40\x15",9);
    cubee_bytes(b,NULL,11);
    cubee_bytes(b,"\x05\x02\x14\x08\x06\x01\x02",7);
    cubee_end(b,esds);
    cubee_end(b,entry);
}

// 视频轨固定为 1，音频轨为 2。旧文件同样使用这两个轨号。
// 分片模式下 stbl 只放描述与空表，时间与样本位置保存在各自 trun 中。
// 一条媒体轨包含轨道头、媒体时钟和样本表。
// 多轨文件不能让视频轨错误地共用音频时间尺度。
static void cubee_track(struct cubee_boxes *b, const struct cubee_parameters *p, unsigned id)
{
    bool video = id == 1;
    // tkhd 中仅视频声明画面宽高。
    // 音轨使用默认播放音量，视频轨的音量为零。
    unsigned trak = cubee_box(b,"trak"), tk = cubee_box(b,"tkhd");
    cubee_put(b,3,4); cubee_put(b,0,8); cubee_put(b,id,4);
    cubee_bytes(b,NULL,20);
    cubee_put(b,video ? 0 : 0x01000000,4);
    cubee_matrix(b);
    cubee_put(b,video ? (unsigned)p->width<<16 : 0,4);
    cubee_put(b,video ? (unsigned)p->height<<16 : 0,4);
    cubee_end(b,tk);
    // 媒体持续时间由后续分片给出。
    // mdhd 只声明时钟，禁止用未知时长估算最终录像长度。
    unsigned mdia = cubee_box(b,"mdia"), md = cubee_box(b,"mdhd");
    cubee_bytes(b,NULL,12); cubee_put(b,video ? US : 16000,4);
    cubee_put(b,0,4); cubee_put(b,0x55c40000,4); cubee_end(b,md);
    // handler 类型标识轨道的媒体用途。
    // 后续媒体头也必须与所选类型相同。
    unsigned hd = cubee_box(b,"hdlr");
    cubee_put(b,0,8); cubee_bytes(b,video ? "vide" : "soun",4);
    cubee_bytes(b,NULL,13); cubee_end(b,hd);
    unsigned minf = cubee_box(b,"minf"), hdr = cubee_box(b,video ? "vmhd" : "smhd");
    cubee_put(b,video,4); cubee_bytes(b,NULL,video ? 8 : 4); cubee_end(b,hdr);
    // 数据引用指向本地文件内部，不产生任何外部媒体依赖。
    unsigned dinf = cubee_box(b,"dinf"), dref = cubee_box(b,"dref");
    cubee_put(b,1,8);
    unsigned url = cubee_box(b,"url ");
    cubee_put(b,1,4); cubee_end(b,url); cubee_end(b,dref); cubee_end(b,dinf);
    // 每个物理段同一媒体类型只包含一种编码描述。
    // 参数集变化需要开启新段。
    unsigned stbl = cubee_box(b,"stbl"), stsd = cubee_box(b,"stsd");
    cubee_put(b,1,8);
    if (video) cubee_visual(b,p);
    else cubee_aac(b);
    cubee_end(b,stsd);
    // 分片模式的静态样本表为空。
    // 样本大小表另有默认大小字段，保留空间比其他表更长。
    const char *names[] = {"stts","stsc","stsz","stco"};
    for (unsigned i = 0; i < COUNT(names); ++i) {
        unsigned empty = cubee_box(b,names[i]);
        cubee_bytes(b,NULL,i == 2 ? 12 : 8); cubee_end(b,empty);
    }
    cubee_end(b,stbl); cubee_end(b,minf); cubee_end(b,mdia); cubee_end(b,trak);
}

// 初始化块尺寸严格限制在旧索引可描述范围。
// 文件总时长未知，静态头使用零，播放器从片段读取真实时间。
// 调用者持有参数集字节。
// 成功输出归调用者释放，失败时不暴露未完成的盒。
// 初始化和分片分别限定缓冲。
int cubee_make_init(const struct cubee_parameters *p, bool audio, uint8_t **out, unsigned *len)
{
    for (int i = p->kind == CUBEE_FRAME_H265 ? 0 : 1; i < 3; ++i)
        if (p->len[i] < 2 || p->len[i] > 4096) return -EINVAL;
    struct cubee_boxes w = {.cap=65536,.p=malloc(65536)}, *b = &w;
    if (!b->p) return -ENOMEM;
    // 兼容品牌允许支持分片模式的播放器识别本机媒体。
    unsigned ft = cubee_box(b,"ftyp");
    cubee_bytes(b,"iso5\0\0\2\0iso5iso6mp41",20); cubee_end(b,ft);
    // 影片级时钟与单轨时钟分开。
    // 后续轨道编号预留在已使用的最大编号之后。
    unsigned moov = cubee_box(b,"moov"), mv = cubee_box(b,"mvhd");
    cubee_bytes(b,NULL,12); cubee_put(b,1000,4); cubee_put(b,0,4);
    cubee_put(b,65536,4); cubee_put(b,256,2); cubee_bytes(b,NULL,10);
    cubee_matrix(b); cubee_bytes(b,NULL,24); cubee_put(b,audio ? 3 : 2,4); cubee_end(b,mv);
    for (unsigned id = 1; id <= 1u+audio; ++id) cubee_track(b,p,id);
    // 每条实际媒体轨都对应一个 trex。
    // 默认样本描述编号为一，大小和时长在 trun 明确给出。
    unsigned mvex = cubee_box(b,"mvex");
    for (unsigned id = 1; id <= 1u+audio; ++id) {
        unsigned trex = cubee_box(b,"trex");
        cubee_put(b,id,8); cubee_put(b,1,4); cubee_bytes(b,NULL,12); cubee_end(b,trex);
    }
    cubee_end(b,mvex); cubee_end(b,moov);
    // 任意先前字段写入失败都会使整个初始化块失效。
    // 只发布真实有效长度，不写出缓冲尾部。
    if (b->failed) { free(b->p); return -EINVAL; }
    *out = b->p;
    *len = b->n;
    return 0;
}

// 逐轨写入 tfdt 和 trun。数据偏移在 moof 整体长度已知后填写。
// 每个同步样本从 IDR 开始，不允许 PTS 与 DTS 不同的样本。
// 序号与时钟分别来自文件内物理次序和单调时间。
// 十六千赫音频不能直接使用视频微秒。
static unsigned cubee_traf(struct cubee_boxes *b, unsigned id, uint64_t time,
                           const struct cubee_sample *samples, unsigned n)
{
    // 默认数据起点是当前 moof。
    // 整段导出时不需要重算绝对文件偏移。
    unsigned traf = cubee_box(b,"traf"), tfhd = cubee_box(b,"tfhd");
    cubee_put(b,0x20000,4); cubee_put(b,id,4); cubee_end(b,tfhd);
    // 版本一允许使用完整六十四位时钟。
    // 高位也明确写出，便于导出时重设基准。
    unsigned tfdt = cubee_box(b,"tfdt");
    cubee_put(b,0x01000000,4); cubee_put(b,time,8); cubee_end(b,tfdt);
    // 视频显式写入样本同步标志。
    // 音频没有帧间依赖，不需要额外标志列。
    unsigned trun = cubee_box(b,"trun");
    cubee_put(b,id == 1 ? 0x01000701 : 0x01000301,4); cubee_put(b,n,4);
    // 当前位置稍后回填为 mdat 中对应轨道的首字节。
    unsigned position = b->n;
    cubee_put(b,0,4);
    for (unsigned i = 0; i < n; ++i) {
        cubee_put(b,samples[i].duration,4);
        cubee_put(b,samples[i].size,4);
        if (id == 1) cubee_put(b,samples[i].key ? 0 : 65536,4);
    }
    cubee_end(b,trun); cubee_end(b,traf);
    return position;
}

// 允许启用音频的文件在单个 GOP 缺音时省略第二个 traf。
// 视频和音频负载分别连续写入，数据偏移相对于本次 moof 开头。
// 只提交从恢复帧开始的组。
// 时间回退和无有效样本都不能产生零长度分片。
int cubee_mux(const struct cubee_gop *g, unsigned number, uint64_t origin, uint8_t **data, unsigned *size)
{
    if (!g->count || g->count > MAX_SAMPLES || !g->video[0].key || g->audio_count > 40 ||
        g->pts < origin || (g->audio_count && g->audio_pts < g->pts)) return -EINVAL;
    struct cubee_boxes w = {.cap=MAX_GOP+65536,.p=malloc(MAX_GOP+65536)}, *b = &w;
    if (!b->p) return -ENOMEM;
    // mfhd 序号按一个物理文件独立计数。
    // 首次写入从一开始。
    unsigned moof = cubee_box(b,"moof"), mfhd = cubee_box(b,"mfhd");
    cubee_put(b,number,8); cubee_end(b,mfhd);
    unsigned pos = cubee_traf(b,1,g->pts-origin,g->video,g->count);
    unsigned ap = 0;
    if (g->audio_count) ap = cubee_traf(b,2,(g->audio_pts-origin)*16/1000,g->audio,g->audio_count);
    cubee_end(b,moof);
    // 视频连续写入在前，音频连续写入在后。
    // 数据偏移只依赖实际载荷长度。
    unsigned mdat = cubee_box(b,"mdat");
    cubee_patch(b,pos,b->n);
    for (unsigned i = 0; i < g->count; ++i) cubee_bytes(b,g->video[i].data,g->video[i].size);
    // 视频写完后才能得知音轨首字节。
    // 若没有音轨则不创建无效的空轨偏移。
    if (ap) cubee_patch(b,ap,b->n);
    for (unsigned i = 0; i < g->audio_count; ++i) cubee_bytes(b,g->audio[i].data,g->audio[i].size);
    cubee_end(b,mdat);
    if (b->failed) { free(b->p); return -EFBIG; }
    *data = b->p;
    *size = b->n;
    return 0;
}
