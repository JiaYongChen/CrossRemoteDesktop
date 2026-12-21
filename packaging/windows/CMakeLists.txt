# Native MSI tools use the static CRT so uninstall/rollback need no Qt DLLs.
function(ud_native_tool target)
    set_target_properties(${target} PROPERTIES AUTOMOC OFF AUTORCC OFF AUTOUIC OFF
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        RUNTIME_OUTPUT_DIRECTORY "${ud_packages_root}/tools/$<CONFIG>"
        LIBRARY_OUTPUT_DIRECTORY "${ud_packages_root}/tools/$<CONFIG>"
        ARCHIVE_OUTPUT_DIRECTORY "${ud_packages_root}/tools/$<CONFIG>")
    target_compile_definitions(${target} PRIVATE UNICODE _UNICODE)
    target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(${target} PRIVATE msi shell32 ole32 advapi32)
endfunction()
add_executable(ud_uninstall WIN32 EXCLUDE_FROM_ALL uninstaller/Uninstall.cpp)
ud_native_tool(ud_uninstall)
set_target_properties(ud_uninstall PROPERTIES OUTPUT_NAME uninstall)

set(actions_dir "${CMAKE_CURRENT_BINARY_DIR}/$<CONFIG>")
set(inputs "${actions_dir}/ActionInputs.h")
set(resources "${actions_dir}/Actions.rc")
get_target_property(service_dir UltraDesktopService SOURCE_DIR)
add_custom_target(ud_action_inputs
    COMMAND "${CMAKE_COMMAND}" "-Dfrontend=$<TARGET_FILE:ud_Installed>"
        "-Dprovider=$<TARGET_FILE:UltraDesktopCredentialProvider>" "-Doutput=${inputs}"
        "-Drc=${resources}" "-Dmanagement_script=${service_dir}/Manage-Unattended.ps1"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/installer/BuildActions.cmake"
    BYPRODUCTS "${inputs}" "${resources}" VERBATIM)
add_library(ud_actions MODULE EXCLUDE_FROM_ALL
    installer/Actions.cpp installer/Options.cpp installer/Options.rc "${resources}")
ud_native_tool(ud_actions)
ud_use_build_version(ud_actions)
target_include_directories(ud_actions PRIVATE "${actions_dir}" "${ud_manifest_dir}")
target_compile_definitions(ud_actions PRIVATE APP_VERSION_STR="${PROJECT_VERSION}")
add_dependencies(ud_actions ud_action_inputs ud_update_manifest)
add_custom_target(ud_installer_files DEPENDS ud_actions ud_uninstall)

add_executable(test_installer_products "${PROJECT_SOURCE_DIR}/test/packaging/windows/test_products.cpp")
ud_native_tool(test_installer_products)
add_test(NAME InstallerProductsTest COMMAND test_installer_products)
set_tests_properties(InstallerProductsTest PROPERTIES LABELS "unit")
