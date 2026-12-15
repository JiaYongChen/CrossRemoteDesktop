# 独立构建，安装和注册须由本机管理员显式执行。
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
    ${root}/server/service/TcpServer.cpp
    ${root}/common/config/SettingsManager.cpp
    ${root}/common/config/ConnectionHistory.cpp
    ${root}/common/crypto/PasswordCrypto.cpp)
target_link_libraries(ud_tls PUBLIC ud_wire Qt6::Network OpenSSL::SSL OpenSSL::Crypto crypt32 advapi32)
set_target_properties(ud_tls PROPERTIES ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/lib")


add_executable(UltraDesktopAgent Agent.cpp
    ${root}/server/capture/windows/WindowsDesktopCapture.cpp
    ${root}/server/simulator/InputSimulator.cpp
    ${root}/server/simulator/KeyboardSimulator.cpp
    ${root}/server/simulator/MouseSimulator.cpp
    ${root}/server/simulator/windows/KeyboardSimulatorWindows.cpp
    ${root}/server/simulator/windows/MouseSimulatorWindows.cpp)
target_include_directories(UltraDesktopAgent PRIVATE "${TURBOJPEG_INCLUDE_DIR}")
target_link_libraries(UltraDesktopAgent PRIVATE ud_wire LibJpegTurbo::turbojpeg Qt6::Gui wtsapi32 gdi32 user32 advapi32)

add_library(UltraDesktopCredentialProvider SHARED Provider.cpp Provider.def)
set_target_properties(UltraDesktopCredentialProvider PROPERTIES AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
target_link_libraries(UltraDesktopCredentialProvider PRIVATE advapi32 ole32 shlwapi secur32 credui user32 uuid)
set_property(TARGET UltraDesktopCredentialProvider PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_executable(UltraDesktopService Service.cpp Vault.cpp)
target_compile_definitions(UltraDesktopService PRIVATE APP_VERSION_STR="${PROJECT_VERSION}")
target_link_libraries(UltraDesktopService PRIVATE ud_tls wtsapi32 userenv netapi32)
add_dependencies(CrossRemoteDesktop UltraDesktopAgent UltraDesktopService UltraDesktopCredentialProvider)
add_custom_target(ud_unattended_script
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:UltraDesktopService>"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/Manage-Unattended.ps1"
        "$<TARGET_FILE_DIR:UltraDesktopService>/Manage-Unattended.ps1"
    VERBATIM)
add_dependencies(UltraDesktopService ud_unattended_script)
