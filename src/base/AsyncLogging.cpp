/**
 * @file AsyncLogging.cpp
 * @brief 异步落盘引擎核心实现
 * @author woruo03
 * @date 2026-12-05
 * @version 2.0
 */

#include "base/AsyncLogging.h"

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <string>
#include <vector>

namespace lean_web_server::base {

namespace {
thread_local AsyncLogging* t_current_backend = nullptr;

class BackendThreadGuard : NonCopyable {
public:
    explicit BackendThreadGuard(AsyncLogging* self) noexcept { t_current_backend = self; }
    ~BackendThreadGuard() { t_current_backend = nullptr; }
};
}  // namespace

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
AsyncLogging::AsyncLogging(std::string log_dir, std::string base_name, size_t roll_size,
                           int flush_interval, int max_backup_files)
    : log_dir_(std::move(log_dir)),
      base_name_(std::move(base_name)),
      roll_size_bytes_(std::max<size_t>(1, roll_size)),
      flush_interval_sec_(std::max(1, flush_interval)),
      max_backup_files_(static_cast<size_t>(std::max(1, max_backup_files))),
      current_buffer_(std::make_unique<Buffer>()),
      next_buffer_(std::make_unique<Buffer>()) {
    buffers_.reserve(16);
}

AsyncLogging::~AsyncLogging() {
    stop();
    if (fp_ != nullptr) {
        ::fflush(fp_);
        ::fclose(fp_);
        fp_ = nullptr;
    }
}

void AsyncLogging::start() {
    std::scoped_lock state_lock(state_mutex_);
    if (running_.load(std::memory_order_relaxed)) {
        return;
    }
    {
        std::scoped_lock lock(mutex_);
        running_.store(true, std::memory_order_release);
    }
    thread_ = std::thread(&AsyncLogging::thread_func, this);
}

void AsyncLogging::stop() {
    std::scoped_lock state_lock(state_mutex_);
    {
        std::scoped_lock lock(mutex_);
        if (!running_.load(std::memory_order_relaxed)) {
            return;
        }
        running_.store(false, std::memory_order_release);
    }
    cond_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
}

AsyncLogging* AsyncLogging::current_thread_backend() noexcept {
    return t_current_backend;
}

void AsyncLogging::flush_from_backend_thread(const char* log_line, size_t len) {
    if (fp_ != nullptr) {
        if (log_line != nullptr && len > 0) {
            ::fwrite_unlocked(log_line, 1, len, fp_);
        }
        ::fflush(fp_);
    }
}

void AsyncLogging::append(const char* log_line, size_t len) {
    if (log_line == nullptr || len == 0) {
        return;
    }
    std::unique_lock<std::mutex> lock(mutex_);
    if (!running_.load(std::memory_order_acquire)) [[unlikely]] {
        lock.unlock();
        ::fwrite(log_line, 1, len, stderr);
        return;
    }
    if (current_buffer_->avail() >= len) [[likely]] {
        current_buffer_->append(log_line, len);
    } else {
        buffers_.push_back(std::move(current_buffer_));
        if (next_buffer_) {
            current_buffer_ = std::move(next_buffer_);
        } else {
            current_buffer_ = std::make_unique<Buffer>();
        }
        current_buffer_->append(log_line, len);
        cond_.notify_one();
    }
}

void AsyncLogging::write_to_file(const char* data, size_t len) {
    if (data == nullptr || len == 0) {
        return;
    }

    // 写前懒切分：先检查未打开/超大小/跨日再落盘，避免跨天首块错写旧文件及停机遗留 0 字节空文件
    if (fp_ == nullptr || written_bytes_ >= roll_size_bytes_) {
        roll_file();
    } else {
        const time_t now = ::time(nullptr);
        struct tm tm_now{};
        if (::localtime_r(&now, &tm_now) != nullptr &&
            (tm_now.tm_yday != current_yday_ || tm_now.tm_year != current_year_)) {
            roll_file();
        }
    }

    if (fp_ == nullptr) {
        return;
    }

    const size_t written = ::fwrite_unlocked(data, 1, len, fp_);
    written_bytes_ += written;
}

void AsyncLogging::roll_file() {
    if (fp_ != nullptr) {
        ::fflush(fp_);
        ::fclose(fp_);
        fp_ = nullptr;
    }

    ::mkdir(log_dir_.c_str(), 0755);

    const Timestamp now = Timestamp::now();
    const time_t sec = now.seconds();
    struct tm tm_now{};
    if (::localtime_r(&sec, &tm_now) != nullptr) {
        current_year_ = tm_now.tm_year;
        current_yday_ = tm_now.tm_yday;
    }
    written_bytes_ = 0;

    const std::string base_prefix = log_dir_ + "/" + base_name_ + "." + now.to_filename_string() +
                                    "." + std::to_string(::getpid());
    auto make_counted_name = [&base_prefix](uint32_t counter) {
        std::array<char, 24> suffix{};
        std::snprintf(suffix.data(), suffix.size(), ".%04u.log", counter);
        return base_prefix + suffix.data();
    };

    std::string filename;
    if (sec != last_roll_sec_) {
        last_roll_sec_ = sec;
        roll_counter_ = 0;
        filename = base_prefix + ".log";
    } else {
        filename = make_counted_name(++roll_counter_);
    }

    struct stat st{};
    while (::stat(filename.c_str(), &st) == 0) {
        filename = make_counted_name(++roll_counter_);
    }

    fp_ = ::fopen(filename.c_str(), "ae");
    if (fp_ != nullptr) {
        ::setbuffer(fp_, file_buffer_.data(), file_buffer_.size());
    }

    // 清理超过 max_backup_files_ 的旧日志（去掉 ".log" 后缀比较，确保 "...pid.log" 早于
    // "...pid.0001.log"）
    DIR* dir = ::opendir(log_dir_.c_str());
    if (dir != nullptr) {
        std::vector<std::string> log_files;
        struct dirent* entry = nullptr;
        const std::string prefix = base_name_ + ".";
        const std::string suffix = ".log";

        while ((entry = ::readdir(dir)) != nullptr) {
            const std::string_view name(entry->d_name);
            if (name.size() >= prefix.size() + suffix.size() && name.starts_with(prefix) &&
                name.ends_with(suffix)) {
                log_files.push_back(log_dir_ + "/" + std::string(name));
            }
        }
        ::closedir(dir);

        if (log_files.size() > max_backup_files_) {
            const size_t suffix_len = suffix.size();
            std::ranges::sort(log_files, [suffix_len](const std::string& a, const std::string& b) {
                const std::string_view sa(a.data(), a.size() - suffix_len);
                const std::string_view sb(b.data(), b.size() - suffix_len);
                return sa < sb;
            });
            const size_t to_delete = log_files.size() - max_backup_files_;
            for (size_t i = 0; i < to_delete; ++i) {
                ::unlink(log_files[i].c_str());
            }
        }
    }
}

void AsyncLogging::write_buffers(BufferPtrVector& buffers) {
    if (buffers.size() > k_log_queue_capacity) {
        const size_t dropped = buffers.size() - 2;
        dropped_buffers_.fetch_add(dropped, std::memory_order_relaxed);

        // 保留首块（初始上下文）与末块（最新日志 / Shutdown / FATAL），按时间顺序落盘
        BufferPtr first = std::move(buffers.front());
        BufferPtr last = std::move(buffers.back());

        if (first && first->length() > 0) {
            write_to_file(first->data(), first->length());
        }

        std::array<char, 256> drop_msg{};
        const int n =
            std::snprintf(drop_msg.data(), drop_msg.size(),
                          "\n*** DROPPED %zu LOG BUFFERS DUE TO DISK BACKPRESSURE ***\n", dropped);
        if (n > 0) {
            write_to_file(drop_msg.data(), std::min(static_cast<size_t>(n), drop_msg.size() - 1));
        }

        if (last && last->length() > 0) {
            write_to_file(last->data(), last->length());
        }

        buffers.clear();
        buffers.push_back(std::move(first));
        buffers.push_back(std::move(last));
        return;
    }

    for (const auto& buffer : buffers) {
        if (buffer && buffer->length() > 0) {
            write_to_file(buffer->data(), buffer->length());
        }
    }
}

void AsyncLogging::replenish_buffers(BufferPtr& new_buffer1, BufferPtr& new_buffer2,
                                     BufferPtrVector& buffers_to_write) {
    if (buffers_to_write.size() > 2) {
        buffers_to_write.resize(2);
    }

    if (!new_buffer1 && !buffers_to_write.empty()) {
        new_buffer1 = std::move(buffers_to_write.back());
        buffers_to_write.pop_back();
        (*new_buffer1).reset();
    }
    if (!new_buffer2 && !buffers_to_write.empty()) {
        new_buffer2 = std::move(buffers_to_write.back());
        buffers_to_write.pop_back();
        (*new_buffer2).reset();
    }

    if (!new_buffer1) {
        new_buffer1 = std::make_unique<Buffer>();
    }
    if (!new_buffer2) {
        new_buffer2 = std::make_unique<Buffer>();
    }

    buffers_to_write.clear();
}

void AsyncLogging::thread_func() {
    const BackendThreadGuard guard(this);

    auto new_buffer1 = std::make_unique<Buffer>();
    auto new_buffer2 = std::make_unique<Buffer>();

    BufferPtrVector buffers_to_write;
    buffers_to_write.reserve(16);

    while (true) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (buffers_.empty() && running_.load(std::memory_order_acquire)) {
                cond_.wait_for(lock, std::chrono::seconds(flush_interval_sec_));
            }

            const bool is_running = running_.load(std::memory_order_acquire);
            if (!is_running && buffers_.empty() &&
                (!current_buffer_ || current_buffer_->length() == 0)) {
                break;
            }

            if (current_buffer_ && current_buffer_->length() > 0) {
                buffers_.push_back(std::move(current_buffer_));
                current_buffer_ = std::move(new_buffer1);
            }
            buffers_to_write.swap(buffers_);
            if (!next_buffer_) {
                next_buffer_ = std::move(new_buffer2);
            }
        }

        if (!buffers_to_write.empty()) {
            write_buffers(buffers_to_write);
            replenish_buffers(new_buffer1, new_buffer2, buffers_to_write);
        }

        if (fp_ != nullptr) {
            ::fflush(fp_);
        }
    }

    if (fp_ != nullptr) {
        ::fflush(fp_);
        ::fclose(fp_);
        fp_ = nullptr;
    }
}

}  // namespace lean_web_server::base
