# 参与 CubeeIPC · Contributing

欢迎提交文档修正、可复现的问题和小范围补丁。涉及隐私、授权或数据泄漏时，请先读[安全报告说明](SECURITY.md)。

## 报告问题

在 [Issues](https://github.com/cubeeAi/cubee-IPC/issues) 搜索相似问题。新报告请写明提交或版本、主机或板卡环境、最小复现步骤、预期和实际结果。硬件问题另附板型、传感器、SDK 和内核版本。直播问题请注明编码、画质、是否同时录像及检测状态。只附脱敏后的最小日志片段。

## 提交修改

1. 从最新的 `main` 创建分支。每个 PR 处理一个问题，描述用户可观察的变化和验证范围。
2. 先读[系统架构](docs/architecture.md)和[仓库编码规范](AGENTS.md)。采集和硬件编码归媒体服务，平台会话及存储归主控。协议变化请同步[接口文档](docs/interfaces.md)与相关测试。
3. 运行与改动对应的检查。主机测试只能证明主机行为。未做实板、QEMU 或 SFU 验证时，请在 PR 中写明。
4. 检查 `git diff --check` 和待提交文件。保留第三方声明。不要提交 SDK、工具链、模型、凭据、原始录音录像或本机配置。

| 改动 | 最小检查 |
| --- | --- |
| 主控 | `make test-controller` |
| 媒体服务 | `make build-media && ctest --test-dir build/media-host --output-on-failure` |
| 板级适配 | 按[开发说明](docs/development.md)交叉编译，注明实机条件与未验证项 |
| 文档 | 核对相对链接、目标文件、命令和适用范围 |

只提交有权贡献的材料。自有贡献按本项目的 [Apache-2.0](LICENSE) 许可提供。引入依赖请固定版本并更新[第三方说明](THIRD_PARTY.md)。

## English

Search existing issues first. Include the revision, host or board, minimal steps, expected and actual behavior. For hardware, add the sensor, SDK and kernel. For live video, include the codec, quality and recording or detection state. Follow [SECURITY.md](SECURITY.md) for private reports.

Branch from `main`, keep the patch focused and update the affected tests and protocol documentation. Run the relevant checks above and `git diff --check`. Distinguish host, emulator, server and board results. Keep SDKs, models, credentials, recordings and local configurations out of Git. Contribute only material you can license under [Apache-2.0](LICENSE) and preserve third-party notices.
