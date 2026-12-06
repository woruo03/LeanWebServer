/**
 * @file TimerWheel.h
 * @brief 基于动态可配置散列时间轮的长连接滚动空闲检测与剔除器
 * @author woruo03
 * @date 2026-12-04
 * @version 2.0
 */

#pragma once

#include <memory>
#include <vector>

#include "base/NonCopyable.h"
#include "net/TimerQueue.h"

namespace lean_web_server::net {

class EventLoop;
class TcpConnection;

/**
 * @class TimerWheel
 * @brief 基于散列时间轮的长连接滚动空闲检测剔除器
 */
class TimerWheel : base::NonCopyable {
public:
    static constexpr size_t k_default_slot_count = 1024;  ///< 默认环形槽位总数（1024 槽）

    explicit TimerWheel(EventLoop* loop, size_t slot_count = k_default_slot_count);
    ~TimerWheel();

    [[nodiscard]] size_t get_slot_count() const noexcept { return num_slots_; }

    /// 启动时间轮（向所属 loop 注册 1 秒步进任务）
    void start();

    /// 活跃续命（热路径：同秒短路命中时零原子计数、零内存写入）
    void refresh(TcpConnection* conn);

    /// 兼容重载：透传至裸指针热路径
    void refresh(const std::shared_ptr<TcpConnection>& conn) { refresh(conn.get()); }

private:
    /// 每秒步进驱动与槽位代际验真
    void tick();

    EventLoop* loop_;
    size_t num_slots_{k_default_slot_count};
    size_t cursor_{0};
    TimerId wheel_timer_id_;

    // 每个槽位保存 weak_ptr，实现惰性淘汰与零锁开销
    std::vector<std::vector<std::weak_ptr<TcpConnection>>> slots_;
};

}  // namespace lean_web_server::net
