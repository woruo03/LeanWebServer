/**
 * @file CurrentThread.h
 * @brief 线程局部缓存 Linux 内核真实 TID（Thread ID）与预格式化字符串
 * @author woruo03
 * @date 2026-11-13
 * @version 1.0
 */

#pragma once

#include <sys/syscall.h>
#include <unistd.h>

#include <array>
#include <string_view>

namespace lean_web_server::base::current_thread {

extern thread_local int t_cached_tid;
extern thread_local std::array<char, 32> t_tid_string;
extern thread_local int t_tid_string_length;

void cache_tid();

inline int get_tid() {
    if (t_cached_tid == 0) [[unlikely]] {
        cache_tid();
    }
    return t_cached_tid;
}

inline const char* get_tid_string() {
    if (t_cached_tid == 0) [[unlikely]] {
        cache_tid();
    }
    return t_tid_string.data();
}

inline int get_tid_string_length() {
    if (t_cached_tid == 0) [[unlikely]] {
        cache_tid();
    }
    return t_tid_string_length;
}

inline std::string_view get_tid_view() {
    if (t_cached_tid == 0) [[unlikely]] {
        cache_tid();
    }
    return {t_tid_string.data(), static_cast<size_t>(t_tid_string_length)};
}

}  // namespace lean_web_server::base::current_thread
