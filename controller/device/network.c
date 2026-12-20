// Linux 网卡快照与增量通知。仅保留当前控制连接对应的有线口。
#define _GNU_SOURCE
#include "cubee_network.h"
#include "json_fields.h"
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <limits.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <net/route.h>
#include <netpacket/packet.h>
#include <stdio.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

// 通知只是重新采样的提示，不携带已经过期的地址。
// 本对象在 MQTT 所在线程中串行使用，无长期轮询线程。
struct cubee_network {
    // 接口名是本次监控的目标，源地址来自当前 MQTT 连接的本地套接字。
    char name[IF_NAMESIZE], source[INET6_ADDRSTRLEN];
    // 路径借自进程环境，运行时不会改写环境变量。
    const char *resolver;
    // 两个描述符独立失效，负数表示缺少对应的事件来源。
    int route, changes;
};

// 只读取有界的文本节点。空文件与无法读取有不同的业务含义。
// procfs 和 sysfs 的 stat 长度不代表真实文本长度。
static char *cubee_file(const char *path, size_t max)
{
    // 只读系统公开的文本状态，失败时上层省略对应属性。
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    // 多读一个字节区分恰好达到上限和被截断。
    char *s = malloc(max+1);
    size_t n = s ? fread(s,1,max+1,f) : 0;
    // 嵌入的零字节会掩盖尾部内容，按非法文本处理。
    bool ok = s && !ferror(f) && n <= max && !memchr(s,0,n);
    // 读取、关闭或格式任一失败都不交付半成品。
    if (fclose(f) || !ok) {
        free(s);
        return NULL;
    }
    // 预留的一个字节足以容纳终止符。
    s[n] = 0;
    // 调用者取得完整文件并负责释放。
    return s;
}

// 地址只接受系统提供的二进制 IP，禁止进行名称解析。
// 地址族由内核接口记录给出。
// 输出缓冲必须能容纳最长的 IPv6 文本地址。
static bool cubee_ip(struct sockaddr *s, char *out)
{
    // 接口列表可能包含还没有协议地址的条目。
    if (!s) return false;
    if (s->sa_family == AF_INET)
        return inet_ntop(AF_INET,&((struct sockaddr_in *)s)->sin_addr,out,INET_ADDRSTRLEN) != NULL;
    // 匹配出口时允许 IPv6，即使平台 IPv4 字段缺失。
    if (s->sa_family == AF_INET6)
        return inet_ntop(AF_INET6,&((struct sockaddr_in6 *)s)->sin6_addr,out,INET6_ADDRSTRLEN) != NULL;
    // 链路层地址由单独的分支解析。
    return false;
}

// 同一源地址绑定多个接口时，仅板级指定的匹配口具有优先权。
// 没有匹配时允许观察显式指定的接口，以覆盖 DHCP 地址被撤销的窗口。
static bool cubee_select(struct cubee_network *n, const char *configured)
{
    struct ifaddrs *list;
    // 同一个源地址出现在不同接口上时无法单靠地址选择。
    bool ambiguous = false;
    // 只在有真实的连接源地址时遍历本机接口。
    if (n->source[0] && !getifaddrs(&list)) {
        for (struct ifaddrs *p = list; p; p = p->ifa_next) {
            char addr[INET6_ADDRSTRLEN];
            // 先统一地址文本表示，排除其它路由的网卡。
            if (!cubee_ip(p->ifa_addr,addr) || strcmp(addr,n->source)) continue;
            // 记下歧义，继续寻找板级配置指定的接口。
            if (*n->name && strcmp(n->name,p->ifa_name)) ambiguous = true;
            // 后续既要保存名称也要构造 sysfs 路径，禁止截断。
            if (strlen(p->ifa_name) >= IF_NAMESIZE) continue;
            strcpy(n->name,p->ifa_name);
            // 显式指定的名称可在多个匹配中消除歧义。
            if (!strcmp(n->name,configured)) {
                ambiguous = false;
                break;
            }
        }
        // 只保存名称副本，不保留接口列表中的指针。
        freeifaddrs(list);
    }
    // 没有找到唯一结果时不猜测默认出口。
    if (ambiguous) return false;
    // 找不到源地址时才使用板级提供的候选接口名。
    if (!*n->name && strlen(configured) < IF_NAMESIZE) strcpy(n->name,configured);
    // 名称必须是独立路径分量，禁止向上访问目录。
    if (!*n->name || strchr(n->name,'/') || !strcmp(n->name,".") || !strcmp(n->name,".."))
        return false;
    // 排除无线接口及未被板级配置认可的虚拟设备。
    char path[96];
    struct stat st;
    // 动态推断的接口应能追溯到真实设备节点。
    snprintf(path,sizeof(path),"/sys/class/net/%s/device",n->name);
    if (strcmp(n->name,configured) && stat(path,&st)) return false;
    // 两种内核无线标记均可判断设备不属于有线网络。
    const char *wifi[] = {"wireless","phy80211"};
    for (int i = 0; i < 2; ++i) {
        snprintf(path,sizeof(path),"/sys/class/net/%s/%s",n->name,wifi[i]);
        // 无权限确认无线标记是否存在时也不报告为以太网。
        if (!lstat(path,&st) || errno != ENOENT) return false;
    }
    // 最后核实内核的硬件类型值，避免误报回环设备。
    snprintf(path,sizeof(path),"/sys/class/net/%s/type",n->name);
    char *type = cubee_file(path,32);
    // sysfs 属性通常含有一个换行字节。
    bool ethernet = type && (!strcmp(type,"1\n") || !strcmp(type,"1"));
    free(type);
    return ethernet;
}

// 同时监听目录替换和解析后的实际目标。DHCP 脚本通常采用原子改名。
// 监听失败时保留周期快照，不能因此断开平台连接。
static void cubee_watch(struct cubee_network *n)
{
    // 缺少 inotify 时周期采样仍然读取最新文件。
    if (n->changes < 0) return;
    char target[PATH_MAX];
    // 第一项捕获软链接本身替换，第二项捕获实际文件更新。
    const char *paths[] = {n->resolver,realpath(n->resolver,target)};
    for (int i = 0; i < 2; ++i) {
        // 解析失败不能阻止监控仍然存在的父路径。
        if (!paths[i] || strlen(paths[i]) >= PATH_MAX) continue;
        char dir[PATH_MAX];
        // 只在局部副本上截取目录，原路径仍供采样使用。
        strcpy(dir,paths[i]);
        char *slash = strrchr(dir,'/');
        // 根目录的首个斜杠需要保留，防止变为空路径。
        if (slash) slash[slash==dir] = 0;
        // 目录被多次注册时，内核会为同一个对象更新已有监听。
        int wd = inotify_add_watch(n->changes,slash ? dir : ".",
            IN_CLOSE_WRITE | IN_MOVED_TO | IN_MOVED_FROM | IN_DELETE | IN_CREATE | IN_ATTRIB);
        // 目标暂时缺失可能是 DHCP 正在更新链接，继续尝试另一项。
        if (wd < 0 && errno != ENOENT) break;
    }
}

// 路由通知只订阅链路、地址和 IPv4 路由事件。
// NETLINK_ROUTE 只接收组播，绝不写路由或触发 DHCP。
struct cubee_network *cubee_network_open(const char *source)
{
    // 每次重连重新选定出口，旧连接的路由不再作为依据。
    struct cubee_network *n = calloc(1,sizeof(*n));
    if (!n) return NULL;
    // 接口名由板端启动环境提供，不能由平台下行指定。
    const char *configured = getenv("CUBEE_IFACE");
    // 过长源地址不能截断后再做匹配。
    if (source && strlen(source)<sizeof(n->source)) strcpy(n->source,source);
    // 没有可信网卡时省略整组属性，连接本身继续服务。
    if (!cubee_select(n,configured ? configured : "")) {
        free(n);
        return NULL;
    }
    // 板级可选择对应 DHCP 客户端维护的解析器文件。
    n->resolver = getenv("CUBEE_RESOLV");
    if (!n->resolver || !*n->resolver) n->resolver = "/etc/resolv.conf";
    // 不设置阻塞式读取，网络静默时不能拖延控制任务。
    n->route = socket(AF_NETLINK,SOCK_RAW|SOCK_NONBLOCK|SOCK_CLOEXEC,NETLINK_ROUTE);
    // 只订阅影响当前网络属性的路由组。
    struct sockaddr_nl addr = {.nl_family=AF_NETLINK,
        .nl_groups=RTMGRP_LINK|RTMGRP_IPV4_IFADDR|RTMGRP_IPV6_IFADDR|RTMGRP_IPV4_ROUTE};
    // 监听失败单独关闭描述符，不释放仍可用的接口选择结果。
    if (n->route >= 0 && bind(n->route,(struct sockaddr *)&addr,sizeof(addr))) {
        close(n->route);
        n->route = -1;
    }
    // 目录变化和链路事件相互独立，任一可用均可唤起快照。
    n->changes = inotify_init1(IN_NONBLOCK|IN_CLOEXEC);
    cubee_watch(n);
    return n;
}

// 每轮最多合并两批通知，避免网络抖动导致 MQTT 读写饥饿。
// 接收缓冲溢出也意味着旧快照失效。
bool cubee_network_changed(struct cubee_network *n)
{
    // 无监控对象时平台仍然可以上报其它设备属性。
    if (!n) return false;
    // 仅需要知道状态是否失效，无需在此解析可变长度载荷。
    char buf[4096];
    // 队列溢出后重新采样，从当前内核状态重建结果。
    bool changed = n->route >= 0 && (read(n->route,buf,sizeof(buf)) > 0 || errno == ENOBUFS);
    // 目录变化可能意味着符号链接指向了新的位置。
    if (n->changes >= 0 && read(n->changes,buf,sizeof(buf)) > 0) {
        // 每次变化后重新核对监听目标，再由上层比较快照。
        cubee_watch(n);
        changed = true;
    }
    // 多个来源同时变化也只触发一次属性比较。
    return changed;
}

// 接口关闭和重建后原先的硬件地址或租约可能失效，重新按名称匹配。
// 优先选中与当前 MQTT 连接一致的 IPv4，其次选第一个可用地址。
static void cubee_link(struct cubee_network *n, yyjson_mut_doc *d, yyjson_mut_val *obj)
{
    struct ifaddrs *list;
    // 读取失败时保留已经采集的链路信息。
    if (getifaddrs(&list)) return;
    struct ifaddrs *chosen = NULL;
    for (struct ifaddrs *p = list; p; p = p->ifa_next) {
        // 按选中设备过滤，防止混用不同网卡的地址和掩码。
        if (!p->ifa_addr || strcmp(p->ifa_name,n->name)) continue;
        // 硬件地址与 IP 地址来自不同类型的接口记录。
        if (p->ifa_addr->sa_family == AF_PACKET) {
            struct sockaddr_ll *ll = (struct sockaddr_ll *)p->ifa_addr;
            // 仅接受标准六字节以太网地址。
            if (ll->sll_halen != 6) continue;
            unsigned char *a = ll->sll_addr;
            char mac[18];
            // 固定使用大写十六进制与冒号，保持平台字段格式。
            snprintf(mac,sizeof(mac),"%02X:%02X:%02X:%02X:%02X:%02X",a[0],a[1],a[2],a[3],a[4],a[5]);
            // 文档复制局部字符串，接口数组释放后仍可序列化。
            yyjson_mut_obj_add_strcpy(d,obj,"mac",mac);
        } else if (p->ifa_addr->sa_family == AF_INET) {
            // 主机序仅用于分类，实际文本转换仍使用原始网络序。
            uint32_t ip = ntohl(((struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr);
            char addr[INET6_ADDRSTRLEN];
            // 不将未配置、组播或回环地址当成当前局域网地址。
            if (!ip || IN_MULTICAST(ip) || (ip>>24)==127) continue;
            // 多个有效 IPv4 地址时优先使用本次连接的出口。
            if (!chosen || (cubee_ip(p->ifa_addr,addr) && !strcmp(addr,n->source))) chosen = p;
        }
    }
    // 地址和掩码必须来自同一条记录。
    if (chosen) {
        char addr[INET6_ADDRSTRLEN];
        if (cubee_ip(chosen->ifa_addr,addr)) yyjson_mut_obj_add_strcpy(d,obj,"ipAddress",addr);
        // 缺少掩码时不填默认子网长度。
        if (cubee_ip(chosen->ifa_netmask,addr)) yyjson_mut_obj_add_strcpy(d,obj,"subnetMask",addr);
    }
    freeifaddrs(list);
}

// 只检查本口可用的默认路由。metric 为零同样有效。
// 下一跳为直连时省略网关，不用另一条低优先级路由补齐。
static void cubee_gateway(char *data, const char *name, yyjson_mut_doc *d, yyjson_mut_val *obj)
{
    unsigned best = 0, gateway = 0;
    // 初始状态无法推断网关，按完整路由表再选。
    bool found = false;
    char *save = NULL;
    // 逐行处理内核输出，跳过表头和不完整的记录。
    for (char *row = strtok_r(data,"\n",&save); row; row = strtok_r(NULL,"\n",&save)) {
        char iface[16], dest[9], mask[9];
        unsigned raw, flags, metric;
        // 只比较本接口上生效的默认路由。
        // 禁用或拒绝路由不能作为设备可达性证据。
        if (sscanf(row,"%15s %8s %8x %8x %*s %*s %10u %8s",iface,dest,&raw,&flags,&metric,mask)!=6 ||
            strcmp(iface,name) || strcmp(dest,"00000000") || strcmp(mask,"00000000") ||
            !(flags & RTF_UP) || (flags & RTF_REJECT) || (found && metric >= best)) continue;
        // 更小的 metric 优先，避免由文件出现顺序决定网关。
        found = true;
        best = metric;
        // 直连路由无需下一跳，不得复用之前的网关地址。
        gateway = (flags & RTF_GATEWAY) ? raw : 0;
    }
    char ip[INET_ADDRSTRLEN];
    // 网关为零时不向平台伪造地址。
    if (gateway && inet_ntop(AF_INET,&gateway,ip,sizeof(ip))) yyjson_mut_obj_add_strcpy(d,obj,"gateway",ip);
}

// 空的 resolver 文件表示确实没有配置 DNS。
// 如果只读到了损坏的指令，省略该字段，不能上报已清空。
static void cubee_dns(char *data, yyjson_mut_doc *d, yyjson_mut_val *obj)
{
    // 按配置文件顺序保留解析器地址，不能自行增加公共 DNS。
    yyjson_mut_val *list = yyjson_mut_arr(d);
    bool invalid = false;
    char *save = NULL;
    // 每行独立处理，注释和搜索域不参与地址解析。
    for (char *row = strtok_r(data,"\n",&save); row; row = strtok_r(NULL,"\n",&save)) {
        row[strcspn(row,"#;")] = 0;
        char key[32], value[128], extra;
        // 用额外字符检测值之后的非法参数，拒绝被截断的地址。
        int num = sscanf(row,"%31s %127s %c",key,value,&extra);
        if (num < 1 || strcmp(key,"nameserver")) continue;
        if (num != 2) { invalid = true; continue; }
        // IPv6 地址可能附带链路作用域，平台只接收地址本身。
        char *scope = strchr(value,'%');
        int family = strchr(value,':') ? AF_INET6 : AF_INET;
        if (scope && scope[1] && family == AF_INET6) *scope = 0;
        uint8_t addr[16];
        char normalized[INET6_ADDRSTRLEN];
        // 先转换为二进制确认地址合法，再输出规范文本。
        if (inet_pton(family,value,addr)!=1 || !inet_ntop(family,addr,normalized,sizeof(normalized))) {
            invalid = true;
            continue;
        }
        // 文档持有地址副本，归还文件缓冲不会影响结果。
        yyjson_mut_arr_add_strcpy(d,list,normalized);
        // 平台最多接受三个服务器，剩余行无需继续扫描。
        if (yyjson_mut_arr_size(list) == 3) break;
    }
    // 全部条目损坏时省略此字段，确实没有配置时才报告空列表。
    if (!invalid || yyjson_mut_arr_size(list)) yyjson_mut_obj_add_val(d,obj,"dnsServers",list);
}

// 采样时只打开只读节点，不通过网络探测网关或 DNS。
// 网卡载波状态独立于是否已分配 IP 地址。
char *cubee_network_snapshot(struct cubee_network *n)
{
    // 不用缺少测量证据的对象构造占位状态。
    if (!n) return NULL;
    yyjson_mut_doc *d = yyjson_mut_doc_new(NULL);
    if (!d) return NULL;
    yyjson_mut_val *obj = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d,obj);
    // 入口已核对接口类型，采样只读取该接口当前状态。
    yyjson_mut_obj_add_str(d,obj,"connectionType","ethernet");
    char path[96];
    snprintf(path,sizeof(path),"/sys/class/net/%s/carrier",n->name);
    char *carrier = cubee_file(path,32);
    // 只接受完整的零或一，不把读取失败解释为断网。
    if (carrier && (*carrier=='0' || *carrier=='1') && (!carrier[1] || !strcmp(carrier+1,"\n")))
        yyjson_mut_obj_add_bool(d,obj,"linkUp",*carrier=='1');
    free(carrier);
    // MAC 和 IP 地址独立于物理载波状态，断网时仍可能有效。
    cubee_link(n,d,obj);
    // 两份系统文件使用各自的长度上限，避免控制线程无界分配。
    char *routes = cubee_file("/proc/net/route",65536), *dns = cubee_file(n->resolver,16384);
    if (routes) cubee_gateway(routes,n->name,d,obj);
    if (dns) cubee_dns(dns,d,obj);
    // 解析结果已复制到文档，原始文本不随快照保留。
    free(routes);
    free(dns);
    // 调用者只接收最终序列化结果，负责释放这一份字符串。
    char *result = yyjson_mut_write(d,0,NULL);
    yyjson_mut_doc_free(d);
    return result;
}

// 会话结束时撤销所有监听，下一次连接重新按实际出口建档。
void cubee_network_close(struct cubee_network **net)
{
    // 清理可以用于部分初始化的状态。
    if (!net || !*net) return;
    // 先停止接收通知，再释放目标名称和解析器路径引用。
    if ((*net)->route >= 0) close((*net)->route);
    if ((*net)->changes >= 0) close((*net)->changes);
    free(*net);
    *net = NULL;
}
