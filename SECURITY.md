# 安全问题报告 · Security policy

请针对 `main` 上仍可复现的问题提供报告。涉及未授权观看或对讲、录像泄漏、身份验证、敏感日志、路径或权限边界时，请勿直接在公开 Issue 或 PR 写出细节。

1. 优先使用仓库 **Security → Report a vulnerability**（如已启用）。若入口不可用，可在 [Issues](https://github.com/cubeeAi/cubee-IPC/issues) 仅请求维护者提供私下沟通渠道，收到回复后再通过私密渠道发送详情。
2. 说明提交、板型、受影响的功能、可观察到的结果和影响范围。请在自己的隔离环境里用合成数据复现。
3. 不要附上设备密钥、Token、完整 MQTT 报文、真实音视频、带身份信息的安装清单或含定位信息的截图。已暴露的凭据应及时撤销并更换。

## Reporting privately

Report issues affecting the current `main` branch through **Security → Report a vulnerability** if available. Otherwise, open an [issue](https://github.com/cubeeAi/cubee-IPC/issues) requesting a private contact channel **without disclosing the vulnerability**. Wait for a private channel before sending details.

Include the revision, target board, affected feature, observed impact and a minimal reproduction with synthetic data on equipment you control. Omit credentials, tokens, raw protocol traces, identifying metadata, and real camera or microphone recordings. Revoke and rotate any exposed secrets.
