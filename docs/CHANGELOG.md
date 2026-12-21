# 变更日志

> 历史条目保留当时的应用版本号。下方的基础版本 `1.0.0` 与本次采用独立发布版本号的构建属于不同阶段。当前可用性以[平台支持](PLATFORM_SUPPORT.md)为准。

## 发布版本 1.0.0 · 技术版本 5.0.0 — 未发布

- Windows 新增 [x64 安装版和便携版](BUILD.md#windows-发布包)。安装版支持自选受保护目录，通过 MSI 管理无人值守服务、Agent 和登录预览组件，日常启动不再部署服务。旧服务经核验后迁移，保留设备身份、授权、识别码和端口。
- Windows 应用管理界面和安装目录内的 `uninstall.exe` 使用同一卸载流程。卸载确认界面不列出组件，默认保留个人数据，仅勾选「同时删除个人数据」时清理当前用户的已知应用数据。正式卸载撤销无人值守授权。
- 便携版和未部署的开发版支持主动控制与[临时被控](WINDOWS_LOCK_SCREEN.md#临时被控)，锁屏或退出时断开临时连接并释放端口。开发服务改为通过 `-deploy` 和 `-undeploy` 显式管理。
- Windows 各版本使用程序目录下的 [`Data`](WINDOWS_LOCK_SCREEN.md#数据目录与导入)，安装版按用户隔离。设置中可打开数据目录、手动导入旧配置，导入前自动备份。
- [构建脚本](BUILD.md#增量构建与完整重建)自动清理失效的 MSBuild 和 Qt 依赖，保留正常增量编译。新增 `-rebuild` 和 `--rebuild`，可单独重建选定配置。
- 移除已停用的手动信任弹窗、旧信任列表读写、手动指定本机识别码及生成提示状态。保留识别码迁移、异常恢复和双向验证后的自动换证。
- [版本信息](ARCHITECTURE.md#版本与兼容性)由根目录 `Version.cmake` 统一配置。「关于」、`--version`、`--service-status` 和日志均显示发布版本 `1.0.0` 和完整内部版本 `5.0.0.N`。编译序号 `N` 取自当前 Git 提交的可达提交数。握手和服务健康检查继续使用三段技术版本 `5.0.0`，RDCP 4 和 Windows 本机 IPC v2 保持不变。
- Windows 无人值守服务默认[跟随当前物理控制台](WINDOWS_LOCK_SCREEN.md#物理控制台与-rdp)，取消主动恢复 RDP 会话。由 Windows 决定接回原会话或新建会话，服务重新核验已解锁用户的 SID。只要是同一授权用户，两种会话都可共享。UltraDesktop 不切换会话、不注销用户、不主动断开 RDP。真实控制台行为仍需实机验收。
- 移除应用内 Windows 登录框、保存密码和自动提交功能。用户通过 Windows 原生界面登录。控制端不读取或主动删除旧版 Windows 登录凭据，删除连接历史也不会清理这些凭据。
- [只读登录预览](WINDOWS_LOCK_SCREEN.md#只读登录预览)改用 RDCP 4 可选能力 `ConsolePreview`，仅查看模式也可使用。本地输入后停止预览。旧登录及 RDP 恢复能力不再协商，兼容旧端通过基本桌面状态等待桌面就绪。
- 远程服务端更换证书后，控制端可使用已记住或手动输入的识别码完成双向验证，自动更新证书及对应的 Windows 指纹，保留连接历史。
- `UltraDesktopCredentialProvider.dll` 仅用于原生登录预览。原有密码组件与新版不兼容，被占用时须等释放后手动重试更新。仅当同代组件经核验兼容且只有系统 `LogonUI.exe` 占用时，才可先更新其他组件，再由 Windows 在下次重启时替换 DLL。应用不自动等待、重试或重启。详见[登录组件被占用时的更新](WINDOWS_LOCK_SCREEN.md#登录组件被占用时的更新)。
- Windows 新增 [`--service-status`](WINDOWS_LOCK_SCREEN.md#在终端只读查询服务状态)，只读显示服务安装及运行状态、各项版本和可核验的监听端口。识别码同步结果仅通过退出码返回。查询结束后终端自动恢复提示符。
- 新增 `--show-access-code`，可在被控电脑的终端只读查看当前用户的本机识别码。查询独立于主窗口和服务，无需重新启动。
- 新增 [RDCP 4 握手协商](ARCHITECTURE.md#版本与兼容性)，允许达到最低安全技术版本并满足协议及必要能力要求的不同构建互连。旧版 4.x 应用需要升级。
- 使用被控端识别码完成双向认证，多台控制端可独立记住同一目标。保留证书变更检测和认证限速。

## [2.0.0] — 2026-08-06

### 重大变更
- **协议重构**：HANDSHAKE/AUTH_CHALLENGE 移除 → VERSION_EXCHANGE + AUTHENTICATION 新握手流
- **TLS PKI 化**：TcpClient 从 VerifyNone + 指纹比对改为 VerifyPeer + 注入 CA 证书
- **ServerTrustStore**：指纹存储改为 PEM 证书存储
- **ErrorCode**：移除非故障码（VersionMismatch/Auth*/SessionNotAuthenticated）

### 新增
- 认证连接内重试模型：失败不断连、响应统一、全计数、阶梯锁定复活
- 版本不兼容对话框
- 凭据重输对话框（防重入守卫）

### 重构
- APP_VERSION 统一到 CMake project() — 通过 APP_VERSION_STR 宏传入，消除双源维护
- ConnectionManager 移除枚举改为事件信号 + VERSION_EXCHANGE/ENCODE_PREFS 适配
- ProtocolSession 移除 startSession 死守卫 + pipeline null 改断言
- ConnectionLifecycle 精简为纯传输层
- 服务端同步协议消息重命名 — VERSION_EXCHANGE/ENCODE_PREFS

### 修正
- m_authDialogPending 复位 + ACCESS_DENIED 重入守卫
- 对话框取消定时器 + TLS双错误抑制 + 证书清除
- TOFU 自动证书记录 + 错误态重连 + m_window 判空

## [1.0.0] — 基础版本

### 核心功能
- 屏幕捕获：DXGI / Qt QScreen；PipeWire 原型
- JPEG 编解码：CPU TurboJPEG + GPU NVJPEG；VA-API 原型
- 远程键盘/鼠标输入转发（三平台）
- 剪贴板双向同步（文本 + 图片）
- 光标形状同步
- TLS 传输加密 + TOFU 证书信任 + PKI
- PBKDF2 密码认证
- 全屏模式 + 浮动工具栏
- 深色/浅色主题
- 连接历史 + 搜索
- 系统托盘
- 中英文国际化

### 架构
- 依赖注入（DI），无全局单例
- Worker 基类 + ThreadManager 统一线程管理
- 统一错误类型 RdError
- 日志六棵分类树

> 注：v1.0.0 的变更通过 git log 追溯，此处仅列出主要功能。
