/**
 * @file main.cpp
 * @brief LeanWebServer 主程序入口与基于 ServerConfig 的标准生命周期启动/优雅停机编排
 * @author woruo03
 * @date 2026-11-19
 * @version 1.0
 */

#include <cerrno>
#include <csignal>
#include <filesystem>
#include <iostream>

#include "base/Logger.h"
#include "http/HttpServer.h"
#include "http/ServerConfig.h"
#include "net/EventLoop.h"
#include "version.hpp"

namespace {
// 进程退出码规范
constexpr int k_exit_bind = 10;       ///< 端口绑定/监听失败
constexpr int k_exit_log_init = 11;   ///< 日志目录创建失败
constexpr int k_exit_loop_init = 12;  ///< 信号屏蔽失败
}  // namespace

int main(int argc, char* argv[]) {
    lean_web_server::ServerConfig config;
    bool help_requested = false;
    std::string err_msg;
    if (!config.parse_args(argc, argv, &help_requested, &err_msg)) {
        if (help_requested) {
            lean_web_server::ServerConfig::print_usage(argv[0]);
            return 0;
        }
        std::cerr << "Command line error: " << err_msg << "\n\n";
        lean_web_server::ServerConfig::print_usage(argv[0]);
        return 1;
    }

    if (!config.is_valid(&err_msg)) {
        std::cerr << "Configuration error: " << err_msg << "\n\n";
        lean_web_server::ServerConfig::print_usage(argv[0]);
        return 1;
    }

    std::signal(SIGPIPE, SIG_IGN);

    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    if (::pthread_sigmask(SIG_BLOCK, &mask, nullptr) != 0) {
        std::cerr << "Failed to set pthread_sigmask: errno=" << errno << '\n';
        return k_exit_loop_init;
    }

    std::error_code fs_ec;
    std::filesystem::create_directories(config.log.log_dir, fs_ec);
    if (fs_ec || !std::filesystem::is_directory(config.log.log_dir, fs_ec)) {
        std::cerr << "Failed to create log directory " << config.log.log_dir
                  << (fs_ec ? (": " + fs_ec.message()) : ": path is not a directory") << '\n';
        return k_exit_log_init;
    }

    lean_web_server::base::Logger::get_instance().init(config.log);
    LOG_INFO << "LeanWebServer version " << LEAN_SERVER_VERSION << " starting up";

    {
        lean_web_server::net::EventLoop main_loop(config.timeout.timer_wheel_slots);
        lean_web_server::http::HttpServer server(&main_loop, config);

        if (!server.is_valid()) {
            LOG_ERROR << "Server listen socket is invalid, port=" << config.port;
            lean_web_server::base::Logger::get_instance().shutdown();
            return k_exit_bind;
        }

        server.start();
        main_loop.loop();

        server.stop();  // Ctrl-C 时会自动调用
        server.join();  // 析构时会自动调用
    }

    LOG_INFO << "Shutdown complete, flushing logs";
    lean_web_server::base::Logger::get_instance().shutdown();

    return 0;
}
