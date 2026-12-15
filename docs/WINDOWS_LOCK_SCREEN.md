# Windows 锁屏与登录界面远控实施方案

本文是实施方案。当前普通桌面程序尚未实现锁屏登录界面远控。2.0.5 的 RGB 行跨度修复属于独立缺陷修复，不表示已具备本方案能力。

## 目标与现有边界

目标：CandY 锁屏或重启进入 Windows 登录界面后，已通过 UltraDesktop 认证的控制端仍能看到当前登录界面，发送键鼠输入，使用 Windows 自身的登录流程进入用户桌面，并保持远程连接。

当前 `MainWindow → ServerService → CapturePipeline` 的捕获进程位于启动者的 Windows 会话和桌面中。只检测 RDP、改用 GDI 或提权运行 GUI，都不足以作为完整的锁屏支持实现。DXGI 明确存在安全桌面的访问权限要求，服务也与交互会话隔离：[DuplicateOutput](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/nf-dxgi1_2-idxgioutput1-duplicateoutput)、[Interactive Services](https://learn.microsoft.com/en-us/windows/win32/services/interactive-services)。

## 推荐进程结构

```text
控制端 UltraDesktop.exe
  └─ RDCP / TLS → UltraDesktopService.exe（Windows 服务，LocalSystem）
                    ├─ 认证、证书、TcpListener、ServerSession、JPEG 编码与广播
                    ├─ WindowsSessionBroker（会话和桌面生命周期）
                    └─ 受限本机 IPC → UltraDesktopAgent.exe（目标 Session / Desktop）
                                       ├─ 屏幕捕获
                                       └─ 键鼠输入

本机 UltraDesktop.exe（普通用户 GUI）
  └─ 本机 IPC → 服务状态与配置；客户端功能仍保留在 GUI 中
```

服务持有唯一的 5921 监听端口，认证和网络连接不随用户锁屏、注销或采集进程重建而退出。服务模式下 GUI 不再启动第二个监听器。

复用 `ServerService` 前先抽离对 GUI 剪贴板和用户目录的直接依赖：系统服务使用 `QCoreApplication`，剪贴板监听与用户会话文件访问放在用户 Agent 中，服务只做已授权消息路由。登录/安全桌面 Agent 不启用这些用户桌面功能。

`Agent` 是短生命周期的会话采集进程。服务为选定的交互会话创建它，并明确绑定用户桌面或当前可访问的登录/安全桌面。不能让 Session 0 服务直接沿用 `GetDC(nullptr)` 捕获用户屏幕。

## 模块与接口

| 建议模块 | 职责 |
|---|---|
| `WindowsServiceHost` | SCM 服务入口、启动/停止、会话变更通知、服务恢复 |
| `WindowsSessionBroker` | 枚举会话，选择目标 SessionId，识别桌面变化，管理 Agent |
| `AgentLauncher` | 准备适用的令牌、会话和桌面，创建受控 Agent，检查启动结果 |
| `AgentFrameSource` | 将 Agent 输出接入现有 `CapturedFrame → FrameBroadcaster → ServerSession` 管线 |
| `AgentInputSink` | 将已授权输入发送给同一会话、同一采集代次的 Agent |
| `DesktopState` | 向控制端报告登录界面、用户桌面、切换中、断开和采集失败 |

核心组件继续通过构造函数注入。Windows 模块仅在 Windows 构建；Linux/macOS 保留当前进程内捕获路径。

服务会话通知使用 `HandlerEx` 的 `SERVICE_CONTROL_SESSIONCHANGE`，配合 WTS 查询获取初始状态；普通桌面模式使用 `WTSRegisterSessionNotification`。关注连接、断开、登录、注销、锁定、解锁、桌面就绪事件，同时处理桌面切换和显示模式变化。事件不是首帧成功的替代条件：[WM_WTSSESSION_CHANGE](https://learn.microsoft.com/en-us/windows/win32/termserv/wm-wtssession-change)。

## 会话选择与桌面切换

1. 明确区分物理控制台会话与 RDP 会话。默认无人值守目标为当前控制台；连接已有 RDP 会话时必须明确选择目标会话，不能仅凭进程当前 SessionId 或用户名猜测。
2. 服务启动即查询会话与桌面状态，覆盖开机尚无人登录的情况，不能只等待未来的解锁事件。
3. 使用匹配目标会话、具备所需权限的令牌启动 Agent。`CreateProcessAsUser` 的目标会话取决于令牌，桌面需要明确指定。尚无人登录时，不能依赖一定能取得已登录用户令牌。具体令牌与安全桌面访问须先做目标 Windows 版本原型验证：[CreateProcessAsUser](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-createprocessasuserw)。
4. Agent 在初始化 Qt/窗口/钩子之前绑定目标桌面。桌面切换优先重建 Agent；不要让已创建窗口或钩子的 GUI 线程直接调用 `SetThreadDesktop` 切换：[SetThreadDesktop](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setthreaddesktop)。
5. 每次切换递增采集代次，丢弃旧代次的捕获帧、异步编码结果和输入。清空服务端缓存及控制端旧画面，在新 Agent 提交有效首帧后恢复显示。
6. 重建采用有界退避，输出明确失败原因；桌面静止、真实黑色内容均不能作为锁屏判断依据。

状态应分别表示 `SessionDisconnected`、`DesktopSwitching`、`LoginDesktop`、`UserDesktop`、`CaptureUnavailable`。锁定与“无法采集”不是同一个状态：服务模式的目标恰恰是锁定时仍能采集登录桌面。

## IPC、配置和输入

- 帧 IPC 使用受限命名管道配合共享内存/事件，描述 SessionId、采集代次、帧序号、尺寸、像素格式、行跨度与有效长度。校验长度、代次和进程身份后才进入已有编码队列。
- Agent 可执行文件路径固定在安装目录；IPC 不接受任意可执行路径、桌面路径或令牌作为客户端指令。网络认证通过后，服务才允许控制端订阅画面和转发输入。
- 远程控制授权与 Windows 登录分别验证。Windows 密码/PIN 由 Windows 登录界面处理；服务不持久化或记录这些输入，锁屏界面禁用剪贴板和文件传输。
- `SendInput` 必须由匹配桌面与权限的 Agent 执行，并检查实际注入数量。需要 Ctrl+Alt+Delete 时使用服务端 `SendSAS` 路径和适用的系统策略，不能把三个普通按键注入当作等价实现；策略不满足时向客户端报告：[SendSAS](https://learn.microsoft.com/en-us/windows/win32/api/sas/nf-sas-sendsas)。
- 服务配置、证书和运行日志采用系统级目录与访问权限；从 GUI 模式迁移现有证书要保留服务端身份，避免无故触发客户端 TOFU 身份变化。

## 协议与发布

新增桌面状态及必要的会话/SAS 控制消息，接入 `ProtocolSession` 和远程窗口状态层。TCP 连接、应用认证、桌面状态、首帧就绪分别表达；切换期间保持心跳，清楚显示“正在切换到 Windows 登录界面”等提示。

协议变更按项目当前规则升级主版本，两端同步更新。2.0.5 行跨度修复无线上格式变更，单独按 patch 发布。

服务/Agent 由 Windows 安装流程部署，提供安装、升级、停止、卸载和失败回滚；安装流程显式获得管理员授权。方案验证阶段不自动安装系统服务或修改登录策略。

## 实施顺序与验收

| 阶段 | 交付与验收 |
|---|---|
| 1. 原型验证 | 在目标 Windows 机器以服务启动目标会话 Agent；普通桌面、Win+L 登录桌面均能取得真实图像并完成输入验证 |
| 2. 服务与 IPC | TLS 连接跨锁屏保持；Agent 崩溃后有界重启；拒绝错误会话、错误代次和无权 IPC 客户端 |
| 3. 状态与输入闭环 | 登录界面输入、SAS、解锁、桌面切换正确，旧帧与旧输入不串到新桌面 |
| 4. 安装与无人值守 | GUI 关闭后仍可连；重启后尚未登录也能看到登录界面；升级和卸载可恢复 |
| 5. 真机回归 | 控制台/RDP、锁定/解锁、断开/重连、注销/重新登录、显示器关闭、分辨率变化、多客户端 |

特别验收：从锁屏界面完成 Windows 登录后，无需重新启动 UltraDesktop、重新输入 UltraDesktop 凭据或重新建立 TLS，即可看到并控制用户桌面。无可用图形输出时须报告具体状态；是否需要虚拟显示驱动，应由原型阶段的显示器关闭测试决定。
