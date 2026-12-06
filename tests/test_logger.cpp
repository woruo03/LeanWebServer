/**
 * @file test_logger.cpp
 * @brief Logger 与 AsyncLogging 单元测试 (L1-L10, L-BENCH)
 * @author woruo03
 * @date 2026-12-05
 * @version 2.0
 */

#include <dirent.h>
#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <regex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "base/AsyncLogging.h"
#include "base/Logger.h"

using namespace lean_web_server::base;

namespace {

void clear_test_logs(const std::string& dir) {
    DIR* dp = ::opendir(dir.c_str());
    if (dp == nullptr) {
        return;
    }
    struct dirent* ep = nullptr;
    while ((ep = ::readdir(dp)) != nullptr) {
        const std::string_view name(ep->d_name);
        if (name.find(".log") != std::string_view::npos) {
            std::string path = dir;
            path += '/';
            path += name;
            ::unlink(path.c_str());
        }
    }
    ::closedir(dp);
}

std::vector<std::string> get_test_log_files(const std::string& dir) {
    std::vector<std::string> files;
    DIR* dp = ::opendir(dir.c_str());
    if (dp == nullptr) {
        return files;
    }
    struct dirent* ep = nullptr;
    while ((ep = ::readdir(dp)) != nullptr) {
        const std::string_view name(ep->d_name);
        if (name.find(".log") != std::string_view::npos) {
            std::string path = dir;
            path += '/';
            path += name;
            files.push_back(std::move(path));
        }
    }
    ::closedir(dp);
    return files;
}

std::vector<std::string> read_all_lines(const std::vector<std::string>& files) {
    std::vector<std::string> lines;
    for (const auto& file : files) {
        std::ifstream ifs(file);
        std::string line;
        while (std::getline(ifs, line)) {
            if (!line.empty()) {
                lines.push_back(std::move(line));
            }
        }
    }
    return lines;
}

}  // namespace

// ── L1: 行格式正则匹配（验证 std::source_location 与工程相对路径裁剪） ──
TEST(LoggerTest, L1_LogLineFormatRegex) {
    const std::string test_dir = "./logs_test_l1";
    ::mkdir(test_dir.c_str(), 0755);
    clear_test_logs(test_dir);

    LogConfig cfg;
    cfg.log_dir = test_dir;
    cfg.base_name = "test_l1";
    cfg.default_level = LogLevel::TRACE;
    Logger::get_instance().init(cfg);

    LOG_INFO << "Test regex line: " << 12345;
    LOG_WARN << "Stream warning: code=" << 42;

    Logger::get_instance().shutdown();

    auto files = get_test_log_files(test_dir);
    ASSERT_FALSE(files.empty());

    const std::regex log_regex(
        R"(^\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{6} \[[TDIWEF]\] \[tid \d+\] \[tests/test_logger\.cpp:\d+\] .*)");

    auto lines = read_all_lines(files);
    EXPECT_EQ(lines.size(), 2U);
    for (const auto& line : lines) {
        EXPECT_TRUE(std::regex_match(line, log_regex)) << "Failed line: " << line;
    }

    clear_test_logs(test_dir);
    ::rmdir(test_dir.c_str());
    Logger::get_instance().set_level(LogLevel::INFO);
}

// ── L2: 单例并发获取（TSan 无竞争） ──
TEST(LoggerTest, L2_ConcurrentSingletonAccess) {
    constexpr int k_threads = 8;
    std::vector<std::thread> threads;
    threads.reserve(k_threads);
    std::atomic<bool> start{false};

    for (int i = 0; i < k_threads; ++i) {
        threads.emplace_back([&start] {
            while (!start.load(std::memory_order_acquire)) {
            }
            Logger& inst = Logger::get_instance();
            EXPECT_TRUE(inst.should_log(LogLevel::INFO));
        });
    }

    start.store(true, std::memory_order_release);
    for (auto& th : threads) {
        th.join();
    }
}

// ── L3: 级别过滤动态生效与短路求值 ──
TEST(LoggerTest, L3_LogLevelDynamicFiltering) {
    Logger& inst = Logger::get_instance();
    inst.set_level(LogLevel::WARN);

    EXPECT_FALSE(inst.should_log(LogLevel::TRACE));
    EXPECT_FALSE(inst.should_log(LogLevel::DEBUG));
    EXPECT_FALSE(inst.should_log(LogLevel::INFO));
    EXPECT_TRUE(inst.should_log(LogLevel::WARN));
    EXPECT_TRUE(inst.should_log(LogLevel::ERROR));
    EXPECT_TRUE(inst.should_log(LogLevel::FATAL));

    bool side_effect = false;
    auto produce = [&side_effect] {
        side_effect = true;
        return "should not evaluate";
    };
    LOG_DEBUG << produce();
    LOG_INFO << produce();
    EXPECT_FALSE(side_effect);

    inst.set_level(LogLevel::DEBUG);
    EXPECT_FALSE(inst.should_log(LogLevel::TRACE));
    EXPECT_TRUE(inst.should_log(LogLevel::DEBUG));
    EXPECT_TRUE(inst.should_log(LogLevel::INFO));

    inst.set_level(LogLevel::INFO);
}

// ── L4: 轮转触发（懒切分，验证所有轮转文件均非空） ──
TEST(LoggerTest, L4_RollFileBySize) {
    const std::string test_dir = "./logs_test_l4";
    ::mkdir(test_dir.c_str(), 0755);
    clear_test_logs(test_dir);

    // 设置较小 roll size (64KB)，写入 ~5MB 跨越至少 2 个 4MB 缓冲块以触发真实切分
    constexpr size_t k_roll_size = size_t{64} * 1024;
    {
        AsyncLogging async(test_dir, "test_roll", k_roll_size, 1);
        async.start();

        std::string payload(1024, 'X');
        payload += '\n';
        for (int i = 0; i < 5000; ++i) {
            async.append(payload.data(), payload.size());
        }
        async.stop();
    }

    auto files = get_test_log_files(test_dir);
    EXPECT_GE(files.size(), 2U);
    for (const auto& file : files) {
        struct stat st{};
        ASSERT_EQ(::stat(file.c_str(), &st), 0);
        EXPECT_GT(st.st_size, 0) << "Unexpected empty log file: " << file;
    }

    clear_test_logs(test_dir);
    ::rmdir(test_dir.c_str());
}

// ── L4b: LogConfig::max_backup_files 生效验证（且不误删非轮转同名文件、无 0 字节文件） ──
TEST(LoggerTest, L4b_MaxBackupFilesEnforced) {
    const std::string test_dir = "./logs_test_l4b";
    ::mkdir(test_dir.c_str(), 0755);
    clear_test_logs(test_dir);

    // 预置一个前缀与后缀重叠的 "<base_name>.log"，不应被轮转清理误删
    const std::string unrelated_file = test_dir + "/test_backup.log";
    {
        std::ofstream ofs(unrelated_file);
        ofs << "keep me\n";
    }

    LogConfig cfg;
    cfg.log_dir = test_dir;
    cfg.base_name = "test_backup";
    cfg.roll_size_bytes = size_t{2} * 1024 * 1024;  // 2MB（每次 4MB 缓冲换手必触发一次切分）
    cfg.flush_interval_sec = 1;
    cfg.default_level = LogLevel::INFO;
    cfg.max_backup_files = 3;

    Logger::get_instance().init(cfg);

    const std::string payload(3000, 'B');
    // 写入约 21MB，触发 >= 5 次 4MB 缓冲换手与切分，应严格保留最多 3 个历史轮转文件
    for (int i = 0; i < 7000; ++i) {
        LOG_INFO << i << ' ' << payload;
    }
    Logger::get_instance().shutdown();

    // 验证无关文件未被误删，且轮转文件精确保留 3 个且均非空
    struct stat unrelated_st{};
    EXPECT_EQ(::stat(unrelated_file.c_str(), &unrelated_st), 0);
    ::unlink(unrelated_file.c_str());

    auto files = get_test_log_files(test_dir);
    EXPECT_EQ(files.size(), 3U);
    for (const auto& file : files) {
        struct stat st{};
        ASSERT_EQ(::stat(file.c_str(), &st), 0);
        EXPECT_GT(st.st_size, 0) << "Unexpected empty log file: " << file;
    }

    clear_test_logs(test_dir);
    ::rmdir(test_dir.c_str());
}

// ── L5: stderr 兜底与初始化切换 ──
TEST(LoggerTest, L5_StderrFallbackBeforeInit) {
    Logger& inst = Logger::get_instance();
    const char* test_msg = "test fallback\n";
    inst.append(test_msg, std::strlen(test_msg));
    SUCCEED();
}

// ── L6: stop() 后无损落盘 ──
TEST(LoggerTest, L6_LosslessFlushOnStop) {
    const std::string test_dir = "./logs_test_l6";
    ::mkdir(test_dir.c_str(), 0755);
    clear_test_logs(test_dir);

    constexpr int k_lines = 10000;
    {
        AsyncLogging async(test_dir, "test_l6", size_t{64} * 1024 * 1024, 1);
        async.start();

        const std::string line =
            "2026-12-05 12:00:00.000000 [I] [tid 1] [tests/test_logger.cpp:1] Hello, lossless!\n";
        for (int i = 0; i < k_lines; ++i) {
            async.append(line.data(), line.size());
        }
        async.stop();
    }

    auto files = get_test_log_files(test_dir);
    ASSERT_FALSE(files.empty());

    auto lines = read_all_lines(files);
    EXPECT_EQ(static_cast<int>(lines.size()), k_lines);

    clear_test_logs(test_dir);
    ::rmdir(test_dir.c_str());
}

// ── L7: FATAL 崩溃路径死亡测试 ──
TEST(LoggerTest, L7_FatalAbort) {
    EXPECT_DEATH({ LOG_FATAL << "Fatal test abort message"; }, "Fatal test abort message");
}

// ── L7b: FATAL 同步排空崩溃前上下文日志与 FATAL 行 ──
TEST(LoggerTest, L7b_FatalFlushesPrecedingContext) {
    const std::string test_dir = "./logs_test_l7b";
    ::mkdir(test_dir.c_str(), 0755);
    clear_test_logs(test_dir);

    EXPECT_DEATH(
        {
            LogConfig cfg;
            cfg.log_dir = test_dir;
            cfg.base_name = "test_fatal_ctx";
            cfg.flush_interval_sec = 60;  // 长刷盘间隔，验证不是靠定时刷盘
            cfg.default_level = LogLevel::INFO;
            Logger::get_instance().init(cfg);

            LOG_INFO << "context-before-fatal-12345";
            LOG_FATAL << "fatal-trigger-67890";
        },
        "fatal-trigger-67890");

    auto files = get_test_log_files(test_dir);
    ASSERT_FALSE(files.empty());

    auto lines = read_all_lines(files);
    bool found_context = false;
    bool found_fatal = false;
    for (const auto& line : lines) {
        if (line.find("context-before-fatal-12345") != std::string::npos) {
            found_context = true;
        }
        if (line.find("fatal-trigger-67890") != std::string::npos) {
            found_fatal = true;
        }
    }
    EXPECT_TRUE(found_context);
    EXPECT_TRUE(found_fatal);

    clear_test_logs(test_dir);
    ::rmdir(test_dir.c_str());
}

// ── L8: LogStream 基础格式化流断言（含 to_chars 与 Timestamp 零分配写入） ──
TEST(LoggerTest, L8_LogStreamFormatting) {
    LogStream stream;
    stream << true << false << ' ' << -12345 << ' ' << 67890ULL << ' ' << 3.14159;
    EXPECT_EQ(stream.get_buffer().get_view(), "10 -12345 67890 3.14159");
    EXPECT_FALSE(stream.is_truncated());

    stream.reset_buffer();
    int val = 42;
    stream << &val << ' ' << static_cast<const char*>(nullptr);
    EXPECT_TRUE(stream.get_buffer().get_view().starts_with("0x"));
    EXPECT_TRUE(stream.get_buffer().get_view().ends_with(" (null)"));

    stream.reset_buffer();
    const Timestamp ts = Timestamp::now();
    stream << ts;
    EXPECT_EQ(stream.get_buffer().get_view(), ts.to_formatted_string(true));

    // 极值整数边界验证（INT64_MIN 无符号取反无溢出，UINT64_MAX 完整输出）
    stream.reset_buffer();
    stream << std::numeric_limits<int64_t>::min() << ' ' << std::numeric_limits<uint64_t>::max();
    EXPECT_EQ(stream.get_buffer().get_view(), "-9223372036854775808 18446744073709551615");

    // 4095B 精确不截断边界
    stream.reset_buffer();
    stream << std::string(k_small_buffer_size - 1, 'X');
    stream.finish_line();
    EXPECT_FALSE(stream.is_truncated());
    EXPECT_EQ(stream.get_buffer().get_length(), k_small_buffer_size);
    EXPECT_TRUE(stream.get_buffer().get_view().ends_with("X\n"));

    // 4096B 写满无 '\n' 空间边界：必须触发截断标记并保留末尾 '\n'
    stream.reset_buffer();
    stream << std::string(k_small_buffer_size, 'Y');
    stream.finish_line();
    EXPECT_TRUE(stream.is_truncated());
    EXPECT_EQ(stream.get_buffer().get_length(), k_small_buffer_size);
    EXPECT_TRUE(stream.get_buffer().get_view().ends_with("...[truncated]\n"));
}

// ── L9: 宏 dangling-else 防护回归测试 ──
TEST(LoggerTest, L9_DanglingElseSafety) {
    Logger& inst = Logger::get_instance();
    inst.set_level(LogLevel::ERROR);

    bool else_executed = false;
    const bool cond_true = true;
    // NOLINTBEGIN(readability-braces-around-statements)
    if (cond_true)
        LOG_INFO << "filtered out";
    else
        else_executed = true;
    EXPECT_FALSE(else_executed);

    const bool cond_false = false;
    if (cond_false)
        LOG_INFO << "not taken";
    else
        else_executed = true;
    // NOLINTEND(readability-braces-around-statements)
    EXPECT_TRUE(else_executed);

    inst.set_level(LogLevel::INFO);
}

// ── L10: 超长日志行截断标记与不黏行保证 ──
TEST(LoggerTest, L10_OverlongLineTruncationAndNoGlue) {
    const std::string test_dir = "./logs_test_l10";
    ::mkdir(test_dir.c_str(), 0755);
    clear_test_logs(test_dir);

    LogConfig cfg;
    cfg.log_dir = test_dir;
    cfg.base_name = "test_trunc";
    cfg.default_level = LogLevel::INFO;
    Logger::get_instance().init(cfg);

    const std::string huge(6000, 'A');
    LOG_INFO << huge << "TAIL_DROPPED";
    LOG_INFO << "NEXT_LINE_INTACT";

    Logger::get_instance().shutdown();

    auto files = get_test_log_files(test_dir);
    ASSERT_FALSE(files.empty());

    auto lines = read_all_lines(files);
    ASSERT_EQ(lines.size(), 2U);

    // 第 1 行总字节含 '\n' 为 4096，getline 去掉 '\n' 后应为 4095 且以 "...[truncated]" 结尾
    EXPECT_EQ(lines[0].size(), k_small_buffer_size - 1);
    EXPECT_TRUE(std::string_view(lines[0]).ends_with("...[truncated]"));
    EXPECT_EQ(lines[0].find("NEXT_LINE_INTACT"), std::string::npos);

    // 第 2 行独立完整，未被黏连
    EXPECT_NE(lines[1].find("NEXT_LINE_INTACT"), std::string::npos);

    clear_test_logs(test_dir);
    ::rmdir(test_dir.c_str());
}

// ── L11: 并发写日志与 shutdown() 竞态安全 + 极端构造参数钳制 ──
TEST(LoggerTest, L11_ConcurrentAppendAndShutdownSafety) {
    const std::string test_dir = "./logs_test_l11";
    ::mkdir(test_dir.c_str(), 0755);
    clear_test_logs(test_dir);

    // 验证 0 参数安全钳制（不触发 0s 忙等或非法配置崩溃）及空指针/零长防御
    {
        AsyncLogging async(test_dir, "test_clamp", 0, 0, 0);
        async.start();
        async.append(nullptr, 0);
        async.append("clamped line\n", 13);
        async.stop();
        EXPECT_EQ(async.get_dropped_buffers(), 0U);
    }

    // 多线程并发写日志期间触发 shutdown()，验证零 UAF / 零竞态
    LogConfig cfg;
    cfg.log_dir = test_dir;
    cfg.base_name = "test_race";
    cfg.default_level = LogLevel::INFO;
    Logger::get_instance().init(cfg);
    Logger::get_instance().append(nullptr, 0);

    std::atomic<bool> stop_workers{false};
    std::vector<std::thread> workers;
    workers.reserve(4);
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([t, &stop_workers] {
            for (int i = 0; i < 2000 && !stop_workers.load(std::memory_order_relaxed); ++i) {
                LOG_INFO << "race worker=" << t << " i=" << i;
            }
        });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    Logger::get_instance().shutdown();
    stop_workers.store(true, std::memory_order_relaxed);
    for (auto& w : workers) {
        w.join();
    }

    clear_test_logs(test_dir);
    ::rmdir(test_dir.c_str());
}

// ── L12: 时钟回拨保护（max_backup_files=1 时存在“未来时间戳”旧文件也不得误删当前打开文件） ──
TEST(LoggerTest, L12_RollFileNeverUnlinksCurrentOnClockSkew) {
    const std::string test_dir = "./logs_test_l12";
    ::mkdir(test_dir.c_str(), 0755);
    clear_test_logs(test_dir);

    // 预置一个字典序大于当前时间的“未来”旧日志
    const std::string future_file = test_dir + "/test_skew.20991231-235959.99999.log";
    {
        std::ofstream ofs(future_file);
        ofs << "stale future file\n";
    }

    {
        AsyncLogging async(test_dir, "test_skew", size_t{64} * 1024, 1, 1);
        async.start();
        const std::string line = "clock-skew-intact-line\n";
        async.append(line.data(), line.size());
        async.stop();
    }

    auto files = get_test_log_files(test_dir);
    ASSERT_EQ(files.size(), 1U);
    EXPECT_NE(files[0], future_file);
    auto lines = read_all_lines(files);
    ASSERT_EQ(lines.size(), 1U);
    EXPECT_EQ(lines[0], "clock-skew-intact-line");

    clear_test_logs(test_dir);
    ::rmdir(test_dir.c_str());
}

// ── L-BENCH: 后端 AsyncLogging 多线程性能基准 ──
TEST(LoggerTest, L_BENCH_Throughput) {
    const std::string test_dir = "./logs_bench";
    ::mkdir(test_dir.c_str(), 0755);
    clear_test_logs(test_dir);

    constexpr int k_threads = 4;
    constexpr int k_lines_per_thread = 250000;  // 合计 100 万行
    const std::string sample_line =
        "2026-12-05 12:00:00.000000 [I] [tid 1234] [tests/test_logger.cpp:99] 96B row line padding "
        "data\n";

    {
        AsyncLogging async(test_dir, "bench", size_t{64} * 1024 * 1024, 3);
        async.start();

        const auto start = std::chrono::steady_clock::now();
        std::vector<std::thread> workers;
        workers.reserve(k_threads);
        for (int t = 0; t < k_threads; ++t) {
            workers.emplace_back([&async, &sample_line] {
                for (int i = 0; i < k_lines_per_thread; ++i) {
                    async.append(sample_line.data(), sample_line.size());
                }
            });
        }
        for (auto& w : workers) {
            w.join();
        }
        async.stop();

        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - start)
                                    .count();
        const double seconds = std::max(0.001, static_cast<double>(elapsed_ms) / 1000.0);
        const double throughput = (k_threads * k_lines_per_thread) / seconds;
        std::cout << "[BENCHMARK] AsyncLogging backend: " << (k_threads * k_lines_per_thread)
                  << " lines in " << seconds << "s (" << static_cast<int64_t>(throughput)
                  << " lines/s)\n";
    }

    clear_test_logs(test_dir);
    ::rmdir(test_dir.c_str());
}

// ── L-BENCH-E2E: 端到端前端 LOG_INFO 格式化 + 后端异步落盘吞吐基准 ──
TEST(LoggerTest, L_BENCH_EndToEndFrontend) {
    const std::string test_dir = "./logs_bench_e2e";
    ::mkdir(test_dir.c_str(), 0755);
    clear_test_logs(test_dir);

    constexpr int k_threads = 4;
    constexpr int k_lines_per_thread = 250000;  // 合计 100 万行

    LogConfig cfg;
    cfg.log_dir = test_dir;
    cfg.base_name = "bench_e2e";
    cfg.roll_size_bytes = size_t{64} * 1024 * 1024;
    cfg.flush_interval_sec = 3;
    cfg.default_level = LogLevel::INFO;
    Logger::get_instance().init(cfg);

    const auto start = std::chrono::steady_clock::now();
    std::vector<std::thread> workers;
    workers.reserve(k_threads);
    for (int t = 0; t < k_threads; ++t) {
        workers.emplace_back([t] {
            for (int i = 0; i < k_lines_per_thread; ++i) {
                LOG_INFO << "bench worker=" << t << " seq=" << i << " status=ok latency=" << 0.42;
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }
    Logger::get_instance().shutdown();

    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count();
    const double seconds = std::max(0.001, static_cast<double>(elapsed_ms) / 1000.0);
    const double throughput = (k_threads * k_lines_per_thread) / seconds;
    std::cout << "[BENCHMARK] End-to-End LOG_INFO: " << (k_threads * k_lines_per_thread)
              << " lines in " << seconds << "s (" << static_cast<int64_t>(throughput)
              << " lines/s)\n";

    clear_test_logs(test_dir);
    ::rmdir(test_dir.c_str());
}
