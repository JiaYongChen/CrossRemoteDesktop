# 构建指南

## 依赖

| 依赖 | 版本要求 | 获取方式 |
|------|---------|---------|
| Git | 2.15+，需要完整提交历史 | [Git](https://git-scm.com/) |
| Qt | 6.9+（Linux 已验证 6.9.3） | Qt 官方 SDK / aqtinstall |
| OpenSSL | 3.6.2 | `third_party/` 缓存 |
| libjpeg-turbo | 3.1.4.1 | `third_party/` 缓存 |
| nvJPEG / CUDA Runtime | CUDA 12.x（仅 Windows） | `third_party/` 缓存；完整 Toolkit 仅用于维护缓存 |
| CMake | 3.21+ | [cmake.org](https://cmake.org/download/) |
| C++ 编译器 | C++20 支持 | MSVC 2022+ / GCC 13+ / Clang 16+ |

## 获取源码

```bash
git clone <repo-url>
cd CrossRemoteDesktop
```

### 编译版本

[Version.cmake](../Version.cmake) 配置对外发布版本和三段内部技术版本。构建应用或 Windows 服务组件时，`ud_build_version` 读取 `git rev-list --count HEAD`，将编译序号作为内部版本第四段，写入构建目录的 `generated/BuildVersion.h`。同一提交的 Debug、Release 及重复构建使用相同序号。未提交的改动不影响计数。切换 HEAD 后正常执行增量构建即可，头文件内容不变时保留时间戳。

构建需要 Git 和完整历史，请在 CI 中检出完整仓库。浅克隆、缺少 Git 历史、无有效提交或编译序号超过 Windows 版本字段的 65535 上限时，构建会明确报错。不同分支的提交计数可能相同，精确定位提交仍需 Git 哈希。

Windows 主程序、服务和会话 Agent 的 `ProductVersion` 采用发布版本，`FileVersion` 采用四段内部版本。凭据提供程序 DLL 保持独立构建。服务升级使用文件版本前三段判断技术版本升降，继续验证组件摘要和运行服务健康状态。

## 第三方库

项目使用 [vcpkg](https://github.com/microsoft/vcpkg) 获取预编译依赖，产物缓存于 `third_party/` 并提交 git。CMake 构建时直接使用缓存，不调用 vcpkg；当前 Windows x64 和 Linux x64 缓存完整，macOS 各架构的已知缺口见下文。

OpenSSL 的公共头文件位于 `third_party/openssl/include/openssl/`；各平台仅在 `third_party/openssl/include/<OS>-<Arch>/openssl/configuration.h` 保存平台配置头，构建时平台目录优先于公共目录。

项目目标应链接 `OpenSSL::SSL` / `OpenSSL::Crypto`，或在确需路径变量时使用包含平台目录和公共目录的 `OPENSSL_INCLUDE_DIRS`。为避免误用缺少平台 `configuration.h` 的单一路径，项目不导出 `OPENSSL_INCLUDE_DIR`。

Linux x64 缓存使用 `x64-linux` triplet 构建，包含 OpenSSL 3.6.2（Debug/Release 静态库及 Linux 专用 `configuration.h`）和 libjpeg-turbo 3.1.4.1（静态库）。可复现基线为 vcpkg commit `7ff71c68261ecf3b60cdb8772f2e6759ee0a71b1`。

开发者首次设置：Windows 运行 `.claude\scripts\setup-symlinks.bat`；macOS/Linux 运行 `chmod +x .claude/scripts/setup-symlinks.sh && ./.claude/scripts/setup-symlinks.sh`。

## 构建

### 跨平台参数约定

两个脚本使用相同的 kebab-case 参数词汇。Linux/macOS 遵循 POSIX 风格使用双横线长参数，PowerShell 遵循自身语法使用单横线；例如 `--run-tests` 对应 `-run-tests`。参数和值统一使用空格分隔。

| 用途 | Linux / macOS (`build.sh`) | Windows (`build.ps1`) |
|------|----------------------------|-----------------------|
| 构建配置 | `-c, --configuration` | `-c, -configuration` |
| 构建根目录 | `-B, --build-directory` | `-B, -build-directory` |
| 构建目标 | `-t, --target` | `-t, -target` |
| 并行任务数 | `-j, --jobs` | `-j, -jobs` |
| 构建后测试 | `--run-tests` | `-run-tests` |
| 测试标签 | `--test-label` | `-test-label` |
| 测试名称正则 | `--test-regex` | `-test-regex` |
| 仅配置 | `--configure-only` | `-configure-only` |
| 跳过配置 | `--skip-configure` | `-skip-configure` |
| 重建当前配置 | `--rebuild` | `-rebuild` |
| 生成 Windows x64 发布包 | — | `-package Installer`、`-package Portable`、`-package All` |
| 部署或移除开发服务 | — | `-deploy`、`-undeploy` |
| CMake 生成器 | `-G, --generator` | `-G, -generator` |
| Qt SDK 根目录 | `--qt-root` | `-qt-root` |
| 额外 CMake 前缀 | `--prefix-path` | `-prefix-path` |
| 额外 CMake 参数 | `--cmake-argument` | `-cmake-argument` |
| 帮助 | `-h, --help` | `-h, -help` |

PowerShell 参数不区分大小写，原有的 `-RunTests`、`-BuildDirectory`、`-QtRoot` 等写法继续兼容；新文档统一使用上表形式。Bash 的目标、前缀和 CMake 参数可通过重复选项传入多个值；PowerShell 在交互式会话中使用逗号数组，例如 `-target target_a,target_b`。从其他 Shell 通过 `powershell.exe -File` 或 `pwsh -File` 调用时，公共用法建议一次只传一个数组值。

`build-directory` 表示构建根目录，脚本会按配置自动选择独立子目录：

```text
build/
├── debug/
├── release/
├── relwithdebinfo/
└── minsizerel/
```

因此默认 Debug 构建使用 `build/debug`，Release 构建使用 `build/release`。直接调用 CMake 时也应使用相同布局，不能让不同配置共用同一个 CMake 缓存。

### 增量构建与完整重建

日常构建直接运行平台脚本即可。脚本会在配置前调用 [PrepareBuildTree.cmake](../cmake/PrepareBuildTree.cmake)，检查 MSBuild 的 `.AdditionalInputs`、Qt 的 moc 源文件依赖和 AUTOGEN 依赖。删除或重命名源码后，脚本清理引用失效路径的记录和对应的失效生成文件，随后由 CMake 和构建工具刷新依赖。这样可以避免旧的 `timestamp_*.rule` 输入引起 `MSB8064`。普通源码编辑和切换 Git 提交都不会触发整树清理。

若选择跳过配置且检测到失效依赖，脚本会在清理前停止。去掉 `-skip-configure` 或 `--skip-configure` 再运行一次即可。直接调用 `cmake --build` 不会运行脚本的检查。

需要从头编译时，以下命令会清空对应的 **Release 构建目录** 并重新配置和构建。示例中的自定义根目录只影响 `out/build/release`。

```powershell
./build.ps1 -configuration Release -rebuild
./build.ps1 -B out/build -configuration Release -rebuild -target CrossRemoteDesktop
```

```bash
./build.sh --configuration Release --rebuild
./build.sh -B out/build --configuration Release --rebuild --target CrossRemoteDesktop
```

- 重建可与指定目标和运行测试合用。即使只指定一个目标，仍会先清空当前配置的整个构建目录，随后只构建所选目标和依赖。请勿在构建目录存放个人文件。需要的自定义 CMake 参数应随重建命令重新传入。
- 重建与跳过配置、仅配置互斥。脚本核对缓存记录的源码和构建路径，拒绝清理来源不明的非空目录、移动过的缓存、包含链接的待清理目录以及项目根目录下的 `Debug/`、`Release/`。其他配置不会被清空。程序输出目录只按正常构建流程更新二进制和运行时依赖，保留用户配置及数据。

Linux 和 macOS 可运行 `bash test/scripts/test_build_cleanup.sh`。该测试在临时目录创建独立 CMake 工程，无需 Qt，覆盖依赖失效、重建、跳过配置以及符号链接和用户文件保护。

### Windows

Windows 需要 CMake 3.21+。PowerShell 构建脚本使用 Visual Studio Installer 自带的 `vswhere` 检测已安装的 C++ 工具，选择当前 CMake 支持的最新 Visual Studio，最低支持 VS 2019 16.11，推荐 VS 2022 或更新版本；默认显式指定 x64。检测同时支持独立 Build Tools 和预览版，不依赖 CMake 的默认生成器或 `CMAKE_GENERATOR` 环境变量。脚本兼容 Windows PowerShell 5.1 和 PowerShell 7：

使用 **VS 2026 时需要 CMake 4.2+**，因为 `Visual Studio 18 2026` 生成器从该版本才开始提供（见 [CMake 官方说明](https://cmake.org/cmake/help/latest/generator/Visual%20Studio%2018%202026.html)）。如果已经安装 VS 2026，但 PATH 中仍是 CMake 3.x，需升级 CMake，并使用 `Get-Command cmake -All` 确认脚本实际调用的路径和 `cmake --version` 的版本。脚本会区分“缺少 C++20 工具链”和“已安装工具链，但 CMake 不支持其生成器”。

Qt SDK 会自动从各盘符根目录、`Program Files`、`Program Files (x86)` 和用户目录下的 `Qt*` 目录查找，支持 `Qt/<版本>/<MSVC套件>` 和 `Qt<版本>/<MSVC套件>` 布局。例如 `D:/Qt/6.9.1/msvc2022_64`、`E:/Qt/6.9.1/msvc2022_64` 及 `E:/Program Files/Qt/6.9.1/msvc2022_64` 均可自动发现。搜索按目标架构筛选 MSVC 套件，并检查 `Qt6Config.cmake`；不会递归扫描整盘。显式 `-qt-root` / `CMAKE_PREFIX_PATH` 和 `Qt6_DIR`、`QTDIR` 环境提示优先于自动搜索结果，自定义布局仍可用 `-qt-root` 指定。

```powershell
./build.ps1
./build.ps1 -configuration Release -jobs 8
./build.ps1 -run-tests
./build.ps1 -qt-root C:\Qt\6.9.3\msvc2022_64
./build.ps1 -help
```

在其他 Shell 中可改用 `powershell.exe -File ./build.ps1` 或 `pwsh -File ./build.ps1`。可用 `-generator 'Visual Studio 17 2022'` 指定已安装的版本，或用 `-cmake-argument '-A','ARM64'` 显式选择架构（仍需对应平台依赖缓存）。兼容的缓存会复用原 Visual Studio 实例；如果缓存绑定了 VS 2013、x86 或其他不兼容配置，脚本会先确认可用的新工具链，再自动删除当前配置目录中的 `CMakeCache.txt` 和 `CMakeFiles` 并重新配置，保留其他文件及其他配置目录。未找到可用工具链时不会清理缓存。使用 `-skip-configure` 时不执行清理，遇到不兼容缓存需去掉该选项后重试。也可直接调用 CMake：

```powershell
cmake -S . -B build/debug -DCMAKE_BUILD_TYPE=Debug -G "Visual Studio 17 2022" -A x64
cmake --build build/debug --config Debug
```

必须使用 VS 生成器（非 Ninja），需要 `/FS` 避免 PDB 锁冲突。

可用隔离的模拟安装验证脚本的工具链选择、缓存迁移和其他配置保留行为：

```powershell
pwsh -NoProfile -File test/scripts/test_buildscript.ps1
# 也支持 Windows PowerShell 5.1：
powershell.exe -NoProfile -ExecutionPolicy Bypass -File test/scripts/test_buildscript.ps1
cmake -P test/scripts/test_windows_qt_discovery.cmake
cmake -P test/scripts/test_nvjpeg_runtime.cmake
```

安装 Visual Studio 和 Qt 后，可在临时目录运行实际编译回归测试。脚本创建独立 Qt 工程，检查增量复用、删除和重命名源码后的 MSBuild 依赖、重建范围及目录保护。

```powershell
./test/scripts/test_build_cleanup.ps1 -QtRoot C:\Qt\6.9.3\msvc2022_64
```

#### Windows 发布包

普通 `./build.ps1` 和 `./build.ps1 -configuration Release` 生成的是开发版。需要分发时，在项目根目录按需选择一条打包命令。

```powershell
./build.ps1 -package All
./build.ps1 -package Installer
./build.ps1 -package Portable
```

打包使用 Release 配置，要求 x64 Visual Studio 工具链、对应的可再发行运行库、Windows SDK 和含 `lrelease`、`qtbase_zh_CN.qm` 的 Qt SDK。MSI 使用系统的 Windows Installer 接口和 `makecab.exe` 生成。打包本身不安装程序，也不部署服务。每次打包都在构建根目录下的 `packages` 中写入所选包及其 `SHA256SUMS.txt`。例如，`-B out/build -package All` 输出到 `out/build/packages`。

| 默认输出 | 用途 |
| --- | --- |
| `build/packages/UltraDesktop-1.0.0-Windows-x64.msi` | 安装、升级和修复。包括主程序、系统服务、Agent、只读登录预览组件和 `uninstall.exe` |
| `build/packages/UltraDesktop-1.0.0-Windows-x64-Portable.zip` | 解压到可写目录使用。仅包含便携版主程序和运行依赖，无安装、服务或卸载工具 |

[WindowsPackages.cmake](../cmake/WindowsPackages.cmake) 分别构建安装版和便携版主程序。[打包脚本](../windows/installer/Package.ps1) 按清单复制运行库、插件和翻译，不收集用户的 `Data`、旧配置、日志或调试文件。请勿直接压缩开发目录作为发布包。可使用 `Get-FileHash -Algorithm SHA256 .\build\packages\*.msi` 或同样的 ZIP 文件命令比对校验清单。安装目录、旧服务迁移及卸载时的数据选择详见 [Windows 使用说明](WINDOWS_LOCK_SCREEN.md#安装升级和修复)。

#### 开发服务

默认开发版只在当前已解锁的用户桌面临时接受连接。若需要测试无人值守、物理控制台或原生登录预览，可在专用测试机上显式部署。部署和移除都会请求管理员授权，涉及真实的 Windows 服务、登录预览组件及注册信息。

```powershell
# 二选一，构建并部署指定配置的开发服务
./build.ps1 -configuration Debug -deploy
./build.ps1 -configuration Release -deploy

# 测试结束后移除开发服务，无需先构建
./build.ps1 -undeploy
```

- 开发服务部署到 `%ProgramFiles%\UltraDesktop Development`，使用独立授权和身份。它与正式服务共用同一服务名和登录组件注册位置。已有正式、旧版或归属不明的服务时，开发脚本拒绝接管。仅需测试临时被控时可直接运行开发版，并为它选择未占用的端口。
- 部署后重新启动对应配置的 `UltraDesktop.exe`，在已解锁的本地控制台完成授权。只有路径匹配的开发程序使用该开发服务。重新编译导致程序或组件摘要改变时，需重新执行 `-deploy`。普通启动不会自动部署或更新服务。移除开发服务后，重新启动开发程序将恢复临时被控。
- `-package`、`-deploy`、`-undeploy` 三者互斥，均不可与 `-target`、`-configure-only` 或 `-run-tests` 合用。打包不接受非 Release 配置。部署和移除只接受 Debug、Release，移除还不能组合 `-rebuild` 或 `-skip-configure`。

### macOS

macOS 的 Objective-C++ 平台实现和 CMake 接入已完成：Apple 构建会启用 `OBJCXX`、收集 `.mm` 源文件，并在目标创建后链接 ScreenCaptureKit、ImageIO/CoreGraphics 等框架。应用以 `.app` bundle 生成，`Info.plist` 含屏幕录制用途说明；首次捕获会触发系统授权。ScreenCaptureKit 初始化失败时回退 Qt QScreen；ImageIO/CoreGraphics 解码失败时由工作线程回退 TurboJPEG。

当前仍被第三方缓存阻塞：x64 缺少 `third_party/libjpeg-turbo/lib/macOS-x64/libturbojpeg.a` 和 OpenSSL Debug 静态库；ARM64 尚未提供 OpenSSL/libjpeg-turbo 平台缓存。因此上述接入尚未在 macOS 构建和真机运行中验证。

推荐安装 Qt 6.9.3 Desktop SDK 和 ImageFormats 模块（完整测试中的 WEBP 编解码需要该模块）：

```bash
uvx --from aqtinstall==3.3.0 aqt install-qt \
  --outputdir "$HOME/Qt" \
  mac desktop 6.9.3 clang_64 \
  --modules qtimageformats
```

`build.sh` 的参数解析、路径处理和作业数检测兼容 macOS 自带 Bash 3.2；补齐当前宿主架构缓存后，调用形式为：

```bash
./build.sh
./build.sh --run-tests
./build.sh --qt-root "$HOME/Qt/6.9.3/macos"
```

脚本和 CMake 当前按宿主机架构选择依赖缓存，仅计划支持原生单架构构建，不支持 Apple Silicon 上的 x86_64 交叉构建或 Universal 构建。补齐缓存后，需要直接排障时也可调用 CMake：

```bash
cmake -S . -B build/debug -DCMAKE_BUILD_TYPE=Debug
cmake --build build/debug --config Debug
```

### Linux

以 Ubuntu 为例，先安装编译器和平台开发头：

```bash
sudo apt install build-essential cmake pkg-config libgl1-mesa-dev libx11-dev libxtst-dev
cmake --version
```

请确认安装结果为 CMake 3.21 或更高版本；发行版软件源版本过旧时，需要改用新版 CMake 安装源或官方发行包。

当前已验证的 Linux 基线使用 `QScreen::grabWindow` 捕获和 CPU TurboJPEG 解码。PipeWire 与 VA-API 仅保留 fail-closed 占位实现，CMake 不链接依赖、也不定义 `HAS_PIPEWIRE` / `HAS_VAAPI`；即使系统已安装相应开发包，也不会误启用未完成后端。未来完成门户授权、流生命周期和有效 VA 解码上下文后，再显式接入。

推荐安装 Qt 6.9.3 Desktop SDK 和 ImageFormats 模块（测试中的 WEBP 编解码需要该模块）：

```bash
uvx --from aqtinstall==3.3.0 aqt install-qt \
  --outputdir "$HOME/Qt" \
  linux desktop 6.9.3 linux_gcc_64 \
  --modules qtimageformats
```

推荐使用仓库根目录的 `build.sh`；当前已验证平台为 Linux。脚本也兼容 Darwin，但 macOS 缓存缺口见上节。在其他目录可通过脚本实际路径调用：

```bash
./build.sh
./build.sh --configuration Release --jobs "$(nproc)"
./build.sh --run-tests
./build.sh --target test_threadmanager --run-tests --test-regex ThreadManagerTest
./build.sh --qt-root "$HOME/Qt/6.9.3/gcc_64"
```

使用 `./build.sh --help` 可查看目标、测试筛选、生成器及额外 CMake 参数等完整选项。也可直接调用 CMake：

```bash
cmake -S . -B build/debug -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_PREFIX_PATH="$HOME/Qt/6.9.3/gcc_64"
cmake --build build/debug --config Debug --parallel
```

若无系统包安装权限，可把 OpenGL/X11 开发包解压到用户目录，并通过可重复的 `--prefix-path` 传入额外前缀：

```bash
./build.sh \
  --qt-root "$HOME/Qt/6.9.3/gcc_64" \
  --prefix-path "$HOME/.local/share/crossrd-linux-sdk/usr"
```

### 脚本约定

- 两个脚本都可从任意工作目录通过其实际路径调用。相对的构建根目录以项目根目录为基准；`qt-root` 和 `prefix-path` 均以调用目录为基准。
- 首次可用 `./build.sh --configure-only` 或 `./build.ps1 -configure-only` 只生成对应配置的构建树；后续用 `--skip-configure` / `-skip-configure` 增量构建。跳过配置要求对应配置目录（如 `build/debug`）中已有 `CMakeCache.txt`。
- `configure-only` 不能与 `skip-configure` 或 `run-tests` 同时使用。指定测试目标时，脚本只构建所选目标，不会自动构建筛选条件匹配的其他测试。
- CMake 构建树位于 `build/<配置小写>/`；最终程序仍输出到项目根目录的 `Debug/` 或 `Release/`，不在 `build/` 中。
- 额外 CMake 选项可通过 `build.sh --cmake-argument '-D...'`（也可放在 `--` 后）或 `build.ps1 -cmake-argument '-D...'` 传入。PowerShell 的稳定接口是显式参数，不提供 `--` 透传。
- `qt-root` 会作为 `CMAKE_PREFIX_PATH` 第一项，之后依次追加 `prefix-path`；Windows 现与 Linux/macOS 使用相同的合并规则。
- 脚本能够解析平台并编排 CMake 命令，不等同于目标平台的依赖缓存和运行时后端已经完成验证。
- 两个平台脚本运行 CTest 时都会传递 `--no-tests=error`；拼错 `test-regex` / `test-label` 并导致零匹配时，脚本会失败。

## 运行测试

推荐由平台脚本完成构建并运行测试：

```bash
# Linux（macOS 需先补齐前述第三方缓存）
./build.sh --run-tests
./build.sh --run-tests --test-label unit
./build.sh --target test_threadmanager --run-tests --test-regex ThreadManagerTest
```

```powershell
# Windows
./build.ps1 -run-tests
./build.ps1 -run-tests -test-label unit
./build.ps1 -target test_threadmanager -run-tests -test-regex ThreadManagerTest
```

也可在已有构建目录中直接调用 CTest：

```bash
cd build/debug
ctest -C Debug --output-on-failure               # 全部测试
ctest -C Debug --output-on-failure --no-tests=error -L unit        # 仅单元测试
ctest -C Debug --output-on-failure --no-tests=error -L integration # 仅集成测试
ctest -C Debug --no-tests=error -R ThreadManagerTest               # 按名称运行
```

测试清单随平台、Qt 翻译工具及 SDK 可用性而变化。可用 `ctest --test-dir build/debug -C Debug -N` 列出当前配置实际注册的测试。Windows 下可单独验证临时被控和服务维护流程。以下测试使用环回连接、模拟桌面或模拟系统接口，真实安装和登录行为另见[实机验收建议](WINDOWS_LOCK_SCREEN.md#验收建议)。

```powershell
ctest --test-dir build/debug -C Debug --output-on-failure --no-tests=error -R '^(TemporaryServerTest|ServiceLifecycleTest)$'
```

## IDE 配置

### Qt Creator
1. 打开 `CMakeLists.txt` 作为项目
2. Kit 选择 Qt 6.9+ 的 Desktop 配置
3. Debug 构建目录设为 `build/debug`，Release 构建目录设为 `build/release`

### Visual Studio
通过 VS 的「打开 CMake 项目」直接打开 `CMakeLists.txt`

## 常见问题

### Q: 构建报 `Qt6 not found`

优先将 Qt SDK 根目录交给平台脚本：

```bash
# Linux
./build.sh --qt-root /path/to/Qt/6.9.3/gcc_64 --configure-only

# macOS（补齐对应架构缓存后）
./build.sh --qt-root /path/to/Qt/6.9.3/macos --configure-only
```

```powershell
./build.ps1 -qt-root C:\Qt\6.9.3\msvc2022_64 -configure-only
```

直接使用 CMake 时：

```bash
# Linux
cmake -S . -B build/debug -DCMAKE_BUILD_TYPE=Debug -DCMAKE_PREFIX_PATH=/path/to/Qt/6.9.3/gcc_64

# macOS（补齐对应架构缓存后）
cmake -S . -B build/debug -DCMAKE_BUILD_TYPE=Debug -DCMAKE_PREFIX_PATH=/path/to/Qt/6.9.3/macos
```

### Q: Windows PDB 锁定错误
确保使用 VS 生成器。如切换过生成器，只删除受影响的配置目录（如 `build/debug`）后重新配置，不要删除包含其他配置的整个 `build/`。

### Q: nvJPEG 链接错误
nvJPEG 仅在 Windows 构建中启用，使用 `third_party/nvjpeg/` 内缓存的 CUDA 12.x 文件；缓存不完整时 CMake 会停止并列出缺失文件。Linux 固定使用 CPU TurboJPEG，VA-API 当前显式禁用。macOS 的解码状态见 [平台支持](PLATFORM_SUPPORT.md)。

### Q: 启动时提示找不到 cudart64_12.dll

Windows 程序直接链接 CUDA Runtime 和 nvJPEG，运行目录必须同时包含 `cudart64_12.dll` 和 `nvjpeg64_12.dll`。两者均缓存于 `third_party/nvjpeg/bin/Windows-x64/`，构建后会自动复制到程序输出目录；测试从同一缓存目录加载。启动程序不应依赖开发机 CUDA Toolkit 的 PATH。

更新源码后重新构建主程序即可补齐部署。维护缓存时，`cudart64_12.dll` 应从与缓存头文件/导入库对应的 CUDA Toolkit 获取；当前缓存使用 CUDA Runtime 12.8。

### Q: 翻译文件未更新
```bash
cmake --build build/debug --target update_translations
```
