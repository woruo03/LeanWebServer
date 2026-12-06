/**
 * @file HttpServer.h
 * @brief HTTP 服务器主体类，实现主从 Reactor 调度、Share-Nothing 纯整数连接分发与 signalfd 优雅停机
 * @author woruo03
 * @date 2026-11-06
 * @version 1.0
 */

#pragma once

#include <cstdint>
#include <memory>

#include "base/NonCopyable.h"
#include "http/ServerConfig.h"
#include "net/Accepter.h"
#include "net/EventLoopThreadPool.h"
#include "net/TcpConnection.h"

namespace lean_web_server::http {

/**
 * @class HttpServer
 * @brief HTTP 服务器顶层协调器
 */
class HttpServer : base::NonCopyable {
public:
    /// 基于统一配置 ServerConfig 构造 HttpServer
    explicit HttpServer(net::EventLoop* event_loop, const ServerConfig& config = {});
    ~HttpServer();

    /// 启动服务器（开启监听端口与工作线程池）
    void start();

    /// 异步发起优雅停机（非阻塞：关闭监听并向所有 Sub-Reactor 广播排空，可在 main_loop 回调内调用）
    void stop();

    /// 同步回收全部 Sub-Reactor 工作线程（幂等；应在 main_loop_->loop() 返回后调用，析构自动兜底）
    void join();

    /// 检查底层监听套接字是否有效创建并绑定成功
    [[nodiscard]] bool is_valid() const { return accepter_->is_valid(); }

    /// 获取服务器当前生效的统一配置对象
    [[nodiscard]] const ServerConfig& get_config() const noexcept { return config_; }

private:
    net::EventLoop* main_loop_;
    uint64_t conn_id_{0};
    std::unique_ptr<net::Accepter> accepter_;
    std::unique_ptr<net::EventLoopThreadPool> event_loop_thread_pool_;
    ServerConfig config_;
    std::atomic<bool> stopping_{false};

    int signal_fd_{-1};
    std::unique_ptr<net::Channel> signal_channel_;

    /// 新连接就绪回调（整型派发至 IO 线程池）
    void on_new_connection(int sockfd);

    /// signalfd 可读事件回调（处理优雅停机与二次强杀）
    void handle_signal();
};

}  // namespace lean_web_server::http
