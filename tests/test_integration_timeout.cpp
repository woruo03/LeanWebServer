/**
 * @file test_integration_timeout.cpp
 * @brief 超时集成、Keep-Alive、Sub-Reactor 自治与状态机测试 (K1-K8, S2-S3)
 * @author woruo03
 * @date 2026-11-18
 * @version 1.0
 */

#include <arpa/inet.h>
#include <dirent.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fstream>
#include <future>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "base/Logger.h"
#include "http/HttpContext.h"
#include "http/HttpServer.h"
#include "net/Accepter.h"
#include "net/Buffer.h"
#include "net/EventLoop.h"
#include "net/TcpConnection.h"

using namespace lean_web_server::net;
using namespace lean_web_server::http;
using namespace std::chrono_literals;

namespace {

struct SignalIgnorer {
    SignalIgnorer() { std::signal(SIGPIPE, SIG_IGN); }
} s_signal_ignorer;

int connect_to_server(uint16_t port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

/// 严格遵守 One-Loop-Per-Thread 的测试服务托管器：在独立后台线程内构造与销毁 EventLoop/HttpServer
class ScopedTestServer {
public:
    ScopedTestServer(uint16_t port, int io_threads, TimeoutConfig tc = {}) {
        std::promise<std::pair<EventLoop*, HttpServer*>> ready;
        auto fut = ready.get_future();
        thread_ = std::thread([port, io_threads, tc, &ready] {
            ServerConfig cfg;
            cfg.port = port;
            cfg.io_threads = io_threads;
            cfg.timeout = tc;
            EventLoop main_loop(static_cast<size_t>(cfg.timeout.timer_wheel_slots));
            HttpServer server(&main_loop, cfg);
            server.start();
            ready.set_value({&main_loop, &server});
            main_loop.loop();
            server.stop();
            server.join();
        });
        auto [loop, srv] = fut.get();
        loop_ = loop;
        server_ = srv;
    }

    ~ScopedTestServer() { stop_and_join(); }

    void request_stop(bool also_quit_main = false) {
        if (stop_requested_.exchange(true)) {
            return;
        }
        loop_->queue_in_loop([srv = server_, loop = loop_, also_quit_main] {
            srv->stop();
            if (also_quit_main) {
                loop->quit();
            }
        });
    }

    void join() {
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    void stop_and_join(bool also_quit_main = false) {
        request_stop(also_quit_main);
        join();
    }

private:
    EventLoop* loop_{nullptr};
    HttpServer* server_{nullptr};
    std::thread thread_;
    std::atomic<bool> stop_requested_{false};
};

}  // namespace

// ── K1: 空闲超时检测与关闭 ──
TEST(IntegrationTimeoutTest, K1_IdleTimeoutClose) {
    TimeoutConfig tc;
    tc.idle_timeout_sec = 1;  // 1 秒超时以加速单测
    tc.max_lifetime_sec = 10;

    ScopedTestServer server(19001, 1, tc);

    int client_fd = connect_to_server(19001);
    ASSERT_GT(client_fd, 0);

    auto start = std::chrono::steady_clock::now();
    std::array<char, 128> buf{};
    ssize_t n = ::read(client_fd, buf.data(), buf.size());
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start)
                       .count();

    EXPECT_EQ(n, 0);
    EXPECT_GE(elapsed, 900);
    EXPECT_LE(elapsed, 2500);

    ::close(client_fd);
    server.stop_and_join(true);
}

// ── K2: 活动刷新存活与生命周期上限 (L2) ──
TEST(IntegrationTimeoutTest, K2_ActivityRefreshAndLifetimeCap) {
    TimeoutConfig tc;
    tc.idle_timeout_sec = 2;
    tc.max_lifetime_sec = 3;  // 3s 绝对生命周期上限

    ScopedTestServer server(19002, 1, tc);

    int client_fd = connect_to_server(19002);
    ASSERT_GT(client_fd, 0);

    auto start = std::chrono::steady_clock::now();
    std::thread client_worker([client_fd] {
        for (int i = 0; i < 5; ++i) {
            std::this_thread::sleep_for(500ms);
            std::string req = "GET / HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n";
            ssize_t wn = ::write(client_fd, req.data(), req.size());
            if (wn <= 0)
                break;
            std::array<char, 256> buf{};
            ssize_t rn = ::read(client_fd, buf.data(), buf.size());
            if (rn <= 0)
                break;
        }
    });

    std::array<char, 128> buf{};
    ssize_t n = 0;
    while ((n = ::read(client_fd, buf.data(), buf.size())) > 0) {
    }

    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start)
                       .count();

    client_worker.join();
    EXPECT_EQ(n, 0);
    EXPECT_GE(elapsed, 2500);
    EXPECT_LE(elapsed, 4500);

    ::close(client_fd);
    server.stop_and_join(true);
}

// ── K3: fd 复用防误杀 ──
TEST(IntegrationTimeoutTest, K3_FdReuseNoFalseKill) {
    TimeoutConfig tc;
    tc.idle_timeout_sec = 5;  // 5s 超时，测试 B 不被 1s 内误杀
    tc.max_lifetime_sec = 20;

    ScopedTestServer server(19003, 1, tc);

    // 1. 客户端 A 建连后立刻主动关闭，制造被释放的 fd
    int client_a = connect_to_server(19003);
    ASSERT_GT(client_a, 0);
    ::close(client_a);

    std::this_thread::sleep_for(50ms);

    // 2. 客户端 B 建连，内核大概率复用相同的 fd
    int client_b = connect_to_server(19003);
    ASSERT_GT(client_b, 0);

    // 3. 持续 1.5s 周期发送数据刷新 B，断言 B 存活且通信正常
    for (int i = 0; i < 3; ++i) {
        std::this_thread::sleep_for(400ms);
        std::string req = "GET / HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n";
        ssize_t wn = ::write(client_b, req.data(), req.size());
        EXPECT_GT(wn, 0);
        std::array<char, 256> buf{};
        ssize_t rn = ::read(client_b, buf.data(), buf.size());
        EXPECT_GT(rn, 0);
    }

    ::close(client_b);
    server.stop_and_join(true);
}

// ── K4: 关闭连接后无残留定时器 ──
TEST(IntegrationTimeoutTest, K4_NoResidualTimersAfterClose) {
    EventLoop loop;
    auto conn = std::make_shared<TcpConnection>(&loop, -1, 101);
    conn->connect_established();

    // 刚建立时已装载 L1 与 L2
    conn->force_close();
    conn->connect_destroyed();

    EXPECT_EQ(conn->get_state(), TcpConnection::State::kDisconnected);
    EXPECT_EQ(conn->get_last_slot(), -1);
}

// ── K5: Keep-Alive 响应头断言 ──
TEST(IntegrationTimeoutTest, K5_KeepAliveHeaderMatch) {
    TimeoutConfig tc;
    tc.idle_timeout_sec = 25;
    tc.max_lifetime_sec = 120;

    ScopedTestServer server(19005, 1, tc);

    int client_fd = connect_to_server(19005);
    ASSERT_GT(client_fd, 0);

    // 1. HTTP/1.1 请求断言包含 Keep-Alive: timeout=25
    std::string req = "GET / HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n";
    ssize_t wn = ::write(client_fd, req.data(), req.size());
    ASSERT_GT(wn, 0);

    std::array<char, 1024> buf{};
    ssize_t n = ::read(client_fd, buf.data(), buf.size() - 1);
    ASSERT_GT(n, 0);
    std::string resp(buf.data(), static_cast<size_t>(n));

    EXPECT_NE(resp.find("HTTP/1.1 200 OK"), std::string::npos);
    EXPECT_NE(resp.find("Connection: keep-alive"), std::string::npos);
    EXPECT_NE(resp.find("Keep-Alive: timeout=25"), std::string::npos);

    // 2. HTTP/1.0 显式 close 请求断言响应 Connection: close
    std::string req10 = "GET / HTTP/1.0\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    wn = ::write(client_fd, req10.data(), req10.size());
    ASSERT_GT(wn, 0);

    buf.fill(0);
    n = ::read(client_fd, buf.data(), buf.size() - 1);
    ASSERT_GT(n, 0);
    std::string resp10(buf.data(), static_cast<size_t>(n));

    EXPECT_NE(resp10.find("Connection: close"), std::string::npos);

    ::close(client_fd);
    server.stop_and_join(true);
}

// ── K6: 慢客户端细粒度写缓冲不误杀 ──
TEST(IntegrationTimeoutTest, K6_SlowClientNonFatalWrite) {
    ScopedTestServer server(19006, 1);

    int client_fd = connect_to_server(19006);
    ASSERT_GT(client_fd, 0);

    std::string req = "GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    ssize_t wn = ::write(client_fd, req.data(), req.size());
    ASSERT_GT(wn, 0);

    std::this_thread::sleep_for(50ms);
    std::string full_resp;
    std::array<char, 32> buf{};
    ssize_t n = 0;
    while ((n = ::read(client_fd, buf.data(), buf.size())) > 0) {
        full_resp.append(buf.data(), static_cast<size_t>(n));
        std::this_thread::sleep_for(10ms);
    }

    EXPECT_NE(full_resp.find("HTTP/1.1 200 OK"), std::string::npos);
    EXPECT_NE(full_resp.find("<h1>Hello, World!</h1>"), std::string::npos);

    ::close(client_fd);
    server.stop_and_join(true);
}

// ── K7: Sub-Reactor 自治连接表断言 ──
TEST(IntegrationTimeoutTest, K7_SubReactorConnectionAutonomy) {
    ScopedTestServer server(19007, 1);

    int client_fd = connect_to_server(19007);
    ASSERT_GT(client_fd, 0);

    std::this_thread::sleep_for(50ms);

    // 断言连接已建立且能正常通讯
    std::string req = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
    ssize_t wn = ::write(client_fd, req.data(), req.size());
    EXPECT_GT(wn, 0);

    std::array<char, 256> buf{};
    ssize_t rn = ::read(client_fd, buf.data(), buf.size());
    EXPECT_GT(rn, 0);

    ::close(client_fd);
    server.stop_and_join(true);
}

// ── K8: TcpConnection 四态状态机防重入 ──
TEST(IntegrationTimeoutTest, K8_StateMachineGuard) {
    EventLoop loop;
    auto conn = std::make_shared<TcpConnection>(&loop, -1, 100);

    EXPECT_EQ(conn->get_state(), TcpConnection::State::kConnecting);
    EXPECT_FALSE(conn->is_connected());

    conn->connect_established();
    EXPECT_EQ(conn->get_state(), TcpConnection::State::kConnected);
    EXPECT_TRUE(conn->is_connected());

    conn->shutdown();
    (void)loop.run_after(10ms, [&loop] { loop.quit(); });
    loop.loop();

    conn->connect_destroyed();
    EXPECT_EQ(conn->get_state(), TcpConnection::State::kDisconnected);
    EXPECT_FALSE(conn->is_connected());
}

// ── S3: 空载优雅停机耗时 <= 2s ──
TEST(IntegrationTimeoutTest, S3_EmptyShutdownWithinLimit) {
    ScopedTestServer server(19008, 2);

    auto start = std::chrono::steady_clock::now();
    server.stop_and_join();
    auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - start)
                          .count();

    EXPECT_LE(elapsed_ms, 2000);
}

// ── S1: 端到端五项优雅停机定义 ──
TEST(IntegrationTimeoutTest, S1_GracefulShutdownEndToEnd) {
    ScopedTestServer server(19009, 2);

    int client1 = connect_to_server(19009);
    ASSERT_GT(client1, 0);
    int client2 = connect_to_server(19009);
    ASSERT_GT(client2, 0);

    // client1 发送正常请求
    std::string req = "GET / HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n";
    ssize_t wn = ::write(client1, req.data(), req.size());
    ASSERT_GT(wn, 0);

    std::array<char, 1024> buf{};
    ssize_t rn = ::read(client1, buf.data(), buf.size() - 1);
    ASSERT_GT(rn, 0);
    EXPECT_NE(std::string(buf.data()).find("200 OK"), std::string::npos);

    // 触发停机
    server.request_stop();

    // client2 应当收到 EOF (0)，因为服务端开始排空主动关闭
    std::array<char, 128> buf2{};
    ssize_t n2 = ::read(client2, buf2.data(), buf2.size());
    EXPECT_EQ(n2, 0);

    ::close(client1);
    ::close(client2);

    server.join();
}

// ── S2: 信号转接单元（signalfd 在 100ms 内唤醒并处理） ──
TEST(IntegrationTimeoutTest, S2_SignalFdDelivery) {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    sigprocmask(SIG_BLOCK, &mask, nullptr);

    int sfd = ::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
    ASSERT_GT(sfd, 0);

    EventLoop loop;
    Channel sig_channel(&loop, sfd);

    std::atomic<bool> handled{false};
    sig_channel.set_read_callback([&] {
        struct signalfd_siginfo sinfo{};
        ssize_t n = ::read(sfd, &sinfo, sizeof(sinfo));
        if (n == sizeof(sinfo) && sinfo.ssi_signo == SIGUSR1) {
            handled = true;
        }
        loop.quit();
    });
    sig_channel.enable_read();

    auto start = std::chrono::steady_clock::now();
    pthread_t target_thread = ::pthread_self();
    std::thread sender([target_thread] {
        std::this_thread::sleep_for(10ms);
        ::pthread_kill(target_thread, SIGUSR1);
    });

    (void)loop.run_after(1s, [&loop] { loop.quit(); });
    loop.loop();
    sender.join();

    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start)
                       .count();

    EXPECT_TRUE(handled);
    EXPECT_LE(elapsed, 200);

    sig_channel.disable_all();
    sig_channel.remove();
    ::close(sfd);
    sigprocmask(SIG_UNBLOCK, &mask, nullptr);
}

// ── S4: 排水宽限：慢客户端收齐已发响应 ──
TEST(IntegrationTimeoutTest, S4_DrainGracePeriodForSlowClient) {
    ScopedTestServer server(19010, 1);

    int client = connect_to_server(19010);
    ASSERT_GT(client, 0);

    std::string req = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
    ssize_t wn = ::write(client, req.data(), req.size());
    ASSERT_GT(wn, 0);
    std::this_thread::sleep_for(10ms);

    // 立即发起停止
    server.request_stop();

    // 客户端依然能收齐刚才已响应的完整数据
    std::array<char, 2048> buf{};
    size_t total = 0;
    while (true) {
        ssize_t n = ::read(client, buf.data() + total, buf.size() - total - 1);
        if (n <= 0) {
            break;
        }
        total += static_cast<size_t>(n);
    }
    ::close(client);

    std::string resp(buf.data(), total);
    EXPECT_NE(resp.find("200 OK"), std::string::npos);
    EXPECT_NE(resp.find("Hello, World!"), std::string::npos);

    server.join();
}

// ── K5 (HTTP/1.0): 缺省 Close 响应头与短连接关闭 ──
TEST(IntegrationTimeoutTest, K5_Http10CloseHeaderAndDisconnect) {
    ScopedTestServer server(19011, 1);

    int client = connect_to_server(19011);
    ASSERT_GT(client, 0);

    std::string req = "GET / HTTP/1.0\r\nHost: localhost\r\n\r\n";
    ssize_t wn = ::write(client, req.data(), req.size());
    ASSERT_GT(wn, 0);

    std::array<char, 2048> buf{};
    ssize_t n = ::read(client, buf.data(), buf.size() - 1);
    ASSERT_GT(n, 0);
    std::string resp(buf.data(), static_cast<size_t>(n));

    EXPECT_NE(resp.find("Connection: close"), std::string::npos);
    EXPECT_EQ(resp.find("Connection: keep-alive"), std::string::npos);

    // HTTP/1.0 缺省无 keep-alive，服务端发完即主动关闭，客户端随后读到 0 (EOF)
    std::array<char, 64> dump{};
    ssize_t eof_n = ::read(client, dump.data(), dump.size());
    EXPECT_EQ(eof_n, 0);

    ::close(client);
    server.stop_and_join(true);
}

// ── K8: 四态多次调用防重入与防析构异常 ──
TEST(IntegrationTimeoutTest, K8_DoubleCloseSafe) {
    EventLoop loop;
    auto conn = std::make_shared<TcpConnection>(&loop, -1, 202);

    conn->connect_established();
    EXPECT_EQ(conn->get_state(), TcpConnection::State::kConnected);

    // 多次 force_close 幂等不崩溃
    conn->force_close();
    conn->force_close();

    // 多次 connect_destroyed 幂等不崩溃
    conn->connect_destroyed();
    conn->connect_destroyed();

    EXPECT_EQ(conn->get_state(), TcpConnection::State::kDisconnected);
}

// ── S6: 停机时序回归（全部 Sub-Reactor 先于完结日志与 Logger::shutdown 回收落盘） ──
TEST(IntegrationTimeoutTest, S6_ShutdownOrderAndLogCompleteness) {
    const std::string test_dir = "./logs_test_s6";
    ::mkdir(test_dir.c_str(), 0755);

    auto clear_logs = [&test_dir] {
        DIR* dp = ::opendir(test_dir.c_str());
        if (dp == nullptr) {
            return;
        }
        struct dirent* ep = nullptr;
        while ((ep = ::readdir(dp)) != nullptr) {
            const std::string_view name(ep->d_name);
            if (name.ends_with(".log")) {
                std::string path = test_dir;
                path += '/';
                path += name;
                ::unlink(path.c_str());
            }
        }
        ::closedir(dp);
    };
    clear_logs();

    lean_web_server::base::LogConfig log_cfg;
    log_cfg.log_dir = test_dir;
    log_cfg.base_name = "test_s6";
    log_cfg.default_level = lean_web_server::base::LogLevel::INFO;
    lean_web_server::base::Logger::get_instance().init(log_cfg);

    constexpr int k_io_threads = 4;
    {
        ScopedTestServer server(19012, k_io_threads);
        server.stop_and_join();
    }

    LOG_INFO << "Shutdown complete, flushing logs";
    lean_web_server::base::Logger::get_instance().shutdown();

    std::vector<std::string> lines;
    DIR* dp = ::opendir(test_dir.c_str());
    ASSERT_NE(dp, nullptr);
    struct dirent* ep = nullptr;
    while ((ep = ::readdir(dp)) != nullptr) {
        const std::string_view name(ep->d_name);
        if (name.ends_with(".log")) {
            std::string path = test_dir;
            path += '/';
            path += name;
            std::ifstream ifs(path);
            std::string line;
            while (std::getline(ifs, line)) {
                if (!line.empty()) {
                    lines.push_back(std::move(line));
                }
            }
        }
    }
    ::closedir(dp);

    int start_count = 0;
    std::vector<size_t> stop_line_indices;
    size_t all_stopped_idx = std::string::npos;
    size_t joined_idx = std::string::npos;
    size_t shutdown_complete_idx = std::string::npos;

    for (size_t i = 0; i < lines.size(); ++i) {
        const auto& line = lines[i];
        if (line.find("start looping") != std::string::npos) {
            ++start_count;
        }
        if (line.find("stop looping") != std::string::npos) {
            stop_line_indices.push_back(i);
        }
        if (line.find("All Sub-Reactors stopped, notifying main_loop to quit") !=
            std::string::npos) {
            all_stopped_idx = i;
        }
        if (line.find("All Sub-Reactor threads joined (count=4)") != std::string::npos) {
            joined_idx = i;
        }
        if (line.find("Shutdown complete, flushing logs") != std::string::npos) {
            shutdown_complete_idx = i;
        }
    }

    ASSERT_FALSE(lines.empty());
    EXPECT_EQ(start_count, k_io_threads + 1);
    ASSERT_EQ(stop_line_indices.size(), static_cast<size_t>(k_io_threads + 1));
    ASSERT_NE(all_stopped_idx, std::string::npos);
    ASSERT_NE(joined_idx, std::string::npos);
    ASSERT_NE(shutdown_complete_idx, std::string::npos);

    // 严格五阶段行序断言：
    // 前 N 条 Sub-Reactor stop looping < All Sub-Reactors stopped < Main stop looping < joined <
    // Shutdown complete（末行）
    for (size_t k = 0; k < static_cast<size_t>(k_io_threads); ++k) {
        EXPECT_LT(stop_line_indices[k], all_stopped_idx);
    }
    EXPECT_LT(all_stopped_idx, stop_line_indices[static_cast<size_t>(k_io_threads)]);
    EXPECT_LT(stop_line_indices[static_cast<size_t>(k_io_threads)], joined_idx);
    EXPECT_LT(joined_idx, shutdown_complete_idx);
    EXPECT_EQ(shutdown_complete_idx, lines.size() - 1);

    clear_logs();
    ::rmdir(test_dir.c_str());
}

// ── H1: HttpContext 安全校验、上限防护与零拷贝增量解析回归 ──
TEST(IntegrationTimeoutTest, H1_HttpContextHardening) {
    // 1. Content-Length: 0 后重复 Content-Length 必须拒绝 (400)
    {
        Buffer buf;
        const std::string req =
            "POST / HTTP/1.1\r\nContent-Length: 0\r\nContent-Length: 5\r\n\r\nhello";
        buf.append(req.data(), req.size());
        HttpContext ctx;
        EXPECT_FALSE(ctx.parse_request(buf));
        EXPECT_EQ(ctx.get_error_status(), 400);
    }

    // 2. Transfer-Encoding 返回 501
    {
        Buffer buf;
        const std::string req = "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n";
        buf.append(req.data(), req.size());
        HttpContext ctx;
        EXPECT_FALSE(ctx.parse_request(buf));
        EXPECT_EQ(ctx.get_error_status(), 501);
    }

    // 3. 非法版本号、Header key 含空格拒绝 (400)
    {
        Buffer buf;
        const std::string req = "GET / HTTP/garbage extra\r\n\r\n";
        buf.append(req.data(), req.size());
        HttpContext ctx;
        EXPECT_FALSE(ctx.parse_request(buf));
        EXPECT_EQ(ctx.get_error_status(), 400);
    }
    {
        Buffer buf;
        const std::string req = "POST / HTTP/1.1\r\nContent-Length : 5\r\n\r\nhello";
        buf.append(req.data(), req.size());
        HttpContext ctx;
        EXPECT_FALSE(ctx.parse_request(buf));
        EXPECT_EQ(ctx.get_error_status(), 400);
    }

    // 4. 超长请求行 (414)、过多头部 (431)、超大 Content-Length (413)
    {
        Buffer buf;
        const std::string req = "GET /" +
                                std::string(HttpContext::k_max_request_line_bytes + 16, 'a') +
                                " HTTP/1.1\r\n\r\n";
        buf.append(req.data(), req.size());
        HttpContext ctx;
        EXPECT_FALSE(ctx.parse_request(buf));
        EXPECT_EQ(ctx.get_error_status(), 414);
    }
    {
        Buffer buf;
        std::string req = "GET / HTTP/1.1\r\n";
        for (size_t i = 0; i <= HttpContext::k_max_header_count; ++i) {
            req += "X-H" + std::to_string(i) + ": v\r\n";
        }
        req += "\r\n";
        buf.append(req.data(), req.size());
        HttpContext ctx;
        EXPECT_FALSE(ctx.parse_request(buf));
        EXPECT_EQ(ctx.get_error_status(), 431);
    }
    {
        Buffer buf;
        const std::string req = "POST / HTTP/1.1\r\nContent-Length: " +
                                std::to_string(HttpContext::k_max_body_bytes + 1) + "\r\n\r\n";
        buf.append(req.data(), req.size());
        HttpContext ctx;
        EXPECT_FALSE(ctx.parse_request(buf));
        EXPECT_EQ(ctx.get_error_status(), 413);
    }

    // 5. 逗号分隔 Connection 头与跨包拆断 "\r" + "\n" + get_body() 读取
    {
        Buffer buf;
        HttpContext ctx;
        const std::string part1 = "POST /echo HTTP/1.0\r";
        const std::string part2 =
            "\nConnection: upgrade, keep-alive\r\nContent-Length: 5\r\n\r\nhello";
        buf.append(part1.data(), part1.size());
        EXPECT_TRUE(ctx.parse_request(buf));
        EXPECT_EQ(ctx.get_parse_state(), HttpContext::HttpRequestParseState::kExpectRequestLine);

        buf.append(part2.data(), part2.size());
        EXPECT_TRUE(ctx.parse_request(buf));
        EXPECT_EQ(ctx.get_parse_state(), HttpContext::HttpRequestParseState::kDone);
        EXPECT_EQ(ctx.get_method(buf.get_read_ptr()), "POST");
        EXPECT_EQ(ctx.get_path(buf.get_read_ptr()), "/echo");
        EXPECT_EQ(ctx.get_body(buf.get_read_ptr()), "hello");
        EXPECT_TRUE(ctx.is_keep_alive(buf.get_read_ptr()));
    }
    {
        Buffer buf;
        const std::string req = "GET / HTTP/1.1\r\nConnection: keep-alive, close\r\n\r\n";
        buf.append(req.data(), req.size());
        HttpContext ctx;
        EXPECT_TRUE(ctx.parse_request(buf));
        EXPECT_FALSE(ctx.is_keep_alive(buf.get_read_ptr()));
    }
}

// ── H2: 端到端 501/400 细粒度响应与 kDisconnecting 垃圾洪泛保护 ──
TEST(IntegrationTimeoutTest, H2_ErrorResponsesAndDisconnectingFlood) {
    ScopedTestServer server(19013, 1);

    // 1. Transfer-Encoding 返回 501 Not Implemented
    {
        int client = connect_to_server(19013);
        ASSERT_GT(client, 0);
        const std::string req = "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n";
        ASSERT_GT(::write(client, req.data(), req.size()), 0);
        std::array<char, 512> buf{};
        const ssize_t n = ::read(client, buf.data(), buf.size() - 1);
        ASSERT_GT(n, 0);
        const std::string resp(buf.data(), static_cast<size_t>(n));
        EXPECT_NE(resp.find("HTTP/1.1 501 Not Implemented"), std::string::npos);
        EXPECT_NE(resp.find("Connection: close"), std::string::npos);
        ::close(client);
    }

    // 2. kDisconnecting 后持续发垃圾（>64KB）应被主动断开而非无限积压
    {
        int client = connect_to_server(19013);
        ASSERT_GT(client, 0);
        const std::string req = "GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
        ASSERT_GT(::write(client, req.data(), req.size()), 0);
        std::array<char, 512> buf{};
        ASSERT_GT(::read(client, buf.data(), buf.size() - 1), 0);

        const std::string junk(32768, 'J');
        for (int i = 0; i < 4; ++i) {
            if (::write(client, junk.data(), junk.size()) <= 0) {
                break;
            }
            std::this_thread::sleep_for(5ms);
        }
        ssize_t eof_n = 0;
        while ((eof_n = ::read(client, buf.data(), buf.size())) > 0) {
        }
        EXPECT_LE(eof_n, 0);
        ::close(client);
    }

    server.stop_and_join(true);
}

// ── A1: Accepter 重复绑定同端口优雅返回 is_valid() == false（不 abort、不静默共享端口） ──
TEST(IntegrationTimeoutTest, A1_AccepterDuplicateBindReturnsInvalid) {
    EventLoop loop;
    Accepter first(&loop, 19014);
    ASSERT_TRUE(first.is_valid());

    Accepter second(&loop, 19014);
    EXPECT_FALSE(second.is_valid());
}
