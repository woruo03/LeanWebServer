/**
 * @file ServerConfig.cpp
 * @brief ServerConfig 全局统一配置类实现与 getopt_long 参数解析
 * @author woruo03
 * @date 2026-11-19
 * @version 1.0
 */

#include "http/ServerConfig.h"

#include <getopt.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstring>
#include <iostream>
#include <limits>
#include <sstream>
#include <thread>

namespace lean_web_server::http {

namespace {

std::string to_lower_copy(std::string_view sv) {
    std::string s(sv);
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool parse_log_level_string(std::string_view sv, base::LogLevel* level) {
    std::string lower = to_lower_copy(sv);
    if (lower == "trace") {
        *level = base::LogLevel::TRACE;
        return true;
    }
    if (lower == "debug") {
        *level = base::LogLevel::DEBUG;
        return true;
    }
    if (lower == "info") {
        *level = base::LogLevel::INFO;
        return true;
    }
    if (lower == "warn") {
        *level = base::LogLevel::WARN;
        return true;
    }
    if (lower == "error") {
        *level = base::LogLevel::ERROR;
        return true;
    }
    if (lower == "fatal") {
        *level = base::LogLevel::FATAL;
        return true;
    }
    if (lower == "off") {
        *level = base::LogLevel::OFF;
        return true;
    }
    return false;
}

const char* log_level_to_string(base::LogLevel level) {
    switch (level) {
        case base::LogLevel::TRACE:
            return "TRACE";
        case base::LogLevel::DEBUG:
            return "DEBUG";
        case base::LogLevel::INFO:
            return "INFO";
        case base::LogLevel::WARN:
            return "WARN";
        case base::LogLevel::ERROR:
            return "ERROR";
        case base::LogLevel::FATAL:
            return "FATAL";
        case base::LogLevel::OFF:
            return "OFF";
    }
    return "UNKNOWN";
}

template <typename T>
bool parse_number(const char* str, T* out) {
    if (str == nullptr || str[0] == '\0') {
        return false;
    }
    const size_t len = std::strlen(str);
    T val = 0;
    const auto [ptr, ec] = std::from_chars(str, str + len, val);
    if (ec != std::errc{} || ptr != str + len) {
        return false;
    }
    *out = val;
    return true;
}

std::string safe_arg_str(const char* arg) {
    return (arg != nullptr) ? std::string(arg) : std::string();
}

bool is_power_of_two(int val) noexcept {
    return val > 0 && std::has_single_bit(static_cast<unsigned int>(val));
}

bool parse_bounded_int(const char* arg, int min_val, int max_val, const char* err_prefix, int& out,
                       std::string& err) {
    int val = 0;
    if (!parse_number(arg, &val) || val < min_val || val > max_val) {
        err = std::string(err_prefix) + safe_arg_str(arg);
        return false;
    }
    out = val;
    return true;
}

}  // namespace

int ServerConfig::get_default_io_threads() noexcept {
    unsigned int hc = std::thread::hardware_concurrency();
    return (hc > 1) ? static_cast<int>(hc - 1) : 1;
}

bool ServerConfig::is_valid(std::string* error_msg) const {
    auto fail = [&](const std::string& msg) {
        if (error_msg) {
            *error_msg = msg;
        }
        return false;
    };

    if (port == 0) {
        return fail("Port cannot be 0 (must be 1-65535)");
    }
    if (io_threads < 0 || io_threads > 1024) {
        return fail("io_threads must be between 0 and 1024");
    }
    if (listen_backlog <= 0) {
        return fail("listen_backlog must be positive");
    }
    if (timeout.timer_wheel_slots < 64 || timeout.timer_wheel_slots > 65536) {
        return fail("timer_wheel_slots must be between 64 and 65536");
    }
    if (!is_power_of_two(timeout.timer_wheel_slots)) {
        return fail(
            "timer_wheel_slots must be a power of 2 (e.g. 128, 256, 512, 1024, 2048, 4096)");
    }
    if (timeout.idle_timeout_sec <= 0 || timeout.idle_timeout_sec >= timeout.timer_wheel_slots) {
        return fail("idle_timeout_sec must be positive and strictly less than timer_wheel_slots (" +
                    std::to_string(timeout.timer_wheel_slots) + ")");
    }
    if (timeout.max_lifetime_sec < timeout.idle_timeout_sec) {
        return fail("max_lifetime_sec cannot be less than idle_timeout_sec");
    }
    if (shutdown_drain_timeout_sec < 0) {
        return fail("shutdown_drain_timeout_sec cannot be negative");
    }
    if (log.log_dir.empty()) {
        return fail("log_dir cannot be empty");
    }
    if (log.base_name.empty()) {
        return fail("log base_name cannot be empty");
    }
    if (log.roll_size_bytes < static_cast<size_t>(1024 * 1024)) {
        return fail("roll_size_bytes must be at least 1MB (1048576 bytes)");
    }
    if (log.flush_interval_sec <= 0) {
        return fail("flush_interval_sec must be positive");
    }
    if (log.max_backup_files < 1) {
        return fail("max_backup_files must be at least 1");
    }
    return true;
}

std::string ServerConfig::to_string() const {
    std::ostringstream oss;
    oss << "ServerConfig {\n"
        << "  port: " << port << "\n"
        << "  io_threads: " << io_threads << "\n"
        << "  listen_backlog: " << listen_backlog << "\n"
        << "  timeout: { idle=" << timeout.idle_timeout_sec
        << "s, max_lifetime=" << timeout.max_lifetime_sec
        << "s, wheel_slots=" << timeout.timer_wheel_slots
        << ", drain=" << shutdown_drain_timeout_sec << "s }\n"
        << "  log: { dir=" << log.log_dir << ", base=" << log.base_name
        << ", level=" << log_level_to_string(log.default_level)
        << ", roll_size=" << (log.roll_size_bytes / (static_cast<size_t>(1024 * 1024))) << "MB"
        << ", flush=" << log.flush_interval_sec << "s, backups=" << log.max_backup_files << " }\n"
        << "  static_resource_dir: " << static_resource_dir << "\n"
        << "}";
    return oss.str();
}

bool ServerConfig::parse_option(int opt, const char* arg, bool* help_requested, std::string& err) {
    int int_val = 0;
    switch (opt) {
        case 'p':
            if (!parse_bounded_int(arg, 1, 65535, "Invalid port range (must be 1-65535): ", int_val,
                                   err)) {
                return false;
            }
            port = static_cast<uint16_t>(int_val);
            return true;
        case 't':
            return parse_bounded_int(arg, 0, 1024, "Invalid threads count (0-1024): ", io_threads,
                                     err);
        case 'd':
            if (arg == nullptr || arg[0] == '\0') {
                err = "Log directory cannot be empty";
                return false;
            }
            log.log_dir = arg;
            return true;
        case 'l':
            if (arg == nullptr || !parse_log_level_string(arg, &log.default_level)) {
                err = "Invalid log level: " + safe_arg_str(arg) +
                      " (allowed: trace, debug, info, warn, error, fatal, off)";
                return false;
            }
            return true;
        case 'i':
            return parse_bounded_int(arg, 1, std::numeric_limits<int>::max(),
                                     "idle-timeout must be positive: ", timeout.idle_timeout_sec,
                                     err);
        case 'm':
            return parse_bounded_int(arg, 1, std::numeric_limits<int>::max(),
                                     "max-lifetime must be positive: ", timeout.max_lifetime_sec,
                                     err);
        case 'w':
            if (!parse_bounded_int(
                    arg, 64, 65536,
                    "Invalid wheel-slots (must be power of 2 between 64 and 65536): ", int_val,
                    err) ||
                !is_power_of_two(int_val)) {
                err = "Invalid wheel-slots (must be power of 2 between 64 and 65536): " +
                      safe_arg_str(arg);
                return false;
            }
            timeout.timer_wheel_slots = int_val;
            return true;
        case 'r': {
            constexpr size_t k_mib = size_t{1024} * 1024;
            size_t mb_val = 0;
            if (!parse_number(arg, &mb_val) || mb_val < 1 ||
                mb_val > std::numeric_limits<size_t>::max() / k_mib) {
                err = "roll-size must be between 1 and " +
                      std::to_string(std::numeric_limits<size_t>::max() / k_mib) +
                      " (MB): " + safe_arg_str(arg);
                return false;
            }
            log.roll_size_bytes = mb_val * k_mib;
            return true;
        }
        case 'h':
            if (help_requested != nullptr) {
                *help_requested = true;
            }
            return false;
        case '?':
            err = "Unknown or missing argument for option";
            if (optopt != 0) {
                err += std::string(" -") + static_cast<char>(optopt);
            }
            return false;
        default:
            err = "Unexpected option parsed by getopt";
            return false;
    }
}

bool ServerConfig::parse_args(int argc, char* argv[], bool* help_requested,
                              std::string* error_msg) {
    if (help_requested != nullptr) {
        *help_requested = false;
    }

    // 重置 getopt 全局状态，确保多轮次解析（如单元测试）时行为正确
    optind = 1;
    opterr = 0;

    static const std::array<struct option, 10> long_options = {
        {
            {"port", required_argument, nullptr, 'p'},
            {"threads", required_argument, nullptr, 't'},
            {"log-dir", required_argument, nullptr, 'd'},
            {"log-level", required_argument, nullptr, 'l'},
            {"idle-timeout", required_argument, nullptr, 'i'},
            {"max-lifetime", required_argument, nullptr, 'm'},
            {"wheel-slots", required_argument, nullptr, 'w'},
            {"roll-size", required_argument, nullptr, 'r'},
            {"help", no_argument, nullptr, 'h'},
            {nullptr, 0, nullptr, 0},
        },
    };

    int opt = 0;
    int option_index = 0;
    std::string err;
    while ((opt = ::getopt_long(argc, argv, "p:t:d:l:i:m:w:r:h", long_options.data(),
                                &option_index)) != -1) {
        if (!parse_option(opt, optarg, help_requested, err)) {
            if (error_msg != nullptr) {
                *error_msg = err;
            }
            return false;
        }
    }

    // 严格拒绝任何非选项捕获的位置参数
    if (optind < argc) {
        std::string err_pos =
            std::string("Unexpected positional argument: ") + argv[optind] +
            " (positional arguments are not supported, please use options like -p <port>)";
        if (error_msg != nullptr) {
            *error_msg = err_pos;
        }
        return false;
    }

    return true;
}

void ServerConfig::print_usage(const char* prog_name) {
    const char* name =
        (prog_name != nullptr && prog_name[0] != '\0') ? prog_name : "lean_web_server";
    std::cout << "Usage: " << name << " [options]\n\n"
              << "Options:\n"
              << "  -p, --port <port>          Server listen port (1-65535, default: 9006)\n"
              << "  -t, --threads <num>        Number of Sub-Reactor IO threads (default: "
              << get_default_io_threads() << " [CPU cores - 1])\n"
              << "  -d, --log-dir <dir>        Directory to store log files (default: ./logs)\n"
              << "  -l, --log-level <level>    Minimum log level (trace, debug, info, warn, error, "
                 "fatal, off; default: info)\n"
              << "  -i, --idle-timeout <sec>   L1 rolling idle connection timeout in seconds "
                 "(default: 30)\n"
              << "  -m, --max-lifetime <sec>   L2 absolute maximum connection lifetime in seconds "
                 "(default: 120)\n"
              << "  -w, --wheel-slots <num>    Number of TimerWheel hash slots (power of 2, "
                 "default: 1024)\n"
              << "  -r, --roll-size <MB>       Log file roll size in megabytes (default: 64)\n"
              << "  -h, --help                 Display this help message and exit\n"
              << '\n';
}

}  // namespace lean_web_server::http
