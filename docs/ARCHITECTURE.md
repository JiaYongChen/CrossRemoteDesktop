# 架构文档

## 概述

UltraDesktop 是基于 Qt 6 的远程桌面应用。各平台共用客户端和 RDCP 协议。Windows 无人值守访问由独立系统服务提供，临时共享使用主程序内的服务端。Linux 和 macOS 也使用进程内服务端。

## 目录结构

```
src/
├── app/           应用壳（MainWindow, ConnectionDialog, SettingsDialog）
├── client/        客户端
│   ├── core/         核心数据结构（TripleBuffer, FrameSlot）
│   ├── decode/       解码器（TurboJPEG / NVJPEG / macOS ImageIO；VA-API 占位）
│   ├── managers/     解码工作线程
│   ├── network/      网络层（TcpClient, ConnectionManager, ServerTrustStore）
│   ├── session/      会话组装（RemoteDesktopSession, ProtocolSession, DecodePipeline）
│   └── window/       远程桌面窗口（ClientRemoteWindow, GLTextureViewport, CursorManager, ...）
├── common/        共享代码
│   ├── clipboard/    剪贴板管理
│   ├── config/       编译期常量 + 运行时配置 + 连接历史
│   ├── crypto/       凭据保护、密钥派生与证书生成
│   ├── data/         连接参数等共享数据结构（ConnectionParams）
│   ├── error/        统一错误类型 RdError
│   ├── logging/      日志分类（六棵一级分类树）
│   ├── network/      协议定义 + 消息编解码
│   ├── platform/     平台特定（AutoStartManager）
│   ├── theme/        图标加载 + 标题栏主题
│   └── threading/    线程管理 + 线程安全队列 + Worker 基类
├── core/
│   └── transfer/     文件传输
├── server/        服务端
│   ├── capture/      屏幕捕获（DXGI/PipeWire/ScreenCaptureKit 工厂）
│   ├── clienthandler/ 客户端连接处理 + 认证
│   ├── dataflow/     数据流结构 + 队列管理
│   ├── dataprocessing/ JPEG 编码工作线程
│   ├── listener/     TCP 监听器
│   ├── service/      服务编排门面
│   ├── session/      每客户端独立会话
│   └── simulator/    键盘/鼠标输入模拟（三平台）
├── ui/            Qt Designer .ui 文件
└── unattended/
    └── windows/   无人值守服务、会话 Agent、登录预览组件与服务管理脚本
```

Windows 无人值守组件由[独立的 CMake 目标](../src/unattended/windows/CMakeLists.txt)编译。主程序仅按需引用共享头，应用源码收集和翻译扫描跳过 `src/unattended/`。应用清单位于 [resources/windows/UltraDesktop.manifest](../resources/windows/UltraDesktop.manifest)。[packaging/windows/](../packaging/windows/) 管理构建安装版和便携版所需的脚本、安装操作与卸载入口。对应的[无人值守测试](../test/unattended/windows/)和[打包测试](../test/packaging/windows/)在 `test/` 下单独维护。

Linux PipeWire/VA-API 当前保留为显式禁用的 fail-closed 占位实现；macOS ScreenCaptureKit 与 ImageIO/CoreGraphics 已接入 CMake，但受第三方缓存缺口影响尚未完成目标平台验证。组件的可用性与已知限制以 [平台支持](PLATFORM_SUPPORT.md) 为准。

## 依赖注入链

以下列出主程序的客户端与进程内服务端。使用 Windows 无人值守服务时，`MainWindow` 创建 `UnattendedController` 与服务通信，不创建进程内服务端。[Service.cpp](../src/unattended/windows/Service.cpp) 实现独立服务，[Peer.h](../src/unattended/windows/Peer.h) 处理远程握手、认证与消息授权，[会话 Agent](../src/unattended/windows/Agent.cpp) 负责桌面采集及交互。

```
MainWindow
  ├── ThreadManager（线程生命周期管理）
  ├── QueueManager（捕获队列，Drain-to-Latest 语义）
  ├── ServerService（服务端门面）
  │     ├── TcpListener（TCP 监听 + Worker 线程）
  │     ├── CapturePipeline（屏幕捕获 + 帧广播）
  │     │     ├── ScreenCapture（平台工厂）
  │     │     └── FrameBroadcaster（订阅/广播）
  │     └── ServerSession × N（每客户端独立会话）
  │           ├── SessionQueuePair（私有队列对）
  │           ├── DataProcessingWorker（JPEG 编码线程）
  │           └── ClientHandlerWorker（网络发送线程）
  └── RemoteDesktopSession × N（客户端会话）
        ├── ConnectionManager（内部 TcpClient + TOFU 证书管理）
        ├── ProtocolSession（协议编解码 + 消息路由）
        ├── DecodePipeline（DecodeWorker + TripleBuffer）
        └── ClientRemoteWindow（QWidget + GL 视口）
```

## Windows 部署和数据隔离

[RuntimeProfile.h](../src/common/config/RuntimeProfile.h) 依据构建目标选择运行方式。所有版本均可作为控制端。主程序只选择一种被控方式，防止服务异常时意外开启另一条访问路径。

| 构建目标 | 被控方式 | 主程序数据目录 |
| --- | --- | --- |
| `ud_Installed` | 使用安装包部署的系统服务，检查失败时提示修复或升级 | `%LOCALAPPDATA%\UltraDesktop` |
| `ud_Portable` | 进程内临时共享 | 解压目录下的 `Data\` |
| `CrossRemoteDesktop` | 默认临时共享。仅当受保护的服务登记为开发部署且前端路径与本程序一致时使用开发服务 | `<项目根>/data/<配置小写>/windows/` |

[AppPaths.h](../src/common/config/AppPaths.h) 统一解析配置、身份、证书指纹和日志路径。安装版使用 Windows 当前用户的本地应用数据目录。开发程序的路径和数据路径由构建配置确定。`-B` 可以改变程序输出位置，数据仍固定在同一源码根目录。Linux 和 macOS 开发版分别使用 `data/<配置小写>/linux/` 和 `data/<配置小写>/macos/`，用户加密密钥仍由系统账户原目录提供。

[Windows 打包工具](../packaging/windows/)生成 x64 单文件安装版和便携 ZIP。安装程序 `ud_setup` 和卸载程序 `ud_uninstall` 采用原生 Win32 界面、静态 CRT 和统一的 [UD 图标](../resources/windows/app.ico)，运行维护工具无需安装 Qt 或调用 PowerShell。

[打包脚本](../packaging/windows/Package.ps1)将单卷 CAB、独立的 `UD1` 清单和两份 SHA-256 作为资源嵌入 `Setup.exe`。CAB 只使用编号文件名，目标路径来自[清单](../packaging/windows/common/Manifest.h)。安装时检查资源摘要、清单结构、目标区域、路径、文件长度及逐文件摘要。摘要用于检查载荷完整性，不能证明发布者身份。交互界面在用户确认后才请求管理员授权。批量部署见[安装参数](WINDOWS_LOCK_SCREEN.md#安装参数)。

[文件事务](../packaging/windows/common/Files.h)分别管理可选的主程序目录与固定的 `%ProgramFiles%\UltraDesktop-Service`。桌面程序及其父目录无需匹配指定的所有者或 ACL。维护期间持有目录句柄，拒绝重解析点和多重硬链接。服务从自己的目录加载 Agent、登录预览组件及运行库。服务程序、受保护的卸载副本和注册表仍核验权限。服务核验主程序时比对路径、目录标识和文件摘要。

[原生安装记录](../packaging/windows/common/Registration.h)位于 `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\UltraDesktop`，登记目录、文件清单、摘要、发布版本、四段内部版本和卸载入口。相同版本执行修复，较新版本升级，任一版本低于登记值时拒绝降级。目录内的 `uninstall.exe` 与系统卸载入口共用原生卸载逻辑。

运行方式本身不授予服务权限。系统服务独立核验调用进程、受信任的前端路径与摘要、Windows 用户和会话。核对用户识别码时，正式服务依据已验证的控制台用户令牌解析用户目录，开发服务核对登记的 `DevelopmentDataPath` 与前端配置。两者均不接受 IPC 调用者提供的任意文件路径。

| 服务 | 机器身份文件 | 授权记录 |
| --- | --- | --- |
| 正式 | `%ProgramData%\UltraDesktop-Service\identity.bin` | `HKLM\SOFTWARE\UltraDesktop\Unattended` |
| 开发 | `%ProgramData%\UltraDesktop-Development-Service\identity.bin` | `HKLM\SOFTWARE\UltraDesktop\Development` |

正式和开发服务新建身份目录时默认仅允许 SYSTEM 和管理员访问。[身份存储](../src/common/platform/ServiceIdentity.h)要求现有身份目录和 `identity.bin` 归 SYSTEM 或管理员组所有，不检查 DACL 模板，也不改写已有权限。服务核对固定路径，拒绝重解析点和多重硬链接，解密并比对证书及私钥。冲突时终止迁移，不覆盖现有身份。

旧服务身份遵循相同的路径和归属检查。已有写入或删除权限的账户仍可能改动或移除身份文件。开发服务仅从其自身的旧 `Data\service` 迁移。原生安装程序不接管独立旧服务、开发服务或归属不明的部署。

[服务事务](../packaging/windows/common/ServicePolicy.h)先核验当前部署并保存原状态，再停用受管服务。应用变更前重新核对服务和登录组件登记。安装过程会登记主程序及组件、启动服务，检查技术版本、通信和监听状态。发生错误时尝试停止新服务、还原受管文件、注册信息及原服务状态。服务启动错误和运行健康检查分开报告，详见[故障排查](WINDOWS_LOCK_SCREEN.md#服务启动和健康检查)。

同一台电脑只能部署一种服务。服务身份与原有注册表授权独立，卸载正式版或 `-undeploy` 时撤销对应授权，保留机器身份。旧服务身份只在核验对应部署后迁移，不能用另一种部署或用户目录的文件替代。

主程序在图形启动阶段核验同一用户、对应运行方式的旧位置，再由 [ProfileMigration.h](../src/common/config/ProfileMigration.h) 预检允许迁移的文件。Windows 既有用户数据沿用原权限。安装版及开发版的旧目录或待迁移文件归管理员组所有时，当前账户须能通过 DPAPI 验证同一目录中的旧识别码或设备身份。迁移只补齐缺失文件，已有等价数据保留原样，冲突或不安全的路径会使迁移停止。迁移保留源文件，全部成功后才写入 `profile-migration-v2.done`。终端查询提前退出，不触发迁移。手动导入旧配置仅合并选中的允许项，详见[数据目录与导入](WINDOWS_LOCK_SCREEN.md#数据目录与导入)。

从旧 MSI 迁移有独立的事务边界。核验旧产品并确认安装后，通过系统 `msiexec.exe /x {ProductCode} /qn /norestart` 保留个人数据并卸载旧版。卸载失败或返回 `3010`、`1641` 时停止。原生安装失败无法自动还原已经卸载的 MSI，用户可能需要重新授权。原生版本之间的升级和修复不执行这一步。

### 临时共享的边界

- [ServerService](../src/server/service/ServerService.cpp) 检查进程所在的交互会话是否活跃、已解锁、当前用户 SID 是否与进程匹配，以及普通输入桌面是否可用。临时共享允许当前活动的 RDP 桌面。它不跨会话跟随物理控制台。
- 使用 TLS 和识别码双向认证，环回连接也必须提供有效识别码。临时被控不提供系统服务免码自连或 Windows 登录预览。仅查看会话禁止输入、剪贴板同步和文件传输。
- 锁屏、用户切换或会话断开时，关闭监听、断开会话并停止捕获。桌面再次可用后重新监听，新连接需重新认证。端口冲突保留控制端能力，不改动其他监听者。完全退出时回收临时服务的连接和线程，隐藏到托盘仍保持运行。

## 数据管线（生产者-消费者）

### 进程内服务端管线

ScreenCapture → QueueManager(captureQueue) → FrameBroadcaster → [广播到各 Session] → SessionQueuePair.captureQueue → DataProcessingWorker（JPEG 编码）→ SessionQueuePair.processedQueue → ClientHandlerWorker（TCP 发送）

### 客户端管线

TcpClient 接收 → ProtocolSession 解码帧 → DecodePipeline → DecodeWorker（JPEG 解码到 TripleBuffer）→ GLTextureViewport（OpenGL 纹理渲染）

## 线程模型

所有工作线程继承 Worker 基类（`src/common/threading/Worker.h`）：
- 状态机：Stopped → Starting → Running ⇄ Paused → Stopping → Stopped
- 生命周期：initialize() → processTask() loop → cleanup()
- 统一由 ThreadManager 管理

主要线程：Main 线程（GUI）、TcpListener 线程、ScreenCapture 线程、DataProcessingWorker 线程、ClientHandlerWorker 线程、DecodeWorker 线程

## 网络协议（RDCP）

默认端口为 5921，传输使用 TLS 1.2 或更高版本。每帧保留 24 字节小端头部，包含魔数 `0x52444350`、类型、长度、载荷 CRC-32 和时间戳。CRC-32 仅检查数据完整性。

### 版本与兼容性

| 范围 | 维护位置 | 当前规则 |
|------|----------|----------|
| 发布版本 | [Version.cmake](../Version.cmake) 的 `ULTRADESKTOP_RELEASE_VERSION` | `1.0.0`，用于产品展示和 Windows 可执行文件的 `ProductVersion` |
| 技术版本 | [Version.cmake](../Version.cmake) 的 `ULTRADESKTOP_INTERNAL_VERSION` | `5.0.0`，通过 CMake 和 `APP_VERSION_STR` 传给 Qt、RDCP 握手及本机服务 |
| 完整内部版本 | [GenerateBuildVersion.cmake](../cmake/GenerateBuildVersion.cmake) | `5.0.0.N`，用于诊断和 Windows 可执行文件的 `FileVersion`。编译序号 `N` 取自 `git rev-list --count HEAD` |
| 远程通信 | [Rdcp.h](../src/common/network/Rdcp.h) | 双方使用相同的协议号（当前为 RDCP 4）且满足彼此的必要能力 |
| Windows 本机 IPC | [LocalProtocol.h](../src/unattended/windows/LocalProtocol.h) | `Unattended::ProtocolVersion` 保持为 2 |
| Windows 安装和更新 | [UpdatePolicy.h](../src/unattended/windows/UpdatePolicy.h)、[Registration.h](../packaging/windows/common/Registration.h)、[ServicePolicy.h](../packaging/windows/common/ServicePolicy.h) | 服务按三段技术版本判断兼容性，另行检查组件摘要和健康状态。原生安装维护还核验发布版本和四段内部版本，防止降级 |

历史帧头协议曾使用编号 3，后来取消了帧头版本字段。新版将协议号放入握手载荷，使用下一个编号 **4**。UltraDesktop **4.x** 是应用版本，缺少新版协商字段，不能与 RDCP 4 互通。旧格式和畸形握手均拒绝，不回退到旧认证流程。

握手中的 `appVersion` 只接受三段技术版本，最低安全版本为 `5.0.0`。发布版本和编译序号不参与协商。满足协议与安全要求时，技术版本 `5.0.0` 和 `5.1.2` 可以互通。协议不兼容或必要能力缺失时，即使技术版本相同也会拒绝连接。

### 握手载荷

[Protocol.h](../src/common/network/Protocol.h) 定义消息，[MessageCodec.cpp](../src/common/network/MessageCodec.cpp) 按下表顺序读写。整数使用小端序，字符串使用 `quint32` 字节长度前缀和 UTF-8 内容。每个标志为单字节 0 或 1。

| 消息 | 按发送顺序排列的字段 |
|------|----------------------|
| `VERSION_EXCHANGE`（0x0001） | `appVersion`、`clientName`、`clientOS`、协商字段、`viewOnly`、`userInitiated` |
| `VERSION_EXCHANGE_RESPONSE`（0x0002） | `appVersion`、`serverName`、`serverOS`、`iterations`、`keyLength`、`saltHex`、协商字段、`status`、`unattended` |

请求与响应共用 14 字节协商字段，依次为固定标记（`quint32`，`0x50434452`，小端字节为 `RDCP`）、`version`（`quint16`）、`supported` 和 `required`（各 `quint32`）。响应的 `status` 为 `quint8`，0 表示协商成功，1 表示格式异常，2 表示协议不兼容，3 表示缺少必要能力，4 表示应用低于最低安全版本。控制端还会独立验证响应，拒绝未知状态及无法安全解析的内容。

### 能力协商与认证

| 位（从 0 开始） | 能力 | 要求 |
|-----------------|------|------|
| 0 | 双向身份校验 | 必需 |
| 1 | 连接意图与仅查看约束 | 必需 |
| 2 | 桌面状态 | Windows 无人值守服务要求 |
| 3 | 剪贴板及文件传输 | 可选 |
| 4 | `WindowsLogin` | 已废弃，不协商 |
| 5 | 编码偏好 | 可选 |
| 6 | `NativeSignIn` | 已废弃，不协商 |
| 7 | `RdpRecovery` | 已废弃，不协商 |
| 8 | 物理控制台只读登录预览（`ConsolePreview`） | 可选，依赖第 2 位 `DesktopState` |

每端在 `supported` 中声明支持的能力，在 `required` 中声明必要能力。两端均须将第 0、1 位列为必需，Windows 无人值守服务还要求第 2 位。支持集合的交集必须覆盖双方所有必需位。无法识别的必需位导致拒绝，可选功能只在交集内启用。能力协商不能授予操作权限，功能仍受仅查看模式、共享设置和桌面状态等条件限制。

远程连接开始时，客户端保存本地信任记录的快照，用于检测并发修改。TLS 握手检查本次服务端证书的有效性，不把历史证书加入握手的信任列表。协议协商成功后，`AUTHENTICATION_REQUEST` 和 `AUTHENTICATION_RESPONSE` 完成识别码双向验证。双方证明使用不同的标签，均绑定本次 TLS 服务端证书的 SHA-256。

双向验证通过后，客户端复核当前证书仍与证明绑定的证书一致，再与该地址和端口的历史证书和指纹比对。首次连接保存证书，证书一致时沿用原记录，变更时自动更新。仅建立 TLS 连接或收到成功状态都不足以更新信任。

Windows 控制端为无人值守服务保存证书指纹，切回普通服务时也会同步已有指纹。提交指纹失败时尝试恢复原证书并拒绝连接。控制端不读取或提交旧版保存的 Windows 登录凭据，换证和删除历史也不会移除这些凭据。只有使用系统服务的前端在已解锁的本机控制台自连时，才使用独立的[后台身份核验](WINDOWS_LOCK_SCREEN.md#第一次使用)，不适用远程换证逻辑。

### 识别码校验与迁移

本机生成、远程输入、认证重试和历史记录使用相同的规则。识别码恰好 12 位，仅允许 ASCII 小写字母和数字，两者各至少一个，排除 `0`、`1` 和小写字母 `l`。校验完整原值，不截断、不去除空白、不转换大小写。RDCP 仍为 4，握手字段和双向认证证明的格式不变。此规则不适用于 Windows 登录密码。

- 新版图形界面启动时沿用合规识别码，遇到不合规的旧码时一次性迁移。识别码记录丢失、损坏或解密失败时可生成新码。主配置损坏、访问受限或读写失败时停止初始化。只读命令不执行迁移。
- Windows 服务通过本地 IPC 独立核验[迁移或恢复条件](WINDOWS_LOCK_SCREEN.md#升级与排查)，确认后新码才生效。普通端口同步不能替换已配置的识别码。
- `ConnectionHistory` 按目标地址和端口解密记住的识别码。可解密但不合规的旧码会被清除，其他连接参数保留。暂时无法解密的密文仅供原样写回，不进入连接参数或自动认证。

### Windows 物理控制台与只读登录预览

[Windows 服务](../src/unattended/windows/Service.cpp)跟随当前物理控制台。Windows 决定接回已有会话或新建会话，服务不会主动切换会话、注销用户或断开 RDP。控制台变化后，服务停止原 Agent、清除预览并重新核对已解锁用户的 SID 与桌面授权。无论会话 ID 是否变化，只有同一授权用户的控制台桌面可进入 `Ready`，也不会沿用旧会话的输入或剪贴板订阅。

RDCP 4 为预览单独定义 `ConsolePreview = 1u << 8`，由 Windows 控制端和 Windows 服务声明。协商时先排除旧的第 4、6、7 位，若缺少 `DesktopState` 则同时排除预览位，再校验必要能力。要求已废弃能力的连接会被拒绝。与未协商预览的兼容旧端互连时，登录前只交换基本桌面状态，等待 `Ready`。所有连接均禁止收发旧版 `LOGIN_*` 消息。

- [Peer.h](../src/unattended/windows/Peer.h) 仅允许主动发起、已通过识别码认证、协商了预览的非自连连接查看登录画面。服务同时最多向一个连接提供预览。仅查看模式可用，后台重连不继承预览权限。
- 未解锁时，物理控制台须无人登录或是同一授权用户锁屏。存在活动 RDP、其他活跃用户或身份不明、未经授权的已断开用户时，服务暂停预览。控制台解锁后重新按当前用户的 SID 核对授权。
- `UltraDesktopCredentialProvider.dll` 仅提供系统允许绘制的 `LogonUI` 主窗口画面，不处理密码，不枚举或提交凭据。服务用 `SCREEN_DATA` 发送预览，沿用 `DESKTOP_STATE` 的 `NativeSignIn` 状态值。此状态值与已废弃的同名能力位彼此独立。预览不可用时可报告 `NativeUnavailable`，不能继续显示旧桌面帧。
- 本轮登录检测到本地输入后停止预览。预览期间禁止向安全桌面注入键鼠，剪贴板和文件共享保持停用。Windows 本身负责登录验证。详见[只读登录预览](WINDOWS_LOCK_SCREEN.md#只读登录预览)。

### 消息类型

| 范围 | 用途 |
|------|------|
| `0x00xx` | 版本交换、认证、`ENCODE_PREFS`、`DESKTOP_STATE`。保留旧 `LOGIN_*` 编号，禁用相关消息 |
| `0x10xx` | `SCREEN_DATA`、`CURSOR_SHAPE` |
| `0x20xx` | `MOUSE_EVENT`、`KEYBOARD_EVENT` |
| `0x30xx` | `CLIPBOARD_DATA`、`CLIPBOARD_SUBSCRIBE` 及 `CLIPBOARD_FILE_*` |
| `0x40xx` | `FILE_TRANSFER_*` 分块文件传输 |
| `0xF0xx` | `HEARTBEAT`、`HEARTBEAT_RESPONSE` |

## 错误处理

统一错误类型 RdError（code + message + source + timestampMs），所有错误信号使用 const RdError& 参数。协议预期结果通过语义化信号表达，不使用 ErrorCode。
