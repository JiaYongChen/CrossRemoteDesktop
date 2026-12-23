# 系统组件由原生安装程序或显式的开发部署管理。
set(CMAKE_INCLUDE_CURRENT_DIR ON)
include_directories("${PROJECT_SOURCE_DIR}/src")
add_compile_definitions(UNICODE _UNICODE)

set(root "${PROJECT_SOURCE_DIR}/src")
add_library(ud_wire STATIC
    ${root}/common/network/AppVersion.cpp
    ${root}/common/network/MessageCodec.cpp
    ${root}/common/network/ProtocolImpl.cpp
    ${root}/common/logging/LoggingCategories.cpp)
target_link_libraries(ud_wire PUBLIC Qt6::Core)
set_target_properties(ud_wire PROPERTIES ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/lib")

add_library(ud_tls STATIC
    ${root}/server/clienthandler/AuthHandler.cpp
    ${root}/server/service/TcpServer.cpp
    ${root}/common/config/SettingsManager.cpp
    ${root}/common/config/LocalAccessCode.cpp
    ${root}/common/config/ConnectionHistory.cpp
    ${root}/common/crypto/SelfSignedCertificate.cpp
    ${root}/common/crypto/PasswordCrypto.cpp)
target_link_libraries(ud_tls PUBLIC ud_wire Qt6::Network OpenSSL::SSL OpenSSL::Crypto crypt32 advapi32)
set_target_properties(ud_tls PROPERTIES ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/lib")


add_executable(UltraDesktopAgent Agent.cpp
    ${root}/common/clipboard/ClipboardManager.cpp
    ${root}/core/transfer/FileTransferManager.cpp
    ${root}/server/capture/windows/WindowsDesktopCapture.cpp
    ${root}/server/simulator/InputSimulator.cpp
    ${root}/server/simulator/KeyboardSimulator.cpp
    ${root}/server/simulator/MouseSimulator.cpp
    ${root}/server/simulator/windows/KeyboardSimulatorWindows.cpp
    ${root}/server/simulator/windows/MouseSimulatorWindows.cpp)
target_include_directories(UltraDesktopAgent PRIVATE "${TURBOJPEG_INCLUDE_DIR}")
target_link_libraries(UltraDesktopAgent PRIVATE ud_wire LibJpegTurbo::turbojpeg Qt6::Gui wtsapi32 gdi32 user32 advapi32)
target_compile_definitions(UltraDesktopAgent PRIVATE UD_SERVICE_PROCESS)

add_library(UltraDesktopCredentialProvider SHARED Provider.cpp Provider.def)
set_target_properties(UltraDesktopCredentialProvider PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_link_libraries(UltraDesktopCredentialProvider PRIVATE advapi32 ole32 user32 gdi32 uuid)
set_property(TARGET UltraDesktopCredentialProvider PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_executable(UltraDesktopService Service.cpp Vault.cpp)
target_compile_definitions(UltraDesktopService PRIVATE APP_VERSION_STR="${PROJECT_VERSION}" UD_SERVICE_PROCESS)
target_compile_definitions(ud_tls PRIVATE UD_SERVICE_PROCESS)
target_include_directories(UltraDesktopService PRIVATE "${TURBOJPEG_INCLUDE_DIR}")
target_link_libraries(UltraDesktopService PRIVATE ud_tls LibJpegTurbo::turbojpeg wtsapi32 userenv iphlpapi shell32 ole32 uuid)

foreach(target IN ITEMS UltraDesktopService UltraDesktopAgent)
    target_sources(${target} PRIVATE "${PROJECT_SOURCE_DIR}/resources/windows/AppIcon.rc")
    target_include_directories(${target} PRIVATE "${PROJECT_SOURCE_DIR}/resources/windows")
endforeach()

# 仅三个 EXE 共享版本资源。登录 DLL 不随每次提交重新链接。
function(ud_add_version_resource target description)
    set(resource "${CMAKE_CURRENT_BINARY_DIR}/${target}Version.rc")
    configure_file(ServiceVersion.rc.in "${resource}" @ONLY)
    target_sources(${target} PRIVATE "${resource}")
endfunction()
ud_use_build_version(UltraDesktopService)
ud_use_build_version(UltraDesktopAgent)
ud_add_version_resource(CrossRemoteDesktop "UltraDesktop")
ud_add_version_resource(UltraDesktopService "UltraDesktop unattended service")
ud_add_version_resource(UltraDesktopAgent "UltraDesktop desktop agent")

add_dependencies(CrossRemoteDesktop UltraDesktopAgent UltraDesktopService UltraDesktopCredentialProvider)
add_custom_target(ud_unattended_script
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:UltraDesktopService>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/Manage-Unattended.ps1"
        "$<TARGET_FILE_DIR:UltraDesktopService>/Manage-Unattended.ps1"
    VERBATIM)
add_dependencies(UltraDesktopService ud_unattended_script)

# 安装程序和前端必须读取与当前配置的服务二进制对应的清单。
set(ud_manifest_dir "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")
set(ud_manifest_dir "${ud_manifest_dir}" PARENT_SCOPE)
add_custom_target(ud_update_manifest
    COMMAND "${CMAKE_COMMAND}" "-Dconfig=$<CONFIG>" "-Dout=$<TARGET_FILE_DIR:UltraDesktopService>"
        "-Dqt=${QT6_ROOT_DIR}" "-Dopenssl=${OPENSSL_TP_BIN}" "-Djpeg=${TURBOJPEG_TP_BIN}"
        "-Dheader=${ud_manifest_dir}/UpdateManifest.h"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/BuildUpdateManifest.cmake"
    BYPRODUCTS "${ud_manifest_dir}/UpdateManifest.h"
    VERBATIM)
add_dependencies(ud_update_manifest UltraDesktopService UltraDesktopAgent UltraDesktopCredentialProvider)
add_dependencies(CrossRemoteDesktop ud_update_manifest)
target_include_directories(CrossRemoteDesktop PRIVATE "${ud_manifest_dir}")
