# Native MSI tools use the static CRT so uninstall/rollback need no Qt DLLs.
function(ud_native_tool target)
    set_target_properties(${target} PROPERTIES AUTOMOC OFF AUTORCC OFF AUTOUIC OFF
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
        RUNTIME_OUTPUT_DIRECTORY "${ud_packages_root}/tools/$<CONFIG>"
        LIBRARY_OUTPUT_DIRECTORY "${ud_packages_root}/tools/$<CONFIG>"
        ARCHIVE_OUTPUT_DIRECTORY "${ud_packages_root}/tools/$<CONFIG>")
    target_compile_definitions(${target} PRIVATE UNICODE _UNICODE)
    target_link_libraries(${target} PRIVATE msi shell32 ole32 advapi32)
endfunction()
add_executable(ud_uninstall WIN32 EXCLUDE_FROM_ALL Uninstall.cpp)
ud_native_tool(ud_uninstall)
set_target_properties(ud_uninstall PROPERTIES OUTPUT_NAME uninstall)

set(inputs "${CMAKE_CURRENT_BINARY_DIR}/ActionInputs.h")
set(resources "${CMAKE_CURRENT_BINARY_DIR}/Actions.rc")
add_custom_target(ud_action_inputs
    COMMAND "${CMAKE_COMMAND}" "-Dfrontend=$<TARGET_FILE:ud_Installed>"
        "-Dprovider=$<TARGET_FILE:UltraDesktopCredentialProvider>" "-Doutput=${inputs}"
        "-Drc=${resources}" "-Dscript_dir=${CMAKE_CURRENT_SOURCE_DIR}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/BuildActions.cmake"
    BYPRODUCTS "${inputs}" "${resources}" VERBATIM)
add_library(ud_actions MODULE EXCLUDE_FROM_ALL Actions.cpp Options.cpp Options.rc "${resources}")
ud_native_tool(ud_actions)
ud_use_build_version(ud_actions)
target_include_directories(ud_actions PRIVATE "${CMAKE_CURRENT_BINARY_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/../unattended")
target_compile_definitions(ud_actions PRIVATE APP_VERSION_STR="${PROJECT_VERSION}")
add_dependencies(ud_actions ud_action_inputs)
add_custom_target(ud_installer_files DEPENDS ud_actions ud_uninstall)

add_executable(test_installer_products test_products.cpp)
ud_native_tool(test_installer_products)
add_test(NAME InstallerProductsTest COMMAND test_installer_products)
set_tests_properties(InstallerProductsTest PROPERTIES LABELS "unit")
