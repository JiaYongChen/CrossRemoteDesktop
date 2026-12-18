# UltraDesktop（极域桌面）

跨平台远程桌面应用。Windows 通过独立系统服务提供远程访问，Linux 和 macOS 在主程序内运行服务端。

## 版本兼容性

UltraDesktop 当前发布版本为 **1.0.0**，内部技术版本为 **5.0.0**，使用 **RDCP 4**。运行 `UltraDesktop.exe --version` 可查看发布版本和带 Git 编译序号的完整内部版本。控制端和被控端可以运行不同的技术小版本或修订版本。双方需要支持同一通信协议、具备对方要求的必要能力，并达到最低安全技术版本（当前为 5.0.0）。可选功能仅在双方均支持且获得授权时启用。

**旧版 UltraDesktop 4.x 无法连接新版。** 请升级仍在使用 4.x 的电脑。Windows 被控端还需运行一次新版主程序，让系统服务完成更新。详见 [RDCP 协商规则](docs/ARCHITECTURE.md#版本与兼容性)。

## 功能

- **屏幕共享**：实时捕获桌面并通过 JPEG 编码传输
- **远程控制**：键盘/鼠标事件转发，支持仅查看模式
- **平台后端**：Windows 通过用户会话进程采集控制台桌面，支持 NVJPEG 解码；Linux 使用稳定的 QScreen + TurboJPEG；macOS 后端已接入构建，待缓存补齐后验证
- **连接认证**：TLS 加密，使用被控端识别码完成双向验证，后续连接检查服务端证书是否变化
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
| 屏幕捕获 | ✅ 本地控制台 GDI | ✅ Qt QScreen；PipeWire 已禁用 | ⚠️ ScreenCaptureKit → Qt QScreen，待验证 |
| JPEG 解码 | ✅ NVJPEG → TurboJPEG | ✅ TurboJPEG；VA-API 已禁用 | ⚠️ ImageIO/CoreGraphics → TurboJPEG，待验证 |
| 输入模拟 | ✅ SendInput | ✅ X11/XTest | ⚠️ CGEvent 源码存在，未整体验证 |

> 当前 Windows x64 与 Linux x64 的第三方缓存完整；Linux 已验证的基线使用 Qt QScreen 捕获和 CPU TurboJPEG 解码。macOS 的 Objective-C++、ScreenCaptureKit 与 ImageIO/CoreGraphics 已接入 CMake，但第三方缓存仍不完整，暂不能完成整项目构建或真机验证。详见 [平台支持](docs/PLATFORM_SUPPORT.md) 与 [构建指南](docs/BUILD.md#macos)。

## 快速开始

### 服务端（被控端）

1. Windows 请保留完整的程序目录，在本地桌面运行 UltraDesktop.exe。程序自动检查、安装、启动或更新系统服务，必要时 Windows 会请求管理员授权。取消授权后仍可连接其他电脑。Linux 和 macOS 沿用进程内服务。
2. 在主窗口查看或复制「本机识别码」。首次使用时自动生成 12 位随机码，仅含 ASCII 小写字母和数字，两类字符各至少一个，排除 `0`、`1` 和小写字母 `l`。识别码始终单行明文显示，请只提供给可信用户，截图或共享屏幕时注意遮挡。
3. 主窗口不显示本机地址，请在系统网络设置中查看 IP 地址。「应用程序设置 → 通信」仅可调整监听端口（默认 5921），实际端口以状态栏为准。识别码不能手动修改，恢复默认值也会保留原码。

升级时请用原账户启动新版主程序。符合规则的识别码继续使用，不符合规则的旧码会自动迁移一次。Windows 上的新码须经系统服务核验并确认后才生效，可[查询服务状态](#查询-windows-服务状态)。详见[升级与排查](docs/WINDOWS_LOCK_SCREEN.md#升级与排查)。

Windows 退出主程序后，服务会继续运行并随系统启动。常规页的开机自动启动只控制主程序。

在 Windows 远程桌面（RDP）中选择断开并保留登录。用新版 Windows 控制端主动连接时，UltraDesktop 会自动尝试[恢复同一授权用户的原桌面](docs/WINDOWS_LOCK_SCREEN.md#恢复已断开的-rdp-会话)，也可以先连接 UltraDesktop 再断开 RDP。恢复需通过 Windows 账户验证，原有程序继续运行，实体显示器可能显示该桌面。正在使用的 RDP 不会被强制断开。

### 查询 Windows 服务状态

在被控电脑上打开 PowerShell 或 CMD，从项目根目录运行以下命令。

~~~powershell
.\Release\UltraDesktop.exe --service-status
~~~

报告列出安装和运行状态，分别显示应用发布版本、应用完整内部版本、已安装服务文件版本及运行中服务报告的三段技术版本。服务能确认实际监听端口时也会显示端口。查询不会显示识别码或触发同步。识别码同步结果仅通过[退出码](docs/WINDOWS_LOCK_SCREEN.md#在终端只读查询服务状态)返回，可在 PowerShell 中查看 `$LASTEXITCODE`，或在 CMD 中执行 `echo %ERRORLEVEL%`。

### 在本机终端查看识别码

在被控电脑上，用首次生成或迁移识别码的用户账户打开 PowerShell 或 CMD，在项目根目录运行以下命令。

~~~powershell
.\Release\UltraDesktop.exe --show-access-code
~~~

成功时只输出一行本机识别码。主窗口打开或关闭均可查询。命令只读，不执行迁移。若已保存的识别码不符合新规则，命令返回退出码 `6`，请先启动新版主程序。识别码会以明文显示，请避免在共享、录屏或记录输出的终端中执行。用 `--help` 查看参数，详见[只读查询及退出码](docs/WINDOWS_LOCK_SCREEN.md#在终端只读查询本机识别码)。

### 客户端（控制端）

1. 点击「新建连接」，输入目标 IP 地址或主机名及端口。
2. 输入被控端的 12 位识别码，按需勾选「记住此设备的识别码」，点击「连接」。多台控制端可分别使用同一个识别码，无需逐台配对。历史记录中可解密但不符合规则的旧码会被清除，地址和连接选项保留。重新输入后，验证成功才会记住新码。
3. Windows 被控端已解锁且桌面已授权时直接进入。锁屏或待登录时，在 UltraDesktop 登录框中使用该电脑的 Windows 本地账户登录。若有匹配的已保存凭据，首次登录前会显示 3 秒倒计时，取消后保持连接。

在 Windows 控制端主动连接并通过认证后，系统允许时可看到[只读的 Windows 登录预览](docs/WINDOWS_LOCK_SCREEN.md#只读登录预览)。恢复已断开的 RDP 会话时不提供登录预览，请按窗口提示验证 Windows 账户。

Windows 已解锁的本地控制台可用 `127.0.0.1`、`localhost` 或 `::1` 自连。只有实际环回连接通过后台身份核验后才免输识别码。局域网地址及其他网络地址仍需识别码。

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

[Version.cmake](Version.cmake) 统一配置发布版本和内部技术版本。发布版本由用户指定，内部技术版本按未发布批次合并评估。编译序号自动取当前 Git 提交的可达提交数。RDCP 和本地服务协议各自独立维护。详见[版本管理规则](.claude/memory/project_app_version_semver_rules.md)。

详见 [docs/CHANGELOG.md](docs/CHANGELOG.md)。
