# 变更日志

> 历史条目保留当时的应用版本号。下方的基础版本 `1.0.0` 与本次采用独立发布版本号的构建属于不同阶段。当前可用性以[平台支持](PLATFORM_SUPPORT.md)为准。

## 发布版本 1.0.0 · 技术版本 5.0.0 — 未发布

- [版本信息](ARCHITECTURE.md#版本与兼容性)由根目录 `Version.cmake` 统一配置。「关于」、`--version`、`--service-status` 和日志均显示发布版本 `1.0.0` 和完整内部版本 `5.0.0.N`。编译序号 `N` 取自当前 Git 提交的可达提交数。握手和服务健康检查继续使用三段技术版本 `5.0.0`，RDCP 4 和 Windows 本机 IPC v2 保持不变。
- Windows 新增[已断开 RDP 会话恢复](WINDOWS_LOCK_SCREEN.md#恢复已断开的-rdp-会话)。协商可选能力 `RdpRecovery` 后，主动连接可通过 Windows 登录验证恢复同一授权用户的原桌面和正在运行的程序。无需单独设置，不中断活动 RDP。取消后保留 90 秒手动入口，真实会话切换仍需实机验收。

- 远程服务端更换证书后，控制端可使用已记住或手动输入的识别码完成双向验证，自动更新证书及对应的 Windows 指纹。保留连接历史，旧证书关联的 Windows 登录凭据不会用于新身份。
- Windows 更新服务时，若只有系统 `LogonUI.exe` 占用登录组件且旧 DLL 经核验兼容，可先更新其他组件，再由 Windows 在下次重启时替换 DLL。应用复核登记后提醒一次，不自动等待、重试或重启。详见[登录组件被占用时的更新](WINDOWS_LOCK_SCREEN.md#登录组件被占用时的更新)。
- Windows 新增[只读登录预览](WINDOWS_LOCK_SCREEN.md#只读登录预览)，由 RDCP 4 可选能力 `NativeSignIn` 协商。系统不提供画面时显示可能的原因。精简登录框，使用已保存凭据前提供 3 秒倒计时，取消后保持连接。
- Windows 新增 [`--service-status`](WINDOWS_LOCK_SCREEN.md#在终端只读查询服务状态)，只读显示服务安装及运行状态、各项版本和可核验的监听端口。识别码同步结果仅通过退出码返回。查询结束后终端自动恢复提示符。
- 新增 `--show-access-code`，可在被控电脑的终端只读查看当前用户的本机识别码。查询独立于主窗口和服务，无需重新启动。
- 新增 [RDCP 4 握手协商](ARCHITECTURE.md#版本与兼容性)，允许达到最低安全技术版本并满足协议及必要能力要求的不同构建互连。旧版 4.x 应用需要升级。
- 使用被控端识别码完成双向认证，多台控制端可独立记住同一目标。保留证书变更检测、认证限速和独立的 Windows 登录验证。
- Windows 统一由无人值守服务接受连接。主程序自动检查本机服务的安装、启动和更新状态。远程协议兼容性不改变本机服务组件校验。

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
