// 授权对象是完整 COS 桶域名，不是一个 URL 前缀。
// 通配符不能代表所有桶都已经得到设备所有者授权。
// URL 中带协议或端口时应在配置阶段直接拒绝。
// localhost 和任意自建主机不属于本期 COS 配置格式。
// 空列表必须保持功能关闭。
// 合法示例域名来自用户本轮明确确认。
// 这里只验证配置语法，不向域名发起 DNS 或 HTTP 请求。
// 配置测试验证显式 COS 域名边界，不连接外部对象存储。
package config

import "testing"

// TestThumbnailHostConfiguration 防止通配符和 URL 被当成精确授权。
// 空配置保持关闭，用户给定的官方桶域名可合法登记。
func TestThumbnailHostConfiguration(t *testing.T) {
	if (ThumbnailUploadConfig{}).Validate() != nil {
		t.Fatal("disabled upload rejected")
	}
	good := ThumbnailUploadConfig{AllowedHosts: []string{"cn-cubee-1312471620.cos.ap-guangzhou.myqcloud.com"}}
	if err := good.Validate(); err != nil {
		t.Fatal(err)
	}
	for _, host := range []string{"*.myqcloud.com", "https://cn-cubee-1312471620.cos.ap-guangzhou.myqcloud.com", "localhost", "bucket.example.com", "test-0.cos.test-region.myqcloud.com:443"} {
		if (ThumbnailUploadConfig{AllowedHosts: []string{host}}).Validate() == nil {
			t.Fatalf("invalid authorization accepted: %s", host)
		}
	}
}
