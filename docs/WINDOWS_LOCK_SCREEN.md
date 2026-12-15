# Windows 锁屏与登录界面远控实施方案

3.0.0 已加入可选的 Windows x64 无人值守原型。安装和绑定都需要受控电脑的本地管理员明确操作。只编译或启动 UltraDesktop.exe 不会修改系统登录配置。普通桌面模式仍只能访问运行程序的交互桌面。

## 当前可测试范围

- 一个服务实例只接受一个已配对的 Windows 控制端身份，绑定一个有密码的本地 Windows 账户。重新绑定替换原记录并断开原连接。服务独占 TCP 5921，使用独立证书和认证设置。普通 GUI 里的用户名、密码和端口设置不能修改服务绑定。
- 控制端手动连接后，服务校验双方的设备证书指纹和配置的 UltraDesktop 认证。密码和免密码连接都允许触发登录或解锁。免密码仍须通过设备证书验证。连续五次连接密码错误后暂停密码认证 30 秒。
- 仅查看可触发同一流程，服务端拒绝键鼠输入。解锁后同一台电脑的物理屏幕也可能显示用户桌面，现场人员可能操作它。仅对可信的控制端启用。当前服务模式禁用剪贴板和文件传输，画面为主屏 JPEG。
- 控制端只收到会话状态和进入用户桌面后的画面。服务不采集 Windows 安全桌面，不支持远程手输 Windows 密码、发送 Ctrl+Alt+Del 或接管 RDP。其他用户或遗留的 RDP 会话可能阻止登录。先在受控机核对会话，保存工作后再决定如何处理。
- 仅在本机输入 Windows 密码。服务用 DPAPI 保护绑定，Credential Provider 在本机向 Windows 提交。每次授权有效期 60 秒，登录提交前断开会取消授权。断线自动重连和连接期间再次锁屏都不会自动提交凭据。提交失败、超时或结果不明后暂停自动登录，检查后重新绑定。
- [Windows 自动登录提示说明](https://learn.microsoft.com/en-us/windows/win32/api/credentialprovider/nf-credentialprovider-icredentialprovidercredential-setselected)说明系统在某些情况下需要额外确认。保留系统原有登录方式。当前尚未验证真实重启、锁屏、系统策略、安装和卸载，应先在有快照和本地控制台的隔离 Windows 测试机验收。

## 首次安装与配对

使用相同版本的客户端和服务。两端需有 x64 Visual C++ 运行库。以下命令假定从项目根目录运行，使用同一套可信的 Release 文件。务必通过可信渠道核对两端完整的 SHA-256 指纹。不要将 Windows 密码写入脚本或命令参数。

1. 构建并检查文件。Check 仅检查文件存在和 x64 PE 格式，不验证来源或签名。

```powershell
.\build.ps1 -configuration Release -target CrossRemoteDesktop -jobs 8
.\windows\unattended\Manage-Unattended.ps1 -Action Check -Source .\Release
```

2. 在控制端使用日常运行 GUI 的 Windows 用户生成设备身份，记下 Device SHA-256。

```powershell
.\Release\UltraDesktopAccess.exe device
```

3. 在受控测试机先退出普通 UltraDesktop，再在本机管理员 PowerShell 安装。服务启动后默认未绑定。只在可信网络允许必要的端口访问，安装脚本不会修改防火墙或登录策略。

```powershell
.\windows\unattended\Manage-Unattended.ps1 -Action Install -Source .\Release
$access = Join-Path $env:ProgramFiles 'UltraDesktop Unattended\UltraDesktopAccess.exe'
$device = Read-Host '控制端 Device SHA-256'
& $access bind $device --password
```

按提示输入受控机本地用户名和 Windows 密码，再设置 UltraDesktop 连接用户名和密码。若需要免密码，将 `--password` 换成 `--passwordless`。两种模式都能追加 `--view-only` 强制仅查看。没有此参数时，控制端仍可主动选择仅查看。记录返回的 Server SHA-256。

4. 回到控制端，在与第 2 步相同的用户下执行。主机名或 IP 与 GUI 中填写的地址必须一致，不含端口。

```powershell
$address = Read-Host '受控机 IP 或主机名'
$serverPin = Read-Host '受控机 Server SHA-256'
.\Release\UltraDesktopAccess.exe trust $address 5921 $serverPin
.\Release\UltraDesktop.exe
```

先验证已解锁桌面，再在有现场恢复条件时测试锁屏、注销、重启。在每个场景核对仅查看无法输入、错误密码不会触发系统登录、其他用户的桌面不会被显示。测试第一帧时在被控桌面打开可辨识的窗口。若使用 Tailscale，确认无人登录时网络仍可达，参见 [Tailscale 无人值守模式](https://tailscale.com/docs/how-to/run-unattended)。

## 管理与撤销

在受控机本机管理员 PowerShell 中使用上面的 `$access` 路径。

| 命令 | 作用 |
| --- | --- |
| `& $access status` | 检查绑定账户、是否启用、仅查看、认证模式和服务端指纹 |
| `& $access disable` | 停用绑定并断开现有连接 |
| `& $access enable` | 恢复已停用且未因登录失败暂停的绑定 |
| `& $access unbind` | 删除绑定并撤销授权 |

Windows 密码或设备变化后重新执行 bind。设备和服务证书当前有效期一年，没有自动续期。密钥文件保存在各自身份的数据目录，卸载服务会删除绑定记录，保留设备证书和控制端信任记录。卸载前先解绑，退出程序后使用管理员 PowerShell 运行以下命令。若 DLL 被系统占用，重启后重新运行卸载命令完成清理。

```powershell
.\windows\unattended\Manage-Unattended.ps1 -Action Uninstall
```

卸载后重新启动 GUI 会恢复普通桌面模式，使用原有认证配置。安装脚本拒绝覆盖已有安装，升级前应先卸载。确认受控机已解绑并恢复普通模式后，在控制端用原配对用户执行以下命令，清除这一地址的服务证书固定记录。其他地址不受影响。

```powershell
.\Release\UltraDesktopAccess.exe untrust $address 5921
```

此命令只删除控制端本地的服务指纹。丢失设备、收回访问权限时，应在受控机执行 `disable` 或 `unbind`。

## 后续设计与验收目标

以下内容保留完整设计和待验收项目。已实现范围以上文为准。

已确定采用：首次在受控电脑绑定 Windows 账户，后续仅通过 UltraDesktop 连接认证；满足服务端授权条件时，使用托管凭据经 Windows 登录机制自动登录或解锁。Windows 仍执行账户验证，控制端正常流程不再重复输入 Windows 密码。

## 目标与现有边界

目标：CandY 锁屏或重启停留在 Windows 登录界面后，控制端完成一次 UltraDesktop 连接认证；已绑定账户且具有自动登录权限时，自动进入该账户的用户桌面并保持连接。已解锁且账户匹配时直接显示桌面，不重复提交 Windows 凭据。条件不满足或自动流程失败时，显示登录界面及具体原因，保留手动登录入口。

当前 `MainWindow → ServerService → CapturePipeline` 的捕获进程位于启动者的 Windows 会话和桌面中。只检测 RDP、改用 GDI 或提权运行 GUI，都不足以作为完整的锁屏支持实现。DXGI 明确存在安全桌面的访问权限要求，服务也与交互会话隔离：[DuplicateOutput](https://learn.microsoft.com/en-us/windows/win32/api/dxgi1_2/nf-dxgi1_2-idxgioutput1-duplicateoutput)、[Interactive Services](https://learn.microsoft.com/en-us/windows/win32/services/interactive-services)。

## 推荐进程结构

```text
控制端 UltraDesktop.exe
  └─ RDCP / TLS → UltraDesktopService.exe（Windows 服务，LocalSystem）
                    ├─ 认证、证书、TcpListener、ServerSession、JPEG 编码与广播
                    ├─ WindowsSessionBroker（会话和桌面生命周期）
                    ├─ WindowsAccountBinding + CredentialVault（绑定与凭据托管）
                    ├─ AutoLoginCoordinator（登录授权和操作状态）
                    ├─ 受限本机 IPC ↔ UltraDesktopCredentialProvider.dll
                    │                  （位于目标会话 LogonUI，向 Windows 提交凭据）
                    └─ 受限本机 IPC → UltraDesktopAgent.exe（目标 Session / Desktop）
                                       ├─ 屏幕捕获
                                       └─ 键鼠输入

本机 UltraDesktop.exe（普通用户 GUI）
  └─ 本机 IPC → 服务状态、配置及绑定/更新/解除绑定；客户端功能仍保留在 GUI 中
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
| `WindowsAccountBinding` | 管理绑定的 Windows SID、账户信息、凭据引用及自动登录授权 |
| `CredentialVault` | 在服务身份下保护、按需读取、更新和删除 Windows 密码 |
| `AutoLoginCoordinator` | 应用认证及授权后创建一次性登录操作，处理去重、超时和失败 |
| `UltraDesktopCredentialProvider` | 在 Windows LogonUI 中序列化已获准的登录/解锁凭据 |
| `DesktopState` | 向控制端报告登录界面、用户桌面、切换中、断开和采集失败 |
| `AutoLoginState` | 独立报告待提交、Windows 验证中、完成和需手动处理等操作状态 |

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

## 首次绑定与服务端授权

1. 在 CandY 本机由授权管理员进入“无人值守访问 → 绑定 Windows 账户”，启用“UltraDesktop 认证后自动登录/解锁”；新安装默认关闭。
2. 输入 Windows 账户与密码。服务经 Windows 机制校验凭据、读取账户 SID；可用 `LogonUser` 做绑定校验，但取得令牌不等于当前可见会话已经登录或解锁。
3. 首期每台受控电脑绑定一个 Windows 账户，以 SID 标识，记录必要的机器/域及用户名。元数据保存在 JSON，密码独立保护，JSON 只保存凭据引用；不能凭显示名称选择账户。
4. 服务端独立授予 `CanAutoLogin`，用于自动登录和解锁。连接通过所配置的接入校验、绑定启用、目标会话匹配且具备该授权时，即可触发自动流程。控制权限不参与此判断。
5. 本机配置界面提供更新密码、停用、解除绑定与测试入口。密码不回显或导出；更新/停用/解除绑定即撤销未完成授权，解除绑定同时删除凭据。

首期自动流程以本地 Windows 密码账户为验收范围。域账户、Microsoft 账户和 Entra ID 需经相应登录策略验证后再列入支持矩阵；不将 Windows Hello PIN、指纹、人脸直接当作可托管的通用密码。不支持的账户或策略保留手动登录方式。

### 连接方式与操作权限

无密码和用户名密码是两种 UltraDesktop 接入方式。仅查看是连接的操作权限，可以与任一接入方式组合。下表假定服务端已验证授权对象、授予 `CanAutoLogin` 且绑定和目标会话符合条件。

| UltraDesktop 接入方式 | 操作权限 | 尚未登录 | 已锁定 | 进入桌面后 |
|---|---|---|---|---|
| 用户名密码验证成功 | 可控制 | 自动登录 | 自动解锁 | 可查看和操作 |
| 显式启用无密码模式 | 可控制 | 自动登录 | 自动解锁 | 可查看和操作 |
| 用户名密码验证成功 | 仅查看 | 自动登录 | 自动解锁 | 仅可查看 |
| 显式启用无密码模式 | 仅查看 | 自动登录 | 自动解锁 | 仅可查看 |

- 两种接入方式沿用相同的服务端授权规则。服务端依据可验证的授权对象（如已配对设备）判断能否使用绑定。仅凭网络可达、客户端自报身份或连接成功信号不能获得授权。
- 无密码模式仅免输 UltraDesktop 连接密码，仍须明确启用。配置缺失、密码解密失败或校验失败时拒绝接入，不得推断为无密码模式。Windows 仍验证绑定账户。
- 仅查看连接触发解锁后，受控电脑的本地桌面也会解锁。服务端始终拒绝该连接的键鼠、SAS、剪贴板和文件传输请求。若需手动登录，提示由本机用户或有控制权限的连接处理。
- 服务端按连接复核目标桌面的查看权限。其他连接不会因本次解锁获得额外权限。切换查看模式或自动重连均不触发新的登录操作。

## 后续自动登录/解锁流程

```text
UltraDesktop 接入校验通过（显式无密码模式或用户名密码验证成功）
  → 服务端校验目标会话和查看权限
  → 已进入绑定账户的未锁定桌面：按权限直接显示，流程结束
  → 尚未登录或绑定账户的会话锁定：确认绑定启用及 CanAutoLogin 后创建一次性操作
  → Credential Provider 经受限本机 IPC 获取该操作所需凭据
  → 提交给 Windows Winlogon / LSA 验证
  → 确认目标 SID、登录/解锁事件和新桌面有效首帧
  → 按原有操作权限显示用户桌面，保持原 TLS 连接
```

- 授权由服务生成，绑定已认证连接、绑定记录版本、Windows SID、SessionId、操作 ID、随机数和有效期。控制端不能借此指定任意账户、上传任意登录凭据或扩大目标范围。
- 每次用户主动连接/重新认证意图默认只自动提交一次 Windows 凭据。授权短期有效且单次使用，建议从 60 秒有效期做原型验证；并发连接、重复 IPC、迟到消息及自动重连不得导致无限 Windows 密码尝试。
- 目标锁定会话属于其他 Windows SID 时，不自动注销、切换或接管该用户。目标会话或绑定版本改变即取消原授权，重新检查。
- 已连接期间本机用户主动锁屏，不因状态轮询立即反复解锁；控制端重新发起连接或完成 UltraDesktop 重新认证后才生成新操作，仍无需输入 Windows 密码。
- 断开、取消、服务停止及绑定变更撤销未消费授权。已提交 Windows 的验证不保证可撤回，不能承诺断开能够撤销已经完成的登录。
- 不以凭据提交成功、`GetSerialization` 返回或一次绑定校验成功判定已解锁；以真实会话 SID、登录/解锁事件和有效首帧联合确认。

## Windows 登录集成

新增 V2 Credential Provider，部署在受保护的安装目录并由管理员注册；仅处理具有有效服务端授权的绑定账户，不替代或禁用 Windows 自带登录方式。

Provider 通过 `GetSerialization` 向适用的 Windows 认证包提交绑定账户凭据，Windows 仍验证密码和账户策略；不实现“UltraDesktop 返回成功即视为 Windows 登录成功”的旁路：[Credential Providers](https://learn.microsoft.com/en-us/windows/win32/secauthn/credential-providers-in-windows)、[GetSerialization](https://learn.microsoft.com/en-us/windows/win32/api/credentialprovider/nf-credentialprovider-icredentialprovidercredential-getserialization)。

Windows 10 起登录/解锁使用场景已部分合并，Provider 按 Windows 实际传入的场景、目标会话和账户构造凭据，不能只处理 `CPUS_UNLOCK_WORKSTATION`：[使用场景说明](https://learn.microsoft.com/en-us/windows/win32/api/credentialprovider/ne-credentialprovider-credential_provider_usage_scenario)。

不采用开机无条件 `AutoAdminLogon`：自动提交只在 UltraDesktop 认证和授权后触发。`CreateProcessAsUser` 创建进程、`LogonUser` 返回令牌也不作为可见桌面的解锁实现。

## Windows 凭据保护与传递

- Windows 密码只在首次本机绑定/更新时输入；后续控制端只处理 UltraDesktop 认证和结果，密码不经 RDCP 回传。普通采集/输入 Agent 不持有托管密码。
- 由 LocalSystem 服务在自身身份下使用用户作用域 DPAPI 保护独立凭据文件，并以严格文件 ACL 限制普通用户读取。原型必须验证重启尚未登录、服务重启和升级后仍可解密；不依赖绑定时交互用户的 DPAPI 上下文。
- `CRYPTPROTECT_LOCAL_MACHINE` 不能单独提供同机用户访问隔离：其他用户取得密文后可调用解密。平台加密仍须配合存储/IPC 权限；不宣称能抵御本机管理员或 SYSTEM 对托管凭据的访问：[CryptProtectData](https://learn.microsoft.com/en-us/windows/win32/api/dpapi/nf-dpapi-cryptprotectdata)。
- 服务与 Provider 使用独立、受限的本机 IPC，验证实际访问令牌、进程和目标会话归属，再核对一次性授权。客户端自报 PID、SessionId 或随机数不能单独作为信任依据。
- 服务按需解密，仅通过可信本机通道交给 Provider 提交 Windows；采用可显式清零的短生命周期缓冲。密码、序列化凭据、解密结果和可复用授权不进入日志、命令行、普通配置、帧共享内存或诊断转储。
- 凭据存储具有版本与失效状态。密码变更、账户删除/禁用、密码过期或策略不兼容时停用自动提交，提示更新绑定或手动处理，不使用旧密码循环尝试。

## 失败与降级

| 条件 | 行为 |
|---|---|
| UltraDesktop 认证配置无效、连接密码解密失败或验证失败 | 拒绝接入，不降级为无密码模式，不提交 Windows 凭据 |
| 未绑定、未启用或无自动登录权限 | 不提交 Windows 凭据，按查看权限显示目标桌面及当前状态 |
| 密码错误、账户禁用/锁定或密码过期 | 停止本次和自动重连重试，要求更新绑定或手动处理 |
| Windows Hello、MFA、法律声明等需要人工交互的策略 | 显示需手动处理，保留原生登录入口，不绕过策略 |
| Provider 未安装/故障或凭据存储不可用 | 不影响 Windows 自带登录方式，客户端显示故障原因 |
| SAS 策略不允许、目标会话错误或授权失效 | 停止自动操作，不向其他桌面提交凭据 |
| Windows 已登录但新桌面采集失败 | 显示“Windows 已登录，画面恢复失败”，只恢复采集，不重新提交密码 |

除取消或传输本身失败外，保持已认证 TLS，并在可采集时保留登录画面。Windows 凭据错误不能报成 UltraDesktop 认证失败，状态不确定不能显示为已进入桌面。

## IPC、配置和输入

- 帧 IPC 使用受限命名管道配合共享内存/事件，描述 SessionId、采集代次、帧序号、尺寸、像素格式、行跨度与有效长度。校验长度、代次和进程身份后才进入已有编码队列。
- Agent 可执行文件路径固定在安装目录；IPC 不接受任意可执行路径、桌面路径或令牌作为客户端指令。接入校验通过后，服务分别检查画面订阅和输入权限，仅向具有控制权限的连接开放输入。
- UltraDesktop 认证完成后，依账户绑定及服务端权限触发自动登录/解锁；Windows 密码由专用凭据存储托管，日志和普通配置不保存。手动输入为降级入口，锁屏界面禁用剪贴板和文件传输。
- `SendInput` 必须由匹配桌面与权限的 Agent 执行，并检查实际注入数量。需要 Ctrl+Alt+Delete 时使用服务端 `SendSAS` 路径和适用的系统策略，不能把三个普通按键注入当作等价实现；策略不满足时向客户端报告：[SendSAS](https://learn.microsoft.com/en-us/windows/win32/api/sas/nf-sas-sendsas)。
- 服务配置、证书和运行日志采用系统级目录与访问权限；从 GUI 模式迁移现有证书要保留服务端身份，避免无故触发客户端 TOFU 身份变化。

## 协议与发布

新增桌面状态、自动登录结果及必要的会话/SAS 控制消息，接入 `ProtocolSession` 和远程窗口状态层。TCP 连接、UltraDesktop 认证、自动登录操作、Windows 桌面状态和首帧就绪分别表达；切换期间保持心跳，显示“正在自动登录 Windows”“正在解锁”“需要更新绑定凭据”“需要手动处理”等对应状态。

网络协议只传权限、操作 ID 和结果，不传托管 Windows 密码或可复用的本机 Provider 授权。首次绑定、更新和解除绑定使用本机管理通道，首期不增加远程上传 Windows 密码的接口。

协议变更按项目当前规则升级主版本，两端同步更新。2.0.5 行跨度修复无线上格式变更，单独按 patch 发布。

服务、Agent 和 Credential Provider 由 Windows 安装流程部署，提供安装、升级、停止、卸载和失败回滚；显式获得管理员授权。Provider 注册失败必须回滚，保留 Windows 自带登录入口；卸载时撤销授权、移除 Provider 注册及托管凭据。方案验证阶段不自动安装组件或修改登录策略。

## 实施顺序与验收

| 阶段 | 交付与验收 |
|---|---|
| 1. 登录与采集原型 | 服务/Agent 可采集登录桌面，最小 Provider 完成真实登录与锁定会话解锁，不能只验证账户令牌 |
| 2. 本机绑定与凭据存储 | 绑定及 SID 校验、更新/停用/解除绑定；重启未登录仍可读取托管凭据，日志和普通配置无明文密码 |
| 3. 授权与自动登录闭环 | 一次 UltraDesktop 认证触发一次获准 Windows 提交；会话/SID 约束、超时、重放、并发与失败停止测试通过 |
| 4. 桌面切换与降级 | 自动登录后有效首帧恢复；SAS、人工交互、Provider 故障和采集失败状态明确，原生登录入口可用 |
| 5. 安装与无人值守 | GUI 关闭、重启未登录均可经 UltraDesktop 认证自动进入绑定账户；Provider 注册/升级/卸载失败可回滚 |
| 6. 真机回归 | 覆盖控制台/RDP、显示器关闭、分辨率变化及多客户端。按上表四种组合分别验证开机登录、锁屏解锁和已解锁直达。仅查看连接全程不能操作；无授权、配置损坏或认证失败时不触发自动登录或解锁 |

最终验收：首次在 CandY 本机绑定一次 Windows 账户后，在“锁屏”和“重启尚未登录”两种情况下，控制端只需通过 UltraDesktop 连接认证，即可自动进入绑定账户桌面；正常流程不再输入 Windows 密码/PIN，无需重启程序或重新建立 TLS。已进入绑定账户的未锁定桌面不重复登录，错误密码不因重连反复提交，其他 SID 的锁定会话不被自动接管。

无可用图形输出时报告具体状态；是否需要虚拟显示驱动，由原型阶段的显示器关闭测试决定。
