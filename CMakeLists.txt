cmake_minimum_required(VERSION 3.21)

include(cmake/MultiConfig.cmake)

# 项目的 ScreenCaptureKit 实现以 macOS 13 API/运行时为基线。必须在编译器
# 检测前设置默认部署目标，同时允许调用方通过 CMAKE_OSX_DEPLOYMENT_TARGET 覆盖。
if((CMAKE_HOST_APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Darwin")
   AND NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "13.0" CACHE STRING
        "Minimum macOS deployment target")
endif()

include(Version.cmake)
project(CrossRemoteDesktop VERSION "${ULTRADESKTOP_INTERNAL_VERSION}" LANGUAGES CXX C)

# 每次构建读取当前 HEAD，兼容分支切换、packed-refs 和 Git worktree。
# 只有实际使用版本的目标依赖此头，内容不变时不会触发重新编译。
find_package(Git 2.15 REQUIRED)
set(UD_VERSION_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated/$<CONFIG>")
add_custom_target(ud_build_version
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${UD_VERSION_DIR}"
    COMMAND "${CMAKE_COMMAND}" "-Dsource_root=${CMAKE_CURRENT_SOURCE_DIR}"
        "-Doutput_header=${UD_VERSION_DIR}/BuildVersion.h" "-Dgit=${GIT_EXECUTABLE}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/GenerateBuildVersion.cmake"
    BYPRODUCTS "${UD_VERSION_DIR}/BuildVersion.h"
    VERBATIM)
function(ud_use_build_version target)
    add_dependencies(${target} ud_build_version)
    target_include_directories(${target} PRIVATE "${UD_VERSION_DIR}")
endfunction()

# Objective-C++ 仅供 macOS 平台实现使用，Linux/Windows 不要求该编译器。
if(APPLE)
    enable_language(OBJCXX)
endif()

# 设置C++标准
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(APPLE)
    set(CMAKE_OBJCXX_STANDARD 20)
    set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
endif()

# ============================================================================
# Sanitizer support (opt-in via -DENABLE_SANITIZERS=address|thread|undefined|memory)
# ============================================================================
option(ENABLE_SANITIZERS "Comma-separated list of sanitizers to enable (address,thread,undefined,memory)" "")
if(ENABLE_SANITIZERS)
    if(MSVC)
        if(ENABLE_SANITIZERS MATCHES "address")
            add_compile_options(/fsanitize=address)
            message(STATUS "[Sanitizers] Enabled: AddressSanitizer (MSVC)")
        else()
            message(WARNING "[Sanitizers] MSVC only supports 'address'; ignoring: ${ENABLE_SANITIZERS}")
        endif()
    else()
        string(REPLACE "," ";" _sanitizer_list "${ENABLE_SANITIZERS}")
        foreach(_san IN LISTS _sanitizer_list)
            add_compile_options(-fsanitize=${_san})
            add_link_options(-fsanitize=${_san})
            message(STATUS "[Sanitizers] Enabled: ${_san}")
        endforeach()
        add_compile_options(-fno-omit-frame-pointer -g)
    endif()
endif()

# ============================================================================
# MSVC 编译器选项
# ============================================================================
if(MSVC)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)
    add_compile_options(/Zc:__cplusplus /wd4819 /utf-8 /FS)
endif()

# ============================================================================
# 平台检测 + Qt6 + 第三方依赖
# ============================================================================
include(cmake/PlatformDetect.cmake)     # → RD_PLATFORM_NAME, RD_PLATFORM_ARCH
include(cmake/SetupOpenSSL.cmake)       # → OpenSSL::SSL, OpenSSL::Crypto
include(cmake/SetupLibJpegTurbo.cmake)  # → LibJpegTurbo::turbojpeg
include(cmake/SetupQt6.cmake)           # → Qt6::*, QT6_ROOT_DIR
include(cmake/FilterAppleOpenGL.cmake)  # → rd_filter_apple_opengl()
include(cmake/SetupNvJpeg.cmake)        # → rd_setup_nvjpeg(), Cuda::cudart, Cuda::nvjpeg
include(cmake/SetupVideoToolbox.cmake)  # → rd_setup_macos_backends()
include(cmake/DeployWindowsDlls.cmake)  # → rd_deploy_windows_runtime()

rd_setup_nvjpeg()

# 清理 AGL/OpenGL 传播
rd_filter_apple_opengl(Qt6::Gui)
if(TARGET WrapOpenGL::WrapOpenGL)
    rd_filter_apple_opengl(WrapOpenGL::WrapOpenGL)
endif()

# ============================================================================
# Qt 项目标准设置
# ============================================================================
if(COMMAND qt_standard_project_setup)
    qt_standard_project_setup()
endif()

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC_SEARCH_PATHS src/ui)

# ============================================================================
# 警告即错误
# ============================================================================
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|AppleClang|GNU")
    add_compile_options(-Werror)
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-Wmisleading-indentation>)
elseif(MSVC)
    add_compile_options(/WX)
    add_compile_options(/w34768)
endif()

# ============================================================================
# 输出目录
# ============================================================================
ud_runtime_directory(_OUT_DIR)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${_OUT_DIR}")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${_OUT_DIR}")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib/$<CONFIG>")

# ============================================================================
# 源文件自动收集
# ============================================================================
file(GLOB_RECURSE PROJECT_HEADERS RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}" CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.hpp"
)
file(GLOB_RECURSE PROJECT_SOURCES RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}" CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cc"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cxx"
)
if(APPLE)
    file(GLOB_RECURSE PROJECT_APPLE_SOURCES RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}" CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/src/*.mm"
    )
    list(APPEND PROJECT_SOURCES ${PROJECT_APPLE_SOURCES})
endif()
# Unattended components have their own entry points and build targets. Keep
# them out of every GUI edition, including AUTOMOC on non-Windows platforms.
list(FILTER PROJECT_HEADERS EXCLUDE REGEX "^src/unattended/")
list(FILTER PROJECT_SOURCES EXCLUDE REGEX "^src/unattended/")

# ============================================================================
# 可执行目标
# ============================================================================
# Windows 终端会等待控制台子系统应用退出，确保只读命令先输出结果再返回提示符。
qt_add_executable(CrossRemoteDesktop
    ${PROJECT_HEADERS}
    ${PROJECT_SOURCES}
    resources/resources.qrc
)
set_target_properties(CrossRemoteDesktop PROPERTIES OUTPUT_NAME "UltraDesktop")
ud_use_build_version(CrossRemoteDesktop)
if(APPLE)
    set_source_files_properties(resources/macos/app.icns PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    target_sources(CrossRemoteDesktop PRIVATE resources/macos/app.icns)
    set_target_properties(CrossRemoteDesktop PROPERTIES
        MACOSX_BUNDLE TRUE
        MACOSX_BUNDLE_ICON_FILE "app.icns"
        MACOSX_BUNDLE_BUNDLE_NAME "UltraDesktop"
        MACOSX_BUNDLE_GUI_IDENTIFIER "com.crossremotedesktop.ultradesktop"
        MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${ULTRADESKTOP_RELEASE_VERSION}"
        MACOSX_BUNDLE_INFO_PLIST
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/MacOSInfo.plist.in"
    )
endif()

target_include_directories(CrossRemoteDesktop PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${TURBOJPEG_INCLUDE_DIR}
)

target_link_libraries(CrossRemoteDesktop PRIVATE
    Qt6::Core
    Qt6::Widgets
    Qt6::Network
    Qt6::Gui
    Qt6::OpenGL
    Qt6::OpenGLWidgets
    Qt6::Concurrent
    Qt6::Svg
    OpenSSL::SSL
    OpenSSL::Crypto
    LibJpegTurbo::turbojpeg
)

# macOS helper 会给目标附加框架和特征宏，必须在目标创建后调用。
rd_setup_macos_backends(CrossRemoteDesktop)

# Linux 加速后端尚未完成，模块当前仅明确记录 fail-closed 状态，不会因系统
# 安装了开发包而链接或定义特征宏。
include(cmake/SetupPipeWire.cmake)      # → 当前禁用，固定回退 Qt QScreen
include(cmake/SetupVaApi.cmake)         # → 当前禁用，固定回退 TurboJPEG

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(X11 REQUIRED COMPONENTS Xtst)
    target_link_libraries(CrossRemoteDesktop PRIVATE X11::X11 X11::Xtst)
endif()

# ── CUDA + nvJPEG（Windows 专用，编译时直接链接，运行时 DLL 必须存在）──
if(WIN32)
    target_link_libraries(CrossRemoteDesktop PRIVATE
        Cuda::cudart Cuda::nvjpeg)
    message(STATUS "[CUDA] Linked — nvJPEG GPU decode support compiled")
endif()

# ── Windows: D3D11 + DXGI + 子系统 + DLL 部署 ──
if(WIN32)
    target_link_libraries(CrossRemoteDesktop PRIVATE d3d11.lib dxgi.lib dwmapi.lib gdi32.lib user32.lib wtsapi32.lib crypt32 advapi32 shell32 iphlpapi version ole32 uuid)
    set(ud_unattended_binary_dir "${CMAKE_CURRENT_BINARY_DIR}/unattended")
    add_subdirectory(src/unattended/windows "${ud_unattended_binary_dir}")
    target_include_directories(CrossRemoteDesktop PRIVATE "${PROJECT_SOURCE_DIR}/resources/windows")
    # Windows 11 24H2 起，从资源管理器启动时无需分配新控制台。保留 Debug 控制台。
    target_sources(CrossRemoteDesktop PRIVATE
        resources/windows/AppIcon.rc
        "$<$<NOT:$<CONFIG:Debug>>:${CMAKE_CURRENT_SOURCE_DIR}/resources/windows/UltraDesktop.manifest>")
endif()

rd_deploy_windows_runtime(CrossRemoteDesktop)

# ============================================================================
# 编译定义
# ============================================================================
# Only the development target knows the source tree. A custom -B changes
# binaries and build intermediates, never the developer's profile location.
string(TOLOWER "${RD_PLATFORM_NAME}" _data_platform)
target_compile_definitions(CrossRemoteDesktop PRIVATE
    UD_MODE_DEVELOPMENT
    UD_DEVELOPMENT_DATA="${PROJECT_SOURCE_DIR}/data/$<LOWER_CASE:$<CONFIG>>/${_data_platform}"
    UD_DEVELOPMENT_BIN="$<TARGET_FILE_DIR:CrossRemoteDesktop>"
    $<$<CONFIG:Debug>:QT_MESSAGELOGCONTEXT>
    APP_VERSION_STR="${PROJECT_VERSION}"
)

# ============================================================================
# 安装 + 测试
# ============================================================================
install(TARGETS CrossRemoteDesktop
    RUNTIME DESTINATION bin
    BUNDLE DESTINATION .
)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    include(GNUInstallDirs)
    install(FILES resources/linux/com.crossremotedesktop.ultradesktop.desktop
        DESTINATION "${CMAKE_INSTALL_DATADIR}/applications")
    foreach(size IN ITEMS 16 20 24 32 40 48 64 96 128 256 512 1024)
        install(FILES "resources/icons/app-${size}.png"
            DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/${size}x${size}/apps"
            RENAME com.crossremotedesktop.ultradesktop.png)
    endforeach()
endif()

# ============================================================================
# 翻译更新目标（lupdate）
# ============================================================================
# 源码变更后运行，自动扫描 tr() 调用并同步 TS 文件的行号与条目：
#   cmake --build build/windows --config Debug --target update_translations
# ============================================================================
file(GLOB_RECURSE TRANSLATABLE_SOURCES RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}" CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.ui"
)
list(FILTER TRANSLATABLE_SOURCES EXCLUDE REGEX "^src/unattended/")

# 翻译：.ts 为持久翻译源（resources/translations/，跟踪 git，人工维护译文）；
# .qm 按配置生成到 build/<平台>/translations/<配置>/，不进 git。
# lupdate 不在编译时运行——避免每次重建 .ts 冲掉已填译文；源码 tr() 变更后手动跑 update_translations 同步。
set(TS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/resources/translations")
set(QM_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/translations/$<CONFIG>")

set(TS_FILES
    "${TS_DIR}/zh_CN.ts"
    "${TS_DIR}/en_US.ts"
)

find_program(LUPDATE_EXECUTABLE lupdate
    HINTS "${QT6_ROOT_DIR}/bin"
    DOC "Path to Qt lupdate tool"
)

find_program(LRELEASE_EXECUTABLE lrelease
    HINTS "${QT6_ROOT_DIR}/bin"
    DOC "Path to Qt lrelease tool"
)

# pwsh 7+（运行自动翻译脚本；脚本含中文须 UTF-8 默认的 pwsh，Windows PowerShell 5.1 会误读）
find_program(PWSH_EXECUTABLE pwsh DOC "Path to PowerShell 7 (pwsh) for auto-translation")

if(LUPDATE_EXECUTABLE)
    # 手动目标：源码 tr() 变更后刷新 .ts（resources/translations/）。
    # 不在编译时自动运行——避免重建 .ts 冲掉已填译文；lupdate 保留已有译文（标记废弃条目）。
    # -locations none：不写 <location> 标签——它仅供 Linguist 导航、不参与翻译匹配，
    #   去掉后 .ts 不随代码行号变动产生无意义 git diff。
    # lupdate 刷新后自动调用 auto_translate_en.ps1 翻译新增条目（仅填 unfinished，不覆盖已有译文）。
    set(_auto_translate_step COMMAND true)
    if(PWSH_EXECUTABLE)
        set(_auto_translate_step
            COMMAND ${PWSH_EXECUTABLE} -NoProfile -ExecutionPolicy Bypass -File "scripts/auto_translate_en.ps1"
        )
    else()
        message(STATUS "[Translation] pwsh not found — auto-translation disabled; run scripts/auto_translate_en.ps1 manually")
    endif()

    add_custom_target(update_translations
        COMMAND ${CMAKE_COMMAND} -E make_directory "${TS_DIR}"
        COMMAND ${LUPDATE_EXECUTABLE} ${TRANSLATABLE_SOURCES} -ts ${TS_FILES} -no-obsolete -locations none
        ${_auto_translate_step}
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Syncing TS files + auto-translating new entries in ${TS_DIR}..."
    )
endif()

if(LRELEASE_EXECUTABLE)
    # Qt 标准控件的中文翻译随应用部署，避免依赖开发机 Qt 安装目录。
    find_file(QTBASE_ZH_CN_QM qtbase_zh_CN.qm
        HINTS "${QT6_ROOT_DIR}/translations"
        DOC "Qt base Chinese translation"
    )
    set(_qtbase_deploy_step)
    if(QTBASE_ZH_CN_QM)
        set(_qtbase_deploy_step
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${QTBASE_ZH_CN_QM}"
                    "$<TARGET_FILE_DIR:CrossRemoteDesktop>/translations/qtbase_zh_CN.qm"
        )
    else()
        message(WARNING "[Translation] qtbase_zh_CN.qm not found — Qt standard controls will lack Chinese translations")
    endif()

    # 每次编译仅 lrelease：将持久 .ts 编译为 .qm（当前构建树的 translations/）。
    # 不跑 lupdate——.ts 是人工维护的持久翻译源，译文须跨编译保留。-qm 单一输出需逐个调用。
    add_custom_target(release_translations ALL
        COMMAND ${CMAKE_COMMAND} -E make_directory "${QM_OUTPUT_DIR}"
        COMMAND ${LRELEASE_EXECUTABLE} "${TS_DIR}/zh_CN.ts"
                -qm "${QM_OUTPUT_DIR}/zh_CN.qm"
        COMMAND ${LRELEASE_EXECUTABLE} "${TS_DIR}/en_US.ts"
                -qm "${QM_OUTPUT_DIR}/en_US.qm"
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:CrossRemoteDesktop>/translations"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${QM_OUTPUT_DIR}/zh_CN.qm" "${QM_OUTPUT_DIR}/en_US.qm"
                "$<TARGET_FILE_DIR:CrossRemoteDesktop>/translations/"
        ${_qtbase_deploy_step}
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        COMMENT "Compiling TS → QM into ${QM_OUTPUT_DIR}"
    )
    add_dependencies(CrossRemoteDesktop release_translations)

    # 运行时翻译目录注入（编译期自动检测路径，非硬编码）；TranslationUtils 据此加载 .qm。
    # 用普通双引号 + 转义内层引号——方括号参数 [=[]=] 不展开变量，会使宏值成为字面量字符串。
    target_compile_definitions(CrossRemoteDesktop PRIVATE
        "RD_TRANSLATIONS_DIR=\"${QM_OUTPUT_DIR}\""
    )
    message(STATUS "[Translation] .ts source in ${TS_DIR}; .qm compiled to ${QM_OUTPUT_DIR} (runtime loaded)")
endif()

enable_testing()
add_subdirectory(test)

# 仅 Release 隐藏日志设置。
set_property(TARGET CrossRemoteDesktop test_settingsdialog APPEND PROPERTY
    COMPILE_DEFINITIONS "$<$<CONFIG:Release>:RD_HIDE_LOG_SETTINGS>")

if(WIN32)
    include(cmake/WindowsPackages.cmake)
endif()

include(cmake/ReleaseSymbols.cmake)
ud_release_symbols(CrossRemoteDesktop)
if(WIN32)
    foreach(target IN ITEMS ud_Installed ud_Portable UltraDesktopAgent UltraDesktopService
            UltraDesktopCredentialProvider ud_setup ud_uninstall ud_wire ud_tls)
        ud_release_symbols(${target})
    endforeach()
endif()
