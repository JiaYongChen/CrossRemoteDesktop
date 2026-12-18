# 平台支持

状态说明：✅ 表示已接入当前构建并可作为支持路径；⚠️ 表示已接入但尚未完成目标平台验证；🚫 表示主动禁用；⛔ 表示当前平台构建被阻塞；— 表示不适用。

## 实现状态矩阵

| 组件 | Windows | Linux | macOS |
|------|:-------:|:-----:|:-----:|
| **构建基线** | ✅ x64 缓存完整 | ✅ x64 已验证 | ⛔ 第三方缓存不完整 |
| **屏幕捕获** |  |  |  |
| DXGI Desktop Duplication | 仅保留共用实现及测试 | — | — |
| PipeWire | — | 🚫 当前禁用 | — |
| ScreenCaptureKit (`AvFoundationCapture`) | — | — | ⚠️ 已接入，待验证 |
| Windows 会话 GDI | ✅ 本地控制台用户桌面 | — | — |
| Qt QScreen (`QScreen::grabWindow`) | — | ✅ 当前基线 | ⚠️ 已接入回退，待验证 |
| **JPEG 解码** |  |  |  |
| NVIDIA NVJPEG (CUDA) | ✅ | — | — |
| VA-API | — | 🚫 当前禁用 | — |
| `MacOSImageDecoder` (ImageIO/CoreGraphics) | — | — | ⚠️ 已接入，待验证 |
| TurboJPEG (libjpeg-turbo) | ✅ | ✅ | ⚠️ 缓存不完整 |
| **输入模拟** |  |  |  |
| 键盘 | ✅ SendInput | ✅ X11/XTest | ⚠️ CGEvent 源码存在，未整体验证 |
| 鼠标 | ✅ SendInput | ✅ X11/XTest | ⚠️ CGEvent 源码存在，未整体验证 |
| **其他** |  |  |  |
| 被控端运行方式 | 无人值守系统服务 | 主程序内服务 | 主程序内服务，待验证 |
| 识别码加密保存 | 当前用户 DPAPI | AES-256-GCM，用户私有密钥文件 | 同 Linux，待验证 |
| Windows 原生登录界面只读预览 | ⚠️ 需双方支持且系统允许，待实机验收 | — | — |
| 跟随物理控制台 | ⚠️ 仅共享同一授权用户解锁的桌面，待实机验收 | — | — |
| 开机自启 | 注册表 | autostart .desktop | LaunchAgent plist |
| TLS 证书生成 | ✅ | ✅ | ✅ |

## 运行方式与回退路径

所有平台使用同一套 [RDCP 协商规则](ARCHITECTURE.md#版本与兼容性)。当前发布版本为 `1.0.0`，完整内部版本为 `5.0.0.N`。双方需支持 RDCP 4、具备必要能力并达到最低安全技术版本 `5.0.0`。编译序号 `N` 可以不同。旧版 4.x 应用需先升级。

普通网络连接使用 TLS 和被控端识别码进行认证，首次验证后记录服务端身份。各控制端可分别记住同一被控端的识别码，无需逐台配对。Linux 和 macOS 仍使用进程内服务，不安装 Windows 服务或登录组件。

### Windows
- Debug 和 Release 主程序启动时均检查、安装、更新或启动系统服务。服务独占监听端口。若取消 UAC 授权或服务不可用，主程序仍能连接其他电脑，不会自行监听。
- 服务默认[跟随当前物理控制台](WINDOWS_LOCK_SCREEN.md#物理控制台与-rdp)。锁屏或控制台不可用时暂停桌面共享。Windows 决定接回已有会话或新建会话，UltraDesktop 不切换会话、不注销用户、不主动断开 RDP。服务重新核对已解锁用户的 SID 与桌面授权，匹配后由 Agent 通过 GDI 捕获桌面，按权限处理输入、剪贴板及文件传输。仅在本机环回连接通过身份核验且桌面已解锁时免输识别码。
- Windows 控制端主动发起的非自连连接通过认证且双方协商了 `ConsolePreview` 时，可在系统允许的范围内查看[只读登录预览](WINDOWS_LOCK_SCREEN.md#只读登录预览)，包括仅查看连接。预览不接受输入，本地开始输入后停止。Windows 登录须由用户在被控机或独立授权的控制台完成。未协商预览的连接可通过基本桌面状态等待授权桌面就绪。
- 解码：NVJPEG → TurboJPEG CPU

### Linux
- 当前捕获：Qt QScreen（`QScreen::grabWindow`）
- 当前解码：TurboJPEG CPU
- PipeWire 与 VA-API 当前显式禁用，不进入运行时选择链；安装开发包也不会改变该基线

### macOS
- 已接入捕获链：ScreenCaptureKit → Qt QScreen
- 已接入解码链：ImageIO/CoreGraphics → TurboJPEG CPU
- 第三方缓存仍阻止完整 macOS 构建，因此上述链路尚未经过目标平台编译和真机运行验证

## 已知限制

### macOS
- `AvFoundationCapture.mm` 和 `MacOSImageDecoder.mm` 已纳入 Apple 构建；根 CMake 已启用 `OBJCXX`，并在目标创建后链接 ScreenCaptureKit、ImageIO/CoreGraphics 等框架。
- macOS x64 缓存仍缺少 libjpeg-turbo 和 OpenSSL Debug 库，macOS ARM64 尚未提供 OpenSSL/libjpeg-turbo 平台缓存。补齐缓存前，不能从当前仓库完成 macOS 构建，也不能宣称后端已经真机验证。

### Linux
- PipeWire 尚未实现 xdg-desktop-portal 授权、remote fd、node id 和流生命周期，因此 CMake 不定义 `HAS_PIPEWIRE`，固定使用 Qt QScreen。
- VA-API 尚未建立完整有效的 JPEG 解码上下文，因此 CMake 不定义 `HAS_VAAPI`，固定使用 CPU TurboJPEG。
- Linux 输入模拟仅实现 X11/XTest；原生 Wayland 输入注入尚未实现。

### 通用
- 无双显示器选择 UI（DXGI 底层已支持 outputIndex 参数）
- 无带宽自适应（仅静态 JPEG 质量参数）
