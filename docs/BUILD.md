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
| 多配置生成器 | Windows 使用 Visual Studio，Linux 使用 Ninja Multi-Config，macOS 使用 Xcode | 见下文各平台要求 |

## 获取源码

```bash
git clone <repo-url>
cd CrossRemoteDesktop
```

### 编译版本

[Version.cmake](../Version.cmake) 配置对外发布版本和三段内部技术版本。构建应用或 Windows 服务组件时，`ud_build_version` 读取 `git rev-list --count HEAD`，将编译序号作为内部版本第四段，分别写入工程目录的 `generated/Debug/BuildVersion.h` 或 `generated/Release/BuildVersion.h`。同一提交的 Debug、Release 及重复构建使用相同序号。未提交的改动不影响计数。切换 HEAD 后正常执行增量构建即可，头文件内容不变时保留时间戳。

构建需要 Git 和完整历史，请在 CI 中检出完整仓库。浅克隆、缺少 Git 历史、无有效提交或编译序号超过 Windows 版本字段的 65535 上限时，构建会明确报错。不同分支的提交计数可能相同，精确定位提交仍需 Git 哈希。

Windows 主程序、服务和会话 Agent 的 `ProductVersion` 采用发布版本，`FileVersion` 采用四段内部版本。凭据提供程序 DLL 保持独立构建。服务升级使用文件版本前三段判断技术版本升降，继续验证组件摘要和运行服务健康状态。

## 第三方库

项目使用 [vcpkg](https://github.com/microsoft/vcpkg) 获取预编译依赖，产物缓存于 `third_party/` 并提交 git。CMake 构建时直接使用缓存，不调用 vcpkg；当前 Windows x64 和 Linux x64 缓存完整，macOS 各架构的已知缺口见下文。

OpenSSL 的公共头文件位于 `third_party/openssl/include/openssl/`；各平台仅在 `third_party/openssl/include/<OS>-<Arch>/openssl/configuration.h` 保存平台配置头，构建时平台目录优先于公共目录。

项目目标应链接 `OpenSSL::SSL` / `OpenSSL::Crypto`，或在确需路径变量时使用包含平台目录和公共目录的 `OPENSSL_INCLUDE_DIRS`。为避免误用缺少平台 `configuration.h` 的单一路径，项目不导出 `OPENSSL_INCLUDE_DIR`。

Linux x64 缓存使用 `x64-linux` triplet 构建，包含 OpenSSL 3.6.2（Debug/Release 静态库及 Linux 专用 `configuration.h`）和 libjpeg-turbo 3.1.4.1（静态库）。可复现基线为 vcpkg commit `7ff71c68261ecf3b60cdb8772f2e6759ee0a71b1`。

开发者首次设置：Windows 运行 `.claude\scripts\setup-symlinks.bat`；macOS/Linux 运行 `chmod +x .claude/scripts/setup-symlinks.sh && ./.claude/scripts/setup-symlinks.sh`。

## 构建

只支持 **Debug** 和 **Release**，默认构建 Debug。每个平台在同一架构和工具链下共用一个多配置工程和一份 `CMakeCache.txt`。配置工程一次后即可来回切换，以下示例都从仓库根目录执行。

```powershell
# Windows
./build.ps1
./build.ps1 -configuration Release -skip-configure
./build.ps1 -configuration Debug -skip-configure
```

```bash
# Linux / macOS
./build.sh
./build.sh --configuration Release --skip-configure
./build.sh --configuration Debug --skip-configure
```

平台脚本选择对应的生成器。手动调用 CMake 时也必须使用以下生成器，指定其他生成器会报错。用 `cmake --build ... --config Debug` 或 `--config Release` 选择构建配置，运行 CTest 时传入对应的 `-C`。请勿设置 `CMAKE_BUILD_TYPE`、覆盖配置列表或启用跨配置构建。

| 平台 | 生成器 | 工具要求 |
| --- | --- | --- |
| Windows | Visual Studio | C++ 桌面工具、Windows SDK、MSVC 版 Qt |
| Linux | `Ninja Multi-Config` | Ninja、C++20 工具链、`objcopy` 或 `llvm-objcopy` |
| macOS | `Xcode` | 完整 Xcode、对应架构的 Qt 与第三方缓存 |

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

### 构建目录与迁移

平台脚本的 `-B`（`build-directory`）指定构建根目录，默认为 `build/`。脚本自动追加平台名，按需创建共享工程。开发程序与运行依赖输出到 `bin/`。开发版用户数据始终位于源码根目录的 `data/`，按配置和平台隔离。根目录的 `cmake/` 是受版本控制的构建模块源码，请勿清理。

```text
build/
├── windows/             # Visual Studio 工程、缓存、中间文件和测试
├── linux/               # Ninja Multi-Config 工程
└── macos/               # Xcode 工程
bin/
├── debug/
│   ├── windows/         # UltraDesktop.exe
│   ├── linux/           # UltraDesktop
│   └── macos/           # UltraDesktop.app
└── release/             # 同样按平台分开
data/
├── debug/               # 各平台的开发版用户数据
│   ├── windows/
│   ├── linux/
│   └── macos/
└── release/             # 同样按平台分开
distribute/
├── windows/             # 单文件安装 EXE、便携 ZIP 和 SHA256SUMS.txt
├── linux/               # 预留
└── macos/               # 预留
```

| 位置 | 默认构建根 | 自定义 `-B out/build` |
| --- | --- | --- |
| CMake 工程 | `build/<平台>/` | `out/build/<平台>/` |
| 开发程序 | `bin/<配置小写>/<平台>/` | `out/build/bin/<配置小写>/<平台>/` |
| 开发版用户数据 | `data/<配置小写>/<平台>/` | `data/<配置小写>/<平台>/` |
| Release 符号 | `build/<平台>/symbols/release/<目标>/` | `out/build/<平台>/symbols/release/<目标>/` |
| Windows 发布包 | `distribute/windows/` | `distribute/windows/` |

例如，`./build.ps1 -B out/build -configuration Release` 使用 `out/build/windows/`，主程序位于 `out/build/bin/release/windows/UltraDesktop.exe`，与默认构建的 Release 共用 `data/release/windows/`。切回 Debug 时继续传入相同的 `-B out/build`，数据改用 `data/debug/windows/`。同一源码树下即使使用不同的构建根，也请避免同时运行同一平台、同一配置的多个开发副本。

直接调用 CMake 时，`-B` 应指定包含小写平台名的完整工程目录，例如 `-B out/build/windows`。更换生成器、架构、编译器或工具链时，请另选构建根目录。不要将 `data/` 或其子目录用作构建根。构建、重建和打包均应保留用户数据及旧目录原件。

**已有开发版数据的迁移**由对应构建输出位置的主程序在首次图形启动时处理。使用原账户启动需要迁移的那份程序，尤其是曾使用多个 `-B` 目录时。新版只核验本次程序对应的旧目录，不遍历其他构建根或配置。

- Windows 开发版将当前程序旁的 `bin/<配置小写>/windows/Data/` 迁移至 `<项目根>/data/<配置小写>/windows/`。目标目录须归当前账户所有。既有目录和文件保留原权限，不检查 DACL 模板。若旧目录或待迁移文件归 `BUILTIN\Administrators` 所有，当前账户须通过 DPAPI 解密并验证该目录中的 `access-code.bin` 或 `identity.bin`。所有待迁移文件仍须逐项通过检查。失败时请按提示的步骤和路径核对[数据归属](WINDOWS_LOCK_SCREEN.md#数据目录与导入)。
- Linux 和 macOS 只迁移旧程序旁的 `config.json` 和符合命名规则的导入备份。用户加密密钥 `<GenericDataLocation>/UltraDesktop/access-key.bin` 和旧日志保留原位，新日志目录为 `data/<配置小写>/<平台>/logs/`。
- 迁移保留源文件。已存在且等价的目标文件继续沿用，发现冲突或路径不安全时停止。迁移完成后不再自动导入同一份旧数据。终端查询不触发迁移。

当脚本检测到旧的 `debug/cmake/CMakeCache.txt`、`release/cmake/CMakeCache.txt` 或旧运行目录时，会停止并提示迁移。若要暂时保留原目录，可先用新的 `-B` 路径构建。要切换到默认布局，请按以下步骤迁移。

1. 退出开发程序和正在使用旧工程的 IDE，备份旧平台目录及其两份缓存。例如，将原有的 `build/windows/` 整体移到单独的备份位置，给新工程留出空目录。分别核对旧的 `debug/bin/` 和 `release/bin/` 中的 `Data/`、身份数据、历史记录、`config.json` 和日志。更早的版本还可能使用 `build/bin/Debug/`、`build/bin/Release/` 或仓库根目录的 `Debug/`、`Release/`。
2. 分别核对 Debug 与 Release 的旧数据。上面列出的自动迁移只读取匹配的旧位置，更早布局的文件请先保留并按需手动导入配置。不要把旧配置或身份文件直接覆盖到 `data/`。保留 `distribute/` 和历史发布包。
3. 首次运行平台脚本时省略 `-skip-configure` 或 `--skip-configure`，在新位置生成一份共享工程。旧缓存记录了绝对路径，请勿直接复制为新缓存。分别构建并核对两个配置的程序、数据和日志后再处理旧备份。
4. Windows 开发版可通过「应用程序设置 → 导入旧配置」[导入旧版配置](WINDOWS_LOCK_SCREEN.md#数据目录与导入)。已部署的开发服务绑定程序路径，迁移后如仍需该服务，请[重新部署](#开发服务)。

### 增量构建与完整重建

日常构建直接运行平台脚本即可。脚本会在配置前调用 [PrepareBuildTree.cmake](../cmake/PrepareBuildTree.cmake)，检查 MSBuild 的 `.AdditionalInputs`、Qt 的 moc 源文件依赖和 AUTOGEN 依赖。删除或重命名源码后，脚本清理引用失效路径的记录和对应的失效生成文件，随后由 CMake 和构建工具刷新依赖。这样可以避免旧的 `timestamp_*.rule` 输入引起 `MSB8064`。普通源码编辑和切换 Git 提交都不会触发整树清理。

若选择跳过配置且检测到失效依赖，脚本会在清理前停止。去掉 `-skip-configure` 或 `--skip-configure` 再运行一次即可。直接调用 `cmake --build` 不会运行脚本的检查。

需要从头编译时，以下命令会重新配置共享工程，再调用生成器清理并重建当前平台的 **Release 产物**。重建不会删除共享缓存、另一配置的程序、用户数据或已生成的发布包。

```powershell
./build.ps1 -configuration Release -rebuild
./build.ps1 -B out/build -configuration Release -rebuild -target CrossRemoteDesktop
```

```bash
./build.sh --configuration Release --rebuild
./build.sh -B out/build --configuration Release --rebuild --target CrossRemoteDesktop
```

- 重建可以和指定目标、运行测试合用。指定目标时，生成器先清理所选配置，随后只构建指定目标和依赖。运行测试前确认所需测试目标已经构建。
- 重建与跳过配置、仅配置互斥。脚本会拒绝重建没有可核验缓存的非空工程目录，也会拒绝指向源码、程序输出、发布包或经过符号链接的危险路径。遇到不兼容的工具链或来源不明的缓存时，请使用新的 `-B` 目录。手动删除自定义构建根目录会连同其下的 `bin/` 和用户数据一起删除。

Linux 和 macOS 可运行 `bash test/scripts/test_build_cleanup.sh`。该测试在临时目录创建独立 CMake 工程，无需 Qt，覆盖依赖失效、重建、跳过配置以及符号链接和用户文件保护。

### Windows

Windows 需要 CMake 3.21+。脚本兼容 Windows PowerShell 5.1 和 PowerShell 7。首次配置时，脚本使用 Visual Studio Installer 自带的 `vswhere` 检测已安装的 C++ 工具，选择当前 CMake 支持的最新 Visual Studio。工具链检测最低支持 VS 2019 16.11，推荐 VS 2022 或更新版本。默认目标为 x64。检测支持独立 Build Tools 和预览版，不依赖 CMake 的默认生成器或 `CMAKE_GENERATOR` 环境变量。

使用 **VS 2026 时需要 CMake 4.2+**，因为 `Visual Studio 18 2026` 生成器从该版本才开始提供（见 [CMake 官方说明](https://cmake.org/cmake/help/latest/generator/Visual%20Studio%2018%202026.html)）。如果已经安装 VS 2026，但 PATH 中仍是 CMake 3.x，需升级 CMake，并使用 `Get-Command cmake -All` 确认脚本实际调用的路径和 `cmake --version` 的版本。脚本会区分“缺少 C++20 工具链”和“已安装工具链，但 CMake 不支持其生成器”。

Qt SDK 会自动从各盘符根目录、`Program Files`、`Program Files (x86)` 和用户目录下的 `Qt*` 目录查找，支持 `Qt/<版本>/<MSVC套件>` 和 `Qt<版本>/<MSVC套件>` 布局。例如 `D:/Qt/6.9.1/msvc2022_64`、`E:/Qt/6.9.1/msvc2022_64` 及 `E:/Program Files/Qt/6.9.1/msvc2022_64` 均可自动发现。搜索按目标架构筛选 MSVC 套件，并检查 `Qt6Config.cmake`；不会递归扫描整盘。显式 `-qt-root` / `CMAKE_PREFIX_PATH` 和 `Qt6_DIR`、`QTDIR` 环境提示优先于自动搜索结果，自定义布局仍可用 `-qt-root` 指定。

```powershell
./build.ps1
./build.ps1 -configuration Release -jobs 8
./build.ps1 -run-tests
./build.ps1 -qt-root C:\Qt\6.9.3\msvc2022_64
./build.ps1 -help
```

在其他 Shell 中可改用 `powershell.exe -File ./build.ps1` 或 `pwsh -File ./build.ps1`。可用 `-generator 'Visual Studio 17 2022'` 指定已安装的版本，或用 `-cmake-argument '-A','ARM64'` 显式选择架构（仍需对应平台依赖缓存）。

后续构建复用缓存中的 Visual Studio 实例。若该实例已移除，或生成器、架构、工具链与缓存不匹配，脚本会停止并保留共享工程。需要切换工具链时请另选 `-B` 目录。直接调用 CMake 时可用以下命令生成一份 VS 2022 工程并构建两种配置。

```powershell
cmake -S . -B build/windows -G "Visual Studio 17 2022" -A x64
cmake --build build/windows --config Debug
cmake --build build/windows --config Release
```

[无人值守模块](../src/unattended/windows/CMakeLists.txt) 独立构建服务、会话 Agent 和登录预览 DLL。Release 下的开发版、安装版和便携版共用 [Windows 应用清单](../resources/windows/UltraDesktop.manifest)。默认工程按 `Debug`、`Release` 隔离以下生成文件，使用自定义构建根时将 `build/` 换成对应路径。

| 文件 | 位置 |
| --- | --- |
| 服务组件摘要 | `build/windows/unattended/<配置>/UpdateManifest.h` |
| 原生安装及卸载工具 | `build/windows/distribution/tools/<配置>/`，其中 `Setup.exe` 仍需打包 |
| 编译后的翻译 | `build/windows/translations/<配置>/` |

可用以下脚本模拟 Visual Studio 安装环境，验证工具链选择和共享缓存保护。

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

打包使用 Release 配置，要求 x64 Visual Studio 工具链、对应的可再发行运行库、Windows SDK 和含 `lrelease`、`qtbase_zh_CN.qm` 的 Qt SDK。`Installer` 只生成单文件安装 EXE，`Portable` 只生成便携 ZIP，`All` 同时生成两种包。每次打包都会更新 `distribute/windows/SHA256SUMS.txt`，其中只列出本次生成的包。打包本身不安装程序，也不部署服务。

使用 `-B out/build -package All` 时，打包中间文件位于 `out/build/windows/distribution/`，发布包仍写入项目根目录下的 `distribute/windows/`。如需保留旧包，请在重新打包前单独归档。目前只有 Windows 提供打包命令。

| 默认输出 | 用途 |
| --- | --- |
| `distribute/windows/UltraDesktop-1.0.1-Windows-x64-Setup.exe` | 双击安装、升级或修复。包括主程序、系统服务、Agent、只读登录预览组件和 `uninstall.exe` |
| `distribute/windows/UltraDesktop-1.0.1-Windows-x64-Portable.zip` | 解压到可写目录使用。仅包含便携版主程序和运行依赖，无安装、服务或卸载工具 |

[WindowsPackages.cmake](../cmake/WindowsPackages.cmake) 分别构建安装版和便携版主程序。[打包脚本](../packaging/windows/Package.ps1) 按清单复制运行库、插件和翻译，不收集开发版 `data/`、程序旁的 `Data/`、服务身份、旧配置、日志或调试文件。请勿直接压缩开发目录作为发布包。可用 `Get-FileHash -Algorithm SHA256 .\distribute\windows\*-Setup.exe` 或对应的 `*-Portable.zip` 比对校验清单。安装目录、命令行参数、旧 MSI 迁移及卸载时的数据选择详见 [Windows 使用说明](WINDOWS_LOCK_SCREEN.md#安装升级和修复)。

安装和卸载工具使用 Win32 与静态 CRT。打包时用系统 `makecab.exe` 创建单卷 MSZIP 压缩的 CAB。脚本把 CAB、CAB 摘要、独立文件清单及清单摘要分别写入安装 EXE 副本的 `RT_RCDATA` 资源 201–204。摘要采用原始 32 字节 SHA-256，用于发现载荷损坏，不能代替发布者签名。**只分发 `distribute/windows/` 下带版本号的成品**，`distribution/tools/Release/Setup.exe` 尚未嵌入资源。

CAB 内使用 `F0001` 等编号。独立[清单](../packaging/windows/common/Manifest.h)采用无 BOM 的 ASCII 和 LF 换行，`UD1` 首行登记发布版本、四段内部版本、服务组件摘要及登录预览接口摘要。每个编号对应目标区域、相对路径、字节数和 SHA-256。区域 `A` 包含主程序、`uninstall.exe` 和桌面依赖，区域 `S` 包含服务、Agent、登录预览 DLL 和独立运行库。服务固定在 `%ProgramFiles%\UltraDesktop-Service`，安装时还会在此保存受保护的卸载程序副本。

变更依赖时，须同步检查桌面与服务两份文件清单、清单解析规则和服务摘要，重新打包并执行[离线检查](#release-调试符号)。安装 EXE 不含 MSI、维护脚本或自定义操作 DLL。仅迁移已核验的旧 MSI 产品时才调用系统卸载旧版。便携 ZIP 不含服务和卸载组件。

#### 开发服务

默认开发版只在当前已解锁的用户桌面临时接受连接。若需要测试无人值守、物理控制台或原生登录预览，可在专用测试机上显式部署。构建脚本通过 [DeployDevelopment.ps1](../packaging/windows/DeployDevelopment.ps1) 调用 [Manage-Unattended.ps1](../src/unattended/windows/Manage-Unattended.ps1)。部署和移除都会请求管理员授权，涉及真实的 Windows 服务、登录预览组件及注册信息。

```powershell
# 二选一，构建并部署指定配置的开发服务
./build.ps1 -configuration Debug -deploy
./build.ps1 -configuration Release -deploy

# 测试结束后移除开发服务，无需先构建
./build.ps1 -undeploy
```

- 开发服务部署到 `%ProgramFiles%\UltraDesktop Development`，使用独立授权和身份。服务程序目录仍严格检查权限。新旧服务身份目录及 `identity.bin` 须归 SYSTEM 或管理员组所有，允许保留继承权限和额外授权。正式与开发服务共用同一服务名和登录组件注册位置。已有正式、旧版或归属不明的服务时，开发脚本拒绝接管。仅需测试临时被控时可直接运行开发版，并为它选择未占用的端口。
- 部署时登记本次开发程序的实际路径和 `<项目根>\data\<配置小写>\windows`。重新启动对应配置的 `UltraDesktop.exe`，在已解锁的本地控制台完成授权。只有路径匹配的开发程序使用该开发服务。重新编译导致程序或组件摘要改变时，需重新执行 `-deploy`。普通启动不会自动部署或更新服务。
- `-undeploy` 移除开发服务及其登录组件注册，撤销开发授权，保留项目用户数据、`%ProgramData%\UltraDesktop-Development-Service\identity.bin` 和旧开发服务目录下已有的 `Data\service\identity.bin`。再次启动开发程序将恢复临时被控。正式服务的身份及授权独立管理。
- `-package`、`-deploy`、`-undeploy` 三者互斥，均不可与 `-target`、`-configure-only` 或 `-run-tests` 合用。打包不接受非 Release 配置。部署和移除只接受 Debug、Release，移除还不能组合 `-rebuild` 或 `-skip-configure`。

### macOS

需要完整的 Xcode 和对应架构的依赖。用 `xcode-select -p` 和 `xcodebuild -version` 确认当前开发目录指向 Xcode。仅安装 Command Line Tools 无法生成 Xcode 工程。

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
cmake -S . -B build/macos -G Xcode \
  -DCMAKE_PREFIX_PATH="$HOME/Qt/6.9.3/macos"
cmake --build build/macos --config Debug
cmake --build build/macos --config Release
```

### Linux

以 Ubuntu 为例，先安装编译器、Ninja、符号工具和平台开发头。

```bash
sudo apt install build-essential cmake ninja-build binutils pkg-config libgl1-mesa-dev libx11-dev libxtst-dev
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

推荐使用仓库根目录的 `build.sh`。在其他目录可通过脚本实际路径调用。

```bash
./build.sh
./build.sh --configuration Release --jobs "$(nproc)"
./build.sh --run-tests
./build.sh --target test_threadmanager --run-tests --test-regex ThreadManagerTest
./build.sh --qt-root "$HOME/Qt/6.9.3/gcc_64"
```

使用 `./build.sh --help` 可查看目标、测试筛选、生成器及额外 CMake 参数等完整选项。也可直接调用 CMake：

```bash
cmake -S . -B build/linux -G "Ninja Multi-Config" \
  -DCMAKE_PREFIX_PATH="$HOME/Qt/6.9.3/gcc_64"
cmake --build build/linux --config Debug --parallel
cmake --build build/linux --config Release --parallel
```

若无系统包安装权限，可把 OpenGL/X11 开发包解压到用户目录，并通过可重复的 `--prefix-path` 传入额外前缀：

```bash
./build.sh \
  --qt-root "$HOME/Qt/6.9.3/gcc_64" \
  --prefix-path "$HOME/.local/share/crossrd-linux-sdk/usr"
```

### Release 调试符号

Release 保留优化并生成独立调试符号，日志设置入口仍只在 Debug 显示。符号目录为 `build/<平台>/symbols/release/<CMake 目标名>/`。请在下次构建前把对应二进制、符号、完整内部版本和 Git 哈希一起归档。重新链接后即使版本号相同，也要重新核验符号。

| 平台 | 开发版主程序符号（相对于 `symbols/release/`） | 验证依据 |
| --- | --- | --- |
| Windows | `CrossRemoteDesktop/UltraDesktop.pdb` | PE 的 CodeView 记录与 PDB 的 GUID、Age |
| Linux | `CrossRemoteDesktop/UltraDesktop.debug` | ELF build ID、`.gnu_debuglink` 和调试信息所在文件 |
| macOS | `CrossRemoteDesktop/UltraDesktop.app.dSYM` | 可执行文件与 dSYM 的架构和 UUID，DWARF 完整性 |

Windows 的开发版、安装版和便携版主程序都叫 `UltraDesktop.exe`。各自的 `UltraDesktop.pdb` 分别位于 `CrossRemoteDesktop/`、`ud_Installed/` 和 `ud_Portable/`，请保留目标目录。`test_release_symbols.ps1` 核验这三个主程序以及服务、Agent、登录预览 DLL、原生卸载工具和安装工具共 8 对二进制与 PDB。安装工具的符号位于 `ud_setup/Setup.pdb`。

以下命令生成开发版和两种发布包，并离线检查符号及包内容。[TestPackages.ps1](../test/packaging/windows/TestPackages.ps1) 静态读取成品 EXE，检查架构、版本、图标、依赖、资源、CAB 和清单，在临时目录用系统 `expand.exe` 解包，逐项比对安装文件、服务组件摘要、便携 ZIP 及校验清单。测试不启动安装或部署服务。

```powershell
./build.ps1 -configuration Release
./build.ps1 -package All
pwsh -NoProfile -File ./test/scripts/test_release_symbols.ps1 -BuildPath ./build/windows -SetupPath ./distribute/windows/UltraDesktop-1.0.1-Windows-x64-Setup.exe
pwsh -NoProfile -File ./test/packaging/windows/TestPackages.ps1 -BuildPath ./build/windows
```

只重新生成安装包时，可执行 `./build.ps1 -package Installer`，再为上面的 `TestPackages.ps1` 命令添加 `-InstallerOnly`。若已构建开发版 Debug 和 Release，可用 `-IncludeDevelopmentIcons` 一并检查两套开发程序的图标。

先执行上面的 Release 构建，再运行 `installer` 标签下的原生测试，覆盖安装目录、文件占用、服务维护、事务回滚和界面。`NativeServiceTest` 和 `NativeTransactionTest` 采用模拟接口。另向 `test_setup.exe` 传入成品路径可验证实际载荷解包，无需安装。下列示例使用默认构建根。

```powershell
ctest --test-dir build/windows -C Release --output-on-failure --no-tests=error -L installer
$package = '.\distribute\windows\UltraDesktop-1.0.1-Windows-x64-Setup.exe'
./build/windows/distribution/tools/Release/test_setup.exe $package
```

[PreviewInstaller.ps1](../test/packaging/windows/PreviewInstaller.ps1) 通过 `InstallerWindowTest` 的测试程序，在隔离桌面绘制安装、升级、修复和卸载等页面。截图和控件边界写入系统临时目录下的独立空目录。`-WindowPath` 必须指向测试程序，预览不会启动安装。

```powershell
$preview = Join-Path $env:TEMP ('UltraDesktop-Preview-' + [guid]::NewGuid().ToString('N'))
./test/packaging/windows/PreviewInstaller.ps1 -WindowPath ./build/windows/distribution/tools/Release/test_installer_window.exe -OutputDirectory $preview
```

Linux 构建使用 `objcopy` 或 `llvm-objcopy` 分离调试信息，检查脚本需要 `readelf`。macOS 由 Xcode 生成 dSYM，检查时调用 `xcrun dwarfdump`。在对应平台补齐工具和第三方缓存后，先执行 `./build.sh --configuration Release`，再运行相应检查。

```bash
# Linux
bash test/scripts/test_release_symbols.sh build/linux

# macOS
bash test/scripts/test_release_symbols.sh build/macos
```

这些验证脚本接受完整的工程目录。若平台脚本使用 `-B out/build`，请传入 `out/build/windows`、`out/build/linux` 或 `out/build/macos`。

### 脚本约定

- 两个脚本都可从任意工作目录通过其实际路径调用。相对的构建根目录以项目根目录为基准；`qt-root` 和 `prefix-path` 均以调用目录为基准。
- 首次可用 `./build.sh --configure-only` 或 `./build.ps1 -configure-only` 只生成共享工程。后续用 `--skip-configure` / `-skip-configure` 跳过显式配置步骤。此时平台目录（如 `build/windows/`）中必须已有兼容的 `CMakeCache.txt`，两个配置都可以使用它。
- `configure-only` 不能与 `skip-configure` 或 `run-tests` 同时使用。指定测试目标时，脚本只构建所选目标，不会自动构建筛选条件匹配的其他测试。
- [构建目录与迁移](#构建目录与迁移)列出了共享缓存、各配置的程序输出位置和旧目录迁移方法。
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

# 单独构建并运行无人值守和 Agent 剪贴板测试
./build.ps1 -target test_unattended,test_agentclipboard -run-tests -test-regex '^(UnattendedTest|AgentClipboardTest)$'
```

也可在仓库根目录直接调用 CTest。使用 `--test-dir` 让测试结果写入指定工程的 `Testing/`，`-C` 要与已构建的配置一致。以下示例使用 Linux Debug，其他平台请将 `linux` 换成 `windows` 或 `macos`。

```bash
ctest --test-dir build/linux -C Debug --output-on-failure --no-tests=error
ctest --test-dir build/linux -C Debug --output-on-failure --no-tests=error -L unit
ctest --test-dir build/linux -C Debug --output-on-failure --no-tests=error -L integration
ctest --test-dir build/linux -C Debug --output-on-failure --no-tests=error -R ThreadManagerTest
```

测试清单随平台、Qt 翻译工具及 SDK 可用性而变化。`ctest --test-dir build/windows -C Release -N` 可列出 Windows Release 注册的测试。Windows 下可单独验证临时被控和服务维护流程。以下测试使用环回连接、模拟桌面或模拟系统接口，真实安装和登录行为另见[实机验收建议](WINDOWS_LOCK_SCREEN.md#验收建议)。

```powershell
ctest --test-dir build/windows -C Debug --output-on-failure --no-tests=error -R '^(TemporaryServerTest|NativeServiceTest|NativeTransactionTest)$'
```

## IDE 配置

### Qt Creator

1. 打开根目录的 `CMakeLists.txt`，选择 Qt 6.9+ 的 Desktop Kit。
2. 确认 Kit 的生成器与[平台要求](#构建)一致，并移除单配置的 `CMAKE_BUILD_TYPE` 参数。
3. 将构建目录设为 `build/<平台>`，例如 `build/windows`。选择 Debug 或 Release 时使用同一目录。

### Visual Studio

运行 `./build.ps1 -configure-only`，打开 `build/windows/` 中生成的解决方案。在解决方案配置中选择 Debug 或 Release。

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
cmake -S . -B build/linux -G "Ninja Multi-Config" -DCMAKE_PREFIX_PATH=/path/to/Qt/6.9.3/gcc_64

# macOS（补齐对应架构缓存后）
cmake -S . -B build/macos -G Xcode -DCMAKE_PREFIX_PATH=/path/to/Qt/6.9.3/macos
```

### Q: Windows PDB 锁定错误
MSVC 构建已启用 `/FS`。检查是否有调试器占用 PDB、是否同时启动了多个操作同一共享工程的构建。关闭占用的调试会话，等已有构建结束后重试。需要并行维护不同工具链时，请用不同的 `-B` 目录。

### Q: nvJPEG 链接错误
nvJPEG 仅在 Windows 构建中启用，使用 `third_party/nvjpeg/` 内缓存的 CUDA 12.x 文件；缓存不完整时 CMake 会停止并列出缺失文件。Linux 固定使用 CPU TurboJPEG，VA-API 当前显式禁用。macOS 的解码状态见 [平台支持](PLATFORM_SUPPORT.md)。

### Q: 启动时提示找不到 cudart64_12.dll

Windows 程序直接链接 CUDA Runtime 和 nvJPEG，运行目录必须同时包含 `cudart64_12.dll` 和 `nvjpeg64_12.dll`。两者均缓存于 `third_party/nvjpeg/bin/Windows-x64/`，构建后会自动复制到程序输出目录；测试从同一缓存目录加载。启动程序不应依赖开发机 CUDA Toolkit 的 PATH。

更新源码后重新构建主程序即可补齐部署。维护缓存时，`cudart64_12.dll` 应从与缓存头文件/导入库对应的 CUDA Toolkit 获取；当前缓存使用 CUDA Runtime 12.8。

### Q: 翻译文件未更新
```bash
# Linux 示例，Windows 和 macOS 分别使用 windows 和 macos 平台目录
cmake --build build/linux --config Debug --target update_translations
```

`update_translations` 会刷新受版本控制的 `resources/translations/*.ts`。正常编译使用 `lrelease`，将 `.qm` 生成到 `build/<平台>/translations/Debug/` 或 `build/<平台>/translations/Release/`，再复制到相应的运行目录。
