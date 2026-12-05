# cmake/Ccache.cmake
# 模块化 ccache 编译缓存配置与自动挂接（避免在 Fedora 等自带 ccache 软链环境下的重复嵌套）

if(LEAN_WEB_SERVER_ENABLE_CCACHE)
    set(_lean_cxx_uses_ccache FALSE)
    if(CMAKE_CXX_COMPILER)
        file(REAL_PATH "${CMAKE_CXX_COMPILER}" _lean_cxx_real)
        if(
            CMAKE_CXX_COMPILER MATCHES "ccache"
            OR _lean_cxx_real MATCHES "ccache"
        )
            set(_lean_cxx_uses_ccache TRUE)
        endif()
    endif()

    if(_lean_cxx_uses_ccache)
        message(
            STATUS
            "ccache already active via compiler wrapper: ${CMAKE_CXX_COMPILER}"
        )
        if(CMAKE_CXX_COMPILER_LAUNCHER MATCHES "ccache")
            unset(CMAKE_CXX_COMPILER_LAUNCHER CACHE)
        endif()
        if(CMAKE_C_COMPILER_LAUNCHER MATCHES "ccache")
            unset(CMAKE_C_COMPILER_LAUNCHER CACHE)
        endif()
    else()
        find_program(CCACHE_PROGRAM NAMES ccache)
        if(CCACHE_PROGRAM)
            message(STATUS "ccache enabled: ${CCACHE_PROGRAM}")
            set(CMAKE_CXX_COMPILER_LAUNCHER
                "${CCACHE_PROGRAM}"
                CACHE STRING
                "Compiler launcher for CXX"
                FORCE
            )
            if(CMAKE_C_COMPILER_LOADED)
                set(CMAKE_C_COMPILER_LAUNCHER
                    "${CCACHE_PROGRAM}"
                    CACHE STRING
                    "Compiler launcher for C"
                    FORCE
                )
            endif()
        else()
            message(STATUS "ccache not found, compilation caching disabled")
        endif()
    endif()
    unset(_lean_cxx_uses_ccache)
    unset(_lean_cxx_real)
else()
    if(CMAKE_CXX_COMPILER_LAUNCHER MATCHES "ccache")
        unset(CMAKE_CXX_COMPILER_LAUNCHER CACHE)
    endif()
    if(CMAKE_C_COMPILER_LAUNCHER MATCHES "ccache")
        unset(CMAKE_C_COMPILER_LAUNCHER CACHE)
    endif()
endif()
