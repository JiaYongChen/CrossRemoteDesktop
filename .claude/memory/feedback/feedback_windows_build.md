---
name: Windows 构建注意事项
description: Windows 下必须使用 VS 生成器（非 Ninja），需 /FS 避免 PDB 锁冲突
metadata:
  node_type: memory
  type: feedback
---

Windows 构建必须使用 Visual Studio 生成器（MSBuild），不要使用 Ninja 生成器。

**Why:**
1. Ninja 直接调用 cl.exe 时依赖 shell 环境中的 INCLUDE 变量来找 UCRT 标准头文件（stddef.h、limits.h 等）。如果不是从 Developer Command Prompt 启动，INCLUDE 为空，C 语言子项目编译会报 `fatal error C1083: 无法打开包含文件 stddef.h`。
2. Visual Studio 生成器（MSBuild）能自动设置正确的 include/lib 路径，不依赖环境变量。
3. 并行编译时多个 cl.exe 竞争同一 PDB 文件会导致 `C1041` 错误，已通过在 CMakeLists.txt 中添加 `/FS` 编译选项解决。

**How to apply:**
- 优先使用 `./build.ps1`：通过 vswhere 自动选择当前 CMake 支持的最新 C++20 Visual Studio 工具链（最低 VS 2019 16.11），显式使用 x64；不要依赖 CMake 默认生成器，避免选中 VS 2013/Win32。
- VS 2026 需要 CMake 4.2+ 才提供 `Visual Studio 18 2026` 生成器；已安装 VS 2026 却使用 CMake 3.x 时，应升级 PATH 中实际调用的 CMake，而不是重新安装 VS。
- Windows Qt 搜索由 `cmake/FindWindowsQt.cmake` 枚举各盘符及常见父目录下的 `Qt*` 安装，按架构筛选 MSVC 套件；显式 `-qt-root` / CMAKE_PREFIX_PATH 及环境提示优先，不依赖 C 盘安装路径。
- 缓存绑定旧生成器、架构或不可用实例时，脚本先检测可用工具链，再自动清理当前配置中的 `CMakeCache.txt` 和 `CMakeFiles` 并重配；不删除整个配置目录或其他配置。`-skip-configure` 不清理缓存。
- 直接配置时显式指定生成器和架构，例如 `cmake -S . -B build/debug -DCMAKE_BUILD_TYPE=Debug -G "Visual Studio 17 2022" -A x64`（使用实际已安装且被 CMake 支持的版本）。
- 如果遇到第三方子项目编译报找不到标准头文件，只删除受影响的配置目录（如 `build/debug`）后重新配置，不要删除整个 `build/`
- MSVC 编译选项中始终包含 `/FS` 以避免 PDB 锁冲突
- 当前 VS 环境：Visual Studio 18 2026，MSVC 19.50，Windows SDK 10.0.26100.0
