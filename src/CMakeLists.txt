# src/CMakeLists.txt

add_library(
    lean_web_server_core
    base/AsyncLogging.cpp
    base/Logger.cpp
    base/Timestamp.cpp
    http/HttpContext.cpp
    http/HttpServer.cpp
    http/ServerConfig.cpp
    net/Accepter.cpp
    net/Buffer.cpp
    net/Channel.cpp
    net/EpollPoller.cpp
    net/EventLoop.cpp
    net/EventLoopThreadPool.cpp
    net/TcpConnection.cpp
    net/TimerQueue.cpp
    net/TimerWheel.cpp
)
add_library(LeanWebServer::core ALIAS lean_web_server_core)

target_compile_features(lean_web_server_core PUBLIC cxx_std_20)

# 编译期将 __FILE__ / std::source_location::file_name() 裁剪为工程相对路径，零运行时开销
target_compile_options(
    lean_web_server_core
    PUBLIC
        "$<BUILD_INTERFACE:$<$<OR:$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>,$<CXX_COMPILER_ID:GNU>>:-ffile-prefix-map=${PROJECT_SOURCE_DIR}/=>>"
)

target_include_directories(
    lean_web_server_core
    PUBLIC
        $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${PROJECT_BINARY_DIR}/include>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(
    lean_web_server_core
    PUBLIC Threads::Threads
    PRIVATE
        LeanWebServer::warnings
        LeanWebServer::sanitizers
        LeanWebServer::profiling
)
