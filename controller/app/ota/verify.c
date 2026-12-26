// 签名覆盖平台原始清单。设备只执行清单与命令共同允许的 MAIN 应用更新。
#include "ota.h"
#include "trust.h"
#include <mbedtls/base64.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha256.h>
#include <sys/statvfs.h>

#define GET(o,k) yyjson_obj_get(o,k)
#define IS(o,k,v) yyjson_equals_str(GET(o,k),v)

// 二进制摘要统一用小写十六进制上报，输出含结束符。
void cubee_ota_hex(const unsigned char *digest, char *hex)
{
    for (unsigned i=0;i<32;i++) snprintf(hex+2*i,3,"%02x",digest[i]);
}

// MAIN 沿用安装清单的三段正式版本，不对带后缀版本猜测排序。
// 每段最多九位，比较时不会越过有符号整数范围。
static bool cubee_version_parts(const char *s, unsigned out[3])
{
    if (!s) return false;
    for (int i=0;i<3;i++) {
        size_t n=strspn(s,"0123456789");
        if (!n || n>9 || (n>1 && *s=='0')) return false;
        out[i]=(unsigned)strtoul(s,NULL,10);
        s+=n;
        if (i<2 && *s++!='.') return false;
    }
    return !*s;
}

// 已通过格式检查的版本逐段比较，不能按字符串比较补丁号。
static int cubee_compare(const unsigned a[3], const unsigned b[3])
{
    for (unsigned i=0;i<3;i++) if (a[i]!=b[i]) return a[i]>b[i]?1:-1;
    return 0;
}

// 平台以逗号或空格表达多个约束的交集，未识别表达式一律不执行。
static bool cubee_range(const char *range, const unsigned current[3])
{
    if (!range || !*range) return false;
    while (*range) {
        char op=0, part[32];
        bool equal=false;
        if (*range=='<' || *range=='>') op=*range++;
        if (*range=='=') { equal=true; range++; }
        // 精确匹配允许裸版本。比较运算不能省略右端。
        size_t n=strcspn(range," ,");
        if (!n || n>=sizeof(part)) return false;
        memcpy(part,range,n);
        part[n]=0;
        unsigned v[3];
        if (!cubee_version_parts(part,v)) return false;
        int cmp=cubee_compare(current,v);
        if (cmp ? op!=(cmp>0?'>':'<') : op && !equal) return false;
        range+=n;
        if (!*range) break;
        range+=strspn(range," ");
        if (*range==',') range++;
        range+=strspn(range," ");
        if (!*range) return false;
    }
    return true;
}

// 使用发版时注入的 SPKI 公钥，网络消息不能选择证书或提供新的信任根。
// 先验签，再解析原始字节，避免 JSON 重排改变签名输入。
static yyjson_doc *cubee_signed(yyjson_val *m)
{
    const char *body=cubee_text(m,"signingPayload",8192), *sig=cubee_text(m,"signature",128);
    unsigned char raw[6144], der[80], digest[32];
    size_t n, len;
    if (!body || !sig || !IS(m,"signAlg","SHA256withECDSA") ||
        !IS(m,"signingKeyId",CUBEE_KEY_ID) ||
        mbedtls_base64_decode(raw,sizeof(raw),&n,(const unsigned char *)body,strlen(body)) ||
        mbedtls_base64_decode(der,sizeof(der),&len,(const unsigned char *)sig,strlen(sig)) ||
        mbedtls_sha256(raw,n,digest,0)) return NULL;
    // 库负责 DER、曲线和签名有效性检查，所有路径释放密钥对象。
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    int rc=mbedtls_pk_parse_public_key(&pk,(const unsigned char *)CUBEE_PUBLIC,sizeof(CUBEE_PUBLIC));
    if (!rc) rc=mbedtls_pk_verify(&pk,MBEDTLS_MD_SHA256,digest,32,der,len);
    mbedtls_pk_free(&pk);
    return rc ? NULL : yyjson_read((const char *)raw,n,0);
}

// 硬件和安装权限只来自签名清单，拒绝多模块依赖和工厂资产。
static const char *cubee_manifest(yyjson_val *v, yyjson_val *m, const unsigned current[3])
{
    if (!CUBEE_KEYS(v,"schemaVersion","packageId","productKey","artifactType","moduleCode",
        "hardwareModel","version","fileSize","sha256","installHandler","compatibleFrom","dependencies",
        "allowedOperations","productionAllowed","factoryOnly","credentialSensitive","signingKeyId") ||
        yyjson_get_uint(GET(v,"schemaVersion"))!=1) return "BAD_PAYLOAD";
    if (!IS(v,"hardwareModel",CUBEE_MODEL) || !IS(v,"productKey",CUBEE_PRODUCT))
        return "HARDWARE_MISMATCH";
    // 命令内可替换的地址不会进入落盘计划。所有影响执行的资产字段必须一致。
    if (!IS(v,"moduleCode","MAIN") || !IS(v,"artifactType","FIRMWARE") ||
        !IS(v,"installHandler","firmware") || !IS(v,"signingKeyId",CUBEE_KEY_ID) ||
        !yyjson_equals(GET(v,"packageId"),GET(m,"packageId")) ||
        !yyjson_equals(GET(v,"version"),GET(m,"targetVersion")) ||
        !yyjson_equals(GET(v,"fileSize"),GET(m,"fileSize")) ||
        !yyjson_equals(GET(v,"sha256"),GET(m,"sha256"))) return "BAD_PAYLOAD";
    // 不接受缺少安全标志的旧清单，也不隐式解析依赖。
    if (!yyjson_is_true(GET(v,"productionAllowed")) || !yyjson_is_false(GET(v,"factoryOnly")) ||
        !yyjson_is_false(GET(v,"credentialSensitive")) || !yyjson_is_arr(GET(v,"dependencies")) ||
        yyjson_arr_size(GET(v,"dependencies")) || !cubee_range(cubee_text(v,"compatibleFrom",256),current))
        return "SAFETY_LIMIT";
    size_t i,n;
    yyjson_val *op;
    yyjson_arr_foreach(GET(v,"allowedOperations"),i,n,op)
        if (yyjson_equals(op,GET(m,"operationType"))) return NULL;
    return "SAFETY_LIMIT";
}

// 只允许本机配置的 COS 桶，不跟随重定向，不接受带用户信息的 URL。
static bool cubee_download_host(const struct cubee_config *cfg, const char *url)
{
    if (!url || strncmp(url,"https://",8) || strpbrk(url,"#\\\r\n\t ")) return false;
    const char *host=url+8;
    for (unsigned i=0;i<cfg->host_count;i++) {
        size_t n=strlen(cfg->allowed_hosts[i]);
        if (!strncmp(host,cfg->allowed_hosts[i],n) && (host[n]=='/' || !strncmp(host+n,":443/",5)))
            return true;
    }
    return false;
}

// Java Long 的字符串形式严格检查，且不能把外部标识拼接为任意路径或 JSON。
static const char *cubee_decimal(yyjson_val *o, const char *k)
{
    const char *p=cubee_text(o,k,19);
    if (!p || !*p || *p=='0' || p[strspn(p,"0123456789")] ||
        strtoull(p,NULL,10)>INT64_MAX) return NULL;
    return p;
}

// 先核对来源、方向与策略，再一次性填充新记录，拒绝时不改变运行中的任务。
const char *cubee_ota_validate(struct cubee_ota *a, yyjson_val *root, struct cubee_ota_record *s)
{
    yyjson_val *p=GET(root,"payload"), *policy=GET(p,"policy"), *list=GET(p,"modules");
    yyjson_val *m=yyjson_arr_get_first(list);
    const char *req=cubee_text(p,"reqId",100), *task=cubee_decimal(p,"taskId");
    const char *device=cubee_decimal(p,"deviceTaskId"), *pkg=cubee_decimal(m,"packageId");
    uint64_t attempt=yyjson_get_uint(GET(p,"attempt")), seconds=yyjson_get_uint(GET(policy,"timeoutSeconds"));
    // 设备只支持一个可重载的 MAIN。要求允许恢复，拒绝禁止自救的策略。
    if (!CUBEE_KEYS(p,"schemaVersion","reqId","productKey","taskId","deviceTaskId","attempt","modules","policy") ||
        yyjson_get_uint(GET(p,"schemaVersion"))!=1 || GET(root,"mediaConnection") ||
        !req || !*req || req[strspn(req,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.:")] ||
        !IS(root,"reqId",req) || !attempt || attempt>INT32_MAX || !task || !device ||
        !IS(p,"productKey",CUBEE_PRODUCT)) return "BAD_PAYLOAD";
    if (yyjson_arr_size(list)!=1 || !IS(m,"moduleCode","MAIN") || !IS(m,"artifactType","FIRMWARE"))
        return "UNSUPPORTED";
    if (!CUBEE_KEYS(m,"moduleCode","packageId","artifactType","fromVersion","fromSha256","targetVersion",
        "operationType","sequenceNo","downloadUrl","fileSize","sha256","signAlg","signingKeyId",
        "signingPayload","signature") || !pkg || !yyjson_is_uint(GET(m,"sequenceNo")) ||
        yyjson_get_uint(GET(m,"sequenceNo"))>INT32_MAX) return "BAD_PAYLOAD";
    if (!CUBEE_KEYS(policy,"triggerMode","deadline","allowRollback","rebootAfterInstall","timeoutSeconds") ||
        !(IS(policy,"triggerMode","MANUAL") || IS(policy,"triggerMode","SILENT") ||
          IS(policy,"triggerMode","FORCED") || IS(policy,"triggerMode","SCHEDULED") ||
          IS(policy,"triggerMode","GRAY")) || !yyjson_is_true(GET(policy,"allowRollback")) ||
        !yyjson_is_true(GET(policy,"rebootAfterInstall")) || seconds<60 || seconds>86400)
        return "SAFETY_LIMIT";
    // 只接受可在当前预算内执行的指令，不把过期命令作为新的尝试。
    int64_t now=time(NULL);
    const char *deadline=cubee_optional(policy,"deadline",40);
    if (!deadline) return "BAD_PAYLOAD";
    s->expires=now+(int64_t)seconds;
    if (*deadline) {
        struct tm utc={0};
        char *end=strptime(deadline,"%Y-%m-%dT%H:%M:%S",&utc);
        if (!end) return "BAD_PAYLOAD";
        if (*end=='.') { end++; end+=strspn(end,"0123456789"); }
        if (strcmp(end,"Z")) return "BAD_PAYLOAD";
        int64_t until=timegm(&utc);
        if (until<s->expires) s->expires=until;
        if (s->expires-now<30) return "SAFETY_LIMIT";
    }
    // 单个 ARM 应用包有固定大小上限，另预留暂存文件和状态提交空间。
    const char *size=cubee_decimal(m,"fileSize"), *hash=cubee_text(m,"sha256",64);
    const char *url=cubee_text(m,"downloadUrl",4096), *source=cubee_optional(m,"fromSha256",64);
    if (!size || !hash || strspn(hash,"abcdef0123456789")!=64 || !source ||
        !cubee_download_host(a->cfg,url)) return "BAD_PAYLOAD";
    uint64_t bytes=strtoull(size,NULL,10);
    struct statvfs fs;
    if (bytes<48 || bytes>CUBEE_MAX_PACKAGE || statvfs(a->root,&fs) ||
        (uint64_t)fs.f_bavail*fs.f_frsize < bytes*2+524288) return "SAFETY_LIMIT";
    // 回退与重刷仍须签名清单显式授权，不能使用回滚状态替代降级。
    unsigned from[3],to[3];
    const char *target=cubee_text(m,"targetVersion",31);
    if (!IS(m,"fromVersion",a->version) || (*source && strcmp(source,a->installed)) ||
        !cubee_version_parts(a->version,from) || !cubee_version_parts(target,to)) return "VERSION_DIRECTION_MISMATCH";
    int direction=cubee_compare(to,from);
    const char *op=direction>0?"UPGRADE":direction<0?"DOWNGRADE":"REINSTALL";
    if (!IS(m,"operationType",op)) return "VERSION_DIRECTION_MISMATCH";
    yyjson_doc *doc=cubee_signed(m);
    if (!doc) return "SAFETY_LIMIT";
    const char *reason=cubee_manifest(yyjson_doc_get_root(doc),m,from);
    yyjson_doc_free(doc);
    if (reason) return reason;
    // 到这里所有字符串均已通过对应的长度及字符集检查。
    s->attempt=(uint32_t)attempt;
    s->bytes=(uint32_t)bytes;
    s->active=a->state.active;
    s->accepted=now;
    strcpy(s->req,req);
    strcpy(s->task,task);
    strcpy(s->device_task,device);
    strcpy(s->package,pkg);
    strcpy(s->source,a->version);
    strcpy(s->target,target);
    strcpy(s->operation,op);
    strcpy(s->hash,hash);
    strcpy(a->url,url);
    return NULL;
}
