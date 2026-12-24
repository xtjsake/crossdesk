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

## 独立的 macOS ARM64 被控端

分支 `codex/rustdesk-macos-arm64-headless` 的 Actions 构建目标为 `rustdesk_host`。
在现有 ARM64 定制构建选项上加 `--CROSSDESK_RUSTDESK_HOST=true` 和
`--CROSSDESK_HOST_CERT_SHA256="$(cat scripts/rustdesk/macos-cert.sha256)"`，
打包和验包时设置 `MAC_RUSTDESK_HOST=true`。Host 不链接 Slint，不带主控窗口、
菜单栏图标或虚拟麦克风安装包。安装会替换原 RustDesk.app。切换前请完全退出原程序，
确认有其他方式操作这台 Mac，并保留一份已签名的桌面安装包。

仅使用已通过原证书签名和验证的包。安装后在已登录的普通用户终端运行，不使用 sudo。

```sh
app=/Applications/RustDesk.app/Contents/MacOS/CrossDesk
open /Applications/RustDesk.app
sleep 3
"$app" --status
```

- 推荐用 `open` 启动应用包。直接在终端运行包内主程序时，辅助功能检查结果可能不同。
  `running` 表示检测到 Host 进程。请用主控端连接原设备 ID 验证画面、键鼠和数据传输。
- 默认复用当前用户的设备 ID、密码、可信设备策略、服务器、代理和功能开关。
  仅在新设备上用 `"$app" --setup` 交互注册。妥善保管终端显示的初始密码。
  停止 Host 后可用 `"$app" --headless-check` 离线检查终端启动时的配置、屏幕录制和辅助功能。
- 被控端支持 ID 连接、键鼠、剪贴板和文件传输。沿用全局和连接级的同步限制。
  不提供 IP 直连监听、音频、自动隐私屏或登录前服务。仅 IP 直连、自动隐私屏、
  未完成的密码变更等会阻止启动。复杂设置可切回已签名的桌面版修改。
- 用 `"$app" --stop` 正常退出。仅在直接前台运行时可用 Ctrl+C 退出。
  正常退出、权限失效或认证失败不会触发异常重启。
  停止后用 `--autostart-on`、`--restart-on`、`--clipboard-on` 分别开启登录自启、
  异常重启和剪贴板同步。对应的 `-off` 选项可关闭。登录项沿用当前用户的
  `~/Library/LaunchAgents/CrossDesk.plist`，下次登录生效。

### Host 1.6.4 起仅手动更新

Host 不会在启动、登录或运行中自动检查、下载或安装更新。即使以前开启过自动下载，
也无需改动配置。`--status` 显示 `download=0 updates=manual`。旧参数 `--download-off`
只提示当前策略，`--download-on` 会被拒绝。桌面版原有的更新偏好保持不变。

```sh
app=/Applications/RustDesk.app/Contents/MacOS/CrossDesk
"$app" --check-update
"$app" --install-update
```

这两条命令都可以在末尾加本地 PKG 的路径，离线验证或安装。保留包的原始文件名，
将对应的 `<文件名>.pkg.update.json` 放在同一目录。该文件是签名信封，内容与线上
Host 条目的 `update` 字段相同。离线校验失败不会转为联网下载。
1.6.3 不接受本地路径，首次切换请用原证书签名的完整安装包，并用 `open /Applications/RustDesk.app` 启动。

检查不会停止运行中的 Host。安装需要交互终端确认和系统管理员授权。安装器完成准备和校验后，
Host 会断开连接并中断文件传输，请先确保有备用连接方式。命令交给安装器后会退出。
安装器以原路径重新打开应用包。请用 `"$app" --status` 确认新版正在运行，再实测远控。
安装器检查应用和更新器的原证书摘要、应用标识、版本和代码签名要求，校验失败时尝试恢复旧版。
保留相同身份有助于沿用原有隐私授权，最终由 macOS 决定。

### Host 更新渠道

Host 只接受自建清单中 `downloads["macos-arm64-host"].update` 对应的 Ed25519
签名更新，文件名为 `RustDesk-Host-macOS-arm64-<版本>.pkg`。应用内标识
`RustDeskVariant=host`。清单缺少 Host 条目时检查会失败，不会改装桌面版。
正式发布前须适配发行工具的分支、产物名、无 Slint 验包规则和清单条目，
沿用原证书及更新公钥，保留桌面版条目。请勿直接使用桌面版发布命令或安装 Actions 临时签名包。
