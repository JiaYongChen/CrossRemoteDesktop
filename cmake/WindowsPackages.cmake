# Release packages use distinct executables. Only compile these targets when
# explicitly packaging. Keep intermediates separate from bin/ and distribute/.
set(ud_packages_root "${CMAKE_CURRENT_BINARY_DIR}/distribution")
get_target_property(ud_app_libs CrossRemoteDesktop LINK_LIBRARIES)
get_target_property(ud_app_includes CrossRemoteDesktop INCLUDE_DIRECTORIES)
foreach(mode IN ITEMS Installed Portable)
    set(app "ud_${mode}")
    string(TOUPPER "${mode}" profile)
    add_executable(${app} EXCLUDE_FROM_ALL
        ${PROJECT_HEADERS} ${PROJECT_SOURCES} resources/resources.qrc
        resources/windows/UltraDesktop.manifest resources/windows/AppIcon.rc
        "${ud_unattended_binary_dir}/CrossRemoteDesktopVersion.rc")
    set_target_properties(${app} PROPERTIES OUTPUT_NAME "UltraDesktop"
        RUNTIME_OUTPUT_DIRECTORY "${ud_packages_root}/${mode}/$<CONFIG>")
    ud_use_build_version(${app})
    target_include_directories(${app} PRIVATE ${ud_app_includes})
    target_link_libraries(${app} PRIVATE ${ud_app_libs})
    target_compile_definitions(${app} PRIVATE UD_MODE_${profile}
        APP_VERSION_STR="${PROJECT_VERSION}" "$<$<CONFIG:Release>:RD_HIDE_LOG_SETTINGS>")
    add_dependencies(${app} ud_update_manifest)
    if(TARGET release_translations)
        add_dependencies(${app} release_translations)
    endif()
    rd_deploy_windows_runtime(${app})
endforeach()
add_subdirectory(packaging/windows packaging)
