/**
 * @file Timestamp.cpp
 * @brief 高精度时间戳类实现
 * @author woruo03
 * @date 2026-11-18
 * @version 1.0
 */

#include "base/Timestamp.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace lean_web_server::base {

Timestamp Timestamp::now() {
    struct timespec ts{};
    ::clock_gettime(CLOCK_REALTIME, &ts);
    int64_t micro_seconds = (static_cast<int64_t>(ts.tv_sec) * k_micro_seconds_per_second) +
                            static_cast<int64_t>(ts.tv_nsec / 1000);
    return Timestamp(micro_seconds);
}

std::string Timestamp::to_string() const {
    return to_formatted_string(true);
}

size_t Timestamp::format_to(char* buf, size_t size, bool show_us) const noexcept {
    const time_t sec = seconds();
    const int64_t us = std::max<int64_t>(micro_seconds(), 0);

    thread_local bool t_has_cached_second = false;
    thread_local time_t t_last_second = 0;
    thread_local std::array<char, 32> t_time_str{};
    thread_local size_t t_time_len = 0;

    if (!t_has_cached_second || sec != t_last_second) {
        struct tm tm_time{};
        if (::localtime_r(&sec, &tm_time) != nullptr) {
            const int len =
                std::snprintf(t_time_str.data(), t_time_str.size(), "%04d-%02d-%02d %02d:%02d:%02d",
                              tm_time.tm_year + 1900, tm_time.tm_mon + 1, tm_time.tm_mday,
                              tm_time.tm_hour, tm_time.tm_min, tm_time.tm_sec);
            t_time_len = (len > 0) ? std::min(static_cast<size_t>(len), t_time_str.size() - 1) : 0;
        } else {
            t_time_len = 0;
        }
        t_last_second = sec;
        t_has_cached_second = true;
    }

    constexpr size_t k_us_suffix_len = 7;  // ".000000"
    const size_t total_len = show_us ? (t_time_len + k_us_suffix_len) : t_time_len;
    if (buf == nullptr || t_time_len == 0 || size < total_len) {
        return 0;
    }

    std::memcpy(buf, t_time_str.data(), t_time_len);
    if (show_us) {
        char* p = buf + t_time_len;
        p[0] = '.';
        auto rem = static_cast<uint32_t>(us);
        for (size_t i = 6; i >= 1; --i) {
            p[i] = static_cast<char>('0' + (rem % 10));
            rem /= 10;
        }
    }
    return total_len;
}

std::string Timestamp::to_formatted_string(bool show_us) const {
    std::array<char, 64> buf{};
    const size_t len = format_to(buf.data(), buf.size(), show_us);
    return {buf.data(), len};
}

std::string Timestamp::to_filename_string() const {
    std::array<char, 32> buf{};
    const time_t sec = seconds();
    struct tm tm_time{};
    if (::localtime_r(&sec, &tm_time) == nullptr) {
        return "";
    }
    const int len = std::snprintf(buf.data(), buf.size(), "%04d%02d%02d-%02d%02d%02d",
                                  tm_time.tm_year + 1900, tm_time.tm_mon + 1, tm_time.tm_mday,
                                  tm_time.tm_hour, tm_time.tm_min, tm_time.tm_sec);
    if (len > 0) {
        return {buf.data(), std::min(static_cast<size_t>(len), buf.size() - 1)};
    }
    return "";
}

}  // namespace lean_web_server::base
