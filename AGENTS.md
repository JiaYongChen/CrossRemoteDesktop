# AGENTS.md

本文件为 AI 编码代理（Codex、Claude Code 等）在本仓库中工作时提供指导。

> 最后更新：2026-12-21

## 修改前必须手动确认

**所有修改必须经过我手动确认后再执行。** 本规则适用于本仓库的所有会话及项目代理。

- 确认前可进行只读检查、分析和方案说明。执行变更前，须向用户说明拟修改的内容、涉及的文件及影响范围，等待用户明确手动确认。提问、讨论或沉默均不视为确认。
- 规则涵盖代码、配置、文档、规则及依赖变更，会写入文件的构建或测试，系统服务及注册表变更，以及 Git 提交、推送、拉取、回退等操作。
- 一次确认可覆盖明确列出的多项操作。仅可执行已确认的内容，范围变化须重新确认。不得通过委托其他代理或使用其他工具绕过确认。
- 应用 Major 升级仍须针对该次升级单独取得用户明确手动确认。

## 版本管理

根目录 [Version.cmake](Version.cmake) 是发布版本和内部技术版本的唯一配置来源。根 `CMakeLists.txt` 引用它，`project(VERSION ...)` 使用三段内部技术版本。本批发布版本为 `1.0.0`，内部技术版本保留 `5.0.0`。

- **发布版本** `ULTRADESKTOP_RELEASE_VERSION` 仅在用户明确指定时修改，用于对外展示和 Windows 产品版本。只修改发布版本不会递增内部技术版本。
- **内部技术版本** `ULTRADESKTOP_INTERNAL_VERSION` 由 AI 按实际变更自动评估，依照上文确认规则执行。纯文档、纯测试无需递增。修复、优化和细节调整评估 Patch，新增功能、界面、设置或命令行参数评估 Minor。同一批未发布改动合并评估，只递增一次。仅在重大架构升级或重大不兼容变化时提出 Major 升级，**必须事先取得用户针对该次 Major 升级的单独明确确认**。
- **编译序号** 由构建系统在完整 Git 历史中执行 `git rev-list --count HEAD` 取得。完整内部版本为 `内部技术版本.编译序号`，用于 Windows 文件版本和诊断。相同提交的序号不受机器、配置、时间、清理或构建次数影响。不要手填序号、提交生成的头文件或以浅克隆计数代替完整历史。
- 远程握手、最低安全版本及 Windows 服务的技术版本比较使用三段内部技术版本。服务更新另行核对组件摘要和健康状态。RDCP、Windows 本地 IPC 各自独立维护，修改协议文件不会自动触发应用 Major 升级。
- 具体规则见[应用与协议版本管理](.claude/memory/project_app_version_semver_rules.md)。

## 首次设置（新设备）

项目记忆（编码规范、反馈、工作流）存放在 `.claude/memory/`（已提交 git，跨设备共享），任何代理工具均可直接读取。

如使用 Claude Code，可运行以下脚本，将其本地记忆路径通过 symlink 重定向到该目录：

```bash
# Windows:
.claude\scripts\setup-symlinks.bat

# macOS / Linux:
chmod +x .claude/scripts/setup-symlinks.sh && ./.claude/scripts/setup-symlinks.sh
```

Hooks 配置在 `.claude/settings.json` 的 `hooks` 键中（仅 Claude Code 生效）。
项目自定义 Skills 存放在 `.claude/skills/`（仅 Claude Code 加载）。

## 目录职责

先按功能划分模块，再在模块内按平台组织实现。仅在有实际实现时创建平台目录。新增文件按以下规则归类。

| 目录 | 职责 |
| --- | --- |
| `src/` | 应用、客户端、进程内服务端和公共代码。`src/unattended/windows/` 单独构建无人值守组件，包含服务、Agent、登录预览组件、共享头及 `Manage-Unattended.ps1` |
| `packaging/windows/` | `Package.ps1`、`WriteMsi.ps1`、`DeployDevelopment.ps1`、共享的 `Products.h` 和构建规则。`installer/` 存放安装操作、资源与维护脚本，`uninstaller/` 存放卸载入口 |
| `resources/` | 应用资源、翻译及平台资源。Windows 应用清单位于 `resources/windows/UltraDesktop.manifest` |
| `test/` | 按模块保存测试，Windows 无人值守和打包测试分别位于 `test/unattended/windows/`、`test/packaging/windows/` |
| `cmake/`、`third_party/`、`docs/` | 分别存放构建模块、第三方依赖缓存和项目文档 |
| `bin/`、`build/`、`distribute/` | 分别存放可运行程序及其数据、工程与编译中间文件、对外发布包。清理构建产物时保护用户数据和已归档的包 |

## 构建命令

推荐优先使用项目根目录的平台脚本；两者默认构建 Debug。以下示例假设当前位于项目根目录；从其他目录调用时需使用脚本的实际路径：

```bash
# Linux（当前已验证）
./build.sh
./build.sh --run-tests
./build.sh --target test_threadmanager --run-tests --test-regex ThreadManagerTest
```

`build.sh` 的命令行与路径处理兼容 macOS/Bash 3.2；macOS 当前仍需补齐对应架构的第三方缓存后才能完成构建和验证。详见 [构建指南](docs/BUILD.md#macos)。

```powershell
# Windows PowerShell 5.1 / PowerShell 7
./build.ps1
./build.ps1 -run-tests
./build.ps1 -target test_threadmanager -run-tests -test-regex ThreadManagerTest
```

更多参数（Qt SDK、额外前缀、生成器、增量构建等）见 [构建指南](docs/BUILD.md)。需要直接排障时使用底层 CMake/CTest 命令：

### 工程、配置与输出

- 只支持 **Debug** 和 **Release**，默认 Debug。同一平台、架构和工具链共用一份多配置工程与 CMake 缓存。Windows 使用 Visual Studio，Linux 使用 Ninja Multi-Config，macOS 使用 Xcode。不支持单配置生成器，不传 `CMAKE_BUILD_TYPE`。
- 默认工程位于 `build/<平台>/`，平台取 `windows`、`linux` 或 `macos`。主程序、运行依赖及各自的 `Data` 位于根目录的 `bin/<配置小写>/<平台>/`。例如 `bin/debug/windows/UltraDesktop.exe` 与 `bin/release/windows/UltraDesktop.exe` 共用 `build/windows/`。
- 平台脚本的 `-B out` 将工程和程序分别放在 `out/<平台>/` 与 `out/bin/<配置小写>/<平台>/`。更换架构、生成器或工具链时选用独立的构建根。直接使用 CMake 时 `-B` 指向包含平台名的完整工程目录。
- 版本头、服务摘要、安装器输入、翻译和测试二进制按配置隔离。Windows 默认将服务摘要写入 `build/windows/unattended/<配置>/UpdateManifest.h`，安装器输入写入 `build/windows/packaging/<配置>/`。单配置重建使用 `-rebuild` 或 `--rebuild`，保留共享工程、另一配置与用户数据。不得以清空整个构建树代替单配置重建。
- Release 保持优化，匹配的 Windows PDB、Linux `.debug` 或 macOS dSYM 按目标保存在 `build/<平台>/symbols/release/<目标>/`。需要排障时单独归档符号，用户发布包排除调试符号和个人数据。Windows 发布包及校验文件固定写入 `distribute/windows/`。

以下示例使用 Linux。Windows 和 macOS 请使用各自的平台脚本或[构建指南](docs/BUILD.md)中的生成器和目录。

```bash
cmake -S . -B build/linux -G "Ninja Multi-Config"

# 构建主应用程序
cmake --build build/linux --config Debug

# 构建单个测试目标
cmake --build build/linux --config Debug --target test_threadmanager

# 运行所有测试
ctest --test-dir build/linux -C Debug --output-on-failure

# 按标签运行测试
ctest --test-dir build/linux -C Debug --output-on-failure --no-tests=error -L unit
ctest --test-dir build/linux -C Debug --output-on-failure --no-tests=error -L integration

# 按名称运行单个测试
ctest --test-dir build/linux -C Debug --no-tests=error -R ThreadManagerTest

# 自定义聚合测试目标
cmake --build build/linux --config Debug --target run_all_tests
cmake --build build/linux --config Debug --target run_quick_tests
cmake --build build/linux --config Debug --target run_core_tests
cmake --build build/linux --config Debug --target run_threading_tests
cmake --build build/linux --config Debug --target run_performance_tests

# 同步 TS 文件（修改源码 tr() 调用或 .ui 文件后执行，仅扫描刷新 .ts，不编译）
cmake --build build/linux --config Debug --target update_translations
```

各平台构建时显式指定 `--config Debug` 或 `--config Release`，测试时使用对应的 `ctest -C Debug` 或 `ctest -C Release`。
使用测试名称或标签筛选时必须加 `--no-tests=error`，或明确核对执行数量；项目平台脚本和聚合测试目标均已传递该选项，零匹配会失败。

Qt 测试默认使用 `QT_QPA_PLATFORM=offscreen`。需要 Windows 原生捕获或渲染的测试可在 CMake 中指定其他平台，执行前核对各测试的运行环境。

**翻译机制**保留 `resources/translations/` 下的 `.ts` 作为**持久翻译源**，含人工译文并由 Git 跟踪。`lrelease` 将 `.qm` 生成到 `build/<平台>/translations/<配置>/`，构建时复制到程序的 `translations/` 目录，运行时从文件加载。`.qm` 不进 Git，`.qrc` 不嵌入 `.qm`。**编译时只跑 `lrelease`，不跑 `lupdate`**，避免重建 `.ts` 冲掉已填译文。源码 `tr()` 变更后手动运行 `update_translations` 刷新 `.ts`（lupdate 保留已有译文）。qtbase 翻译优先从程序目录加载，缺失时可回退到 Qt 安装目录（`QLibraryInfo`）。中文源文本即中文界面的兜底（`zh_CN.qm` 可空），`en_US.ts` 已填充全部英文译文，切换英文即显示英文界面。完整流程和常见问题见 [翻译系统维护规范](.claude/memory/project_i18n_workflow.md)。

## 依赖

- **Qt 6.9+**: Core, Widgets, Network, Gui, OpenGL, OpenGLWidgets, Concurrent, Svg（Test 仅测试目录使用）
- **Qt ImageFormats**: 测试中的 WEBP 编解码需要（Linux 已验证 Qt 6.9.3 `qtimageformats` 模块）。
- **OpenSSL**: 3.6.2，缓存于 `third_party/openssl/`；公共头共享，`configuration.h` 按平台存放。
- **libjpeg-turbo**: 3.1.4.1，缓存于 `third_party/libjpeg-turbo/`。
- **Linux 系统开发包**: OpenGL、X11、Xtst 必需。当前已验证路径为 Qt QScreen 捕获和 CPU TurboJPEG；PipeWire、VA-API 保留为显式禁用的 fail-closed 占位实现，不会因检测到开发包而自动启用。
- **nvJPEG**（Windows）: CUDA 12.x SDK 缓存于 `third_party/nvjpeg/`；Windows 缓存缺失时配置失败，其他平台不启用。
- **C++20** 必需；CMake 3.21+

当前 Windows x64 和 Linux x64 的基础第三方缓存完整；Linux 本次新增缓存需与相关构建文件一并纳入版本控制，提交后才能保证克隆后离线使用。macOS x64 尚缺 libjpeg-turbo 及 OpenSSL Debug 静态库，macOS ARM64 尚未提供 OpenSSL/libjpeg-turbo 平台缓存；macOS CMake/Objective-C++ 接入已完成，但尚未在目标平台验证。

### 第三方库管理

> 详细规则（目录结构、CMake 模块模式、开发者流程）见 [第三方库管理规则](.claude/memory/feedback/feedback_third_party_libs.md)。

项目使用 [vcpkg](https://github.com/microsoft/vcpkg) 作为开发者获取预编译包的工具。**CMake 构建时不调用 vcpkg**——目标平台的完整产物应缓存于 `third_party/` 并提交 git，构建时直接使用；缓存完整的平台支持 `git clone` 后离线构建。

**开发者流程**：vcpkg 下载 → 按约定重组到 `third_party/<lib>/` → 提交 git。

OpenSSL 使用公共头目录加平台头目录：项目目标应优先链接 `OpenSSL::SSL` / `OpenSSL::Crypto`；确需路径变量时使用 `OPENSSL_INCLUDE_DIRS`。为避免遗漏平台 `configuration.h`，项目不导出单数 `OPENSSL_INCLUDE_DIR`。

### CMake 模块结构

`cmake/` 存放构建模块。根 `CMakeLists.txt` 引入平台与依赖模块，`SetupQt6.cmake` 在 Windows 引入 Qt 搜索辅助模块，`test/CMakeLists.txt` 引入测试辅助模块：

```
cmake/
├── MultiConfig.cmake         # 生成器、配置与输出目录
├── GenerateBuildVersion.cmake # 生成含 Git 提交计数的版本头
├── ReleaseSymbols.cmake      # 自研目标的 Release 调试符号
├── SplitDebugInfo.cmake      # Linux 独立调试信息
├── PrepareBuildTree.cmake    # 共享缓存检查和失效依赖处理
├── SetupOpenSSL.cmake        # OpenSSL — 直接使用 third_party/ 缓存
├── SetupLibJpegTurbo.cmake   # libjpeg-turbo — 直接使用 third_party/ 缓存
├── SetupNvJpeg.cmake         # Windows nvJPEG — third_party/ 缓存
├── SetupVideoToolbox.cmake   # macOS ScreenCaptureKit + ImageIO 框架接入
├── SetupPipeWire.cmake       # Linux PipeWire（当前显式禁用）
├── SetupVaApi.cmake          # Linux VA-API（当前显式禁用）
├── PlatformDetect.cmake      # OS/架构自动识别
├── SetupQt6.cmake            # Qt6 路径搜索 + 架构验证
├── FindWindowsQt.cmake       # Windows 各盘符常见 Qt SDK 目录搜索
├── FilterAppleOpenGL.cmake   # macOS AGL/OpenGL 过滤
├── DeployWindowsDlls.cmake   # Windows 运行时 DLL 部署
├── WindowsPackages.cmake     # Windows 安装版、便携版和原生安装工具
└── TestHelpers.cmake         # 测试目录使用的 add_rd_test() 辅助函数
```

## 架构

所有平台的控制端通过 `ConnectionManager` 协商 RDCP。Windows 安装版和与开发服务绑定的开发版由 `UnattendedController` 联系系统服务。[Service.cpp](src/unattended/windows/Service.cpp) 管理服务和会话 Agent，[Peer.h](src/unattended/windows/Peer.h) 负责远程握手与消息授权。Windows 便携版和默认开发版使用下述进程内服务端临时共享桌面。Linux 和 macOS 同样使用进程内服务端，由 `ClientHandlerWorker` 处理握手。

### 依赖注入链（DI）

所有核心组件通过构造函数注入，**没有全局单例**。注入起点为 `MainWindow` 构造函数：

```
MainWindow → new ThreadManager(this)
          → new QueueManager(this)
          → new ServerService(m_threadManager, m_queueManager)（服务端门面）
                → [start()] new TcpListener（监听端口，接受连接）
                → [start()] new CapturePipeline（屏幕捕获 + 帧广播）
                      → new ScreenCapture(m_threadManager, m_queueManager)
                      → new FrameBroadcaster(m_queueManager)
                → [onNewConnection] new ServerSession（每客户端独立会话）
                      → SessionQueuePair（每会话私有队列对）
                      → DataProcessingWorker（JPEG 编码）
                      → ClientHandlerWorker（发送到客户端）
```

**说明**：`ServerService`（`src/server/service/`）是服务端编排门面，管理 `TcpListener` + `CapturePipeline` + 会话生命周期，从 MainWindow 分离以提升可测试性。`ServerSession` 在 `TcpListener::newConnection` 信号触发时按需创建，每个客户端连接对应一个独立会话。

### 服务端会话架构

```
TcpListener（接受连接）
  └─ newConnection(qintptr) → ServerService 创建 ServerSession
                                  ├── SessionQueuePair（私有队列对）
                                  │     ├── captureQueue（FrameBroadcaster → 编码）
                                  │     └── processedQueue（编码 → 网络发送）
                                  ├── DataProcessingWorker（JPEG 编码线程）
                                  └── ClientHandlerWorker（网络发送线程）

CapturePipeline（捕获线程）
  ├── ScreenCapture（屏幕捕获 + ScreenCaptureWorker 子线程）
  └── FrameBroadcaster（帧广播器）
        └── subscribe/unsubscribe → 广播到各 ServerSession::enqueueFrame()
```

### 服务端数据管线（生产者-消费者模式）

```
ScreenCapture → QueueManager(captureQueue)
  → FrameBroadcaster（拉帧，广播到所有订阅 session）
    → SessionQueuePair.captureQueue（每 session 私有）
      → DataProcessingWorker（JPEG 编码）
        → SessionQueuePair.processedQueue
          → ClientHandlerWorker（TCP 发送）
```

- **QueueManager** 拥有共享的 `ThreadSafeQueue<CapturedFrame>`（捕获队列，Drain-to-Latest 语义）
- **SessionQueuePair** 是每 session 私有的队列对（纯数据结构，非 QObject），包含 captureQueue 和 processedQueue
- **FrameBroadcaster** 从共享队列拉帧，通过 `QMetaObject::invokeMethod` 跨线程投递到各 ServerSession
- 通过 `QueueManager::initialize(captureQueueSize)` 初始化（默认 `MAX_QUEUE_SIZE`）
- Worker 直接从队列拉取数据（非信号槽），以获得更高性能

### 客户端架构

```
RemoteDesktopSession（组装 + 生命周期）
  ├── ConnectionManager (TCP，内部自建 TcpClient)
  ├── ProtocolSession（协议编解码 + 消息路由）
  ├── DecodePipeline（DecodeWorker + TripleBuffer 所有权）
  └── ClientRemoteWindow (QWidget)
        ├── GLTextureViewport（OpenGL渲染 + 坐标映射）
        ├── InputForwarder（键鼠事件转发）
        ├── ConnectionLifecycle（状态+断连管理）
        ├── CursorManager（光标显示）
        └── ClipboardManager（剪贴板同步）
```

**ClientRemoteWindow** 通过提取两个协调类聚焦于 QWidget + GL 视口管理：
- `InputForwarder`：事件过滤器，处理全部鼠标/键盘/滚轮事件转发
- `ConnectionLifecycle`：连接状态机 + 窗口标题同步 + 断连对话框

### 线程模型

所有 Worker 继承 `Worker` 基类（`src/common/threading/Worker.h`），提供：
- 状态机：Stopped → Starting → Running ⇄ Paused → Stopping → Stopped
- 信号：started, stopped, paused, resumed, errorOccurred
- 重写 `processTask()` 实现工作循环，`initialize()`/`cleanup()` 管理生命周期

**ThreadManager** 管理所有 Worker 线程（通过依赖注入传递，非单例）：
- `createThread(name, unique_ptr<Worker>, autoStart, autoRestart, maxRestarts)` 注册 Worker
- `startThread/stopThread/pauseThread/resumeThread/destroyThread` 单独控制
- `stopAllThreads/destroyAllThreads` 批量控制
- 所有返回 bool 的方法已添加 `[[nodiscard]]`

### 错误处理系统

**统一错误类型**（`src/common/error/`）：
- `RdError`：轻量值类型结构体，含 `code`（ErrorCode 枚举）、`message`、`source`、`timestampMs` 四字段
- `ErrorCode`：16 个枚举值，按模块分类（网络/认证/会话/捕获/数据处理/队列/线程/服务端）
- 项目中 13 个错误信号全部迁移到 `const RdError&` 参数
- 可为跨线程传递（`Q_DECLARE_METATYPE`）

### 网络协议（RDCP）

`src/common/network/Protocol.h` 定义消息，`ProtocolImpl.cpp` 处理 24 字节帧头与 CRC-32，`MessageCodec.cpp` 负责载荷编解码。帧头魔数为 `0x52444350`，默认端口为 5921。

- `src/common/network/Rdcp.h` 定义 RDCP 版本和协商规则。`VERSION_EXCHANGE` 及响应在 TLS 内交换应用版本、协议版本、支持和必需的能力。当前使用 RDCP 4，最低安全应用版本为 `5.0.0`。
- 应用 Minor 或 Patch 可以不同。双方必须通过协议、必要能力及安全校验，旧版或异常握手不得降级放行。身份认证与服务端核验仍然必需。
- 可选能力取交集，仍受用户设置和授权限制。修改握手时同步检查控制端、进程内服务端和 Windows 无人值守端，覆盖跨版本互通与安全拒绝测试。详见 [RDCP 协议说明](docs/ARCHITECTURE.md#版本与兼容性)。

### 配置

运行时配置通过 `SettingsManager` 类管理。编译期常量分布在 6 个域名空间文件中（`src/common/config/`）：

| 文件 | 命名空间 | 领域 |
|------|----------|------|
| `ProtocolConstants.h` | `ProtocolConstants` | 协议标识、消息字段长度 |
| `NetworkConstants.h` | `NetworkConstants` | 连接超时、心跳、缓冲区、默认端口 |
| `CaptureConstants.h` | `CaptureConstants` | 捕获帧率、捕获内部阈值 |
| `ProcessingConstants.h` | `ProcessingConstants` | 队列控制、JPEG编码参数、数据处理阈值 |
| `SecurityConstants.h` | `SecurityConstants` | 加密参数、认证速率限制 |
| `GuiConstants.h` | `GuiConstants` | OpenGL渲染参数 |

**常量规范**：统一 `namespace` + `inline constexpr`，`PascalCase` 命名。完整决策树、类型规范、禁止事项见 [常量组织规范](.claude/memory/project_constants_organization_rules.md)。2 个及以上文件引用的常量必须放入公共文件。

## Git 提交规范

- **禁止在 commit message 末尾追加 `Co-Authored-By` 署名**，所有提交信息仅包含用户指定的内容。

## 日志规范

> 详细规则见 [日志规范](.claude/memory/feedback/feedback_logging_rules.md)，本节为日志分类树和级别语义概要参考。

**所有日志必须使用分类流式宏：**
```cpp
qCInfo(lcServer) << "message" << variable;    // 正确
qCWarning(lcXxx, "fmt %s", arg);              // 错误 - 禁止 printf 风格
qWarning() << "message";                      // 错误 - 禁止无分类日志
```

### 日志分类树（六棵一级树）

| 树根 | 分类变量 | 覆盖范围 |
|------|---------|----------|
| `app` | `lcApp` | 应用入口、生命周期、Translation |
| `core.*` | `lcCoreProtocol`, `lcCoreThreading`, `lcCoreConfig` | 协议、线程、配置 |
| `server.*` | `lcServer`, `lcServerNetwork`, `lcServerCapture`, `lcServerCaptureDxgi`, `lcServerEncode`, `lcServerQueue`, `lcServerClientHandler`, `lcServerInput` | 服务端全链路 |
| `client.*` | `lcClient`, `lcClientSession`, `lcClientSessionDecode`, `lcClientSessionProtocol`, `lcClientGL`, `lcClientRemoteWindow` | 客户端全链路 |
| `ui.*` | `lcUI`, `lcUIMainWindow`, `lcUISettingsDialog` | 用户界面 |
| `test.*` | `lcTest`, `lcTestScreenCapture`, `lcTestScreenCaptureIntegration`, `lcTestClientHandler`, `lcTestProducerConsumer` | 测试 |

**类别字符串命名**：统一 `domain.component[.subcomponent]` 点分格式，默认两级，三级仅用于独立调试子组件。

**默认级别**：所有分类 `QtDebugMsg`，运行时通过 `QLoggingCategory::setFilterRules()` 按需控制。

错误日志推荐使用 `RdError::logLabel()` 而非裸字符串：
```cpp
qCWarning(lcServer) << error.logLabel();      // 推荐
```

所有日志分类在 `src/common/logging/LoggingCategories.h` 中声明，在对应 `.cpp` 中定义。禁止在其他文件中定义 `Q_LOGGING_CATEGORY` 或 `Q_DECLARE_LOGGING_CATEGORY`。新增分类时必须添加到 `LoggingCategories.h/.cpp`。

### 日志级别语义规范

| 级别 | 受众 | 语义 | 示例 |
|------|------|------|------|
| `qCDebug` | 开发者 | 开发期追踪，正常运行时无意义 | 构造/析构、状态跃迁、算法中间值 |
| `qCInfo` | 运维/用户 | 可观测的运行时事件 | 服务启动/停止、客户端连接/断开、初始化成功 |
| `qCWarning` | 运维/开发者 | 可恢复异常，系统已自行处理 | 重试成功、降级方案、资源临时不足 |
| `qCCritical` | 所有人 | 不可恢复错误，功能受损 | 异常崩溃、关键线程失败、数据损坏 |

**判定规则：**
1. "如果这条日志没开，你会后悔吗？" — 后悔 → qCInfo；不 → qCDebug
2. "这条日志出现在正常生产环境合理吗？" — 合理 → qCInfo；不合理 → qCDebug
3. "系统自己修好了吗？" — 修好了 → qCWarning；没修好 → qCCritical

**默认过滤建议：** 运行时设置 `*.debug=false` 即可获得有意义的运维视图。

## 编译器设置

- **警告视为错误**，全局启用：`-Werror`（GCC/Clang）、`/WX`（MSVC）
- MSVC 额外使用：`/utf-8`、`/Zc:__cplusplus`、`NOMINMAX`、`WIN32_LEAN_AND_MEAN`
- 测试目标使用更严格的 `-Wall -Wextra -Wpedantic -Werror`
- **代码风格**：全部 encode/decode 方法、生命周期方法（initialize/startThread/...）已添加 `[[nodiscard]]`

## 平台特定代码

Windows 的 `UltraDesktopService`、`UltraDesktopAgent`、`UltraDesktopCredentialProvider` 是独立目标，由 [src/unattended/windows/CMakeLists.txt](src/unattended/windows/CMakeLists.txt) 定义。主程序各版本的源码、头文件及翻译扫描均排除 `src/unattended/`。跨模块引用共享头时使用 `#include "unattended/windows/LocalProtocol.h"` 等相对 `src/` 的路径。安装工具只在 Windows 构建，入口见 [packaging/windows/CMakeLists.txt](packaging/windows/CMakeLists.txt)。

输入模拟器有平台变体，位于 `src/server/simulator/` 下按平台分子目录：`windows/`、`macos/`、`linux/`。CMake 自动收集 `.cpp` / `.cc` / `.cxx`，并在 Apple 平台收集 `.mm`；平台选择通过文件内 `#ifdef Q_OS_*` 编译期守卫实现。

### macOS 平台实现状态

以下两个 Objective-C++（`.mm`）实现已接入当前 macOS 构建，但受第三方缓存缺口影响尚未在 macOS 编译和真机验证：

- **`AvFoundationCapture`**（`src/server/capture/macos/AvFoundationCapture.mm`）：
  macOS ScreenCaptureKit 屏幕捕获（macOS 13.0+），通过 PIMPL 隔离 ObjC 类型；权限、初始化或首帧获取失败时回退 Qt QScreen。

- **`MacOSImageDecoder`**（`src/client/decode/macos/MacOSImageDecoder.mm`）：
  使用 ImageIO/CoreGraphics 解码 JPEG；平台解码失败时由 `DecodeWorker` 对当前帧重试 TurboJPEG，并在成功后切换到 CPU 解码器。

根 CMake 已启用 `OBJCXX`、收集 `.mm`，并在目标创建后配置所需框架。补齐 macOS 平台缓存后，仍需在目标设备验证捕获、解码及回退路径。

## 测试

平台、依赖和配置会影响可用测试。用 `ctest --test-dir build/windows -C Debug -N` 查看当前注册清单，按平台及配置替换参数。常规 Qt 测试在 [test/CMakeLists.txt](test/CMakeLists.txt) 中通过 [add_rd_test()](cmake/TestHelpers.cmake) 声明，支持 `EXTRA_SOURCES`、`EXTRA_ENV` 等参数。Windows 验证还须关注以下项目。

- `test/unattended/windows/` 中的 `UnattendedTest` 和 `AgentClipboardTest` 覆盖服务与会话 Agent。剪贴板测试使用 Qt 离屏平台。
- [packaging/windows/CMakeLists.txt](packaging/windows/CMakeLists.txt) 将 `test/packaging/windows/test_products.cpp` 注册为 `InstallerProductsTest`。完成两种发布包的构建后，另行运行 [TestPackages.ps1](test/packaging/windows/TestPackages.ps1) 离线检查包内容，命令见[构建指南](docs/BUILD.md#release-调试符号)。离线测试无需安装 MSI 或执行 `-deploy`。

## 已移除的功能

- **音频协议**：AUDIO_DATA/AUDIO_FORMAT 枚举 + AudioData 结构体 + AudioSettings 配置（未实现）
- **性能叠加层**：ClientRemoteWindow::drawPerformanceInfo()（m_showPerformanceInfo 恒为 false）
- **ServerManager / ServerWorker**：整类删除，服务端编排逻辑由 `ServerService`（`src/server/service/`）接管，`TcpListener` + `CapturePipeline` + 会话管理统一封装
- **ConfigBinding<T> 模板类** + 7 个 CONFIG_* 便利宏（零引用死代码）
- **DataProcessor / DataValidator / DataCleanerFormatter / IDataStore / InMemoryDataStore**：整类链删除（创建但方法从未调用，原管线已被 JPEG 直编码替代）
- **DataRecord 数据结构**：仅被 DataProcessing 类链引用，随其一并删除
- **test_dataprocessing**：占位测试（类已删除后仅剩 QVERIFY(true)，目标随源代码一并移除）
- **Worker/ThreadManager 性能统计与监控子系统**：Worker::PerformanceStats 结构体 + getPerformanceStats/resetPerformanceStats/updatePerformanceStats/startPerformanceTiming/endPerformanceTiming + performanceStatsUpdated/stateChanged 信号 + isStopped()；ThreadManager::ThreadStats 结构体 + getThreadStats + 监控定时器（setMonitoringInterval/monitoringInterval/setMonitoringEnabled/isMonitoringEnabled/onMonitoringTimer）+ performanceStatsUpdated/threadCreated 信号 + restartThread/startAllThreads/pauseAllThreads/resumeAllThreads（统计"只采集从不消费"，监控定时器默认每 5 秒空转发信号无人订阅）
- **src/common 死常量**：6 个常量头文件中 32 个零引用常量，含文件传输遗留（MaxFilenameLength/DefaultMaxFileSize/MaxFrameSize/MinFrameSize/FrameHeaderSize/MaxErrorMessageLength）、未接线的 GC/内存/CPU 阈值（GarbageCollectionIntervalMs/MemoryWarningThresholdMb/CpuUsageThresholdPercent）、GuiConstants 帧丢弃策略枚举整组、CaptureConstants::IsValidFrameRate、NetworkConstants::IsValidPort 等
- **ErrorCode 死枚举值**（11 个）：NetworkTimeout、AuthChallengeFailed、AuthNotAuthenticated、SessionStartFailed、SessionAlreadyActive、CaptureDxgiError、DataProcessingFailed、QueueEnqueueFailed、ThreadStateError、ConfigInvalid、ConfigFileError（整个"配置"分类随之移除）
- **MessageType 死消息类型**：SCREEN_UPDATE/SCREEN_RESOLUTION/CURSOR_POSITION（从未实现的消息类型）+ AuthResult::UNKNOWN_ERROR
- **SettingsManager 死成员**：contains/childKeys/filePath/isModified 方法 + valueChanged/saved 信号（发射但从未连接）
- **其他死方法**：ThreadSafeQueue::isEmpty/getTotalDropped（及 m_totalDropped 成员）、HistoryEntry::addressPort（与 searchKey 实现重复）

## 代码风格

### Include / 前向声明

> 完整规范见 [Include 前向声明规范](.claude/memory/project_include_forward_declare_rules.md)，本节为快速参考。

**`.h` 文件**：优先前向声明，仅值类型 / 基类 / 内联访问成员时 `#include`。按 标准库 → Qt → 项目内部 → 前向声明 四区块组织，每区块字母序。

**`.cpp` 文件**：需要什么就 include 什么，不做前向声明。按 自身.h → 标准库 → Qt → 项目内部 三区块组织。

**路径格式**（`.h` 和 `.cpp` 统一）：全部使用 `src/` 相对路径，禁止 `../`。
```cpp
#include "common/error/RdError.h"        // ✅ src/ 相对路径
#include "server/capture/ScreenCapture.h" // ✅
#include "../../common/..."               // ❌ 禁止
#include "error/RdError.h"                // ❌ 禁止（依赖额外 -I src/common/）
```
同目录文件使用裸文件名（`"Worker.h"`）。引用 `src/` 内的代码时，CMake 统一提供 `src/` 作为项目头文件根目录。生成头目录以及 `packaging/windows/` 内的共享头目录只提供给需要它们的目标。

**分库策略**：
- **Qt 类型**：用到即 `#include <QtModule/QClass>`，不做前向声明（MOC 兼容）
- **标准库**：用到即 `#include`，不做前向声明
- **信号参数 `const T&`**：跨线程 QueuedConnection 时需 `#include` 完整类型（MOC 需 `Q_DECLARE_METATYPE` 可见）
