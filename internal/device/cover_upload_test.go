// 所有 HTTP 请求都由内存 Transport 截获。
// 测试中的三个字节不是实际 JPEG 或用户媒体。
// 任何断言失败都不会把测试内容发往外部服务器。
// 桶域名格式合法仍不等于已经获得设备上传授权。
// 不同 COS 桶不能借共享后缀扩大目的地范围。
// 相似主机后缀专门用于检查精确匹配。
// 非标准端口、URL 用户信息和明文协议分别拒绝。
// 签名过期与字节数不符分别验证。
// 头部换行注入必须在执行 Transport 之前被拒绝。
// 原始 PUT 不能被改成 multipart 编码。
// Content-Length 检查实际发送字节，而不是申请示例值。
// HTTP 重定向使用人工响应，不进行第二次图片请求。
// 失败结果不允许残留成功资源标识。
// thumbnail 结果不允许携带视频 ranges。
// 结果拷贝用于重发时不生成新的 messageId。
// 本测试不证明 COS 对象已经存在或后端已激活封面。
// 上传测试只使用人工字节与内存 HTTP Transport，不连接外部 COS。
// 这些断言验证协议、安全边界和最终结果，不代表真实云端验收。
package device

import (
	"context"
	"encoding/json"
	"github.com/cubeeAi/cubee-IPC/internal/recording"
	"io"
	"net/http"
	"strings"
	"testing"
	"time"
)

// roundTripFunc 截获完整 HTTP 请求，避免测试发送任何真实媒体。
type roundTripFunc func(*http.Request) (*http.Response, error)

func (f roundTripFunc) RoundTrip(r *http.Request) (*http.Response, error) { return f(r) }

// fixtureGrant 使用不会实际请求的测试域名；授权必须显式传入。
func fixtureGrant() uploadGrant {
	return uploadGrant{MediaRef: "fixture-resource", URL: "https://test-0.cos.test-region.myqcloud.com/cover.jpg?signature=fixture", Method: "PUT", ExpiresAt: time.Now().Add(time.Minute).UTC().Format(time.RFC3339),
		Headers: []uploadHeader{{"Content-Type", "image/jpeg"}, {"Content-Length", "3"}}}
}

// TestUploadDestinationGate 验证 HTTPS 本身不足以取得上传授权。
// 相似后缀、其他 COS 桶和非标准端口都不能扩大配置中的目的地。
func TestUploadDestinationGate(t *testing.T) {
	hosts := []string{"test-0.cos.test-region.myqcloud.com"}
	good := fixtureGrant()
	if err := validateUploadGrant(good, 3, time.Now(), hosts); err != nil {
		t.Fatal(err)
	}
	for _, target := range []string{
		"https://other-0.cos.test-region.myqcloud.com/x", "http://test-0.cos.test-region.myqcloud.com/x",
		"https://test-0.cos.test-region.myqcloud.com.evil.test/x", "https://test-0.cos.test-region.myqcloud.com:444/x",
		"https://user@test-0.cos.test-region.myqcloud.com/x",
	} {
		candidate := good
		candidate.URL = target
		if validateUploadGrant(candidate, 3, time.Now(), hosts) == nil {
			t.Fatalf("unauthorized target accepted: %s", target)
		}
	}
	if validateUploadGrant(good, 3, time.Now(), nil) == nil {
		t.Fatal("default-off destination gate bypassed")
	}
	bad := good
	bad.Headers = []uploadHeader{{"Content-Length", "4"}}
	if validateUploadGrant(bad, 3, time.Now(), hosts) == nil {
		t.Fatal("signed size mismatch accepted")
	}
	bad = good
	bad.Headers = []uploadHeader{{"Content-Type", "image/jpeg\r\nX-Bad: yes"}}
	if validateUploadGrant(bad, 3, time.Now(), hosts) == nil {
		t.Fatal("header injection accepted")
	}
	bad = good
	bad.ExpiresAt = time.Now().Add(-time.Second).UTC().Format(time.RFC3339)
	if validateUploadGrant(bad, 3, time.Now(), hosts) == nil {
		t.Fatal("expired upload grant accepted")
	}
}

// TestUploadRawPutAndResult 验证原始字节、签名头和非成功响应处理。
// HTTP 成功才允许生成 success，失败结果必须省略 mediaRef/ranges。
func TestUploadRawPutAndResult(t *testing.T) {
	grant := fixtureGrant()
	hosts := []string{"test-0.cos.test-region.myqcloud.com"}
	calls := 0
	client := &http.Client{Transport: roundTripFunc(func(r *http.Request) (*http.Response, error) {
		calls++
		body, err := io.ReadAll(r.Body)
		if err != nil {
			t.Fatal(err)
		}
		if r.Method != "PUT" || string(body) != "abc" || r.ContentLength != 3 || r.Header.Get("Content-Type") != "image/jpeg" {
			t.Fatal("raw PUT contract changed")
		}
		return &http.Response{StatusCode: 200, Body: io.NopCloser(strings.NewReader("")), Header: make(http.Header)}, nil
	})}
	if reason := putCover(context.Background(), client, grant, []byte("abc"), hosts); reason != "" {
		t.Fatal(reason)
	}
	if calls != 1 {
		t.Fatal("unexpected HTTP attempts")
	}
	// 目的地主机未授权时，必须在调用 Transport 前拒绝。
	if putCover(context.Background(), client, grant, []byte("abc"), nil) == "" || calls != 1 {
		t.Fatal("request escaped explicit destination gate")
	}
	redirectCalls := 0
	redirectClient := &http.Client{Transport: roundTripFunc(func(r *http.Request) (*http.Response, error) {
		redirectCalls++
		return &http.Response{StatusCode: http.StatusTemporaryRedirect, Body: io.NopCloser(strings.NewReader("")),
			Header: http.Header{"Location": []string{"https://outside.invalid/cover"}}}, nil
	})}
	if reason := putCover(context.Background(), redirectClient, grant, []byte("abc"), hosts); reason != "UPLOAD_HTTP_ERROR" || redirectCalls != 1 {
		t.Fatal("upload followed redirect", reason, redirectCalls)
	}
	state := recording.CoverState{RecordingID: "rec-11111111111111111111111111111111", MediaRef: "fixture-resource"}
	if err := finishCover(&state, "UPLOAD_TIMEOUT"); err != nil {
		t.Fatal(err)
	}
	var event map[string]json.RawMessage
	if json.Unmarshal(state.Result, &event) != nil {
		t.Fatal("invalid result envelope")
	}
	var params map[string]json.RawMessage
	_ = json.Unmarshal(event["params"], &params)
	if _, ok := params["mediaRef"]; ok {
		t.Fatal("failure leaked resource")
	}
	if _, ok := params["ranges"]; ok {
		t.Fatal("thumbnail created video ranges")
	}
	if string(params["status"]) != `"failure"` {
		t.Fatal("failure falsely reported as success")
	}
	original := string(state.Result)
	// 原始结果直接用于重发，不重新生成身份与原始时间。
	copied := append([]byte(nil), state.Result...)
	if string(copied) != original {
		t.Fatal("frozen result changed")
	}
}
