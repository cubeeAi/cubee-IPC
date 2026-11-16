# 一次性公开文件接收器

开发用 C11 工具，不属于正式后台服务。用 make build-file-receiver / make build-file-receiver-arm 构建。

调用：cubee-file-receiver BIND_IP PORT ALLOWED_PEER_IP NEW_ABSOLUTE_FILE BYTES。

只接受指定局域网对端的一次 TCP 连接；文件长度最多 64 MiB。新文件以 O_EXCL/O_NOFOLLOW、0600 创建，拒绝覆盖；接收、总运行时间有限，异常时删除自身未完成文件，成功 fsync 后退出。部署者必须在执行程序前比对本机与设备 SHA-256。仅用于公开应用产物/公开 CA/无秘密配置，不用于设备密钥、JWT 或媒体。

主机已验证完整接收、拒绝覆盖和截断；板端曾完整传输并核对摘要。它没有身份认证或传输加密，不作为正式升级协议，不常驻监听。测试证据在 build/live-bringup-20261116 和 build/memory-verification-20261116。
