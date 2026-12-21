# Each edition links its own UltraDesktop binary. Use the CMake target name
# rather than the output name to keep the matching symbol files separate.
function(ud_release_symbols target)
    set(dir "${CMAKE_BINARY_DIR}/symbols/release/${target}")
    if(MSVC)
        target_compile_options(${target} PRIVATE "$<$<AND:$<CONFIG:Release>,$<COMPILE_LANGUAGE:C,CXX>>:/Z7>")
        get_target_property(type ${target} TYPE)
        if(NOT type STREQUAL "STATIC_LIBRARY")
            # Record just the PDB name in CodeView, never the developer's path.
            get_target_property(name ${target} OUTPUT_NAME)
            if(NOT name)
                set(name "${target}")
            endif()
            set_property(TARGET ${target} PROPERTY PDB_OUTPUT_DIRECTORY_RELEASE "${dir}")
            target_link_options(${target} PRIVATE
                "$<$<CONFIG:Release>:/DEBUG:FULL;/OPT:REF;/OPT:ICF;/INCREMENTAL:NO;/PDBALTPATH:${name}.pdb>")
        endif()
        return()
    endif()

    target_compile_options(${target} PRIVATE "$<$<CONFIG:Release>:-g>")
    if(APPLE)
        # Xcode invokes dsymutil before stripping the executable.
        set_target_properties(${target} PROPERTIES
            XCODE_ATTRIBUTE_DEBUG_INFORMATION_FORMAT "$<IF:$<CONFIG:Release>,dwarf-with-dsym,dwarf>"
            XCODE_ATTRIBUTE_DWARF_DSYM_FOLDER_PATH "$<IF:$<CONFIG:Release>,${dir},$(CONFIGURATION_BUILD_DIR)>")
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        if(NOT CMAKE_OBJCOPY)
            find_program(CMAKE_OBJCOPY NAMES objcopy llvm-objcopy REQUIRED)
        endif()
        target_link_options(${target} PRIVATE "$<$<CONFIG:Release>:-Wl,--build-id>")
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND "${CMAKE_COMMAND}" "-Dconfig=$<CONFIG>" "-Dprogram=$<TARGET_FILE:${target}>"
                "-Dsymbols=${dir}/$<TARGET_FILE_NAME:${target}>.debug" "-Dobjcopy=${CMAKE_OBJCOPY}"
                -P "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/SplitDebugInfo.cmake"
            VERBATIM)
    endif()
endfunction()
