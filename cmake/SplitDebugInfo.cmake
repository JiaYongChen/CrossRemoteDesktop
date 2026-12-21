cmake_minimum_required(VERSION 3.21)
if(NOT config STREQUAL "Release")
    return()
endif()
cmake_path(GET symbols PARENT_PATH dir)
file(MAKE_DIRECTORY "${dir}")
execute_process(COMMAND "${objcopy}" --only-keep-debug "${program}" "${symbols}"
    COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${objcopy}" --strip-debug "--add-gnu-debuglink=${symbols}" "${program}"
    COMMAND_ERROR_IS_FATAL ANY)
