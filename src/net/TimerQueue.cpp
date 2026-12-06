/**
 * @file TimerQueue.cpp
 * @brief 内核 timerfd 驱动的索引 4 叉最小堆定时调度队列实现
 * @author woruo03
 * @date 2026-12-04
 * @version 2.0
 */

#include "net/TimerQueue.h"

#include <sys/timerfd.h>
#include <unistd.h>

#include <algorithm>
#include <cassert>
#include <cerrno>

#include "base/Logger.h"
#include "net/EventLoop.h"

namespace lean_web_server::net {

std::atomic<uint64_t> TimerQueue::s_next_sequence{1};

namespace {

int create_timerfd() {
    int timerfd = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (timerfd < 0) {
        LOG_FATAL << "Failed to create timerfd, errno=" << errno;
    }
    return timerfd;
}

struct timespec how_much_time_from_now(TimerQueue::TimePoint when) {
    using namespace std::chrono;
    auto now = steady_clock::now();
    nanoseconds ns = when > now ? duration_cast<nanoseconds>(when - now) : nanoseconds(0);
    struct timespec ts{};
    ts.tv_sec = static_cast<time_t>(ns.count() / 1000000000);
    ts.tv_nsec = static_cast<long>(ns.count() % 1000000000);
    if (ts.tv_sec == 0 && ts.tv_nsec == 0) {
        ts.tv_nsec = 1000;  // 至少 1 微秒相对时间，保证 timerfd 必然触发
    }
    return ts;
}

}  // namespace

TimerQueue::TimerQueue(EventLoop* loop)
    : loop_(loop), timer_fd_(create_timerfd()), timerfd_channel_(loop, timer_fd_) {
    active_timers_.max_load_factor(0.75F);
    active_timers_.reserve(64);
    heap_.reserve(64);
    expired_.reserve(16);

    timerfd_channel_.set_read_callback([this] { handle_read(); });
    timerfd_channel_.enable_read();
}

TimerQueue::~TimerQueue() {
    timerfd_channel_.disable_all();
    timerfd_channel_.remove();
    ::close(timer_fd_);
}

TimerId TimerQueue::add_timer(Callback cb, TimePoint when, std::chrono::nanoseconds interval) {
    const uint64_t seq = s_next_sequence.fetch_add(1, std::memory_order_relaxed);
    TimerId id(seq);
    if (loop_->is_in_loop_thread()) {
        add_timer_in_loop(seq, std::move(cb), when, interval);
    } else {
        loop_->queue_in_loop([this, seq, cb = std::move(cb), when, interval]() mutable {
            add_timer_in_loop(seq, std::move(cb), when, interval);
        });
    }
    return id;
}

void TimerQueue::cancel(TimerId id) {
    if (!id.is_valid()) {
        return;
    }

    if (loop_->is_in_loop_thread()) {
        cancel_in_loop(id.get_sequence());
    } else {
        loop_->queue_in_loop([this, seq = id.get_sequence()] { cancel_in_loop(seq); });
    }
}

void TimerQueue::add_timer_in_loop(uint64_t seq, Callback&& cb, TimePoint when,
                                   std::chrono::nanoseconds interval) {
    auto [it, inserted] = active_timers_.try_emplace(seq, seq, std::move(cb), when, interval);
    assert(inserted);
    (void)inserted;

    push_to_heap(&it->second);

    if (!timerfd_armed_ || when < armed_expiration_) {
        arm_timerfd(when);
    }
}

void TimerQueue::cancel_in_loop(uint64_t seq) {
    auto it = active_timers_.find(seq);
    if (it == active_timers_.end()) {
        return;
    }

    TimerEntry& entry = it->second;
    if (entry.heap_index >= 0) {
        remove_from_heap(static_cast<size_t>(entry.heap_index));
        active_timers_.erase(it);
    } else {
        // 正在本轮 handle_read() 的回调队列中：仅打标，禁止后续执行及周期重插
        entry.canceled = true;
    }
}

void TimerQueue::handle_read() {
    uint64_t how_many = 0;
    ssize_t n = ::read(timer_fd_, &how_many, sizeof(how_many));
    if (n != sizeof(how_many) && errno != EAGAIN) {
        LOG_ERROR << "TimerQueue::handle_read read " << n << " bytes instead of 8";
    }

    // 单发 timerfd 到期触发后内核已停表
    timerfd_armed_ = false;

    auto now = std::chrono::steady_clock::now();
    expired_.clear();
    while (!heap_.empty() && heap_[0].expiration <= now) {
        TimerEntry* entry = heap_[0].entry;
        remove_from_heap(0);
        expired_.push_back(entry);
    }

    // 执行到期回调（回调中可能重入 add_timer 或 cancel 同批次/其它任务）
    for (TimerEntry* entry : expired_) {
        if (!entry->canceled) {
            entry->callback();
        }
    }

    // 复用周期任务原节点零分配重插；单次或已取消任务从索引表回收
    for (TimerEntry* entry : expired_) {
        if (entry->is_repeat() && !entry->canceled) {
            entry->restart(now);
            push_to_heap(entry);
        } else {
            active_timers_.erase(entry->sequence);
        }
    }
    expired_.clear();

    assert(active_timers_.size() == heap_.size());

    if (!heap_.empty() && (!timerfd_armed_ || heap_[0].expiration < armed_expiration_)) {
        arm_timerfd(heap_[0].expiration);
    }
}

void TimerQueue::push_to_heap(TimerEntry* entry) {
    size_t idx = heap_.size();
    heap_.push_back(HeapItem{entry->expiration, entry});
    sift_up(idx);
}

void TimerQueue::remove_from_heap(size_t idx) {
    assert(idx < heap_.size());
    heap_[idx].entry->heap_index = -1;

    const size_t last = heap_.size() - 1;
    if (idx == last) {
        heap_.pop_back();
        return;
    }

    HeapItem moved = heap_[last];
    heap_.pop_back();
    heap_[idx] = moved;
    moved.entry->heap_index = static_cast<int64_t>(idx);

    if (idx > 0 && moved.expiration < heap_[(idx - 1) >> 2U].expiration) {
        sift_up(idx);
    } else {
        sift_down(idx);
    }
}

void TimerQueue::sift_up(size_t idx) {
    HeapItem item = heap_[idx];
    while (idx > 0) {
        size_t parent = (idx - 1) >> 2U;
        if (heap_[parent].expiration <= item.expiration) {
            break;
        }
        heap_[idx] = heap_[parent];
        heap_[idx].entry->heap_index = static_cast<int64_t>(idx);
        idx = parent;
    }
    heap_[idx] = item;
    item.entry->heap_index = static_cast<int64_t>(idx);
}

void TimerQueue::sift_down(size_t idx) {
    const size_t n = heap_.size();
    HeapItem item = heap_[idx];
    while (true) {
        size_t first = (idx << 2U) + 1;
        if (first >= n) {  // [0-n)
            break;
        }
        size_t smallest = first;
        const size_t last = std::min(first + k_heap_arity, n);
        for (size_t c = first + 1; c < last; ++c) {
            if (heap_[c].expiration < heap_[smallest].expiration) {
                smallest = c;
            }
        }
        if (item.expiration <= heap_[smallest].expiration) {
            break;
        }
        heap_[idx] = heap_[smallest];
        heap_[idx].entry->heap_index = static_cast<int64_t>(idx);
        idx = smallest;
    }
    heap_[idx] = item;
    item.entry->heap_index = static_cast<int64_t>(idx);
}

void TimerQueue::arm_timerfd(TimePoint expiration) {
    struct itimerspec new_value{};
    new_value.it_value = how_much_time_from_now(expiration);
    int ret = ::timerfd_settime(timer_fd_, 0, &new_value, nullptr);
    if (ret < 0) {
        LOG_ERROR << "timerfd_settime failed: errno=" << errno;
        return;
    }
    timerfd_armed_ = true;
    armed_expiration_ = expiration;
}

}  // namespace lean_web_server::net
