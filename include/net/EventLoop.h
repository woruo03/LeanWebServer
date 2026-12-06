/**
 * @file EventLoop.h
 * @brief Reactor 核心事件循环类，管理 I/O 多路复用、无锁任务队列、高精度定时与自治连接生命周期
 * @author woruo03
 * @date 2026-10-29
 * @version 1.0
 */

#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "base/NonCopyable.h"
#include "net/Channel.h"
#include "net/EpollPoller.h"

namespace lean_web_server::net {

class TimerQueue;
class TimerId;
struct TimeoutConfig;
class TimerWheel;
class TcpConnection;

/**
 * @class EventLoop
 * @brief 单线程 Reactor 核心事件循环（One Loop Per Thread）
 */
class EventLoop : base::NonCopyable {
public:
    using Functor = std::function<void()>;
    using TimePoint = std::chrono::steady_clock::time_point;
    using TimerCallback = std::function<void()>;

    explicit EventLoop(size_t timer_wheel_slots = 1024);
    ~EventLoop();

    [[nodiscard]] TimerId run_at(TimePoint when, TimerCallback cb);
    [[nodiscard]] TimerId run_after(std::chrono::nanoseconds delay, TimerCallback cb);
    [[nodiscard]] TimerId run_every(std::chrono::nanoseconds interval, TimerCallback cb);
    void cancel(TimerId id);

    TimerWheel* get_timer_wheel() { return timer_wheel_.get(); }

    void loop();

    void run_in_loop(Functor cb);

    void queue_in_loop(Functor cb);

    void update_channel(Channel* channel) { poller_->update_channel(channel); }

    void remove_channel(Channel* channel) { poller_->remove_channel(channel); }

    [[nodiscard]] bool is_in_loop_thread() const {
        return thread_id_ == std::this_thread::get_id();
    }

    void new_connection(int sockfd, uint64_t conn_id, const TimeoutConfig& config);

    void erase_connection(int fd);

    void initiate_graceful_shutdown(Functor on_complete = {}, int drain_timeout_sec = 5);

    void quit();

private:
    const std::thread::id thread_id_;          // 线程 ID
    std::atomic<bool> looping_{false};         // 循环运行状态标志
    std::unique_ptr<EpollPoller> poller_;      // I/O 轮询器
    std::vector<Channel*> active_channel_;     // 本轮活跃通道列表
    int wakeup_fd_;                            // eventfd 唤醒描述符
    std::unique_ptr<Channel> wakeup_channel_;  // 唤醒通道

    std::mutex mutex_;                       // 保护 pending_functors_
    std::vector<Functor> pending_functors_;  // 待跨线程执行的函数队列

    std::atomic<bool> quit_{false};         // 退出标志
    bool calling_pending_functors_{false};  // 是否正在执行待处理任务（用于剪枝 wakeup()）
    bool draining_{false};                  // 是否处于停机排水中
    Functor on_drain_complete_;             // 排水完成回调

    std::unique_ptr<TimerQueue> timer_queue_;
    std::unique_ptr<TimerWheel> timer_wheel_;

    // 声明序防线：必须声明在 poller_ / timer_queue_ 之后，保证反向析构先释放连接与 Channel
    std::unordered_map<int, std::shared_ptr<TcpConnection>> local_connections_;

    void wakeup() const;
    void handle_wakeup() const;
    void do_pending_functors();
};

}  // namespace lean_web_server::net
