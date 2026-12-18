# 架构文档

## 概述

UltraDesktop 是基于 Qt 6 的远程桌面应用。各平台共用客户端和 RDCP 协议。Windows 使用独立的无人值守系统服务，Linux 和 macOS 将服务端集成在主程序中。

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
├── server/        服务端
│   ├── capture/      屏幕捕获（DXGI/PipeWire/ScreenCaptureKit 工厂）
│   ├── clienthandler/ 客户端连接处理 + 认证
│   ├── dataflow/     数据流结构 + 队列管理
│   ├── dataprocessing/ JPEG 编码工作线程
│   ├── listener/     TCP 监听器
│   ├── service/      服务编排门面
│   ├── session/      每客户端独立会话
│   └── simulator/    键盘/鼠标输入模拟（三平台）
└── ui/            Qt Designer .ui 文件
```

Linux PipeWire/VA-API 当前保留为显式禁用的 fail-closed 占位实现；macOS ScreenCaptureKit 与 ImageIO/CoreGraphics 已接入 CMake，但受第三方缓存缺口影响尚未完成目标平台验证。组件的可用性与已知限制以 [平台支持](PLATFORM_SUPPORT.md) 为准。

## 依赖注入链

以下列出主程序的客户端与进程内服务端。Windows 的服务端由 `windows/unattended/Service.cpp` 单独启动，`Peer.h` 处理远程握手、认证与消息授权，会话 Agent 负责桌面采集及交互。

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
| Windows 本机 IPC | [LocalProtocol.h](../windows/unattended/LocalProtocol.h) | `Unattended::ProtocolVersion` 保持为 2 |
| Windows 安装和更新 | [UpdatePolicy.h](../windows/unattended/UpdatePolicy.h)、[ServiceHealth.h](../windows/unattended/ServiceHealth.h) | 按三段技术版本判断降级，另行检查组件摘要和服务健康状态 |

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
| 4 | Windows 登录 | 可选 |
| 5 | 编码偏好 | 可选 |
| 6 | 原生登录预览与取消登录挑战（`NativeSignIn`） | 可选，依赖第 2、4 位 |
| 7 | 恢复已断开的 Windows RDP 会话（`RdpRecovery`） | 可选，依赖第 2、4、6 位 |

每端在 `supported` 中声明支持的能力，在 `required` 中声明必要能力。两端均须将第 0、1 位列为必需，Windows 无人值守服务还要求第 2 位。支持集合的交集必须覆盖双方所有必需位。无法识别的必需位导致拒绝，可选功能只在交集内启用。能力协商不能授予操作权限，功能仍受仅查看模式、共享设置和桌面状态等条件限制。

远程连接开始时，客户端保存本地信任记录的快照，用于检测并发修改。TLS 握手检查本次服务端证书的有效性，不把历史证书加入握手的信任列表。协议协商成功后，`AUTHENTICATION_REQUEST` 和 `AUTHENTICATION_RESPONSE` 完成识别码双向验证。双方证明使用不同的标签，均绑定本次 TLS 服务端证书的 SHA-256。

双向验证通过后，客户端复核当前证书仍与证明绑定的证书一致，再与该地址和端口的历史证书和指纹比对。首次连接保存证书，证书一致时沿用原记录，变更时自动更新。仅建立 TLS 连接或收到成功状态都不足以更新信任。

Windows 控制端为无人值守服务保存证书指纹，切回普通服务时也会同步已有指纹。提交指纹失败时尝试恢复原证书并拒绝连接。Windows 登录凭据按地址、端口和已验证的证书指纹隔离，只有认证完成且需要登录时才会使用。已解锁的本机环回连接使用独立的[后台身份核验](WINDOWS_LOCK_SCREEN.md)，不适用远程换证逻辑。

### 识别码校验与迁移

本机生成、远程输入、认证重试和历史记录使用相同的规则。识别码恰好 12 位，仅允许 ASCII 小写字母和数字，两者各至少一个，排除 `0`、`1` 和小写字母 `l`。校验完整原值，不截断、不去除空白、不转换大小写。RDCP 仍为 4，握手字段和双向认证证明的格式不变。此规则不适用于 Windows 登录密码。

- 新版图形界面启动时沿用合规识别码，遇到不合规的旧码时一次性迁移。识别码记录丢失、损坏或解密失败时可生成新码。主配置损坏、访问受限或读写失败时停止初始化。只读命令不执行迁移。
- Windows 服务通过本地 IPC 独立核验[迁移或恢复条件](WINDOWS_LOCK_SCREEN.md#升级与排查)，确认后新码才生效。普通端口同步不能替换已配置的识别码。
- `ConnectionHistory` 按目标地址和端口解密历史凭据。可解密但不合规的旧码会被清除，其他连接参数保留。暂时无法解密的密文仅供原样写回，不进入连接参数或自动认证。

### Windows 登录预览与取消

RDCP 4 的 `NativeSignIn` 依赖 `DesktopState` 和 `WindowsLogin`。没有协商该能力时不发送预览状态或 `LOGIN_CANCEL`，已协商的 Windows 凭据登录仍可独立使用。沿用主程序、系统服务、会话 Agent 和凭据提供程序四个组件，工具栏不变。

- 仅允许通过识别码认证、主动发起且获准登录的 Windows 远程连接查看预览。服务再次核验物理控制台，限无人登录或已授权的同一用户锁屏。后台重连、本机自连和其他用户的会话不能继承此权限。
- 仅尝试获取系统允许 `LogonUI` 主窗口绘制的内容。可用时通过 `SCREEN_DATA` 发送只读预览，并以 `DESKTOP_STATE` 的 `NativeSignIn` 标记。不可用时以 `NativeUnavailable` 提示，不能沿用旧桌面帧。预览期间禁止向安全桌面注入键鼠，剪贴板和文件共享保持停用。具体限制见[只读登录预览](WINDOWS_LOCK_SCREEN.md#只读登录预览)。
- `LOGIN_CANCEL`（`0x000B`）只携带本次 32 字节挑战，只能撤销本连接尚未提交的登录请求。取消后保持连接，已提交给 Windows 的登录不受影响。仅当用户点击手动登录时，控制端才通过 `LOGIN_REQUEST`（`0x000C`）引用已撤销的挑战。服务核验同一连接、会话与挑战后签发一次新挑战，必须由用户重新输入。登录凭据仍经原有 `LOGIN_ENVELOPE` 和凭据提供程序处理。保存的凭据仅在主动连接初次需要登录时，经 3 秒可取消倒计时提交一次。

### 恢复已断开的 RDP 会话

仅当 Windows 控制端和服务协商了 `RdpRecovery`，且主动发起的远程连接已通过识别码验证并获准登录和控制时，服务才会尝试恢复。未协商时沿用原有桌面状态。后台重连、本机自连和仅查看连接均不触发恢复。

1. [RdpRecovery.h](../windows/unattended/RdpRecovery.h) 通过 Windows 会话信息和事件核验空闲物理控制台及唯一的 RDP 用户会话。用户 SID 必须匹配已有桌面授权。会话仍在使用时只报告 `RdpActive`，不主动断开。若协议字段在断开后丢失，须有同一服务进程观察到的对应 RDP 连接和断开证据。
2. 确认已断开后，[服务](../windows/unattended/Service.cpp) 发送 `RdpRecovering` 和一次性 `LOGIN_CHALLENGE`，复用 Windows 凭据提供程序完成登录，不发送登录预览。提交前再次核对来源会话、控制台及本地账户 SID。
3. 提交后须收到登录成功回执，以及原会话的登录、解锁或控制台连接事件。物理控制台已解锁且会话 ID、SID 和登录时间均与原会话相符后，服务才确认恢复。若用户在提交前自行解锁了原桌面，服务撤销挑战，不回报凭据登录成功。恢复不改写桌面授权。无法确认原会话时报告 `RdpFailed`，该连接不能转而查看同一账户的新桌面。

### 消息类型

| 范围 | 用途 |
|------|------|
| `0x00xx` | 版本交换、认证、`ENCODE_PREFS`、`DESKTOP_STATE` 及 `LOGIN_*` |
| `0x10xx` | `SCREEN_DATA`、`CURSOR_SHAPE` |
| `0x20xx` | `MOUSE_EVENT`、`KEYBOARD_EVENT` |
| `0x30xx` | `CLIPBOARD_DATA`、`CLIPBOARD_SUBSCRIBE` 及 `CLIPBOARD_FILE_*` |
| `0x40xx` | `FILE_TRANSFER_*` 分块文件传输 |
| `0xF0xx` | `HEARTBEAT`、`HEARTBEAT_RESPONSE` |

## 错误处理

统一错误类型 RdError（code + message + source + timestampMs），所有错误信号使用 const RdError& 参数。协议预期结果通过语义化信号表达，不使用 ErrorCode。
