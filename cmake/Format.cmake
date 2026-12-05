# cmake/Format.cmake
# 执行期动态扫描 C++ 源码并调用 clang-format，避免在配置期使用
# file(GLOB ... CONFIGURE_DEPENDS) 导致每次常规构建触发 VERIFY_GLOBS。

if(NOT CLANG_FORMAT_EXE)
    message(FATAL_ERROR "CLANG_FORMAT_EXE must be specified")
endif()

if(NOT SOURCE_DIR)
    message(FATAL_ERROR "SOURCE_DIR must be specified")
endif()

file(
    GLOB_RECURSE ALL_SOURCE_FILES
    LIST_DIRECTORIES FALSE
    "${SOURCE_DIR}/include/*.h"
    "${SOURCE_DIR}/include/*.hpp"
    "${SOURCE_DIR}/src/*.h"
    "${SOURCE_DIR}/src/*.hpp"
    "${SOURCE_DIR}/src/*.cpp"
    "${SOURCE_DIR}/app/*.h"
    "${SOURCE_DIR}/app/*.hpp"
    "${SOURCE_DIR}/app/*.cpp"
    "${SOURCE_DIR}/tests/*.h"
    "${SOURCE_DIR}/tests/*.hpp"
    "${SOURCE_DIR}/tests/*.cpp"
)
list(SORT ALL_SOURCE_FILES)

if(NOT ALL_SOURCE_FILES)
    message(STATUS "No C++ source files found to format.")
    return()
endif()

if(CHECK_ONLY)
    set(_format_args --dry-run --Werror -style=file)
else()
    set(_format_args -i -style=file)
endif()

execute_process(
    COMMAND "${CLANG_FORMAT_EXE}" ${_format_args} ${ALL_SOURCE_FILES}
    WORKING_DIRECTORY "${SOURCE_DIR}"
    RESULT_VARIABLE _format_result
)

if(NOT _format_result EQUAL 0)
    message(FATAL_ERROR "clang-format failed with exit code ${_format_result}")
endif()
