/**
 * @file TimerWheel.cpp
 * @brief 基于散列时间轮的长连接滚动空闲检测剔除器实现
 * @author woruo03
 * @date 2026-12-04
 * @version 2.0
 */

#include "net/TimerWheel.h"

#include <limits>

#include "net/EventLoop.h"
#include "net/TcpConnection.h"

namespace lean_web_server::net {

namespace {

size_t normalize_slot_count(size_t slot_count) noexcept {
    if (slot_count == 0) {
        return TimerWheel::k_default_slot_count;
    }
    if (slot_count < 2) {
        return 2;
    }
    if ((slot_count & (slot_count - 1)) == 0) {
        return slot_count;
    }
    size_t pow2 = 2;
    while (pow2 < slot_count && pow2 <= (std::numeric_limits<size_t>::max() >> 1U)) {
        pow2 <<= 1U;
    }
    return pow2;
}

}  // namespace

TimerWheel::TimerWheel(EventLoop* loop, size_t slot_count)
    : loop_(loop), num_slots_(normalize_slot_count(slot_count)), slots_(num_slots_) {}

TimerWheel::~TimerWheel() {
    if (wheel_timer_id_.is_valid() && loop_ != nullptr) {
        loop_->cancel(wheel_timer_id_);
    }
}

void TimerWheel::start() {
    wheel_timer_id_ = loop_->run_every(std::chrono::seconds{1}, [this] { tick(); });
}

void TimerWheel::refresh(TcpConnection* conn) {
    if (conn == nullptr) {
        return;
    }
    const int timeout = conn->get_timeout_config().idle_timeout_sec;
    if (timeout <= 0) {
        return;
    }
    auto offset = static_cast<size_t>(timeout);
    if (offset >= num_slots_) {
        offset = num_slots_ - 1;
    }
    const int target_slot = static_cast<int>((cursor_ + offset) & (num_slots_ - 1));

    // 1. 同秒内短路去重：未跨秒前不触碰 shared_ptr/weak_ptr 原子引用计数
    if (conn->get_last_slot() == target_slot) {
        return;
    }

    // 2. 跨秒续命：仅在真正入槽时构造弱引用
    auto weak_conn = conn->weak_from_this();
    if (weak_conn.expired()) {
        return;
    }
    conn->set_last_slot(target_slot);
    slots_[static_cast<size_t>(target_slot)].emplace_back(std::move(weak_conn));
}

void TimerWheel::tick() {
    cursor_ = (cursor_ + 1) & (num_slots_ - 1);
    auto& slot = slots_[cursor_];

    for (const auto& weak_conn : slot) {
        auto conn = weak_conn.lock();
        if (!conn) {
            continue;
        }
        // 代际验真防误杀：仅当连接的最近槽位与当前游标一致时才说明超时
        if (conn->get_last_slot() == static_cast<int>(cursor_)) {
            conn->timeout_close(TimeoutKind::kIdle);
        }
    }
    slot.clear();
}

}  // namespace lean_web_server::net
