/**
 * @file test_timer.cpp
 * @brief 定时器系统单元测试 (T0-T9)
 * @author woruo03
 * @date 2026-11-18
 * @version 1.0
 */

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <numeric>
#include <random>
#include <thread>
#include <vector>

#include "net/EventLoop.h"
#include "net/TcpConnection.h"
#include "net/TimerQueue.h"
#include "net/TimerWheel.h"

using namespace lean_web_server::net;
using namespace std::chrono_literals;

// ── T0: 时钟单调性（基于 steady_clock） ──
TEST(TimerTest, T0_SteadyClockMonotonic) {
    auto t1 = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(10ms);
    auto t2 = std::chrono::steady_clock::now();
    EXPECT_GT(t2, t1);
}

// ── T1: 单发定时器到期与执行 ──
TEST(TimerTest, T1_SingleShotTimer) {
    EventLoop loop;
    bool fired = false;
    auto start = std::chrono::steady_clock::now();

    (void)loop.run_after(50ms, [&] {
        fired = true;
        loop.quit();
    });

    loop.loop();

    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start)
                       .count();

    EXPECT_TRUE(fired);
    EXPECT_GE(elapsed, 45);  // 允许微小抖动
    EXPECT_LE(elapsed, 150);
}

// ── T2: loop 阻塞在 epoll_wait 时由 timerfd 驱动唤醒 ──
TEST(TimerTest, T2_TimerfdWakesUpLoop) {
    std::promise<EventLoop*> loop_promise;
    auto loop_future = loop_promise.get_future();

    std::thread loop_thread([&loop_promise] {
        EventLoop loop;
        loop_promise.set_value(&loop);
        loop.loop();
    });

    EventLoop* loop = loop_future.get();
    std::this_thread::sleep_for(20ms);  // 确保 loop 已阻塞于 epoll_wait

    std::atomic<bool> fired{false};
    auto start = std::chrono::steady_clock::now();

    (void)loop->run_after(60ms, [&] {
        fired = true;
        loop->quit();
    });

    loop_thread.join();

    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start)
                       .count();

    EXPECT_TRUE(fired);
    EXPECT_GE(elapsed, 50);
}

// ── T3: cancel 晚于到期（合法竞态） ──
TEST(TimerTest, T3_CancelAfterExpiration) {
    EventLoop loop;
    int count = 0;
    TimerId tid = loop.run_after(20ms, [&] { ++count; });

    (void)loop.run_after(50ms, [&] {
        loop.cancel(tid);  // 已到期，应当静默安全忽略
        loop.quit();
    });

    loop.loop();
    EXPECT_EQ(count, 1);
}

// ── T4: weak_ptr token 作废 ──
TEST(TimerTest, T4_WeakTokenInvalidation) {
    EventLoop loop;
    bool called = false;

    struct Context {
        int val = 42;
    };
    auto ctx = std::make_shared<Context>();
    std::weak_ptr<Context> weak_ctx = ctx;

    (void)loop.run_after(30ms, [&called, weak_ctx] {
        if (auto c = weak_ctx.lock()) {
            called = true;
        }
    });

    ctx.reset();  // 提前销毁上下文

    (void)loop.run_after(60ms, [&loop] { loop.quit(); });
    loop.loop();

    EXPECT_FALSE(called);
}

// ── T5: 周期任务 repeat 与不追帧 ──
TEST(TimerTest, T5_RepeatTimer) {
    EventLoop loop;
    int count = 0;

    TimerId tid = loop.run_every(25ms, [&] {
        if (++count == 4) {
            loop.quit();
        }
    });

    loop.loop();
    loop.cancel(tid);
    EXPECT_EQ(count, 4);
}

// ── T6: 回调内自撤销 (calling_cancel_) ──
TEST(TimerTest, T6_SelfCancelInCallback) {
    EventLoop loop;
    int count = 0;
    TimerId tid;

    tid = loop.run_every(20ms, [&] {
        ++count;
        if (count == 2) {
            loop.cancel(tid);  // 回调内部撤销自身
            (void)loop.run_after(50ms, [&loop] { loop.quit(); });
        }
    });

    loop.loop();
    EXPECT_EQ(count, 2);
}

// ── T7: 精度验收（100ms 档位误差分布） ──
TEST(TimerTest, T7_PrecisionAccuracy) {
    EventLoop loop;
    constexpr int k_trials = 10;
    int completed = 0;
    std::vector<int64_t> errors_ms;

    for (int i = 0; i < k_trials; ++i) {
        auto start = std::chrono::steady_clock::now();
        (void)loop.run_after(50ms, [&loop, start, &errors_ms, &completed] {
            auto now = std::chrono::steady_clock::now();
            auto diff = std::abs(
                std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count() - 50);
            errors_ms.push_back(diff);
            if (++completed == k_trials) {
                loop.quit();
            }
        });
    }

    loop.loop();
    EXPECT_EQ(completed, k_trials);

    int64_t sum = 0;
    for (auto err : errors_ms) {
        sum += err;
        EXPECT_LE(err, 10);  // 误差不超过 10ms
    }
    double avg = static_cast<double>(sum) / k_trials;
    EXPECT_LE(avg, 5.0);
}

// ── T8: TimerWheel 槽位计算与同秒短路去重 ──
TEST(TimerTest, T8_TimerWheelSlotGeneration) {
    EventLoop loop;
    TimerWheel wheel(&loop);

    TimeoutConfig tc;
    tc.idle_timeout_sec = 15;
    auto conn = std::make_shared<TcpConnection>(&loop, -1, 555, tc);

    EXPECT_EQ(conn->get_last_slot(), -1);
    wheel.refresh(conn);
    int slot1 = conn->get_last_slot();
    EXPECT_GE(slot1, 0);
    EXPECT_LT(slot1, 1024);

    // 同一秒内再次 refresh：应当短路去重，槽位不重复插入且保持原值
    wheel.refresh(conn);
    EXPECT_EQ(conn->get_last_slot(), slot1);

    // 自定义槽位时间轮验证
    TimerWheel custom_wheel(&loop, 256);
    EXPECT_EQ(custom_wheel.get_slot_count(), 256);
    conn->set_last_slot(-1);
    custom_wheel.refresh(conn);
    int slot2 = conn->get_last_slot();
    EXPECT_GE(slot2, 0);
    EXPECT_LT(slot2, 256);
}

// ── T9: add / cancel 吞吐基准 ──
TEST(TimerTest, T9_AddCancelThroughput) {
    EventLoop loop;
    constexpr int k_ops = 50000;
    std::vector<TimerId> ids;
    ids.reserve(k_ops);

    auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < k_ops; ++i) {
        ids.push_back(loop.run_after(100s, [] {}));
    }
    for (auto id : ids) {
        loop.cancel(id);
    }
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start)
                       .count();

    double sec = static_cast<double>(elapsed) / 1000.0;
    if (sec > 0.0) {
        double ops_per_sec = (k_ops * 2) / sec;
        std::cout << "[BENCHMARK] Timer add/cancel: " << static_cast<int>(ops_per_sec) << " ops/s"
                  << std::endl;
        EXPECT_GE(ops_per_sec, 100000.0);
    }
}

// ── T10: TimerQueue 计数与结构生命周期 ──
TEST(TimerTest, T10_TimerQueueSizeAndLifecycle) {
    EventLoop loop;
    TimerQueue queue(&loop);

    EXPECT_EQ(queue.get_size_for_debug(), 0);

    auto id1 = queue.add_timer([] {}, std::chrono::steady_clock::now() + 10s, 0s);
    auto id2 = queue.add_timer([] {}, std::chrono::steady_clock::now() + 20s, 0s);
    EXPECT_EQ(queue.get_size_for_debug(), 2);

    queue.cancel(id1);
    EXPECT_EQ(queue.get_size_for_debug(), 1);

    queue.cancel(id2);
    EXPECT_EQ(queue.get_size_for_debug(), 0);
}

// ── T11: TimerId 8 字节紧凑句柄与防 ABA 校验 ──
TEST(TimerTest, T11_TimerIdCompactAndAbaSafety) {
    static_assert(sizeof(TimerId) == sizeof(uint64_t), "TimerId must be a compact 8-byte handle");

    TimerId empty;
    EXPECT_FALSE(empty.is_valid());
    EXPECT_EQ(empty.get_sequence(), 0U);

    EventLoop loop;
    TimerQueue queue(&loop);

    constexpr int k_count = 100;
    std::vector<TimerId> stale_ids;
    stale_ids.reserve(k_count);

    auto far_future = std::chrono::steady_clock::now() + 60s;
    for (int i = 0; i < k_count; ++i) {
        auto id = queue.add_timer([] {}, far_future, 0s);
        EXPECT_TRUE(id.is_valid());
        EXPECT_GT(id.get_sequence(), 0U);
        stale_ids.push_back(id);
    }
    for (auto id : stale_ids) {
        queue.cancel(id);
    }
    EXPECT_EQ(queue.get_size_for_debug(), 0U);

    // 重新分配同样数量的定时器（促使哈希节点内存复用），再使用旧句柄反复取消
    std::vector<TimerId> live_ids;
    live_ids.reserve(k_count);
    for (int i = 0; i < k_count; ++i) {
        live_ids.push_back(queue.add_timer([] {}, far_future, 0s));
    }
    for (auto id : stale_ids) {
        queue.cancel(id);
    }
    // 旧句柄绝不能误删任何新定时器
    EXPECT_EQ(queue.get_size_for_debug(), static_cast<size_t>(k_count));

    for (auto id : live_ids) {
        queue.cancel(id);
    }
    EXPECT_EQ(queue.get_size_for_debug(), 0U);
}

// ── T12: 同批次到期任务交叉取消（A 取消同批未执行的 B） ──
TEST(TimerTest, T12_BatchExpiredCrossCancel) {
    EventLoop loop;
    auto now = std::chrono::steady_clock::now();

    bool a_fired = false;
    bool b_fired = false;
    bool c_fired = false;

    TimerId id_b;
    (void)loop.run_at(now - 3ms, [&] {
        a_fired = true;
        loop.cancel(id_b);  // B 已在同一批次出堆进入 expired_，应被静默跳过
    });
    id_b = loop.run_at(now - 2ms, [&] { b_fired = true; });
    (void)loop.run_at(now - 1ms, [&] { c_fired = true; });
    (void)loop.run_after(30ms, [&loop] { loop.quit(); });

    loop.loop();

    EXPECT_TRUE(a_fired);
    EXPECT_FALSE(b_fired);
    EXPECT_TRUE(c_fired);
}

// ── T13: 4 叉最小堆乱序插入、随机取消与到期单调性验证 ──
TEST(TimerTest, T13_FourAryHeapOrderingAndRandomCancel) {
    EventLoop loop;
    constexpr size_t k_total = 200;

    std::mt19937_64 rng(20261204);
    std::vector<int64_t> offsets_us(k_total);
    for (size_t i = 0; i < k_total; ++i) {
        offsets_us[i] = static_cast<int64_t>((i + 1) * 300);  // 0.3ms .. 60ms
    }
    std::shuffle(offsets_us.begin(), offsets_us.end(), rng);

    auto base = std::chrono::steady_clock::now() + 10ms;
    std::vector<TimerId> ids(k_total);
    std::vector<bool> cancelled(k_total, false);
    std::vector<int> fire_counts(k_total, 0);
    std::vector<int64_t> fired_offsets;
    fired_offsets.reserve(k_total);

    for (size_t i = 0; i < k_total; ++i) {
        int64_t off = offsets_us[i];
        ids[i] = loop.run_at(base + std::chrono::microseconds(off), [&, i, off] {
            ++fire_counts[i];
            fired_offsets.push_back(off);
        });
    }

    // 随机取消一半（覆盖堆顶、中间节点与叶子节点）
    std::vector<size_t> indices(k_total);
    std::iota(indices.begin(), indices.end(), 0);
    std::shuffle(indices.begin(), indices.end(), rng);
    for (size_t k = 0; k < k_total / 2; ++k) {
        size_t idx = indices[k];
        cancelled[idx] = true;
        loop.cancel(ids[idx]);
    }

    (void)loop.run_at(base + 80ms, [&loop] { loop.quit(); });
    loop.loop();

    size_t expected_fired = 0;
    for (size_t i = 0; i < k_total; ++i) {
        if (cancelled[i]) {
            EXPECT_EQ(fire_counts[i], 0);
        } else {
            EXPECT_EQ(fire_counts[i], 1);
            ++expected_fired;
        }
    }
    EXPECT_EQ(fired_offsets.size(), expected_fired);
    EXPECT_TRUE(std::is_sorted(fired_offsets.begin(), fired_offsets.end()));
}

// ── T14: 惰性 timerfd 校准（先删早任务、再挂晚任务，空唤醒后准确续表） ──
TEST(TimerTest, T14_LazyTimerfdRecalibration) {
    EventLoop loop;
    bool t1_fired = false;
    bool t2_fired = false;

    auto start = std::chrono::steady_clock::now();
    TimerId t1 = loop.run_after(15ms, [&] { t1_fired = true; });
    loop.cancel(t1);  // 惰性校准：不推迟已装载的 15ms timerfd

    (void)loop.run_after(55ms, [&] {
        t2_fired = true;
        loop.quit();
    });

    loop.loop();
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start)
                       .count();

    EXPECT_FALSE(t1_fired);
    EXPECT_TRUE(t2_fired);
    EXPECT_GE(elapsed, 45);
    EXPECT_LE(elapsed, 150);
}

// ── T15: TimerWheel 非 2 的幂槽位自动规整与裸指针热路径 ──
TEST(TimerTest, T15_TimerWheelNonPowerOfTwoAndRawPtrRefresh) {
    EventLoop loop;

    TimerWheel w_zero(&loop, 0);
    EXPECT_EQ(w_zero.get_slot_count(), TimerWheel::k_default_slot_count);

    TimerWheel w_one(&loop, 1);
    EXPECT_EQ(w_one.get_slot_count(), 2U);

    TimerWheel w_non_pow2(&loop, 100);
    EXPECT_EQ(w_non_pow2.get_slot_count(), 128U);

    TimeoutConfig tc;
    tc.idle_timeout_sec = 20;
    auto conn = std::make_shared<TcpConnection>(&loop, -1, 777, tc);

    w_non_pow2.refresh(static_cast<TcpConnection*>(nullptr));
    w_non_pow2.refresh(conn.get());
    int slot = conn->get_last_slot();
    EXPECT_GE(slot, 0);
    EXPECT_LT(slot, 128);

    // 同秒内裸指针再次 refresh 短路返回
    w_non_pow2.refresh(conn.get());
    EXPECT_EQ(conn->get_last_slot(), slot);
}

// ── T16: loop() 启动前调用 quit() 立即退出不死锁 ──
TEST(TimerTest, T16_PreLoopQuitDoesNotDeadlock) {
    EventLoop loop;
    loop.quit();

    auto start = std::chrono::steady_clock::now();
    loop.loop();
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start)
                       .count();

    EXPECT_LE(elapsed, 100);
}

// ── T17: 独立 TimerWheel 先于 EventLoop 析构时安全注销内部周期定时器 ──
TEST(TimerTest, T17_TimerWheelDestroyCancelsTimer) {
    EventLoop loop;
    {
        TimerWheel temp_wheel(&loop, 64);
        temp_wheel.start();
    }
    (void)loop.run_after(30ms, [&loop] { loop.quit(); });
    loop.loop();
    SUCCEED();
}
