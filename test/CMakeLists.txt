cmake_minimum_required(VERSION 3.21)

project(CrossRemoteDesktopTests LANGUAGES CXX)

if(APPLE)
    enable_language(OBJCXX)
    set(CMAKE_OBJCXX_STANDARD 20)
    set(CMAKE_OBJCXX_STANDARD_REQUIRED ON)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
include(../cmake/SetupVideoToolbox.cmake)

# ── 编译选项 ──
if(MSVC)
    add_compile_options(/W4 /WX /FS)
else()
    add_compile_options(-Wall -Wextra -Wpedantic -Werror)
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    add_compile_options(-Wno-c++20-attribute-extensions)
endif()

# ── Qt6 + OpenSSL ──
if(NOT TARGET Qt6::Core)
    find_package(Qt6 6.9 REQUIRED COMPONENTS Core Network Test Gui Concurrent)
endif()
if(NOT TARGET Qt6::Test)
    find_package(Qt6 6.9 REQUIRED COMPONENTS Test)
endif()
include(../cmake/FilterAppleOpenGL.cmake)
rd_filter_apple_opengl(Qt6::Gui)

if(TARGET OpenSSL::SSL AND TARGET OpenSSL::Crypto)
    message(STATUS "[Tests] Reusing OpenSSL targets from parent project")
else()
    find_package(OpenSSL REQUIRED)
endif()

# ── 自动工具 + 包含目录 + 输出 ──
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)
# .ui 文件统一位于 src/ui/（与主项目一致），供 AUTOUIC 搜索
set(CMAKE_AUTOUIC_SEARCH_PATHS ${CMAKE_CURRENT_SOURCE_DIR}/../src/ui)
include_directories(
    ${CMAKE_CURRENT_SOURCE_DIR}/../src
    ${CMAKE_CURRENT_SOURCE_DIR}/../include
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${TURBOJPEG_INCLUDE_DIR}
)
set(_TEST_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${_TEST_OUTPUT_DIR}")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${_TEST_OUTPUT_DIR}")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${_TEST_OUTPUT_DIR}")
enable_testing()
add_test(NAME BuildVersionTest COMMAND "${CMAKE_COMMAND}"
    "-Dgit=${GIT_EXECUTABLE}" -P "${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_build_version.cmake")
set_tests_properties(BuildVersionTest PROPERTIES TIMEOUT 60 LABELS "unit;app;version")

# ── Windows 运行时 PATH 配置 ──
if(WIN32 AND QT6_ROOT_DIR)
    set(_qt_bindir "${QT6_ROOT_DIR}/bin")
    set(_qt_plugindir "${QT6_ROOT_DIR}/plugins")

    set(_test_path_value "${_qt_bindir}")
    if(OPENSSL_TP_BIN)
        string(APPEND _test_path_value "\;${OPENSSL_TP_BIN}")
    endif()
    if(TURBOJPEG_TP_BIN)
        string(APPEND _test_path_value "\;${TURBOJPEG_TP_BIN}")
    endif()
    if(NVJPEG_TP_BIN)
        string(APPEND _test_path_value "\;${NVJPEG_TP_BIN}")
    endif()
    string(REPLACE ";" "\;" _sys_path_escaped "$ENV{PATH}")
    string(APPEND _test_path_value "\;${_sys_path_escaped}")

    set(_TEST_BASE_ENV
        "QT_QPA_PLATFORM=offscreen"
        "PATH=${_test_path_value}"
        "QT_PLUGIN_PATH=${_qt_plugindir}"
    )
    message(STATUS "[Tests] Windows runtime PATH configured (Qt: ${_qt_bindir})")
else()
    set(_TEST_BASE_ENV "QT_QPA_PLATFORM=offscreen")
endif()

# Tests that bind loopback sockets must not inherit developer/CI proxy settings.
# Qt may otherwise route localhost connections through the configured proxy.
list(APPEND _TEST_BASE_ENV
    "http_proxy="
    "https_proxy="
    "all_proxy="
    "HTTP_PROXY="
    "HTTPS_PROXY="
    "ALL_PROXY="
    "no_proxy=localhost,127.0.0.1,::1"
    "NO_PROXY=localhost,127.0.0.1,::1"
    "CROSSRD_DISABLE_SCREEN_CAPTURE_PERMISSION_PROMPT=1"
)

# ── 共享静态库 ──
qt_add_library(common_test_core STATIC
    ../src/common/logging/LoggingCategories.cpp
    ../src/common/config/SettingsManager.cpp
    ../src/common/config/LocalAccessCode.cpp
    ../src/common/config/ConnectionHistory.cpp
    ../src/common/crypto/PasswordCrypto.cpp
)
target_link_libraries(common_test_core PUBLIC Qt6::Core OpenSSL::SSL OpenSSL::Crypto)
if(WIN32)
    target_link_libraries(common_test_core PUBLIC crypt32 advapi32 shell32 ole32)
endif()

qt_add_library(threading_test_core STATIC
    ../src/common/threading/Worker.cpp
    ../src/common/threading/ThreadManager.cpp
)
target_link_libraries(threading_test_core PUBLIC Qt6::Core common_test_core)

qt_add_library(capture_test_core STATIC
    ../src/server/capture/ScreenCaptureWorker.cpp
    ../src/server/capture/ScreenCaptureFactory.cpp
    ../src/server/dataflow/QueueManager.cpp
    ../src/common/network/ProtocolImpl.cpp
    ../src/common/network/MessageCodec.cpp
)
if(WIN32)
    target_sources(capture_test_core PRIVATE
        ../src/server/capture/windows/DxgiCapture.cpp
        ../src/server/capture/windows/WindowsDesktopCapture.cpp)
elseif(APPLE)
    target_sources(capture_test_core PRIVATE
        ../src/server/capture/macos/AvFoundationCapture.mm)
    rd_setup_macos_screen_capture(capture_test_core)
endif()
target_link_libraries(capture_test_core PUBLIC Qt6::Core Qt6::Gui threading_test_core)
if(WIN32)
    target_link_libraries(capture_test_core PUBLIC d3d11 dxgi gdi32 user32 wtsapi32)
endif()

# ── 聚合测试目标 ──
include(../cmake/TestHelpers.cmake)

add_custom_target(run_all_tests
    COMMAND ${CMAKE_CTEST_COMMAND} --test-dir "${CMAKE_BINARY_DIR}" -C "$<CONFIG>" --output-on-failure --no-tests=error
    COMMENT "Running all tests"
)
add_custom_target(run_quick_tests
    COMMAND ${CMAKE_CTEST_COMMAND} --test-dir "${CMAKE_BINARY_DIR}" -C "$<CONFIG>" --output-on-failure --no-tests=error -L unit -E ScreenCapture
    COMMENT "Running quick tests (excluding stress and performance tests)"
)
add_custom_target(run_core_tests
    COMMAND ${CMAKE_CTEST_COMMAND} --test-dir "${CMAKE_BINARY_DIR}" -C "$<CONFIG>" --output-on-failure --no-tests=error -L "unit"
    COMMENT "Running core component tests"
)
add_custom_target(run_threading_tests
    COMMAND ${CMAKE_CTEST_COMMAND} --test-dir "${CMAKE_BINARY_DIR}" -C "$<CONFIG>" --output-on-failure --no-tests=error -L "threading"
    COMMENT "Running threading-related tests"
)
add_custom_target(run_performance_tests
    COMMAND ${CMAKE_CTEST_COMMAND} --test-dir "${CMAKE_BINARY_DIR}" -C "$<CONFIG>" --output-on-failure --no-tests=error -L "performance"
    COMMENT "Running performance-related tests"
)
add_custom_target(run_integration_tests
    COMMAND ${CMAKE_CTEST_COMMAND} --test-dir "${CMAKE_BINARY_DIR}" -C "$<CONFIG>" --output-on-failure --no-tests=error -L "integration"
    COMMENT "Running integration tests"
)

# ═══════════════════════════════════════════════════════════════════════════════
# 测试定义（24 个目标，使用 add_rd_test() 辅助函数）
# ═══════════════════════════════════════════════════════════════════════════════

# unit / threading
add_rd_test(TARGET test_threadmanager  NAME ThreadManagerTest
    SOURCES common/threading/test_threadmanager.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Network Qt6::Concurrent threading_test_core
    TIMEOUT 30  LABELS unit threading manager)

# unit / config
set(_profiles Development)
if(WIN32)
    list(APPEND _profiles Installed Portable)
endif()
foreach(mode IN LISTS _profiles)
    string(TOUPPER "${mode}" profile)
    string(TOLOWER "${mode}" suffix)
    add_rd_test(TARGET test_profile_${suffix} NAME ${mode}ProfileTest
        SOURCES common/config/test_profile_paths.cpp
        LIBRARIES Qt6::Core
        TIMEOUT 20 LABELS unit config)
    if(WIN32)
        target_link_libraries(test_profile_${suffix} PRIVATE shell32 ole32 uuid advapi32)
    endif()
    if(mode STREQUAL "Development")
        # Exercise the same definitions as the application, never its files.
        target_compile_definitions(test_profile_${suffix} PRIVATE
            UD_DEVELOPMENT_DATA="${PROJECT_SOURCE_DIR}/data/$<LOWER_CASE:$<CONFIG>>/${_data_platform}"
            EXPECTED_ROOT="${PROJECT_SOURCE_DIR}" EXPECTED_CONFIG="$<LOWER_CASE:$<CONFIG>>")
    endif()
    target_compile_definitions(test_profile_${suffix} PRIVATE UD_MODE_${profile})
endforeach()

if(WIN32)
    # Keep AppPaths and the DPAPI helpers in the same mode in every translation
    # unit. common_test_core is built without a runtime profile.
    add_rd_test(TARGET test_development_migration NAME DevelopmentMigrationTest
        SOURCES common/config/test_development_migration.cpp
        EXTRA_SOURCES ../src/common/config/LocalAccessCode.cpp
                      ../src/common/crypto/PasswordCrypto.cpp
                      ../src/common/crypto/SelfSignedCertificate.cpp
                      ../src/common/logging/LoggingCategories.cpp
        LIBRARIES Qt6::Core Qt6::Network Qt6::Test OpenSSL::SSL OpenSSL::Crypto
                  crypt32 advapi32 shell32 ole32 uuid
        TIMEOUT 30 LABELS unit config migration)
    target_compile_definitions(test_development_migration PRIVATE
        UD_MODE_DEVELOPMENT UD_DEVELOPMENT_DATA="${_TEST_OUTPUT_DIR}/development-migration")
endif()

add_rd_test(TARGET test_settingsmanager_migration  NAME SettingsManagerMigrationTest
    SOURCES common/config/test_settingsmanager_migration.cpp
    LIBRARIES Qt6::Core Qt6::Network Qt6::Test common_test_core
    TIMEOUT 30  LABELS unit config migration)

add_rd_test(TARGET test_settingsmanager_trustedhosts  NAME SettingsManagerTrustedHostsTest
    SOURCES common/config/test_settingsmanager_trustedhosts.cpp
    LIBRARIES Qt6::Core Qt6::Test common_test_core
    TIMEOUT 30  LABELS unit config trust)

# unit / platform
add_rd_test(TARGET test_autostartmanager  NAME AutoStartManagerTest
    SOURCES common/platform/test_autostartmanager.cpp
    EXTRA_SOURCES ../src/common/platform/AutoStartManager.cpp
    LIBRARIES Qt6::Core Qt6::Test common_test_core
    TIMEOUT 30  LABELS unit platform)
if(WIN32)
    target_link_libraries(test_autostartmanager PRIVATE advapi32)
endif()

# unit / crypto
add_rd_test(TARGET test_passwordcrypto  NAME PasswordCryptoTest
    SOURCES common/crypto/test_passwordcrypto.cpp
    LIBRARIES Qt6::Core Qt6::Test common_test_core
    TIMEOUT 30  LABELS unit crypto)

# unit / error
add_rd_test(TARGET test_rderror  NAME RdErrorTest
    SOURCES common/error/test_rderror.cpp
    LIBRARIES Qt6::Core Qt6::Test common_test_core
    TIMEOUT 30  LABELS unit error)

# unit / capture
add_rd_test(TARGET test_screencaptureworker  NAME ScreenCaptureWorkerTest
    SOURCES server/capture/test_screencaptureworker.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui Qt6::Network Qt6::Concurrent capture_test_core
    TIMEOUT 30  LABELS unit capture worker)

add_rd_test(TARGET test_screencapture  NAME ScreenCaptureTest
    SOURCES server/capture/test_screencapture.cpp
    EXTRA_SOURCES ../src/server/capture/ScreenCapture.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui Qt6::Network Qt6::Concurrent capture_test_core
    TIMEOUT 60  LABELS unit capture main)

set(_capture_test_env)
if(WIN32)
    list(APPEND _capture_test_env "QT_QPA_PLATFORM=windows")
endif()
add_rd_test(TARGET test_dxgi_capture  NAME DxgiCaptureTest
    SOURCES server/capture/test_dxgi_capture.cpp
    EXTRA_SOURCES ../src/common/network/ProtocolImpl.cpp ../src/common/network/MessageCodec.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui common_test_core
    TIMEOUT 30  LABELS unit capture dxgi windows
    EXTRA_ENV ${_capture_test_env})
if(WIN32)
    target_sources(test_dxgi_capture PRIVATE
        ../src/server/capture/windows/DxgiCapture.cpp
        ../src/server/capture/windows/WindowsDesktopCapture.cpp)
    target_link_libraries(test_dxgi_capture PRIVATE d3d11 dxgi gdi32 user32 wtsapi32)
endif()

# unit / server
add_rd_test(TARGET test_queuemanager  NAME QueueManagerTest
    SOURCES server/dataflow/test_queuemanager.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui Qt6::Widgets Qt6::Network capture_test_core
    TIMEOUT 30  LABELS unit server queue)

# integration / listener
add_rd_test(TARGET test_tcplistener  NAME TcpListenerTest
    SOURCES server/listener/test_tcplistener.cpp
    EXTRA_SOURCES ../src/server/listener/TcpListener.cpp
                  ../src/server/service/TcpServer.cpp
                  ../src/common/crypto/SelfSignedCertificate.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Network OpenSSL::SSL OpenSSL::Crypto threading_test_core common_test_core
    TIMEOUT 30  LABELS integration server listener)

# DataProcessing 测试已移除——原 DataProcessor/Validator/Cleaner 管线已删除
# DataProcessingTest 已移除——原 DataProcessor/Validator/Cleaner 类链已从源码删除

# unit / dataflow
add_rd_test(TARGET test_captured_frame  NAME CapturedFrameTest
    SOURCES server/dataflow/test_captured_frame.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui common_test_core
    TIMEOUT 30  LABELS unit server dataflow)

# unit / client
add_rd_test(TARGET test_refresh_latency_metric  NAME RefreshLatencyMetricTest
    SOURCES client/window/test_refresh_latency_metric.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui common_test_core
    TIMEOUT 30  LABELS unit client metrics)

add_rd_test(TARGET test_session_latest_wins  NAME SessionLatestWinsTest
    SOURCES client/session/test_session_latest_wins.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui
    TIMEOUT 30  LABELS unit client queue)

add_rd_test(TARGET test_triple_buffer_swap  NAME TripleBufferSwapTest
    SOURCES client/window/test_triple_buffer_swap.cpp
    LIBRARIES Qt6::Core Qt6::Test
    TIMEOUT 30  LABELS unit client threading)

# unit / render
set(_render_test_env)
if(WIN32)
    # offscreen 插件不支持 QOpenGLWidget；隐藏窗口仍使用原生 OpenGL 上下文。
    list(APPEND _render_test_env "QT_QPA_PLATFORM=windows")
endif()
add_rd_test(TARGET test_render_surface  NAME RenderSurfaceTest
    SOURCES client/decode/test_render_surface.cpp
    EXTRA_SOURCES ../src/client/window/GLTextureViewport.cpp
                  ../src/client/decode/GpuDecodeTarget.cpp
                  ../src/client/window/CursorManager.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets common_test_core
    TIMEOUT 30  LABELS unit client render
    EXTRA_ENV ${_render_test_env})

# unit / decode
add_rd_test(TARGET test_turbojpegdecoder  NAME TurboJpegDecoderTest
    SOURCES client/decode/test_turbojpegdecoder.cpp
    EXTRA_SOURCES ../src/client/decode/TurboJpegDecoder.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui LibJpegTurbo::turbojpeg common_test_core
    TIMEOUT 30  LABELS unit client decode)

# unit / client managers
add_rd_test(TARGET test_decodeworker  NAME DecodeWorkerTest
    SOURCES client/managers/test_decodeworker.cpp
    EXTRA_SOURCES ../src/client/managers/DecodeWorker.cpp
                  ../src/client/decode/TurboJpegDecoder.cpp
                  ../src/client/window/GLTextureViewport.cpp
                  ../src/client/decode/GpuDecodeTarget.cpp
                  ../src/client/window/CursorManager.cpp
                  ../src/common/network/ProtocolImpl.cpp
                  ../src/common/network/MessageCodec.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets LibJpegTurbo::turbojpeg common_test_core
    TIMEOUT 30  LABELS unit client manager)
if(WIN32)
    # DecodeWorker.cpp 引用 NvJpegDecoder（vtable/构造函数在 .cpp 中），需一并编译并链接 CUDA
    target_sources(test_decodeworker PRIVATE ../src/client/decode/windows/NvJpegDecoder.cpp)
    target_link_libraries(test_decodeworker PRIVATE Cuda::cudart Cuda::nvjpeg)
endif()

# unit / client window
add_rd_test(TARGET test_clientremotewindow  NAME ClientRemoteWindowTest
    SOURCES client/window/test_clientremotewindow.cpp
    EXTRA_SOURCES
        ../src/client/window/ClientRemoteWindow.cpp
        ../src/client/window/InputForwarder.cpp
        ../src/client/window/ConnectionLifecycle.cpp
        ../src/client/window/CursorManager.cpp
        ../src/client/session/RemoteDesktopSession.cpp
        ../src/core/transfer/FileTransferManager.cpp
        ../src/client/session/ProtocolSession.cpp
        ../src/client/session/DecodePipeline.cpp
        ../src/client/managers/DecodeWorker.cpp
        ../src/client/decode/TurboJpegDecoder.cpp
        ../src/client/decode/windows/NvJpegDecoder.cpp
        ../src/client/window/GLTextureViewport.cpp
        ../src/client/decode/GpuDecodeTarget.cpp

        ../src/client/network/ConnectionManager.cpp
        ../src/client/network/ServerTrustStore.cpp
        ../src/client/network/TcpClient.cpp
        ../src/common/network/AppVersion.cpp
        ../src/common/network/ProtocolImpl.cpp
        ../src/common/network/MessageCodec.cpp
        ../src/common/clipboard/ClipboardManager.cpp
        ../src/client/window/DragDropHandler.cpp
        ../src/client/window/FloatingRemoteToolbar.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui Qt6::Widgets Qt6::Network Qt6::OpenGL Qt6::OpenGLWidgets OpenSSL::SSL OpenSSL::Crypto common_test_core LibJpegTurbo::turbojpeg $<$<BOOL:${WIN32}>:Cuda::cudart> $<$<BOOL:${WIN32}>:Cuda::nvjpeg>
    TIMEOUT 30  LABELS unit client window)

# unit / server worker
add_rd_test(TARGET test_clienthandlerworker  NAME ClientHandlerWorkerTest
    SOURCES server/clienthandler/test_clienthandlerworker.cpp
    LIBRARIES Qt6::Core Qt6::Test common_test_core
    TIMEOUT 60  LABELS unit server worker network)

# Windows 终端查询。替身使用真实参数解析与输出路径，隔离存储，绝不进入应用启动流程。
if(WIN32)
    qt_add_executable(access_code_cli_fixture
        app/access_code_cli_fixture.cpp ../src/app/TerminalCommand.cpp
        ../src/app/TerminalServiceStatus.cpp ../src/common/network/AppVersion.cpp)
    target_compile_definitions(access_code_cli_fixture PRIVATE APP_VERSION_STR="${CrossRemoteDesktop_VERSION}")
    target_link_libraries(access_code_cli_fixture PRIVATE Qt6::Core common_test_core)
    target_sources(access_code_cli_fixture PRIVATE
        "$<$<NOT:$<CONFIG:Debug>>:${CMAKE_CURRENT_SOURCE_DIR}/../resources/windows/UltraDesktop.manifest>")
    add_rd_test(TARGET test_access_code_cli NAME AccessCodeCliTest
        SOURCES app/test_access_code_cli.cpp
        LIBRARIES Qt6::Core Qt6::Test common_test_core advapi32
        TIMEOUT 60 LABELS integration app config)
    target_compile_definitions(test_access_code_cli PRIVATE
        ACCESS_CODE_CLI_FIXTURE="$<TARGET_FILE:access_code_cli_fixture>"
        APP_VERSION_STR="${CrossRemoteDesktop_VERSION}")
    add_dependencies(test_access_code_cli access_code_cli_fixture)
endif()

# unit / server auth
if(WIN32)
    add_test(NAME ServiceUpdateTest COMMAND powershell.exe -NoProfile -NonInteractive
        -File "${CMAKE_CURRENT_SOURCE_DIR}/app/test_service_update.ps1")
    set_tests_properties(ServiceUpdateTest PROPERTIES TIMEOUT 60 LABELS "integration;app;update")
    add_rd_test(TARGET test_service_update_diagnostics NAME ServiceUpdateDiagnosticsTest
        SOURCES app/test_service_update_diagnostics.cpp
        EXTRA_SOURCES ../src/app/ServiceUpdateDiagnostics.cpp
        LIBRARIES Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Test advapi32 wtsapi32
        TIMEOUT 60 LABELS integration app update gui)
    add_rd_test(TARGET test_agentclipboard NAME AgentClipboardTest
        SOURCES unattended/windows/test_agentclipboard.cpp
        EXTRA_SOURCES ../src/common/clipboard/ClipboardManager.cpp
                      ../src/core/transfer/FileTransferManager.cpp
        LIBRARIES Qt6::Core Qt6::Gui Qt6::Test ud_wire
        TIMEOUT 30 LABELS unit server)
    add_rd_test(TARGET test_unattended NAME UnattendedTest
        SOURCES unattended/windows/test_unattended.cpp ../src/unattended/windows/Vault.cpp
            ../src/app/WindowsServiceInfo.cpp
        EXTRA_SOURCES
            ../src/client/network/ConnectionManager.cpp
            ../src/client/network/TcpClient.cpp
            ../src/client/network/ServerTrustStore.cpp
        LIBRARIES Qt6::Core Qt6::Network Qt6::Test ud_tls
        TIMEOUT 90 LABELS integration server auth)
    add_dependencies(test_unattended UltraDesktopCredentialProvider UltraDesktopService)
    target_compile_definitions(test_unattended PRIVATE UD_TEST_IDENTITY
        UD_SERVICE_VERSION="${CrossRemoteDesktop_VERSION}"
        UD_SERVICE_PATH="$<TARGET_FILE:UltraDesktopService>"
        UD_PROVIDER_PATH="$<TARGET_FILE:UltraDesktopCredentialProvider>")
    target_link_libraries(test_unattended PRIVATE ole32 uuid wtsapi32 shell32 version)
    foreach(target IN ITEMS access_code_cli_fixture test_access_code_cli test_service_update_diagnostics test_unattended)
        ud_use_build_version(${target})
    endforeach()
endif()

add_rd_test(TARGET test_authhandler  NAME AuthHandlerTest
    SOURCES server/clienthandler/test_authhandler.cpp
    EXTRA_SOURCES ../src/server/clienthandler/AuthHandler.cpp
    LIBRARIES Qt6::Core Qt6::Network Qt6::Test common_test_core
    TIMEOUT 30  LABELS unit server auth)

# unit / app
add_rd_test(TARGET test_connectiondialog  NAME ConnectionDialogTest
    SOURCES app/test_connectiondialog.cpp
    EXTRA_SOURCES ../src/app/ConnectionDialog.cpp
                  ../src/common/theme/TitleBarTheme.cpp
    LIBRARIES Qt6::Core Qt6::Network Qt6::Test Qt6::Gui Qt6::Widgets common_test_core
    TIMEOUT 30  LABELS unit app gui)
if(WIN32)
    target_link_libraries(test_connectiondialog PRIVATE dwmapi iphlpapi wtsapi32)
endif()

add_rd_test(TARGET test_application_icon NAME ApplicationIconTest
    SOURCES app/test_application_icon.cpp
    EXTRA_SOURCES ../resources/resources.qrc
                  ../src/app/NavPanel.cpp
                  ../src/app/ConnectionPanel.cpp
                  ../src/app/ConnectionCard.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui Qt6::Widgets common_test_core
    TIMEOUT 30 LABELS unit app gui)

# 仅让 AUTOMOC 处理自启动接口，测试文件提供内存实现，避免修改系统自启动项。
add_rd_test(TARGET test_settingsdialog  NAME SettingsDialogTest
    SOURCES app/test_settingsdialog.cpp
    EXTRA_SOURCES ../src/app/SettingsDialog.cpp
                  ../src/common/config/TranslationUtils.cpp
                  ../src/common/theme/TitleBarTheme.cpp
                  ../src/common/platform/AutoStartManager.h
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui Qt6::Widgets common_test_core
    TIMEOUT 30  LABELS unit app gui)
if(WIN32)
    target_link_libraries(test_settingsdialog PRIVATE dwmapi)
endif()

# unit / deployed translations（隔离 Qt 安装目录，验证随包资源）
if(LRELEASE_EXECUTABLE AND QTBASE_ZH_CN_QM)
    add_rd_test(TARGET test_translationutils NAME TranslationUtilsTest
        SOURCES common/config/test_translationutils.cpp
        EXTRA_SOURCES ../src/common/config/TranslationUtils.cpp
                      ../src/app/ConnectionDialog.cpp
                      ../src/common/theme/TitleBarTheme.cpp
        LIBRARIES Qt6::Core Qt6::Network Qt6::Test Qt6::Gui Qt6::Widgets common_test_core
        TIMEOUT 30 LABELS unit common config app translation)
    set_target_properties(test_translationutils PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/translation/$<CONFIG>")
    add_dependencies(test_translationutils release_translations)
    if(WIN32)
        target_link_libraries(test_translationutils PRIVATE dwmapi iphlpapi wtsapi32)
    endif()
    file(GENERATE OUTPUT "$<TARGET_FILE_DIR:test_translationutils>/qt.conf"
        CONTENT "[Paths]\nTranslations=missing-qt-translations\n")
    add_custom_command(TARGET test_translationutils POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:test_translationutils>/translations"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${QM_OUTPUT_DIR}/zh_CN.qm" "${QM_OUTPUT_DIR}/en_US.qm" "${QTBASE_ZH_CN_QM}"
                "$<TARGET_FILE_DIR:test_translationutils>/translations/")
endif()

# integration
add_rd_test(TARGET test_screen_capture_integration  NAME ScreenCaptureIntegrationTest
    SOURCES integration/test_screen_capture_integration.cpp
    EXTRA_SOURCES ../src/server/capture/ScreenCapture.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui Qt6::Network Qt6::Concurrent capture_test_core
    TIMEOUT 300  LABELS integration screencapture redundancy)

add_rd_test(TARGET test_data_consistency  NAME DataConsistencyTest
    SOURCES server/dataflow/test_data_consistency.cpp
    EXTRA_SOURCES ../src/common/network/ProtocolImpl.cpp ../src/common/network/MessageCodec.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui Qt6::Network threading_test_core
    TIMEOUT 30  LABELS integration consistency network)

add_rd_test(TARGET test_screen_data_flow  NAME ScreenDataFlowTest
    SOURCES integration/test_screen_data_flow.cpp
    EXTRA_SOURCES ../src/common/network/ProtocolImpl.cpp ../src/common/network/MessageCodec.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui Qt6::Widgets Qt6::Network Qt6::Concurrent OpenSSL::SSL OpenSSL::Crypto common_test_core
    TIMEOUT 120  LABELS integration screen data flow network)

set(_session_sources
        ../src/server/capture/FrameBroadcaster.cpp
        ../src/server/session/ServerSession.cpp
        ../src/server/dataprocessing/DataProcessingWorker.cpp

        ../src/server/capture/ScreenCapture.cpp
        ../src/server/clienthandler/ClientHandlerWorker.cpp
        ../src/server/clienthandler/AuthHandler.cpp
        ../src/server/service/TcpServer.cpp
        ../src/common/crypto/SelfSignedCertificate.cpp
        ../src/common/network/AppVersion.cpp)

add_rd_test(TARGET test_producer_consumer_integration  NAME ProducerConsumerIntegrationTest
    SOURCES integration/test_producer_consumer_integration.cpp
    EXTRA_SOURCES ${_session_sources}
        ../src/server/simulator/InputSimulator.cpp
        ../src/server/simulator/MouseSimulator.cpp
        ../src/server/simulator/KeyboardSimulator.cpp
        ../src/common/network/ProtocolImpl.cpp
        ../src/common/network/MessageCodec.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui Qt6::Network Qt6::Concurrent OpenSSL::SSL OpenSSL::Crypto capture_test_core LibJpegTurbo::turbojpeg
    TIMEOUT 300  LABELS integration producer consumer queue threading)
if(WIN32)
    target_link_libraries(test_producer_consumer_integration PRIVATE iphlpapi advapi32)
    target_sources(test_producer_consumer_integration PRIVATE
        ../src/server/simulator/windows/MouseSimulatorWindows.cpp
        ../src/server/simulator/windows/KeyboardSimulatorWindows.cpp)
    add_rd_test(TARGET test_temporary_server NAME TemporaryServerTest
        SOURCES integration/test_temporary_server.cpp
        EXTRA_SOURCES ${_session_sources}
            ../src/server/simulator/InputSimulator.h
            ../src/app/ConnectionDialog.cpp
            ../src/common/theme/TitleBarTheme.cpp
            ../src/client/network/ConnectionManager.cpp
            ../src/client/network/TcpClient.cpp
            ../src/client/network/ServerTrustStore.cpp
            ../src/server/service/ServerService.cpp
            ../src/server/listener/TcpListener.cpp
            ../src/server/capture/CapturePipeline.cpp
            ../src/common/clipboard/ClipboardManager.cpp
            ../src/core/transfer/FileTransferManager.cpp
        LIBRARIES Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Test Qt6::Network Qt6::Concurrent
            OpenSSL::SSL OpenSSL::Crypto capture_test_core LibJpegTurbo::turbojpeg dwmapi
        TIMEOUT 90 LABELS integration server network)
    target_compile_definitions(test_temporary_server PRIVATE UD_MODE_PORTABLE
        UD_TEST_TEMPORARY_DESKTOP UD_TEST_IDENTITY UD_TEST_SERVICE_PIPE)
elseif(APPLE)
    target_sources(test_producer_consumer_integration PRIVATE
        ../src/server/simulator/macos/MouseSimulatorMacOS.cpp
        ../src/server/simulator/macos/KeyboardSimulatorMacOS.cpp)
elseif(UNIX)
    target_sources(test_producer_consumer_integration PRIVATE
        ../src/server/simulator/linux/MouseSimulatorLinux.cpp
        ../src/server/simulator/linux/KeyboardSimulatorLinux.cpp)
    target_link_libraries(test_producer_consumer_integration PRIVATE
        X11::X11 X11::Xtst)
endif()

# integration / trust（端到端 TOFU：真实 TLS 首连记录 + 重连 Trusted）
add_rd_test(TARGET test_tofu_handshake  NAME TofuHandshakeTest
    SOURCES integration/test_tofu_handshake.cpp
    EXTRA_SOURCES
        ../src/client/network/ConnectionManager.cpp
        ../src/client/network/TcpClient.cpp
        ../src/client/network/ServerTrustStore.cpp
        ../src/server/service/TcpServer.cpp
        ../src/common/crypto/SelfSignedCertificate.cpp
        ../src/common/network/AppVersion.cpp
        ../src/common/network/ProtocolImpl.cpp
        ../src/common/network/MessageCodec.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Network OpenSSL::SSL OpenSSL::Crypto common_test_core
    TIMEOUT 60  LABELS integration trust tls network)

# integration / UI（需额外环境变量）
add_rd_test(TARGET test_close_event  NAME CloseEventTest
    SOURCES app/test_close_event.cpp
    LIBRARIES Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Network Qt6::Test Qt6::Concurrent
    TIMEOUT 60  LABELS integration ui closeevent app
    EXTRA_ENV "AUTO_RUN=1")
target_compile_definitions(test_close_event PRIVATE
    RD_DEFAULT_APP_PATH="$<TARGET_FILE:CrossRemoteDesktop>")

# performance
add_rd_test(TARGET test_frame_transmission_latency  NAME FrameTransmissionLatencyTest
    SOURCES integration/test_frame_transmission_latency.cpp
    EXTRA_SOURCES ../src/common/network/ProtocolImpl.cpp ../src/common/network/MessageCodec.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui Qt6::Network threading_test_core
    TIMEOUT 30  LABELS performance latency network)

# unit / client session
add_rd_test(TARGET test_protocolsession  NAME ProtocolSessionTest
    SOURCES client/session/test_protocolsession.cpp
    EXTRA_SOURCES
        ../src/client/session/ProtocolSession.cpp
        ../src/client/session/DecodePipeline.cpp
        ../src/client/managers/DecodeWorker.cpp
        ../src/client/decode/TurboJpegDecoder.cpp
        ../src/client/decode/windows/NvJpegDecoder.cpp
        ../src/client/window/GLTextureViewport.cpp
        ../src/client/decode/GpuDecodeTarget.cpp
        ../src/client/window/CursorManager.cpp
        ../src/client/network/ConnectionManager.cpp
        ../src/client/network/ServerTrustStore.cpp
        ../src/client/network/TcpClient.cpp
        ../src/common/network/AppVersion.cpp
        ../src/common/network/ProtocolImpl.cpp
        ../src/common/network/MessageCodec.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui Qt6::Widgets Qt6::Network Qt6::OpenGL Qt6::OpenGLWidgets common_test_core OpenSSL::SSL OpenSSL::Crypto LibJpegTurbo::turbojpeg $<$<BOOL:${WIN32}>:Cuda::cudart> $<$<BOOL:${WIN32}>:Cuda::nvjpeg>
    TIMEOUT 30  LABELS unit client session)

# unit / nvJPEG decoder（仅 Windows — 依赖 CUDA SDK）
if(WIN32)
add_rd_test(TARGET test_nvjpegdecoder  NAME NvJpegDecoderTest
    SOURCES client/decode/test_nvjpegdecoder.cpp
    EXTRA_SOURCES
        ../src/client/decode/windows/NvJpegDecoder.cpp
        ../src/client/decode/TurboJpegDecoder.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui common_test_core Cuda::cudart Cuda::nvjpeg LibJpegTurbo::turbojpeg
    TIMEOUT 30  LABELS unit client decode)
endif()

# smoke / network components
add_rd_test(TARGET test_smoke_network  NAME SmokeNetworkTest
    SOURCES client/network/test_smoke_network.cpp
    EXTRA_SOURCES
        ../src/client/network/ConnectionManager.cpp
        ../src/client/network/ServerTrustStore.cpp
        ../src/client/network/TcpClient.cpp
        ../src/common/network/AppVersion.cpp
        ../src/common/network/ProtocolImpl.cpp
        ../src/common/network/MessageCodec.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Network common_test_core
    TIMEOUT 30  LABELS smoke network unit)

add_rd_test(TARGET test_decodepipeline  NAME DecodePipelineRestartTest
    SOURCES client/session/test_decodepipeline.cpp
    EXTRA_SOURCES
        ../src/client/session/DecodePipeline.cpp
        ../src/client/managers/DecodeWorker.cpp
        ../src/client/decode/TurboJpegDecoder.cpp
        ../src/client/decode/windows/NvJpegDecoder.cpp
        ../src/client/window/GLTextureViewport.cpp
        ../src/client/decode/GpuDecodeTarget.cpp
        ../src/client/window/CursorManager.cpp
        ../src/common/network/ProtocolImpl.cpp
        ../src/common/network/MessageCodec.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui Qt6::Widgets Qt6::OpenGL Qt6::OpenGLWidgets common_test_core LibJpegTurbo::turbojpeg $<$<BOOL:${WIN32}>:Cuda::cudart> $<$<BOOL:${WIN32}>:Cuda::nvjpeg>
    TIMEOUT 30  LABELS unit client decode
    EXTRA_ENV ${_render_test_env})

add_rd_test(TARGET test_connectionlifecycle  NAME ConnectionLifecycleTest
    SOURCES client/window/test_connectionlifecycle.cpp
    EXTRA_SOURCES ../src/client/window/ConnectionLifecycle.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Widgets common_test_core
    TIMEOUT 30  LABELS unit client trust)

add_rd_test(TARGET test_tcpclient_hostname  NAME TcpClientHostnameTest
    SOURCES client/network/test_tcpclient_hostname.cpp
    EXTRA_SOURCES
        ../src/client/network/TcpClient.cpp
        ../src/server/service/TcpServer.cpp
        ../src/common/crypto/SelfSignedCertificate.cpp
        ../src/common/network/ProtocolImpl.cpp
        ../src/common/network/MessageCodec.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Network OpenSSL::SSL OpenSSL::Crypto common_test_core
    TIMEOUT 30  LABELS unit client tls trust)

# unit / common clipboard
add_rd_test(TARGET test_clipboardmanager  NAME ClipboardManagerTest
    SOURCES common/clipboard/test_clipboardmanager.cpp
    EXTRA_SOURCES ../src/common/clipboard/ClipboardManager.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui Qt6::Widgets common_test_core
    TIMEOUT 30  LABELS unit common clipboard)

# unit / core transfer
add_rd_test(TARGET test_file_transfer_manager  NAME FileTransferManagerTest
    SOURCES core/transfer/test_file_transfer_manager.cpp
    EXTRA_SOURCES ../src/core/transfer/FileTransferManager.cpp
                 ../src/common/network/ProtocolImpl.cpp
                 ../src/common/network/MessageCodec.cpp
    LIBRARIES Qt6::Core Qt6::Test common_test_core
    TIMEOUT 30  LABELS unit core transfer)

# unit / client window drag drop
add_rd_test(TARGET test_drag_drop_handler  NAME DragDropHandlerTest
    SOURCES client/window/test_drag_drop_handler.cpp
    EXTRA_SOURCES ../src/client/window/DragDropHandler.cpp
                  ../src/common/clipboard/ClipboardManager.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui Qt6::Widgets common_test_core
    TIMEOUT 30  LABELS unit client window)

# integration / clipboard file transfer
add_rd_test(TARGET test_clipboard_file_integration  NAME ClipboardFileIntegrationTest
    SOURCES integration/test_clipboard_file_integration.cpp
    EXTRA_SOURCES ../src/core/transfer/FileTransferManager.cpp
                 ../src/client/window/DragDropHandler.cpp
                 ../src/common/clipboard/ClipboardManager.cpp
                 ../src/common/network/ProtocolImpl.cpp
                 ../src/common/network/MessageCodec.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Gui Qt6::Widgets common_test_core
    TIMEOUT 60  LABELS integration clipboard file)

# unit / common network codec
add_rd_test(TARGET test_messagecodec  NAME MessageCodecTest
    SOURCES common/network/test_messagecodec.cpp
    EXTRA_SOURCES ../src/common/network/ProtocolImpl.cpp ../src/common/network/MessageCodec.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Network common_test_core
    TIMEOUT 30  LABELS unit common network codec)

# unit / common network version
add_rd_test(TARGET test_appversion  NAME AppVersionTest
    SOURCES common/network/test_appversion.cpp
    EXTRA_SOURCES ../src/common/network/AppVersion.cpp
    LIBRARIES Qt6::Core Qt6::Test common_test_core
    TIMEOUT 30  LABELS unit common network version)

# unit / client trust
add_rd_test(TARGET test_servertruststore  NAME ServerTrustStoreTest
    SOURCES client/network/test_servertruststore.cpp
    EXTRA_SOURCES ../src/client/network/ServerTrustStore.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Network OpenSSL::SSL OpenSSL::Crypto common_test_core
    TIMEOUT 30  LABELS unit client trust)

# unit / server trust
add_rd_test(TARGET test_server_cert_persistence  NAME ServerCertPersistenceTest
    SOURCES server/service/test_server_cert_persistence.cpp
    EXTRA_SOURCES ../src/server/service/TcpServer.cpp
                  ../src/common/crypto/SelfSignedCertificate.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Network OpenSSL::SSL OpenSSL::Crypto common_test_core
    TIMEOUT 30  LABELS unit server trust tls)

# unit / client trust（ConnectionManager TOFU 信任门）
add_rd_test(TARGET test_connectionmanager_trust  NAME ConnectionManagerTrustTest
    SOURCES client/network/test_connectionmanager_trust.cpp
    EXTRA_SOURCES
        ../src/client/network/ConnectionManager.cpp
        ../src/client/network/TcpClient.cpp
        ../src/client/network/ServerTrustStore.cpp
        ../src/common/network/AppVersion.cpp
        ../src/common/network/ProtocolImpl.cpp
        ../src/common/network/MessageCodec.cpp
    LIBRARIES Qt6::Core Qt6::Test Qt6::Network OpenSSL::SSL OpenSSL::Crypto common_test_core
    TIMEOUT 30  LABELS unit client trust network)

# 直接编译 TcpClient 的 Windows 测试需要本机服务身份核验。
if(WIN32)
    target_compile_definitions(test_tofu_handshake PRIVATE UD_TEST_IDENTITY UD_TEST_SERVICE_PIPE)
    foreach(_network_test IN ITEMS test_clientremotewindow test_unattended test_tofu_handshake test_temporary_server
            test_protocolsession test_smoke_network test_tcpclient_hostname test_connectionmanager_trust)
        target_link_libraries(${_network_test} PRIVATE iphlpapi advapi32 wtsapi32 user32 Qt6::Concurrent)
    endforeach()
endif()

# 这些测试直接编译 DecodeWorker.cpp，因此 macOS 下也必须加入其平台解码实现。
if(APPLE)
    foreach(_decode_test_target IN ITEMS
        test_decodeworker
        test_clientremotewindow
        test_protocolsession
        test_decodepipeline
    )
        target_sources(${_decode_test_target} PRIVATE
            ../src/client/decode/macos/MacOSImageDecoder.mm)
        rd_setup_macos_image_decoder(${_decode_test_target})
    endforeach()
endif()
