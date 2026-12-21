cmake_minimum_required(VERSION 3.21)

if(NOT git)
    find_package(Git 2.15 REQUIRED)
    set(git "${GIT_EXECUTABLE}")
endif()
get_filename_component(root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
include("${CMAKE_CURRENT_LIST_DIR}/ScriptFixture.cmake")
set(work "${_fixture_root}")
set(repo "${work}/sample checkout")
set(header "${work}/generated/BuildVersion.h")
file(MAKE_DIRECTORY "${repo}" "${work}/empty")

# 隔离所有写操作，包括签名、用户钩子和 Git 调用者继承的仓库路径。
foreach(name IN ITEMS GIT_DIR GIT_WORK_TREE GIT_COMMON_DIR GIT_INDEX_FILE GIT_OBJECT_DIRECTORY
                      GIT_ALTERNATE_OBJECT_DIRECTORIES GIT_SHALLOW_FILE GIT_CONFIG_PARAMETERS GIT_CONFIG_COUNT)
    unset(ENV{${name}})
endforeach()
set(ENV{GIT_CONFIG_NOSYSTEM} 1)
set(ENV{GIT_CONFIG_GLOBAL} "${work}/empty/gitconfig")
set(ENV{GIT_TEMPLATE_DIR} "${work}/empty")
set(ENV{GIT_CEILING_DIRECTORIES} "${work}")
function(sample_git)
    execute_process(COMMAND "${git}" -C "${repo}" -c "core.hooksPath=${work}/empty"
        -c user.name=BuildVersionTest -c user.email=build@example.invalid -c commit.gpgsign=false ${ARGN}
        COMMAND_ERROR_IS_FATAL ANY OUTPUT_QUIET)
endfunction()

function(generate source expected_error)
    execute_process(COMMAND "${CMAKE_COMMAND}" "-Dsource_root=${source}" "-Dgit=${git}"
        "-Doutput_header=${header}" -P "${root}/cmake/GenerateBuildVersion.cmake"
        RESULT_VARIABLE result ERROR_VARIABLE error)
    if(expected_error)
        if(result STREQUAL "0" OR NOT error MATCHES "${expected_error}")
            message(FATAL_ERROR "Expected '${expected_error}', got ${result}: ${error}")
        endif()
    elseif(NOT result STREQUAL "0")
        message(FATAL_ERROR "Version generation failed: ${error}")
    endif()
endfunction()

function(check_header revision)
    file(READ "${header}" text)
    foreach(line IN ITEMS
        "UD_RELEASE_VERSION_STR \"2.3.4\"" "UD_FULL_VERSION_STR \"5.8.13.${revision}\""
        "UD_PRODUCT_VERSION_COMPONENTS 2,3,4,0" "UD_FILE_VERSION_COMPONENTS 5,8,13,${revision}")
        string(FIND "${text}" "#define ${line}\n" found)
        if(found EQUAL -1)
            message(FATAL_ERROR "Missing '${line}' in ${header}: ${text}")
        endif()
    endforeach()
endfunction()

# 即使在另一个 Git 仓库的子目录内也不能误用父仓库的提交数。
generate("${repo}" "No Git checkout")
sample_git(init)
file(WRITE "${repo}/Version.cmake"
    "set(ULTRADESKTOP_RELEASE_VERSION 2.3.4)\nset(ULTRADESKTOP_INTERNAL_VERSION 5.8.13)\n")
generate("${repo}" "Cannot determine UltraDesktop build number")
sample_git(add Version.cmake)
sample_git(commit -m first)
generate("${repo}" "")
check_header(1)
file(TIMESTAMP "${header}" first UTC)
execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep 1)
generate("${repo}" "")
file(TIMESTAMP "${header}" again UTC)
if(NOT first STREQUAL again)
    message(FATAL_ERROR "An unchanged build must preserve the header timestamp.")
endif()
sample_git(commit --allow-empty -m second)
generate("${repo}" "")
check_header(2)
sample_git(clone --no-local --depth 1 "${repo}" "${work}/shallow")
generate("${work}/shallow" "shallow checkout")
set(original_git "${git}")
set(git "${work}/missing-git")
generate("${repo}" "requires Git")
set(git "${original_git}")
foreach(invalid IN ITEMS "01.2.3" "1.2" "1.2.3.4" "1.2.1000")
    file(WRITE "${repo}/Version.cmake"
        "set(ULTRADESKTOP_RELEASE_VERSION 2.3.4)\nset(ULTRADESKTOP_INTERNAL_VERSION ${invalid})\n")
    generate("${repo}" "ULTRADESKTOP_INTERNAL_VERSION")
endforeach()
file(WRITE "${repo}/Version.cmake"
    "set(ULTRADESKTOP_RELEASE_VERSION 65536.0.0)\nset(ULTRADESKTOP_INTERNAL_VERSION 5.8.13)\n")
generate("${repo}" "ULTRADESKTOP_RELEASE_VERSION")
check_header(2)

ud_remove_script_fixture()
message(STATUS "Build version generation and isolated Git history checks passed")
