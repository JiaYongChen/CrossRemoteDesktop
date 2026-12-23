# UltraDesktop（极域桌面）

[![最新发布版本][release-badge]](https://github.com/JiaYongChen/CrossRemoteDesktop/releases/latest)　**[Windows x64 安装版（EXE）][windows-setup]** · **[Windows x64 便携版（ZIP）][windows-portable]**

<!-- release-links:start -->
[release-badge]: https://img.shields.io/badge/Latest-v1.0.1-0969DA?logo=github&logoColor=white
[windows-setup]: https://github.com/JiaYongChen/CrossRemoteDesktop/releases/download/v1.0.1/UltraDesktop-1.0.1-Windows-x64-Setup.exe
[windows-portable]: https://github.com/JiaYongChen/CrossRemoteDesktop/releases/download/v1.0.1/UltraDesktop-1.0.1-Windows-x64-Portable.zip
<!-- release-links:end -->

跨平台远程桌面应用。Windows 安装版支持开机无人值守，便携版可临时共享当前桌面。Linux 和 macOS 在主程序内运行服务端。

## 版本兼容性

UltraDesktop 使用 **RDCP 4**。运行 `UltraDesktop.exe --version` 可查看发布版本和带 Git 编译序号的完整内部版本。控制端和被控端可以运行不同的技术小版本或修订版本。双方需要支持同一通信协议、具备对方要求的必要能力，并达到最低安全技术版本（当前为 5.0.0）。可选功能仅在双方均支持且获得授权时启用。

**旧版 UltraDesktop 4.x 无法连接新版。** 请升级仍在使用 4.x 的电脑。Windows 无人值守服务通过安装程序升级。详见 [RDCP 协商规则](docs/ARCHITECTURE.md#版本与兼容性)。

## Windows 版本选择

| 需要 | 选择 | 主程序完全退出后 |
| --- | --- | --- |
| 开机可连接、锁屏时等待登录、查看系统允许的原生登录画面 | [下载安装版（EXE）][windows-setup]，双击运行并按 Windows 提示授权 | 系统服务继续运行 |
| 控制其他电脑，或临时共享已解锁的桌面 | [下载便携版（ZIP）][windows-portable]，完整解压到自己的可写目录，运行 `UltraDesktop.exe` | 断开临时连接，释放端口 |
| 从源码调试 | 常规 Debug、Release 构建均为开发版，默认使用临时被控。测试系统服务时[显式部署](docs/BUILD.md#开发服务) | 默认停止，显式部署的服务继续运行 |

主程序默认安装到 `%ProgramFiles%\UltraDesktop`，首次安装也可填写 `E:\Program Files\UltraDesktop` 等本地专属目录，无需提前创建。安装程序会[核验路径并保护新目录](docs/WINDOWS_LOCK_SCREEN.md#安装升级和修复)，不按所有者或权限列表筛选桌面程序目录及其父目录，也不改动已有权限。已有写权限的账户可能改动程序文件，多人共用的电脑建议使用默认位置。升级沿用原主程序目录。

无人值守服务、桌面代理和登录预览组件固定安装在 `%ProgramFiles%\UltraDesktop-Service`，使用独立运行库。即使把主程序安装在其他磁盘，服务组件仍由系统目录的权限保护。

安装版只需下载一个 EXE。确认目录后按 Windows 提示授权。原生安装版重运行同版安装包可修复，运行新版可升级。批量部署见[安装参数](docs/WINDOWS_LOCK_SCREEN.md#安装参数)。

**从旧 MSI 迁移前，请保留原安装包和独立登录方式。** 新版会先核验并卸载旧 MSI，保留个人数据。若提示重启，请重启后重新运行安装包。后续安装失败无法自动还原已卸载的旧版，安装完成后可能需要重新授权。独立旧服务或开发服务请先[使用原工具移除](docs/WINDOWS_LOCK_SCREEN.md#安装升级和修复)。

可通过 Windows 设置或安装目录中的 `uninstall.exe` [卸载](docs/WINDOWS_LOCK_SCREEN.md#卸载)。默认保留个人数据，只有主动勾选「同时删除个人数据」才会清理当前用户的已知应用文件。

三种版本都能主动连接其他电脑。**最小化或关闭到托盘仍在运行。** 要停止临时共享，请在托盘菜单选择「退出」。锁屏、切换用户或断开所在 RDP 会话时，临时被控关闭连接并停止监听。回到同一已解锁会话后恢复监听，需要重新连接。若端口已被其他程序或正式服务占用，可继续控制其他电脑，或在「应用程序设置 → 通信」为临时被控选择其他端口。

在「应用程序设置」中可打开当前版本的数据目录，或[选择性导入旧配置](docs/WINDOWS_LOCK_SCREEN.md#数据目录与导入)。升级后首次打开安装版或开发版时，只迁移经核验属于当前用户和对应版本的旧数据，保留原件，遇到冲突停止。终端查询不执行迁移。

Windows 各版本沿用已有用户和服务数据的访问权限，不要求匹配固定的权限模板，也不再提示修复权限。请确保运行账户能正常读写，并避免向不受信任的账户开放写入权限。

| 用途 | 数据位置 |
| --- | --- |
| Windows 安装版 | `%LOCALAPPDATA%\UltraDesktop`，按当前账户隔离 |
| Windows 便携版 | `<解压目录>\Data` |
| 源码开发版 | `<项目根>/data/<配置小写>/<平台>/`，例如 `data/debug/windows/` |
| Windows 正式服务身份 | `%ProgramData%\UltraDesktop-Service` |
| Windows 开发服务身份 | `%ProgramData%\UltraDesktop-Development-Service` |

开发程序仍输出到 `bin/`。使用 [`-B` 自定义构建根](docs/BUILD.md#构建目录与迁移)时，程序移到该路径下的 `bin/`，同一项目的同一配置和平台继续使用原数据。正式与开发服务分别保存授权。分发或复制程序时，请勿打包个人数据、服务身份或备份。

## 功能

- **屏幕共享**：实时捕获桌面并通过 JPEG 编码传输
- **远程控制**：键盘/鼠标事件转发，支持仅查看模式
- Windows 无人值守服务通过 Agent 采集控制台桌面，便携版和默认开发版直接采集当前已解锁的用户桌面
- **连接认证**：TLS 加密，使用被控端识别码完成双向验证，后续连接检查服务端证书是否变化
- **剪贴板同步**：双向同步文本和图片
- **光标同步**：远程光标形状实时显示
- **全屏模式**：浮动工具栏 + 缩放控制
- **连接历史**：搜索 + 编辑 + 一键重连
- **深色/浅色主题**
- **系统托盘**：最小化到托盘 + 托盘菜单
- **国际化**：中文 / English
- **开机自启**：Windows 安装版 / macOS / Linux

## 平台支持

| 功能 | Windows | Linux | macOS |
|------|:-------:|:-----:|:-----:|
| 屏幕捕获 | 本地控制台 GDI 或进程内临时捕获 | ✅ Qt QScreen；PipeWire 已禁用 | ⚠️ ScreenCaptureKit → Qt QScreen，待验证 |
| JPEG 解码 | ✅ NVJPEG → TurboJPEG | ✅ TurboJPEG；VA-API 已禁用 | ⚠️ ImageIO/CoreGraphics → TurboJPEG，待验证 |
| 输入模拟 | ✅ SendInput | ✅ X11/XTest | ⚠️ CGEvent 源码存在，未整体验证 |

> 当前 Windows x64 与 Linux x64 的第三方缓存完整；Linux 已验证的基线使用 Qt QScreen 捕获和 CPU TurboJPEG 解码。macOS 的 Objective-C++、ScreenCaptureKit 与 ImageIO/CoreGraphics 已接入 CMake，但第三方缓存仍不完整，暂不能完成整项目构建或真机验证。详见 [平台支持](docs/PLATFORM_SUPPORT.md) 与 [构建指南](docs/BUILD.md#macos)。

## 快速开始

### 服务端（被控端）

1. Windows 请按上表选择版本，首次使用无人值守服务时，在已解锁的本机控制台运行安装目录中的 `UltraDesktop.exe` 完成配置。便携版直接运行解压后的程序。Linux 和 macOS 沿用进程内服务。
2. 在主窗口查看或复制「本机识别码」。首次使用时自动生成 12 位随机码，仅含 ASCII 小写字母和数字，两类字符各至少一个，排除 `0`、`1` 和小写字母 `l`。识别码始终单行明文显示，请只提供给可信用户，截图或共享屏幕时注意遮挡。
3. 主窗口不显示本机地址，请在系统网络设置中查看 IP 地址。「应用程序设置 → 通信」仅可调整监听端口（默认 5921），实际端口以状态栏为准。识别码不能手动修改，恢复默认值也会保留原码。

无人值守服务升级后，请用原账户启动安装版。新码须经系统服务核验并确认后才生效，可[查询服务状态](#查询-windows-服务状态)。详见[升级与排查](docs/WINDOWS_LOCK_SCREEN.md#升级与排查)。

安装版常规页的开机自动启动只控制主程序。便携版和开发版主程序不设置开机自启动。显式部署的开发服务随 Windows 启动。

Windows 无人值守服务默认[跟随当前物理控制台](docs/WINDOWS_LOCK_SCREEN.md#物理控制台与-rdp)，不会主动切换会话、注销用户或断开 Windows 远程桌面（RDP）。断开 RDP 后，由 Windows 决定下次登录时接回原桌面还是新建桌面。服务仅共享已解锁且属于同一授权用户的控制台桌面。

### 查询 Windows 服务状态

在安装版或已显式部署服务的开发版程序目录中打开 PowerShell 或 CMD。便携版与未部署的开发版返回退出码 `8`，不报告其他版本的服务状态。

~~~powershell
.\UltraDesktop.exe --service-status
~~~

报告列出安装和运行状态，分别显示应用发布版本、应用完整内部版本、已安装服务文件版本及运行中服务报告的三段技术版本。服务能确认实际监听端口时也会显示端口。查询不会显示识别码或触发同步。识别码同步结果仅通过[退出码](docs/WINDOWS_LOCK_SCREEN.md#在终端只读查询服务状态)返回，可在 PowerShell 中查看 `$LASTEXITCODE`，或在 CMD 中执行 `echo %ERRORLEVEL%`。

### 在本机终端查看识别码

在被控电脑上，用首次生成或迁移识别码的用户账户打开 PowerShell 或 CMD，在要查询的版本所在目录运行以下命令。

~~~powershell
.\UltraDesktop.exe --show-access-code
~~~

成功时只输出一行本机识别码。主窗口打开或关闭均可查询。命令只读，不执行迁移。若已保存的识别码不符合新规则，命令返回退出码 `6`，请先启动新版主程序。识别码会以明文显示，请避免在共享、录屏或记录输出的终端中执行。用 `--help` 查看参数，详见[只读查询及退出码](docs/WINDOWS_LOCK_SCREEN.md#在终端只读查询本机识别码)。

### 客户端（控制端）

1. 点击「新建连接」，输入目标 IP 地址或主机名及端口。
2. 输入被控端的 12 位识别码，按需勾选「记住此设备的识别码」，点击「连接」。多台控制端可分别使用同一个识别码，无需逐台配对。历史记录中可解密但不符合规则的旧码会被清除，地址和连接选项保留。重新输入后，验证成功才会记住新码。
3. Windows 被控端已解锁且桌面已授权时直接进入。仅查看连接禁用键鼠输入、剪贴板和文件传输。若使用无人值守服务且系统要求登录，请在被控电脑前或通过独立授权的控制台，在 Windows 原生登录界面按系统提供的方式验证身份。可用方式可能包括 PIN、本地账户密码或微软账户。UltraDesktop 不接收或提交 Windows 登录凭据。

从 Windows 控制端主动连接无人值守服务并通过认证后，若双方支持且系统允许，可看到[只读登录预览](docs/WINDOWS_LOCK_SCREEN.md#只读登录预览)，仅查看模式也适用。预览中不能点击或键入，本地开始输入后预览停止。没有预览时可保持连接，等待授权桌面就绪。

Windows 无人值守服务允许已解锁的本地控制台用 `127.0.0.1`、`localhost` 或 `::1` 自连。只有实际环回连接通过后台身份核验后才免输识别码。临时被控即使使用环回地址也需要识别码。

## 构建

```bash
# Linux
./build.sh --run-tests
```

```powershell
# Windows PowerShell 5.1 / PowerShell 7
./build.ps1 -run-tests
./build.ps1 -package All
```

只支持 Debug 和 Release，默认 Debug。每个平台共用一份多配置工程和缓存，位于 `build/<平台>/`。Windows 使用 Visual Studio，Linux 使用 Ninja Multi-Config，macOS 使用 Xcode。开发程序按配置放在 `bin/<配置小写>/<平台>/`，用户数据保留在项目的 `data/<配置小写>/<平台>/`。Windows 默认运行 `.\bin\debug\windows\UltraDesktop.exe`，Release 运行 `.\bin\release\windows\UltraDesktop.exe`。Release 调试符号单独保存在 `build/<平台>/symbols/release/`，不包含在发布包内。

`-package All` 将单文件安装 EXE、便携 ZIP 和 `SHA256SUMS.txt` 写入项目根目录下的 `distribute/windows/`。只需安装包时使用 `-package Installer`。详见 [Windows 发布包](docs/BUILD.md#windows-发布包)和[构建目录与迁移](docs/BUILD.md#构建目录与迁移)。

`build.sh` 的命令行与路径处理兼容 macOS/Bash 3.2；当前仍需先补齐对应架构的第三方缓存，才能在 macOS 上完成构建和验证。

详见 [docs/BUILD.md](docs/BUILD.md)。

## 架构

源码按功能模块组织，平台实现放在相应模块下。Windows [无人值守组件](src/unattended/windows/)独立编译，[安装与打包工具](packaging/windows/)负责生成内嵌 CAB 和文件清单的原生 Win32 安装 EXE 和便携 ZIP。对应的测试位于 [test/unattended/windows/](test/unattended/windows/) 和 [test/packaging/windows/](test/packaging/windows/)。详见[架构文档](docs/ARCHITECTURE.md)。

## 变更日志

[Version.cmake](Version.cmake) 统一配置发布版本和内部技术版本。发布版本由用户指定，内部技术版本按未发布批次合并评估。编译序号自动取当前 Git 提交的可达提交数。RDCP 和本地服务协议各自独立维护。详见[版本管理规则](.claude/memory/project_app_version_semver_rules.md)。

详见 [docs/CHANGELOG.md](docs/CHANGELOG.md)。
