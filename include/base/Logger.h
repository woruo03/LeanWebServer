/**
 * @file Logger.h
 * @brief 前端单例日志门面、4KB 栈缓冲流式格式化与 C++20 单门面日志宏定义
 * @author woruo03
 * @date 2026-12-05
 * @version 2.0
 */

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <source_location>
#include <string>
#include <string_view>

#include "base/NonCopyable.h"
#include "base/Timestamp.h"

namespace lean_web_server::base {

class AsyncLogging;

/// 日志严重级别枚举
enum class LogLevel : uint8_t { TRACE, DEBUG, INFO, WARN, ERROR, FATAL, OFF };

/// 日志初始化配置选项
struct LogConfig {
    std::string log_dir = "./logs";             ///< 日志存储目标目录
    std::string base_name = "lean_web_server";  ///< 日志文件名前缀
    size_t roll_size_bytes =
        static_cast<size_t>(64 * 1024 * 1024);  ///< 触发切分的单文件大小（默认 64MB）
    int flush_interval_sec = 3;                 ///< 后端定时刷盘周期（默认 3 秒）
    LogLevel default_level = LogLevel::INFO;    ///< 默认最低输出级别
    int max_backup_files = 10;                  ///< 最多保留的历史日志备份数量
};

constexpr size_t k_small_buffer_size = 4096;

/**
 * @class FixedBuffer
 * @brief 栈上/堆上高性能定长内存缓冲区模板
 * @tparam SIZE 缓冲区字节数
 *
 * 刻意不做默认全零初始化，消除每条日志 4KB / 后端每块 4MB 的冗余 memset 开销。
 * 提供常数级 append、截断式 append_truncated、view 与 reset 操作。
 */
template <size_t SIZE>
class FixedBuffer : NonCopyable {
public:
    FixedBuffer() noexcept : cur_(data_.data()) {}

    /// 完整追加数据至缓冲区（仅在剩余容量足够时写入）
    void append(const char* buf, size_t len) noexcept {
        if (get_avail() >= len && len > 0) {
            std::memcpy(cur_, buf, len);
            cur_ += len;
        }
    }

    /// 截断式追加数据（尽可能写满可用空间；返回值小于 len 时表示发生截断）
    size_t append_truncated(const char* buf, size_t len) noexcept {
        const size_t n = std::min(len, get_avail());
        if (n > 0) {
            std::memcpy(cur_, buf, n);
            cur_ += n;
        }
        return n;
    }

    /// 覆盖缓冲区尾部最后 len 字节（用于超长截断时保证写入截断标记与换行符）
    void overwrite_tail(const char* buf, size_t len) noexcept {
        if (buf == nullptr || len == 0) {
            return;
        }
        const size_t cur_len = get_length();
        const size_t write_len = std::min(len, SIZE);
        char* target = (cur_len >= write_len) ? (cur_ - write_len) : data_.data();
        std::memcpy(target, buf, write_len);
        if (cur_len < write_len) {
            cur_ = data_.data() + write_len;
        }
    }

    [[nodiscard]] const char* get_data() const noexcept { return data_.data(); }
    [[nodiscard]] size_t get_length() const noexcept {
        return static_cast<size_t>(cur_ - data_.data());
    }
    [[nodiscard]] std::string_view get_view() const noexcept {
        return {data_.data(), get_length()};
    }
    char* get_current() noexcept { return cur_; }
    [[nodiscard]] size_t get_avail() const noexcept {
        return static_cast<size_t>(get_end() - cur_);
    }
    void add(size_t len) noexcept { cur_ += std::min(len, get_avail()); }
    void reset() noexcept { cur_ = data_.data(); }

private:
    [[nodiscard]] const char* get_end() const noexcept { return data_.data() + data_.size(); }

    std::array<char, SIZE> data_;
    char* cur_;
};

/**
 * @class LogStream
 * @brief 轻量级高性能流式格式化器
 *
 * 内嵌 4KB FixedBuffer，结合 <charconv> std::to_chars 实现零堆分配、无 locale
 * 开销的极速日志行拼装；超长输入自动截断并记录状态，避免整段丢弃或行尾换行丢失。
 */
class LogStream : NonCopyable {
public:
    using Buffer = FixedBuffer<k_small_buffer_size>;

    LogStream& operator<<(bool v);
    LogStream& operator<<(short v);
    LogStream& operator<<(unsigned short v);
    LogStream& operator<<(int v);
    LogStream& operator<<(unsigned int v);
    LogStream& operator<<(long v);
    LogStream& operator<<(unsigned long v);
    LogStream& operator<<(long long v);
    LogStream& operator<<(unsigned long long v);
    LogStream& operator<<(float v);
    LogStream& operator<<(double v);
    LogStream& operator<<(char v);
    LogStream& operator<<(const char* str);
    LogStream& operator<<(std::string_view sv);
    LogStream& operator<<(const std::string& str);
    LogStream& operator<<(const void* p);
    LogStream& operator<<(Timestamp ts);

    /// 结束当前日志行：正常追加 '\n'，若曾截断或缓冲写满则覆盖末尾为 "...[truncated]\n"
    void finish_line() noexcept;

    [[nodiscard]] const Buffer& get_buffer() const noexcept { return buffer_; }
    [[nodiscard]] bool is_truncated() const noexcept { return truncated_; }
    void reset_buffer() noexcept {
        buffer_.reset();
        truncated_ = false;
    }

private:
    void append_data(const char* data, size_t len) noexcept;

    template <typename T>
    void format_integer(T v);

    Buffer buffer_;
    bool truncated_{false};
};

/**
 * @class Logger
 * @brief 日志系统前端 Meyers 单例门面类
 *
 * 采用 Meyers 单例与 C++20 std::atomic<std::shared_ptr<AsyncLogging>> 保证多线程并发访问与
 * init()/shutdown() 生命周期切换完全线程安全；未初始化或停机后自动安全回退 stderr 输出。
 */
class Logger : NonCopyable {
public:
    /// 获取全局单例实例（线程安全）
    [[nodiscard]] static Logger& get_instance();

    /// 使用指定配置初始化后端异步落盘引擎（幂等、线程安全）
    void init(const LogConfig& cfg);

    /// 关闭日志系统并彻底排空未落盘缓冲区（幂等、线程安全）
    void shutdown();

    /// 动态修改过滤级别
    void set_level(LogLevel level) noexcept { level_.store(level, std::memory_order_relaxed); }
    [[nodiscard]] LogLevel get_level() const noexcept {
        return level_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] bool should_log(LogLevel level) const noexcept { return level >= get_level(); }

    /// 前端提交待落盘日志行至后端
    void append(const char* log_line, size_t len);

    /// 致命日志同步排空路径：追加 FATAL 行并同步排空全部积压缓冲，确保崩溃前上下文不丢
    void fatal_flush(const char* log_line, size_t len);

private:
    Logger();
    ~Logger();

    std::atomic<LogLevel> level_{LogLevel::INFO};
    std::mutex lifecycle_mutex_;
    std::atomic<std::shared_ptr<AsyncLogging>> async_logging_;
};

/**
 * @class LogMessage
 * @brief RAII 单行日志包装器
 *
 * 构造期零堆分配拼装 "时间戳 [级别] [tid] [相对路径:行号] " 头部，析构时保证换行（超长标记
 * "...[truncated]\n"）并提交至 Logger；FATAL 级别析构时先写 stderr、同步排空队列、输出调用栈并
 * ::abort()。
 */
class LogMessage : NonCopyable {
public:
    explicit LogMessage(LogLevel level, std::source_location loc = std::source_location::current());
    ~LogMessage();

    LogStream& get_stream() noexcept { return stream_; }

private:
    LogStream stream_;
    LogLevel level_;
};

/// 用于将流式日志宏收拢为 void 表达式，彻底杜绝 if/else 下的 dangling-else 陷阱
struct LogMessageVoidify {
    void operator&([[maybe_unused]] const LogStream& stream) const noexcept {}
};

// 单一现代 C++ 流式日志宏门面（支持级别短路求值、std::source_location 与无 dangling-else）
// NOLINTBEGIN(bugprone-macro-parentheses)
#define LOG_STREAM_IMPL(level)                                                              \
    !::lean_web_server::base::Logger::get_instance().should_log(                            \
        ::lean_web_server::base::LogLevel::level)                                           \
        ? static_cast<void>(0)                                                              \
        : ::lean_web_server::base::LogMessageVoidify{} &                                    \
              ::lean_web_server::base::LogMessage(::lean_web_server::base::LogLevel::level, \
                                                  std::source_location::current())          \
                  .get_stream()
// NOLINTEND(bugprone-macro-parentheses)

#define LOG_TRACE LOG_STREAM_IMPL(TRACE)
#define LOG_DEBUG LOG_STREAM_IMPL(DEBUG)
#define LOG_INFO LOG_STREAM_IMPL(INFO)
#define LOG_WARN LOG_STREAM_IMPL(WARN)
#define LOG_ERROR LOG_STREAM_IMPL(ERROR)
#define LOG_FATAL                                                                 \
    ::lean_web_server::base::LogMessage(::lean_web_server::base::LogLevel::FATAL, \
                                        std::source_location::current())          \
        .get_stream()

}  // namespace lean_web_server::base
