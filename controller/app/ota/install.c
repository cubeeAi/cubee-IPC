// 只把经过签名授权的定长二进制流写入候选槽，不解包路径、脚本或任意文件。
#include "ota.h"
#include <curl/curl.h>
#include <fcntl.h>
#include <mbedtls/sha256.h>
#include <sys/stat.h>
#include <unistd.h>

// 下载没有整包内存副本，实际写入量同时受清单与 curl 限制。
struct cubee_sink {
    FILE *file;
    size_t left;
};

// 即使服务端使用分块传输也不能突破签名长度。
static size_t cubee_write(void *buf,size_t size,size_t count,void *arg)
{
    struct cubee_sink *sink=arg;
    if (!size || count>sink->left/size) return 0;
    size_t n=fwrite(buf,1,size*count,sink->file);
    sink->left-=n;
    return n;
}

// 停机信号只发出取消请求，网络对象和文件仍由工作线程释放。
static int cubee_cancel(void *arg,curl_off_t total,curl_off_t got,curl_off_t up,curl_off_t sent)
{
    (void)total; (void)got; (void)up; (void)sent;
    struct cubee_ota *a=arg;
    return atomic_load(&a->cancel) || time(NULL)>=a->state.expires;
}

// 使用本机安装的公共 CA，禁止重定向、代理及非 HTTPS 协议。
static bool cubee_get(struct cubee_ota *a, FILE *f)
{
    CURL *c=curl_easy_init();
    if (!c) return false;
    struct cubee_sink sink={f,a->state.bytes};
    long status=0;
    int64_t budget=a->state.expires-time(NULL);
    // 与封面上传共用裁剪版 curl，代理功能已在编译时移除。
    // 设置不存在的代理选项会中止请求，即使其值是空字符串。
    CURLcode error=CURLE_FAILED_INIT;
    bool ok=budget>0 && !curl_easy_setopt(c,CURLOPT_URL,a->url) &&
        !curl_easy_setopt(c,CURLOPT_FOLLOWLOCATION,0L) && !curl_easy_setopt(c,CURLOPT_NOSIGNAL,1L) &&
        !curl_easy_setopt(c,CURLOPT_PROTOCOLS_STR,"https") &&
        !curl_easy_setopt(c,CURLOPT_CAINFO,a->cfg->livekit.ca_cert_file) &&
        !curl_easy_setopt(c,CURLOPT_CONNECTTIMEOUT,12L) &&
        !curl_easy_setopt(c,CURLOPT_TIMEOUT,(long)(budget>180?180:budget)) &&
        !curl_easy_setopt(c,CURLOPT_MAXFILESIZE_LARGE,(curl_off_t)sink.left) &&
        !curl_easy_setopt(c,CURLOPT_WRITEFUNCTION,cubee_write) &&
        !curl_easy_setopt(c,CURLOPT_WRITEDATA,&sink) &&
        !curl_easy_setopt(c,CURLOPT_XFERINFOFUNCTION,cubee_cancel) &&
        !curl_easy_setopt(c,CURLOPT_XFERINFODATA,a) && !curl_easy_setopt(c,CURLOPT_NOPROGRESS,0L) &&
        !(error=curl_easy_perform(c)) && !curl_easy_getinfo(c,CURLINFO_RESPONSE_CODE,&status) &&
        status==200 && !sink.left && !fflush(f) && !fsync(fileno(f));
    // 诊断只记录数字结果，不输出临时授权、证书或服务器正文。
    if (!ok) fprintf(stderr,"OTA download failed curl=%d http=%ld left=%zu\n",
        (int)error,status,sink.left);
    curl_easy_cleanup(c);
    return ok;
}

// 两次读取都检查整包，防止校验阶段与安装阶段之间文件被更换。
// 仅在第二次读取时同步写入候选槽，不覆盖当前运行文件。
static bool cubee_copy(FILE *in,int dir,const char *name,uint32_t size,mbedtls_sha256_context *hash)
{
    int out=-1;
    if (dir>=0) {
        // 仅允许固定文件名，先移除旧目录项以免截断硬链接指向的文件。
        if (unlinkat(dir,name,0) && errno!=ENOENT) return false;
        out=openat(dir,name,O_WRONLY|O_CLOEXEC|O_CREAT|O_EXCL,0700);
        if (out<0) return false;
    }
    unsigned char block[16384];
    bool ok=true;
    while (size && ok) {
        size_t n=size>sizeof(block)?sizeof(block):size;
        ok=fread(block,1,n,in)==n && !mbedtls_sha256_update(hash,block,n) &&
            (out<0 || write(out,block,n)==(ssize_t)n);
        // ARM 小端 ELF32，拒绝误装主机程序或设备身份文件。
        if (name && (n<20 || memcmp(block,"\177ELF\1\1",6) || block[18]!=40 || block[19])) ok=false;
        name=NULL;
        size-=(uint32_t)n;
    }
    if (out>=0) {
        if (fsync(out)) ok=false;
        if (close(out)) ok=false;
    }
    return ok;
}

// 头部固定 48 字节，两个长度用小端 uint32 编码。版本字段必须与签名值逐字节一致。
static bool cubee_unpack(FILE *f,int dir,const struct cubee_ota_record *s)
{
    struct { char magic[8],version[32]; uint32_t main,media; } header;
    _Static_assert(sizeof(header)==48,"package header");
    if (fread(&header,1,sizeof(header),f)!=sizeof(header) || memcmp(header.magic,"CBIPC01\0",8) ||
        memcmp(header.version,s->target,32) || header.main<20 || header.media<20 ||
        (uint64_t)header.main+header.media+sizeof(header)!=s->bytes) return false;
    unsigned char digest[32];
    mbedtls_sha256_context hash;
    mbedtls_sha256_init(&hash);
    bool ok=!mbedtls_sha256_starts(&hash,0) &&
        !mbedtls_sha256_update(&hash,(unsigned char *)&header,sizeof(header)) &&
        cubee_copy(f,dir,"cubee-ipc",header.main,&hash) && cubee_copy(f,dir,"cubee-media",header.media,&hash) &&
        fgetc(f)==EOF && !ferror(f) && !mbedtls_sha256_finish(&hash,digest);
    mbedtls_sha256_free(&hash);
    if (!ok) return false;
    char hex[65];
    cubee_ota_hex(digest,hex);
    if (strcmp(hex,s->hash)) return false;
    if (dir<0) return true;
    // 安装清单使用整包 SHA，不能以主控或媒体单文件摘要替代。
    if (unlinkat(dir,"inventory",0) && errno!=ENOENT) return false;
    int fd=openat(dir,"inventory",O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0600);
    if (fd<0) return false;
    ok=dprintf(fd,"{\"hardware\":{\"model\":\"" CUBEE_MODEL "\",\"chipModel\":\"Hi3516CV610\"},"
        "\"modules\":[{\"moduleCode\":\"MAIN\",\"artifactType\":\"FIRMWARE\","
        "\"version\":\"%s\",\"sha256\":\"%s\"}]}\n",s->target,hex)>0 && !fsync(fd);
    return !close(fd) && ok && !fsync(dir);
}

// 每阶段只派发一个短寿命线程。阶段之间等待 QoS1 确认，主线程负责切换状态。
// 暂存文件不跨重启续传，终态与失败路径都会删除。
void *cubee_ota_worker(void *arg)
{
    struct cubee_ota *a=arg;
    unsigned stage=a->state.stage;
    char path[4200];
    snprintf(path,sizeof(path),"%s/.ota-package",a->root);
    bool download=stage==CUBEE_DOWNLOAD;
    int fd=open(path,O_CLOEXEC|O_NOFOLLOW|(download ? O_CREAT|O_TRUNC|O_WRONLY : O_RDONLY),0600);
    FILE *f=fd<0?NULL:fdopen(fd,download?"wb":"rb");
    bool ok=false;
    if (!f && fd>=0) close(fd);
    if (f && download) ok=cubee_get(a,f);
    else if (f && stage==CUBEE_OTA_VERIFY) ok=cubee_unpack(f,-1,&a->state);
    else if (f && stage==CUBEE_INSTALL) {
        char slot[4200];
        snprintf(slot,sizeof(slot),"%s/.ota%u",a->root,cubee_candidate(a->state.active));
        if (!mkdir(slot,0700) || errno==EEXIST) {
            int dir=open(slot,O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC|O_RDONLY);
            if (dir>=0) {
                ok=cubee_unpack(f,dir,&a->state);
                if (close(dir)) ok=false;
            }
        }
    }
    if (f && fclose(f)) ok=false;
    if ((!ok || stage==CUBEE_INSTALL) && unlink(path) && errno!=ENOENT) ok=false;
    // 原子发布后不再访问主线程拥有的计划。
    atomic_store(&a->result,ok?1:-1);
    return NULL;
}
