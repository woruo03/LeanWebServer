/**
 * @file Logger.cpp
 * @brief 前端单例日志门面与零堆分配流式格式化实现
 * @author woruo03
 * @date 2026-12-05
 * @version 2.0
 */

#include "base/Logger.h"

#include <execinfo.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <array>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <type_traits>

#include "base/AsyncLogging.h"
#include "base/CurrentThread.h"

namespace lean_web_server::base {

namespace current_thread {
thread_local int t_cached_tid = 0;
thread_local std::array<char, 32> t_tid_string{};
thread_local int t_tid_string_length = 0;

void cache_tid() {
    if (t_cached_tid == 0) {
        t_cached_tid = static_cast<int>(::syscall(SYS_gettid));
        const int len = std::snprintf(t_tid_string.data(), t_tid_string.size(), "%d", t_cached_tid);
        t_tid_string_length =
            (len > 0) ? std::min(len, static_cast<int>(t_tid_string.size() - 1)) : 0;
    }
}

}  // namespace current_thread

namespace {
constexpr std::string_view k_digits =
    "00010203040506070809"
    "10111213141516171819"
    "20212223242526272829"
    "30313233343536373839"
    "40414243444546474849"
    "50515253545556575859"
    "60616263646566676869"
    "70717273747576777879"
    "80818283848586878889"
    "90919293949596979899";

constexpr std::string_view k_truncated_suffix = "...[truncated]\n";

constexpr char level_char(LogLevel level) noexcept {
    switch (level) {
        case LogLevel::TRACE:
            return 'T';
        case LogLevel::DEBUG:
            return 'D';
        case LogLevel::INFO:
            return 'I';
        case LogLevel::WARN:
            return 'W';
        case LogLevel::ERROR:
            return 'E';
        case LogLevel::FATAL:
            return 'F';
        case LogLevel::OFF:
            return 'O';
    }
    return 'U';
}
}  // namespace

void LogStream::append_data(const char* data, size_t len) noexcept {
    if (len == 0) {
        return;
    }
    const size_t written = buffer_.append_truncated(data, len);
    if (written < len) [[unlikely]] {
        truncated_ = true;
    }
}

template <typename T>
void LogStream::format_integer(T v) {
    if (buffer_.avail() == 0) [[unlikely]] {
        truncated_ = true;
        return;
    }

    std::array<char, 32> buf;
    char* p = buf.data() + buf.size();
    bool negative = false;
    using UnsignedT = std::make_unsigned_t<T>;
    UnsignedT u = 0;

    if constexpr (std::is_signed_v<T>) {
        if (v < 0) {
            negative = true;
            u = static_cast<UnsignedT>(0) - static_cast<UnsignedT>(v);
        } else {
            u = static_cast<UnsignedT>(v);
        }
    } else {
        u = v;
    }

    while (u >= 100) {
        const size_t idx = static_cast<size_t>(u % 100) * 2;
        u /= 100;
        *--p = k_digits[idx + 1];
        *--p = k_digits[idx];
    }

    if (u < 10) {
        *--p = static_cast<char>('0' + u);
    } else {
        const size_t idx = static_cast<size_t>(u) * 2;
        *--p = k_digits[idx + 1];
        *--p = k_digits[idx];
    }

    if (negative) {
        *--p = '-';
    }

    append_data(p, static_cast<size_t>((buf.data() + buf.size()) - p));
}

LogStream& LogStream::operator<<(bool v) {
    append_data(v ? "1" : "0", 1);
    return *this;
}

LogStream& LogStream::operator<<(short v) {
    format_integer(v);
    return *this;
}

LogStream& LogStream::operator<<(unsigned short v) {
    format_integer(v);
    return *this;
}

LogStream& LogStream::operator<<(int v) {
    format_integer(v);
    return *this;
}

LogStream& LogStream::operator<<(unsigned int v) {
    format_integer(v);
    return *this;
}

LogStream& LogStream::operator<<(long v) {
    format_integer(v);
    return *this;
}

LogStream& LogStream::operator<<(unsigned long v) {
    format_integer(v);
    return *this;
}

LogStream& LogStream::operator<<(long long v) {
    format_integer(v);
    return *this;
}

LogStream& LogStream::operator<<(unsigned long long v) {
    format_integer(v);
    return *this;
}

LogStream& LogStream::operator<<(float v) {
    *this << static_cast<double>(v);
    return *this;
}

LogStream& LogStream::operator<<(double v) {
    if (buffer_.avail() == 0) [[unlikely]] {
        truncated_ = true;
        return *this;
    }
    std::array<char, 40> buf;
    const auto [ptr, ec] =
        std::to_chars(buf.data(), buf.data() + buf.size(), v, std::chars_format::general, 12);
    if (ec == std::errc{}) {
        append_data(buf.data(), static_cast<size_t>(ptr - buf.data()));
    }
    return *this;
}

LogStream& LogStream::operator<<(char v) {
    append_data(&v, 1);
    return *this;
}

LogStream& LogStream::operator<<(const char* str) {
    if (str != nullptr) {
        append_data(str, std::strlen(str));
    } else {
        append_data("(null)", 6);
    }
    return *this;
}

LogStream& LogStream::operator<<(std::string_view sv) {
    append_data(sv.data(), sv.size());
    return *this;
}

LogStream& LogStream::operator<<(const std::string& str) {
    append_data(str.data(), str.size());
    return *this;
}

LogStream& LogStream::operator<<(const void* p) {
    if (buffer_.avail() == 0) [[unlikely]] {
        truncated_ = true;
        return *this;
    }
    const auto addr = reinterpret_cast<uintptr_t>(p);
    std::array<char, 24> buf;
    buf[0] = '0';
    buf[1] = 'x';
    const auto [ptr, ec] = std::to_chars(buf.data() + 2, buf.data() + buf.size(), addr, 16);
    if (ec == std::errc{}) {
        append_data(buf.data(), static_cast<size_t>(ptr - buf.data()));
    }
    return *this;
}

LogStream& LogStream::operator<<(Timestamp ts) {
    if (buffer_.avail() >= Timestamp::k_formatted_buffer_size) [[likely]] {
        const size_t n = ts.format_to(buffer_.current(), buffer_.avail(), true);
        buffer_.add(n);
    } else {
        std::array<char, Timestamp::k_formatted_buffer_size> tmp;
        const size_t n = ts.format_to(tmp.data(), tmp.size(), true);
        append_data(tmp.data(), n);
    }
    return *this;
}

void LogStream::finish_line() noexcept {
    if (!truncated_ && buffer_.avail() >= 1) [[likely]] {
        buffer_.append("\n", 1);
    } else {
        truncated_ = true;
        buffer_.overwrite_tail(k_truncated_suffix.data(), k_truncated_suffix.size());
    }
}

// ──────────────────────────────────────────
// Logger
// ──────────────────────────────────────────

Logger::Logger() = default;

Logger::~Logger() {
    shutdown();
}

Logger& Logger::get_instance() {
    static Logger instance;
    return instance;
}

void Logger::init(const LogConfig& cfg) {
    std::scoped_lock lock(lifecycle_mutex_);
    if (!async_logging_.load(std::memory_order_acquire)) {
        set_level(cfg.default_level);
        auto backend =
            std::make_shared<AsyncLogging>(cfg.log_dir, cfg.base_name, cfg.roll_size_bytes,
                                           cfg.flush_interval_sec, cfg.max_backup_files);
        backend->start();
        async_logging_.store(std::move(backend), std::memory_order_release);
    }
}

void Logger::shutdown() {
    std::scoped_lock lock(lifecycle_mutex_);
    auto backend = async_logging_.exchange(nullptr, std::memory_order_acq_rel);
    if (backend) {
        backend->stop();
    }
}

void Logger::append(const char* log_line, size_t len) {
    if (log_line == nullptr || len == 0) {
        return;
    }
    auto backend = async_logging_.load(std::memory_order_acquire);
    if (backend) [[likely]] {
        backend->append(log_line, len);
    } else {
        ::fwrite(log_line, 1, len, stderr);
    }
}

void Logger::fatal_flush(const char* log_line, size_t len) {
    // 若由后端写盘线程自触发 FATAL，绕开 lifecycle_mutex_ 与 shared_ptr 析构，防止 AB-BA 与自
    // join 死锁
    if (auto* current = AsyncLogging::current_thread_backend(); current != nullptr) {
        current->flush_from_backend_thread(log_line, len);
        return;
    }
    std::scoped_lock lock(lifecycle_mutex_);
    auto backend = async_logging_.exchange(nullptr, std::memory_order_acq_rel);
    if (!backend) {
        return;
    }
    backend->append(log_line, len);
    backend->stop();
}

// ──────────────────────────────────────────
// LogMessage
// ──────────────────────────────────────────

LogMessage::LogMessage(LogLevel level, std::source_location loc) : level_(level) {
    using namespace std::string_view_literals;
    stream_ << Timestamp::now() << " ["sv << level_char(level) << "] [tid "sv
            << current_thread::tid_view() << "] ["sv << loc.file_name() << ':' << loc.line()
            << "] "sv;
}

LogMessage::~LogMessage() {
    stream_.finish_line();
    const std::string_view line = stream_.buffer().view();

    if (level_ == LogLevel::FATAL) [[unlikely]] {
        [[maybe_unused]] const ssize_t written = ::write(STDERR_FILENO, line.data(), line.size());
        Logger::get_instance().fatal_flush(line.data(), line.size());

        std::array<void*, 64> callstack{};
        const int frames = ::backtrace(callstack.data(), static_cast<int>(callstack.size()));
        ::backtrace_symbols_fd(callstack.data(), frames, STDERR_FILENO);

        ::abort();
    }
    Logger::get_instance().append(line.data(), line.size());
}

}  // namespace lean_web_server::base
