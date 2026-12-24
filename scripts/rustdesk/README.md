## RustDesk macOS ARM64

The Actions package is an intermediate build. Use the NAS release tool to
verify its digest and sign the application on the release Mac before updating
the live channel. Installing an intermediate build can invalidate privacy grants.

Keep the application at /Applications/RustDesk.app with bundle ID cn.crossdesk.app.
macos-cert.sha256 pins the DER SHA-256 of the dedicated application certificate.
Preserve the same certificate and private key across upgrades. Replacing the
certificate changes the app's macOS identity and may require renewed consent.
This certificate is self-signed and does not provide Apple notarization.
The independent Ed25519 key in update.pub verifies update metadata.

## macOS ARM64 终端被控端

分支 `codex/rustdesk-macos-arm64-headless` 在同一个 RustDesk.app 内增加前台被控模式。
普通启动仍进入桌面版。无窗口运行时不创建 Slint 窗口、菜单栏图标或守护进程，
不执行自动更新。应用包仍包含桌面版依赖。正式版 1.6.3 没有这些参数。

使用此分支构建并经原证书签名的应用。先在已登录的 macOS 桌面中完成设备 ID、
密码和可信设备设置，确认屏幕录制和辅助功能已授权，完全退出桌面版。
在同一用户的终端执行以下命令，避免使用 sudo。

```sh
app=/Applications/RustDesk.app/Contents/MacOS/CrossDesk
"$app" --headless-help
"$app" --headless-check && "$app" --headless
```

- 离线检查读取当前服务器的设备配置和进程权限，不测试网络、实际画面或键鼠。
  终端启动时请以本次检查结果为准。若授权缺失，请按系统提示检查隐私设置。
- 运行时沿用已有 ID、服务器、代理、设备密钥、密码及可信设备策略。
  看到“被控端已上线”后可从主控端连接。按 Ctrl+C 正常断开并退出。
  收到 SIGTERM 或 SIGHUP 也会退出。要修改配置或升级，先退出再打开桌面版。
- 支持 ID 被控和键鼠操作，不启动 IP 直连监听、文件传输、剪贴板同步或音频。
  仅 IP 直连、自动隐私屏、未完成密码变更等配置会阻止启动。
  当前会话中桌面版和被控端共用单实例锁，不能同时运行。
- 终端被控端需要现有用户桌面，不提供登录前服务。命令返回 0 表示检查成功或正常退出，
  1 表示运行失败，2 表示启动参数冲突。
