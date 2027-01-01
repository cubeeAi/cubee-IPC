// 协商多个媒体代次时，维护每个端点的同一组 m-line 和 MID。
// 不生成新的候选或者指纹，收发双方携带的网络参数仍由各自的 WebRTC 端生成。
#include "layout.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

// 返回下一个完整媒体段或结尾。空文本由调用者在解码前拒绝。
static const char *cubee_sdp_next(const char *line)
{
    // 调用时传入会话头或一个媒体段的起点。
    // 只有独占一行的 m= 前缀有定位意义，属性值中的相似片段不切段。
    const char *next=strstr(line,"\nm=");
    return next ? next+1 : line+strlen(line);
}

// 早期协议的 SFU 在取消订阅后把原来的发送段留下，方向变为 recvonly。
// 订阅连接从不向对端发媒体，因此这些历史位置不再携带有效来源。
// 第一段作为 BUNDLE 传输首项保留，即使没有媒体也不挪动。
static bool cubee_sdp_unused(const char *m,const char *end,unsigned i)
{
    // 仅处理本版 SFU 使用的标准音视频端口占位符。
    // 无法确认形式的段整体保留，不根据大小猜测其用途。
    if (!i || (strncmp(m,"m=audio 9 ",10) && strncmp(m,"m=video 9 ",10))) return false;
    // 只能移除明确声明对端不会发送的段。
    // 仍有 SSRC 的旧描述交由 WebRTC 核实，不将其视作可以静默关闭的历史槽。
    const char *inactive=strstr(m,"\na=inactive\r\n");
    const char *receiving=strstr(m,"\na=recvonly\r\n");
    const char *ssrc=strstr(m,"\na=ssrc:");
    if (ssrc && ssrc<end) return false;
    return (inactive && inactive<end) || (receiving && receiving<end);
}

// 所有写入均保留字符串终止符。
// 未通过检查的 SDP 不会交给 SDK 或写入信令连接。
static int cubee_sdp_append(char **out,size_t *space,const char *data,size_t n)
{
    // 容量按剩余字节数计算，避免将多个未受信任的长度相加后再检查。
    // 失败不会移动写指针。
    if (n>=*space) return -EMSGSIZE;
    memcpy(*out,data,n);
    // 每一步成功都保证输出是有效的 C 字符串。
    // 返回前实际写入长度由输出指针差计算。
    *out+=n;
    **out=0;
    *space-=n;
    return 0;
}

// 只接受与本机协议绑定相符的单个数字 MID 字段。
// 转发原始编号，不把临时压缩后的索引当成对端标识。
static const char *cubee_remote_mid(const char *m,const char *end,size_t *length)
{
    const char *mid=strstr(m,"\na=mid:");
    // 属性必须落在当前段中。
    // 缺少 MID 时不能跨段采用下一条轨道的身份。
    if (!mid || mid>=end) return NULL;
    mid+=strlen("\na=mid:");
    // 只保留数字字节，无需将编号转换为本机整数。
    // 行尾之后的其他属性不得成为编号的一部分。
    *length=strspn(mid,"0123456789");
    if (!*length || *length>8 || strncmp(mid+*length,"\r\n",2)) return NULL;
    return mid;
}

// SDK 固定接收五个媒体段。频繁更换说话人或开关对讲会不断累积旧的媒体段。
// 只有超过 SDK 原有上限时才压缩。保持普通消息完全透明。
int cubee_remote_offer(const char *offer,char *compact,size_t capacity,bool *trimmed)
{
    // 先统计媒体段，不按外部输入数量分配表。
    // 对端描述已受信令总字节数限制，另限制最多六十四个位置的处理工作。
    const char *first=cubee_sdp_next(offer);
    unsigned count=0;
    for (const char *m=first;*m;m=cubee_sdp_next(m)) ++count;
    if (count>64) return -E2BIG;
    *trimmed=count>5;
    // 未超出核心容量时由 KVS 负责完整解析。
    // 无需重写会话头或重新分配临时副本。
    if (!*trimmed) return cubee_sdp_append(&compact,&capacity,offer,strlen(offer));
    // 仅订阅端能够执行此过程。只针对平台正常返回的单组 BUNDLE。
    // 未知形式会使本轮信令失败，不缩减仍在活动的媒体。
    const char *bundle=strstr(offer,"\na=group:BUNDLE ");
    if (!bundle || bundle>=first) return -EPROTO;
    // 组成员列表必须位于会话级属性。
    // 找不到完整的换行边界时不能直接拼接媒体属性。
    const char *rest=strstr(bundle,"\r\n");
    if (!rest || rest>=first) return -EPROTO;
    // 原始组标签保留到 BUNDLE 末尾。
    // 新成员之间只加入单个空格，换行重新使用原有字节。
    size_t prefix=(size_t)(bundle-offer)+strlen("\na=group:BUNDLE");
    int rc=cubee_sdp_append(&compact,&capacity,offer,prefix);
    unsigned i=0,kept=0;
    // 在会话头内只保留实际交给 SDK 的 MID。原始编号允许不连续。
    for (const char *m=first;!rc && *m;m=cubee_sdp_next(m)) {
        const char *end=cubee_sdp_next(m);
        if (cubee_sdp_unused(m,end,i++)) continue;
        // 即使去掉全部历史段仍然超出容量时显式失败。
        // 不能主动丢弃一个仍在播报的对讲源来满足解析器上限。
        if (++kept>5) return -E2BIG;
        size_t n;
        const char *mid=cubee_remote_mid(m,end,&n);
        // 保留段编号必须真实存在。
        // 不会把数组位置冒充对端分配的 MID。
        if (!mid) return -EPROTO;
        rc=cubee_sdp_append(&compact,&capacity," ",1);
        if (!rc) rc=cubee_sdp_append(&compact,&capacity,mid,n);
    }
    // 会话的其他属性和活动轨道保持原样，避免改变 ICE 和 DTLS 协商。
    // 组列表之外还可能含有会话级 ICE 选项。
    // 完整保留到第一条媒体行开始之前。
    if (!rc) rc=cubee_sdp_append(&compact,&capacity,rest,(size_t)(first-rest));
    i=0;
    for (const char *m=first;!rc && *m;m=cubee_sdp_next(m)) {
        const char *end=cubee_sdp_next(m);
        // 与构建分组时采用相同筛选条件。
        // 输出段的顺序是原始顺序的子序列。
        if (!cubee_sdp_unused(m,end,i++)) rc=cubee_sdp_append(&compact,&capacity,m,(size_t)(end-m));
    }
    return rc;
}

// 远端要求每条 m-line 按原位置应答，包括已退役的段。
// 用端口零拒绝旧位置，不再把它们写入本轮 BUNDLE 成员表。
static int cubee_reject_old(char **dest,size_t *space,const char *m,const char *end)
{
    size_t length;
    const char *mid=cubee_remote_mid(m,end,&length);
    // 拒绝段保留原有负载编号、编码映射与 MID。
    // 截断或过短的媒体声明不能继续改写。
    const char *line=strstr(m,"\r\n");
    if (!mid || !line || line>=end || line-m<10) return -EPROTO;
    // 已核对媒体行为 m=audio 9 或 m=video 9，保留原来的协议和负载类型。
    // 不拷贝历史来源、候选或凭据到当前 Answer。
    int rc=cubee_sdp_append(dest,space,m,8);
    if (!rc) rc=cubee_sdp_append(dest,space,"0",1);
    if (!rc) rc=cubee_sdp_append(dest,space,m+9,(size_t)(line-m-9));
    // 端口零不接收网络数据。
    // 占位连接地址仅用于满足对端对媒体段结构的要求。
    static const char attributes[]="\r\nc=IN IP4 0.0.0.0\r\na=mid:";
    static const char direction[]="\r\na=inactive\r\n";
    if (!rc) rc=cubee_sdp_append(dest,space,attributes,sizeof(attributes)-1);
    if (!rc) rc=cubee_sdp_append(dest,space,mid,length);
    if (!rc) rc=cubee_sdp_append(dest,space,direction,sizeof(direction)-1);
    // 项目固定的 Pion 会逐个解析端口为零的动态负载。只拷贝本段编码映射，
    // 不回送候选、密钥、流标识或历史轨道方向。沿用原应答的总容量限制。
    for (const char *attr=line+2;!rc && attr<end;) {
        const char *next=memchr(attr,'\n',(size_t)(end-attr));
        if (!next || next==attr || next[-1]!='\r') return -EPROTO;
        if (next-attr>9 && !memcmp(attr,"a=rtpmap:",9))
            rc=cubee_sdp_append(dest,space,attr,(size_t)(next+1-attr));
        attr=next+1;
    }
    return rc;
}

// 仅在出现历史段且供 SDK 处理的 Offer 已完成握手时使用。
// 失败前保留原始应答，调用者不会发送拼接不完整的结果。
int cubee_remote_answer(const char *offer,char *answer,size_t capacity)
{
    // 临时扩展区最多与 SDK 的原始 SDP 缓冲区等长。
    // 不会依据观看者开启对讲的次数逐步增加尺寸。
    char *copy=malloc(capacity);
    if (!copy) return -ENOMEM;
    char *out=copy;
    // 本地 Answer 的传输信息归 SDK 管理。
    // 插入历史段时不改写 SDK 颁发的指纹或候选。
    const char *active=cubee_sdp_next(answer);
    int rc=cubee_sdp_append(&out,&capacity,answer,(size_t)(active-answer));
    unsigned i=0;
    for (const char *m=cubee_sdp_next(offer);!rc && *m;m=cubee_sdp_next(m)) {
        const char *end=cubee_sdp_next(m);
        if (cubee_sdp_unused(m,end,i++)) {
            // 旧槽没有对应的 SDK 应答。
            // 插入占位段后继续等待下一个原始活动槽与应答配对。
            rc=cubee_reject_old(&out,&capacity,m,end);
            continue;
        }
        // 每个保留位置应当恰好对应一个 SDK 媒体段。
        // 段数及 MID 都必须符合原来 Offer 的约束。
        const char *next=cubee_sdp_next(active);
        size_t expected,n;
        const char *a=cubee_remote_mid(m,end,&expected);
        const char *b=cubee_remote_mid(active,next,&n);
        if (!a || !b || expected!=n || memcmp(a,b,n)) { rc=-EPROTO; break; }
        rc=cubee_sdp_append(&out,&capacity,active,(size_t)(next-active));
        active=next;
    }
    // 处理完所有原始位置后不允许存在多余应答段。
    // 只有成功时才将完整描述交还信令层。
    if (!rc && *active) rc=-EPROTO;
    if (!rc) memcpy(answer,copy,(size_t)(out-copy)+1);
    free(copy);
    return rc;
}

// KVS 会将新收发器插到队首，并始终在最后生成数据通道。
// JSEP 要求重协商沿用原媒体段的位置和 MID，否则 SFU 仍按原类型接收新 RTP。
// 初次协商使用 SDK 顺序，后续按本地固定轨道名查找旧槽，新槽只可追加。
int cubee_offer_order(struct cubee_layout *p,char *sdp)
{
    char *section=strstr(sdp,"\nm=");
    if (!section) return -EPROTO;
    // 首行之前是会话级属性，保留原样。
    // 仅媒体行参与重排，最多四个已知的本地收发位置。
    char *first=++section,*ordered[4]={0};
    size_t lengths[4]={0};
    unsigned mask=0;
    while (*section) {
        char *end=strstr(section,"\nm=");
        end=end ? end+1 : section+strlen(section);
        // 此时还没有将本地 v0/v1 映射到每次发布的 CID。
        // 只查找当前媒体段中的标识，避免字幕或用户内容参与排序。
        unsigned slot=3;
        if (strncmp(section,"m=application ",14)) {
            const char *identity=strstr(section,"\na=msid:cubee ");
            if (!identity || identity>=end) return -EPROTO;
            identity+=strlen("\na=msid:cubee ");
            if (!strncmp(identity,"v0",2)) slot=0;
            else if (!strncmp(identity,"v1",2)) slot=1;
            else if (!strncmp(identity,"a0",2)) slot=2;
            else return -EPROTO;
        }
        // 一个收发器在单轮 Offer 中只能出现一次。
        // 已经协商过的槽可以停用，不能移除或挪给其他媒体。
        unsigned bit=1u<<slot;
        if (mask&bit) return -EPROTO;
        mask|=bit;
        // 首次出现的收发器决定分配顺序。
        // 后续即使 SDK 的遍历顺序变化，返回的编号保持原值。
        if (!(p->mid_mask&bit)) {
            p->mid_mask|=bit;
            p->mids[slot]=p->mid_count++;
        }
        unsigned pos=p->mids[slot];
        char *mid=strstr(section,"\na=mid:");
        if (!mid || mid+8>=end || (mid[8]!='\r' && mid[8]!='\n')) return -EPROTO;
        // 四段以内的 MID 都是单个数字。BUNDLE 列表仍为连续递增的编号。
        mid[7]=(char)('0'+pos);
        ordered[pos]=section;
        lengths[pos]=(size_t)(end-section);
        section=end;
    }
    // 发起者始终需要可靠数据通道。
    // 某次重协商若遗漏已经存在的媒体位置必须中止，不能让远端沿用过期映射。
    if (mask!=p->mid_mask || !(mask&8u)) return -EPROTO;
    // 仅重排完整媒体段。原本的会话头、ICE 候选及证书均不变。
    size_t size=(size_t)(section-first);
    char *copy=malloc(size);
    if (!copy) return -ENOMEM;
    char *dest=copy;
    for (unsigned i=0;i<p->mid_count;++i) {
        memcpy(dest,ordered[i],lengths[i]);
        dest+=lengths[i];
    }
    memcpy(first,copy,size);
    free(copy);
    return 0;
}

// 停用轨不再声明流身份，但仍需标明其 SSRC。否则延迟抵达的旧 RTP 会
// 触发 Pion 的未声明源兼容逻辑，占用无 MID 的接收器，阻止原槽重新启用。
void cubee_disable_sources(char *sdp)
{
    // 读写指针均在原始可写缓冲区中。
    // 移除字符串后写指针不会超过读取位置，因此无需扩大容量。
    char *read=sdp,*write=sdp;
    bool inactive=false;
    while (*read) {
        char *end=strchr(read,'\n');
        end=end ? end+1 : read+strlen(read);
        // 停用只作用于当前媒体段。
        // 进入下一个媒体段时重新判定，不能抹掉仍在使用的音频源。
        if (!strncmp(read,"m=",2)) {
            const char *next=strstr(read,"\nm=");
            const char *flag=strstr(read,"\na=inactive");
            inactive=flag && (!next || flag<next);
        }
        // 只保留来源的 cname，不保留 msid、标签及重传分组。
        bool keep=true;
        if (inactive && !strncmp(read,"a=ssrc:",7)) {
            const char *attr=memchr(read,' ',(size_t)(end-read));
            keep=attr && end-attr>7 && !strncmp(attr," cname:",7);
        } else if (inactive && (!strncmp(read,"a=ssrc-group:",13) || !strncmp(read,"a=msid:",7))) {
            keep=false;
        }
        if (keep) {
            size_t n=(size_t)(end-read);
            memmove(write,read,n);
            write+=n;
        }
        read=end;
    }
    *write=0;
}
