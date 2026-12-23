# Native setup, uninstaller and test harnesses must work without Qt or an
# already installed Visual C++ runtime.
function(ud_native_tool target)
    set_target_properties(${target} PROPERTIES AUTOMOC OFF AUTORCC OFF AUTOUIC OFF
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        RUNTIME_OUTPUT_DIRECTORY "${ud_packages_root}/tools/$<CONFIG>"
        LIBRARY_OUTPUT_DIRECTORY "${ud_packages_root}/tools/$<CONFIG>"
        ARCHIVE_OUTPUT_DIRECTORY "${ud_packages_root}/tools/$<CONFIG>")
    target_compile_definitions(${target} PRIVATE UNICODE _UNICODE)
    target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(${target} PRIVATE shell32 ole32 uuid advapi32 bcrypt user32 gdi32 comctl32 rstrtmgr setupapi)
    target_include_directories(${target} PRIVATE "${PROJECT_SOURCE_DIR}/src" "${PROJECT_SOURCE_DIR}/resources/windows")
    target_link_options(${target} PRIVATE /DEPENDENTLOADFLAG:0x800)
endfunction()

set(app_icon "${PROJECT_SOURCE_DIR}/resources/windows/AppIcon.rc")
function(ud_maintenance_tool target filename entry description)
    configure_file("${PROJECT_SOURCE_DIR}/src/unattended/windows/ServiceVersion.rc.in"
        "${CMAKE_CURRENT_BINARY_DIR}/${filename}Version.rc" @ONLY)
    add_executable(${target} WIN32 EXCLUDE_FROM_ALL ${entry}
        common/Engine.cpp common/ServiceManager.cpp common/Window.cpp
        "${CMAKE_CURRENT_BINARY_DIR}/${filename}Version.rc" "${app_icon}")
    ud_native_tool(${target})
    ud_use_build_version(${target})
    set_target_properties(${target} PROPERTIES OUTPUT_NAME "${filename}")
endfunction()
ud_maintenance_tool(ud_setup Setup installer/Setup.cpp "UltraDesktop Setup")
target_link_libraries(ud_setup PRIVATE version)
ud_maintenance_tool(ud_uninstall uninstall uninstaller/Uninstall.cpp "UltraDesktop Uninstall")
target_compile_definitions(ud_uninstall PRIVATE UD_UNINSTALL)
add_custom_target(ud_installer_files DEPENDS ud_Installed ud_setup ud_uninstall)

set(ud_package_tests "${PROJECT_SOURCE_DIR}/test/packaging/windows")
function(ud_installer_test target name source)
    add_executable(${target} "${ud_package_tests}/${source}")
    ud_native_tool(${target})
    add_test(NAME ${name} COMMAND ${target})
    set_tests_properties(${name} PROPERTIES LABELS "unit;installer")
    foreach(group IN ITEMS run_all_tests run_core_tests run_quick_tests)
        add_dependencies(${group} ${target})
    endforeach()
endfunction()
ud_installer_test(test_installer_products InstallerProductsTest test_products.cpp)
ud_installer_test(test_setup SetupLauncherTest test_setup.cpp)
target_link_libraries(test_setup PRIVATE version)
ud_installer_test(test_install_path InstallPathTest test_install_path.cpp)
ud_installer_test(test_file_usage InstallerFileUsageTest test_file_usage.cpp)
set_tests_properties(InstallerFileUsageTest PROPERTIES TIMEOUT 90)
ud_installer_test(test_installer_diagnostics InstallerDiagnosticsTest test_installer_diagnostics.cpp)
ud_installer_test(test_native_service NativeServiceTest test_native_service.cpp)
target_sources(test_native_service PRIVATE common/ServiceManager.cpp)
ud_installer_test(test_native_transaction NativeTransactionTest test_native_transaction.cpp)
ud_installer_test(test_pending PendingProviderTest test_pending.cpp)
ud_installer_test(test_profile_cleanup ProfileCleanupTest test_profile_cleanup.cpp)
ud_installer_test(test_installer_window InstallerWindowTest test_window.cpp)
target_compile_definitions(test_installer_window PRIVATE UD_WINDOW_TEST)
target_sources(test_installer_window PRIVATE common/Window.cpp "${app_icon}")
target_link_libraries(test_installer_window PRIVATE windowscodecs)
set_tests_properties(InstallerWindowTest PROPERTIES TIMEOUT 60)
