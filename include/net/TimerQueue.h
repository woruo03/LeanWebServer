/**
 * @file TimerQueue.h
 * @brief 单一内核 timerfd 统一驱动的高性能索引 4 叉最小堆定时调度队列
 * @author woruo03
 * @date 2026-12-04
 * @version 2.0
 */

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <vector>

#include "base/NonCopyable.h"
#include "net/Channel.h"

namespace lean_web_server::net {

class EventLoop;

/**
 * @class TimerId
 * @brief 轻量级 8 字节值类型定时器句柄（纯全局唯一序列号）
 *
 * 仅携带全局单调递增的 64 位序列号（0 保留为无效哨兵），不持有裸指针：
 * - 句柄体积减半（8B）；
 * - 彻底免疫内存地址复用引发的 ABA 误取消问题。
 */
class TimerId {
public:
    TimerId() = default;
    explicit TimerId(uint64_t seq) noexcept : sequence_(seq) {}

    /// 句柄是否绑定了有效定时器序列号
    [[nodiscard]] bool valid() const noexcept { return sequence_ != 0; }

    /// 获取全局唯一序列号
    [[nodiscard]] uint64_t sequence() const noexcept { return sequence_; }

    [[nodiscard]] bool operator==(const TimerId& other) const noexcept {
        return sequence_ == other.sequence_;
    }
    [[nodiscard]] bool operator!=(const TimerId& other) const noexcept {
        return sequence_ != other.sequence_;
    }

private:
    uint64_t sequence_{0};
};

/**
 * @class TimerQueue
 * @brief 通用高精度定时器调度队列（单内核 timerfd + 索引 4 叉最小堆）
 *
 * 核心机制：
 * - 采用 Linux 原生 timerfd_create(CLOCK_MONOTONIC)，免疫系统墙钟跳变；
 * - 仅维护两个主容器：
 *   1. `active_timers_` (`std::unordered_map<uint64_t, TimerEntry>`)：按唯一 sequence 就地存实体，
 *      消除独立 `new Timer` 堆分配，并利用标准保证的 rehash 指针稳定性供堆直接回写下标；
 *   2. `heap_` (`std::vector<HeapItem>`)：16 字节紧凑 4 叉最小堆，一条 64B Cache Line 可容纳 4 个
 *      子节点，上浮/下沉零哈希查找、零指针解引用比较；
 * - 回调期内通过 `heap_index == -1` 标记在途到期任务，`cancel()` 直接置位 `canceled`，
 */
class TimerQueue : base::NonCopyable {
public:
    using Callback = std::function<void()>;
    using TimePoint = std::chrono::steady_clock::time_point;

    explicit TimerQueue(EventLoop* loop);
    ~TimerQueue();

    /// 向队列添加定时任务（跨线程自动转发至所属 loop 线程无锁执行）
    TimerId add_timer(Callback cb, TimePoint when, std::chrono::nanoseconds interval);

    /// 注销指定定时器（O(1) 哈希定位 + O(log_4 N) 堆移除，零 timerfd 系统调用）
    void cancel(TimerId id);

#ifdef LEAN_WEB_SERVER_TESTING
    [[nodiscard]] size_t size_for_debug() const noexcept { return active_timers_.size(); }
#endif

private:
    struct TimerEntry {
        uint64_t sequence{0};
        TimePoint expiration;
        std::chrono::nanoseconds interval{0};
        Callback callback;
        int64_t heap_index{-1};  // >= 0: 在 heap_ 中的下标; -1: 本轮已到期正在回调队列中
        bool canceled{false};

        TimerEntry(uint64_t seq, Callback cb, TimePoint when, std::chrono::nanoseconds iv)
            : sequence(seq), expiration(when), interval(iv), callback(std::move(cb)) {}

        [[nodiscard]] bool repeat() const noexcept { return interval.count() > 0; }

        void restart(TimePoint now) noexcept {
            if (repeat()) {
                expiration = now + interval;
            } else {
                expiration = TimePoint{};
            }
        }
    };

    struct HeapItem {
        TimePoint expiration;
        TimerEntry* entry;
    };

    static constexpr size_t k_heap_arity = 4;
    static_assert(sizeof(HeapItem) == 16,
                  "HeapItem must stay 16 bytes so 4 children fit in one 64B cache line");

    EventLoop* loop_;
    const int timer_fd_;
    Channel timerfd_channel_;

    std::unordered_map<uint64_t, TimerEntry> active_timers_;
    std::vector<HeapItem> heap_;
    std::vector<TimerEntry*> expired_;

    bool timerfd_armed_{false};
    TimePoint armed_expiration_;

    static std::atomic<uint64_t> s_next_sequence;

    void add_timer_in_loop(uint64_t seq, Callback&& cb, TimePoint when,
                           std::chrono::nanoseconds interval);
    void cancel_in_loop(uint64_t seq);
    void handle_read();

    void push_to_heap(TimerEntry* entry);
    void remove_from_heap(size_t idx);
    void sift_up(size_t idx);
    void sift_down(size_t idx);
    void arm_timerfd(TimePoint expiration);
};

}  // namespace lean_web_server::net
