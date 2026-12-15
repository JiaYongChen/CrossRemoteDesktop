# UltraDesktop（极域桌面）

跨平台远程桌面应用 —— 客户端和服务端集成在单个可执行文件中。

## 功能

- **屏幕共享**：实时捕获桌面并通过 JPEG 编码传输
- **远程控制**：键盘/鼠标事件转发，支持仅查看模式
- **平台后端**：Windows 已接通 DXGI + NVJPEG；Linux 使用稳定的 QScreen + TurboJPEG；macOS 后端已接入构建，待缓存补齐后验证
- **安全传输**：TLS 1.3 加密 + PKI 证书 + TOFU（首次信任）模型
- **剪贴板同步**：双向同步文本和图片
- **光标同步**：远程光标形状实时显示
- **全屏模式**：浮动工具栏 + 缩放控制
- **连接历史**：搜索 + 编辑 + 一键重连
- **深色/浅色主题**
- **系统托盘**：最小化到托盘 + 托盘菜单
- **国际化**：中文 / English
- **开机自启**：Windows / macOS / Linux

## 平台支持

| 功能 | Windows | Linux | macOS |
|------|:-------:|:-----:|:-----:|
| 屏幕捕获 | ✅ DXGI → 当前会话 GDI；RDP 使用 GDI | ✅ Qt QScreen；PipeWire 已禁用 | ⚠️ ScreenCaptureKit → Qt QScreen，待验证 |
| JPEG 解码 | ✅ NVJPEG → TurboJPEG | ✅ TurboJPEG；VA-API 已禁用 | ⚠️ ImageIO/CoreGraphics → TurboJPEG，待验证 |
| 输入模拟 | ✅ SendInput | ✅ X11/XTest | ⚠️ CGEvent 源码存在，未整体验证 |

> 当前 Windows x64 与 Linux x64 的第三方缓存完整；Linux 已验证的基线使用 Qt QScreen 捕获和 CPU TurboJPEG 解码。macOS 的 Objective-C++、ScreenCaptureKit 与 ImageIO/CoreGraphics 已接入 CMake，但第三方缓存仍不完整，暂不能完成整项目构建或真机验证。详见 [平台支持](docs/PLATFORM_SUPPORT.md) 与 [构建指南](docs/BUILD.md#macos)。

## 快速开始

### 服务端（被控端）

1. 启动应用，点击左侧「启动服务器」
2. 默认监听端口 `5921`（可在设置中修改）
3. 状态栏显示"服务器运行中"即就绪

Windows 使用系统远程桌面（RDP）时，应在要共享的 RDP 登录会话内运行服务端。程序捕获其所在会话的桌面，不会跨 Windows 登录会话采集。RDP 会话使用 GDI 捕获；从本地桌面切入 RDP 时也会自动切换。

Windows x64 Release 默认勾选无人值守访问。受控端首次启动时确认安装，控制端首次连接时核对设备码。服务端无需绑定 Windows 账户。控制端可记住上次成功登录的本地 Windows 凭据，供下次手动连接时登录或解锁。真实锁屏和重启仍需在隔离环境验收，详见 [安装、配对与撤销步骤](docs/WINDOWS_LOCK_SCREEN.md)。

**RDP 窗口最小化导致黑屏**：Windows 的 mstsc 客户端默认可能暂停远端桌面绘制；此时即使网络连接正常，服务端也可能无法获取有效画面。先将 mstsc 恢复到非最小化状态确认。需要保持最小化时，在**发起 mstsc 连接的电脑**上运行以下 PowerShell 命令，仅修改当前用户的 RDP 客户端设置，然后关闭并重新建立 mstsc 连接：

```powershell
$rdpClientKey = 'HKCU:\Software\Microsoft\Terminal Server Client'
New-Item -Path $rdpClientKey -Force | Out-Null
New-ItemProperty -Path $rdpClientKey -Name RemoteDesktop_SuppressWhenMinimized -PropertyType DWord -Value 2 -Force | Out-Null
```

应用不会自动修改此系统设置；恢复默认行为可删除该注册表值。该设置不能使已断开的 RDP 会话继续生成桌面画面。参考 [SmartBear 的 RDP 最小化说明](https://support.smartbear.com/testcomplete/docs/testing-with/running/via-rdp/in-minimized-window.html)。


### 客户端（控制端）

1. 点击「新建连接」，输入服务端 IP 和端口
2. 可选填写用户名和密码（与服务端设置一致）
3. 点击「连接」

## 构建

```bash
# Linux
./build.sh --run-tests
```

```powershell
# Windows PowerShell 5.1 / PowerShell 7
./build.ps1 -run-tests
```

`build.sh` 的命令行与路径处理兼容 macOS/Bash 3.2；当前仍需先补齐对应架构的第三方缓存，才能在 macOS 上完成构建和验证。

详见 [docs/BUILD.md](docs/BUILD.md)。

## 架构

详见 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)。

## 变更日志

详见 [docs/CHANGELOG.md](docs/CHANGELOG.md)。
