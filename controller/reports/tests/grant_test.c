// 授权回归只解析本地构造的响应，既不联网也不执行上传。
// 测试地址与签名头均为人工字段，不能使用真实设备的授权材料。
#include "../private.h"
#include <assert.h>

// 复用原目标校验场景中的测试桶，明确以设备配置为信任边界。
// 只有完整 authority 在允许表内时才可能接受请求。
#define HOST "test-0.cos.test-region.myqcloud.com"
#define URL "https://" HOST "/cover.jpg"

// 有效期使用绝对 UTC，远期有效值和过去值不依赖当前时区。
// 嵌入字段均来自本文件中的固定字面量。
static int cubee_check(const struct cubee_config *cfg, const char *url, const char *headers,
                       const char *method, const char *expires, const char *ref)
{
    char json[2048];
    // 构造授权对象时使用与平台相同的字段名称。
    // 有限数组确保测试数据超长时立即停止，不能截断为另一种有效请求。
    int n = snprintf(json,sizeof(json),"{\"mediaRef\":\"%s\",\"uploadUrl\":\"%s\","
                     "\"method\":\"%s\",\"headers\":[%s],\"expiresAt\":\"%s\"}",
                     ref,url,method,headers,expires);
    assert(n > 0 && (size_t)n < sizeof(json));
    // 使用正式解析器核对转义结果。
    // 带换行的输入需要先还原控制字符，再由授权校验拒绝。
    yyjson_doc *d = yyjson_read(json,(size_t)n,0);
    assert(d);
    // 模拟本地已验证的图片长度为三字节。
    // 这里只比较签名约束，不用该长度构造伪造的图片。
    int rc = cubee_grant_check(yyjson_doc_get_root(d),cfg,3);
    yyjson_doc_free(d);
    return rc;
}

// 只改变目标，其他字段保持有效，以便精确定位失败来源。
static void cubee_destination(struct cubee_config *cfg)
{
    // 允许服务器明确指定标准 TLS 端口。
    // 没有签名头时也应验证主机和方法。
    const char *expires = "2099-01-01T00:00:00Z";
    assert(!cubee_check(cfg,URL,"","PUT",expires,"item"));
    assert(!cubee_check(cfg,"https://" HOST ":443/cover.jpg","","PUT",expires,"item"));
    // 陌生桶、不安全传输、域名后缀、额外用户信息和非标准端口均须拒绝。
    // URL 片段不参与真实上传，不能作为目标匹配的一部分。
    // 陌生桶与受信任桶使用同一个上级域名。
    // 测试能区分精确允许和错误的后缀匹配。
    const char *bad[] = {"https://other-0.cos.test-region.myqcloud.com/x",
        "http://" HOST "/x", "https://" HOST ".evil.invalid/x",
        "https://user@" HOST "/x", "https://" HOST ":444/x", URL "#fragment"};
    for (size_t i = 0; i < sizeof(bad)/sizeof(*bad); ++i)
        assert(cubee_check(cfg,bad[i],"","PUT",expires,"item") == -EINVAL);
    // 即便地址语法正确，空配置也不得默认开放上传。
    cfg->host_count = 0;
    assert(cubee_check(cfg,URL,"","PUT",expires,"item") == -EINVAL);
    cfg->host_count = 1;
}

// 目标合法时仍须保护方法、类型、长度和 HTTP 消息边界。
// 同名头按 HTTP 大小写不敏感规则去重。
// 合法签名可以要求固定长度和明确的 JPEG 类型。
// 错误值需在传输之前产生无效参数结果。
static void cubee_headers(struct cubee_config *cfg)
{
    const char *expires = "2099-01-01T00:00:00Z";
    assert(!cubee_check(cfg,URL,"{\"name\":\"Content-Length\",\"value\":\"3\"},"
        "{\"name\":\"Content-Type\",\"value\":\"image/jpeg\"}","PUT",expires,"item"));
    // 逐跳字段即使只有一个值也会改变传输行为。
    // 测试中不使用真实鉴权头。
    const char *bad[] = {
        "{\"name\":\"Content-Length\",\"value\":\"4\"}",
        "{\"name\":\"Content-Type\",\"value\":\"image/png\"}",
        "{\"name\":\"Host\",\"value\":\"outside.invalid\"}",
        "{\"name\":\"Connection\",\"value\":\"close\"}",
        "{\"name\":\"Transfer-Encoding\",\"value\":\"chunked\"}",
        "{\"name\":\"x-a\",\"value\":\"1\"},{\"name\":\"X-A\",\"value\":\"2\"}",
        "{\"name\":\"x-a\",\"value\":\"jpeg\\r\\nX-Bad: yes\"}"};
    for (size_t i = 0; i < sizeof(bad)/sizeof(*bad); ++i)
        assert(cubee_check(cfg,URL,bad[i],"PUT",expires,"item") == -EINVAL);
    // 资源标识会持久化，不能包含地址和签名查询参数。
    assert(cubee_check(cfg,URL,"","PUT",expires,"item?query") == -EINVAL);
    assert(cubee_check(cfg,URL,"","PUT",expires,URL) == -EINVAL);
    assert(cubee_check(cfg,URL,"","POST",expires,"item") == -EINVAL);
    // 区分已过期授权和坏日期，以便业务层按正确原因重试。
    assert(cubee_check(cfg,URL,"","PUT","2000-01-01T00:00:00Z","item") == -ETIME);
    assert(cubee_check(cfg,URL,"","PUT","2099-02-30T00:00:00Z","item") == -EINVAL);
}

// 结果消息只能在成功时引用资源。失败必须隐藏已申请的资源名称。
// 重试上限为三次，不能随网络重连重新计数。
static void cubee_result(void)
{
    // 同一媒体可能得到失败和成功两类结果。
    // 分别校验状态，与网络是否连通无关。
    struct cubee_cover c = {.recording_id="rec-00000000000000000000000000000000",.media_ref="item"};
    assert(!cubee_cover_result(&c,"UPLOAD_FAILED"));
    assert(!c.done && c.attempts == 1 && !c.result_sent);
    assert(strstr(c.result,"UPLOAD_FAILED") && !strstr(c.result,"mediaRef"));
    // 成功直接结束重试，等待独立的结果消息确认。
    assert(!cubee_cover_result(&c,""));
    assert(c.done && c.attempts == 2 && !c.result_sent);
    assert(strstr(c.result,"mediaRef") && !strstr(c.result,"reason"));
    // 已经两次失败的另一任务，再次失败后不应无限重试。
    struct cubee_cover d = {.recording_id="rec-10000000000000000000000000000000",.attempts=2};
    assert(!cubee_cover_result(&d,"UPLOAD_TIMEOUT") && d.done && d.attempts == 3);
}

// 无需创建设备连接或维护任务，所有断言均为离线边界。
// 此测试使用实际授权处理函数，不包含替代的目标过滤规则。
int main(void)
{
    struct cubee_config cfg = {.host_count=1,.allowed_hosts={HOST}};
    cubee_destination(&cfg);
    cubee_headers(&cfg);
    cubee_result();
    return 0;
}
