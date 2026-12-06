/**
 * @file TcpConnection.h
 * @brief TCP 连接抽象类，管理连接四态状态机、双轨超时治理、非阻塞写缓冲与 HTTP Keep-Alive 响应
 * @author woruo03
 * @date 2026-11-04
 * @version 1.0
 */

#pragma once

#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "http/HttpContext.h"
#include "net/Buffer.h"
#include "net/Channel.h"
#include "net/TimerQueue.h"

namespace lean_web_server::net {

class EventLoop;

/// 双轨连接超时配置
struct TimeoutConfig {
    int idle_timeout_sec = 30;     ///< L1 滚动空闲超时时间（秒，默认 30s，由散列时间轮治理）
    int max_lifetime_sec = 120;    ///< L2 绝对生存期上限（秒，默认 120s，由 TimerQueue 强杀）
    int timer_wheel_slots = 1024;  ///< 散列时间轮槽位数（默认 1024 槽，需为 2 的幂次）
};

/// 超时触发原因类型
enum class TimeoutKind : uint8_t { kIdle, kLifetime };

/**
 * @class TcpConnection
 * @brief TCP 客户端连接对象
 */
class TcpConnection : public std::enable_shared_from_this<TcpConnection> {
public:
    using CloseCallBack = std::function<void(const std::shared_ptr<TcpConnection>&)>;

    /// TCP 连接四态生命周期状态机
    enum class State : uint8_t {
        kConnecting,     ///< 1. 对象已构建，尚未挂载并调用 connect_established()
        kConnected,      ///< 2. 连接就绪，Channel 已注册 EPOLLIN 并挂载超时保活
        kDisconnecting,  ///< 3. 正在优雅排空输出缓冲（拒收新 send，等待已积压数据发送完毕）
        kDisconnected,   ///< 4. 彻底断开（不可逆终止状态，阻断一切重入，等待最终析构）
    };

    TcpConnection(EventLoop* event_loop, int fd, uint64_t conn_id, TimeoutConfig tc = {});
    ~TcpConnection();

    [[nodiscard]] State get_state() const noexcept {
        return state_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool is_connected() const noexcept { return get_state() == State::kConnected; }
    [[nodiscard]] const TimeoutConfig& get_timeout_config() const noexcept {
        return timeout_config_;
    }

    void connect_established();

    void connect_destroyed();

    void set_close_callback(CloseCallBack cb) { close_callback_ = std::move(cb); }

    void on_http_request();

    [[nodiscard]] int get_fd() const { return fd_; }
    [[nodiscard]] uint64_t get_conn_id() const { return conn_id_; }

    void send(const std::string& msg);

    void shutdown();

    void force_close(int drain_timeout_sec = 5);

    void timeout_close(TimeoutKind kind);

    [[nodiscard]] int get_last_slot() const noexcept { return last_slot_; }
    void set_last_slot(int slot) noexcept { last_slot_ = slot; }

private:
    void set_state(State s) noexcept { state_.store(s, std::memory_order_release); }
    void send_in_loop(std::string_view msg);
    void shutdown_in_loop();
    void force_close_in_loop(int drain_timeout_sec);
    void arm_timeouts();
    void disarm_timeouts();
    void refresh_idle_timeout();

    void handle_read();
    bool read_from_socket();
    void drain_discard_socket();
    void process_http_pipeline();
    void handle_write();
    void handle_close();
    void handle_error();

    EventLoop* event_loop_;
    int fd_;
    uint64_t conn_id_;
    std::unique_ptr<Channel> channel_;
    TimeoutConfig timeout_config_;
    std::atomic<State> state_{State::kConnecting};

    Buffer input_buffer_;
    Buffer output_buffer_;
    http::HttpContext http_context_;

    CloseCallBack close_callback_;
    TimerId lifetime_timer_id_;
    TimerId drain_timer_id_;
    size_t disconnecting_discarded_{0};
    int last_slot_{-1};
};

}  // namespace lean_web_server::net
