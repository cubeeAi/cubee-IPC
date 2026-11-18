// 真实封面上传默认关闭，目的地必须由设备配置显式登记。
// 平台响应不能扩大该授权范围，配置不含签名或密钥。
package config

import (
	"errors"
	"regexp"
)

// ThumbnailUploadConfig 只接受最多四个精确 COS 桶域名。
type ThumbnailUploadConfig struct {
	// AllowedHosts 只保存明确授权的桶域名，不保存协议、路径或签名。
	// 空集合关闭整个抓图上传流程，不能从服务器返回 URL 自动补齐。
	AllowedHosts []string `json:"allowed_hosts"`
}

// cosBucketHost 限定官方 COS 桶端点，不接受通配符和任意 HTTPS 主机。
var cosBucketHost = regexp.MustCompile("^[a-z0-9][a-z0-9-]{0,62}-[0-9]+[.]cos[.][a-z0-9-]+[.]myqcloud[.]com$")

// Validate 的空列表表示关闭；域名授权不能由响应自动补齐。
func (c ThumbnailUploadConfig) Validate() error {
	if len(c.AllowedHosts) > 4 {
		return errors.New("thumbnail host budget exceeded")
	}
	// 小写规范域名按精确字符串去重，不接受通配符或后缀授权。
	// 授权范围只来自本地设备配置；消息响应不能修改这个集合。
	// 字符长度预算先于 URL 使用，错误配置在运行网络前拒绝。
	seen := map[string]bool{}
	for _, host := range c.AllowedHosts {
		if len(host) > 253 || !cosBucketHost.MatchString(host) || seen[host] {
			return errors.New("exact distinct COS bucket hosts required")
		}
		seen[host] = true
	}
	return nil
}
