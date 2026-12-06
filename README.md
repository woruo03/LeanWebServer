# LeanWebServer — 轻量级 C++20 Web 服务器

<p align="center">
  <img src="https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus&logoColor=white" alt="C++20"/>
  <img src="https://img.shields.io/badge/platform-Linux-FCC624?logo=linux&logoColor=black" alt="Linux"/>
  <img src="https://img.shields.io/badge/CMake-3.25%2B-064F8C?logo=cmake&logoColor=white" alt="CMake"/>
  <img src="https://img.shields.io/badge/build-Ninja-brightgreen" alt="Ninja"/>
  <img src="https://img.shields.io/badge/tests-68%2F68%20passing-brightgreen" alt="Tests"/>
  <img src="https://img.shields.io/badge/sanitizers-ASan%20%7C%20UBSan%20clean-success" alt="Sanitizers"/>
  <img src="https://img.shields.io/badge/license-Apache%202.0-blue" alt="Apache 2.0 License"/>
</p>

基于 C++20 的轻量级 Linux Web 服务器。架构参考了 muduo 的 One Loop Per Thread 主从多 Reactor、`timerfd` 定时器与双缓冲异步日志，并针对 HTTP 场景做了几项改动：取消主线程集中连接表，将连接生命周期下沉到 Sub-Reactor 本地（Share-Nothing）；I/O 复用改用 `epoll` 边缘触发（`EPOLLET`）；内置流式零拷贝 HTTP 解析、散列时间轮双轨超时以及基于 `signalfd` 的优雅停机流程。

工程使用 CMake + Ninja 构建，配套单元与集成测试、ASan/UBSan、编译告警、Clang-Tidy 与性能剖析配置。

---

## 核心架构特性

### 1. 并发与网络模型

- **Sub-Reactor Share-Nothing**：Main Reactor 只负责 `accept4` 并生成全局自增连接 ID，将 `(sockfd, conn_id, config)` 投递给目标 IO 线程。连接的创建、注册、读写、超时与析构均在 Sub-Reactor 本地 `unordered_map` 中完成，无集中连接表与跨线程锁争用，断连也不需要跳回主线程。IO 线程池默认线程数为 $N_{\text{cpu}} - 1$（预留 1 核给 Main Reactor，最少 1 线程）。
- **边缘触发 I/O 与故障保护**：基于 Linux `epoll` 边缘触发（`EPOLLET`）与非阻塞 I/O，建连时启用 `TCP_NODELAY`（禁用 Nagle 算法，避免小包延迟抖动）。`Accepter` 仅启用 `SO_REUSEADDR`（不启用 `SO_REUSEPORT`），并通过 `is_valid()` 检查监听状态；端口绑定失败时记录 `LOG_ERROR`、冲刷日志并以退出码 `10` 退出。`EpollPoller` 仅在 `epoll_ctl` 成功后才更新通道状态，忽略 `EINTR`，连续出现 1000 次其他错误时记录 `LOG_FATAL` 熔断，防止空转。
- **非阻塞写与半关闭防护**：单次未发完的数据追加到应用层输出缓冲区，由 `EPOLLOUT` 事件驱动继续发送（写路径与唤醒路径均重试 `EINTR`），避免误关慢客户端；仅在 `EPIPE`、`ECONNRESET` 等致命错误时关闭连接。进入 `kDisconnecting` 后，用 4KB 栈缓冲丢弃对端继续发送的数据，累计超过 64KB 立即关闭连接，防止内存膨胀。

### 2. 双轨定时器系统

- **`TimerQueue`**：基于 Linux `timerfd_create(CLOCK_MONOTONIC)`，不受系统墙钟（NTP 或手工校时）跳变影响。底层以 `unordered_map<uint64_t, TimerEntry>` 就地存储定时器，配合 16 字节紧凑 4 叉最小堆维护到期时间；8 字节全局唯一序列号 `TimerId` 支持 O(1) 哈希定位与 O(log₄ N) 取消（防 ABA）。内核 `timerfd` 采用惰性校准，`cancel()` 不触发系统调用，同时支持回调内自取消与同批次交叉取消。
- **`TimerWheel`**：
    - 槽位数可配置（构造期自动规整为 2 的幂，默认 1024），取模以位与运算实现；
    - 向 `EventLoop` 的 `TimerQueue` 注册 1s 周期驱动，支持 O(1) 滚动续期；
    - 裸指针热路径在同 1 秒内直接短路返回，省去多余的槽位迁移及 `shared_from_this`/`weak_from_this` 原子引用计数开销；
    - 槽位仅保存 `std::weak_ptr<TcpConnection>`，到期时核对当前游标与连接的 `last_slot`，防止已续期连接被误关；
    - 连接正常断开时清空槽位标记并同步撤销存活/排空定时器，`TimerWheel` 析构时主动取消自身 1s 周期任务，消除销毁期 UAF，且 `TimerQueue` 中不残留已断开连接的定时器。

### 3. 连接生命周期、超时与配置

- **四态原子状态机**：连接按 `kConnecting` → `kConnected` → `kDisconnecting` → `kDisconnected` 单向流转，防止同一轮事件中 `EPOLLIN` 与 `EPOLLOUT` 触发重复关闭，以及延迟销毁期的悬空访问。
- **双层超时**：L1 滚动空闲超时（默认 30s）在每次 HTTP 请求解析完成或数据收发时续期，防范 Slowloris 慢速连接攻击；L2 绝对存活上限（默认 120s）限制单个连接无限占用文件描述符。
- **HTTP 解析加固与 Keep-Alive**：`HttpContext` 以增量扫描偏移查找 CRLF，消除慢速流 $O(N^2)$ 重扫，严格校验 RFC token、请求目标与版本号（仅接受 `HTTP/1.0` 和 `HTTP/1.1`），拒绝重复 `Content-Length`（含 `0`）与未实现的 `Transfer-Encoding`（返回 `501`），并强制请求行（8KB，`414`）、头部（64KB / 100 条，`431`）与请求体（1MB，`413`）上限。畸形或超限请求统一返回标准错误报文（含 `Content-Length: 0` 与 `Connection: close`）并半关闭。连接复用支持多头与逗号分隔的 `Connection` token 判定（`close` 优先于 `keep-alive`）：HTTP/1.1 默认返回 `Connection: keep-alive` 与 `Keep-Alive: timeout=30`，HTTP/1.0 默认返回 `Connection: close`。
- **统一配置**：通过 `ServerConfig` 与 POSIX `getopt_long` 解析命令行选项，无异常并在启动前校验全部参数边界（含 `listen_backlog`、`roll-size` 防乘法溢出与空日志路径检查）；`listen_backlog` 与 `shutdown_drain_timeout_sec` 已在启动与停机路径生效，嵌套日志目录通过 `std::filesystem::create_directories` 自动创建。

### 4. 异步日志系统

- **前端单门面与源位置**：Meyers 单例门面通过 C++20 `std::atomic<std::shared_ptr<AsyncLogging>>` 保障并发读写与停机切换安全，提供纯流式日志宏（`LOG_TRACE`、`LOG_DEBUG`、`LOG_INFO`、`LOG_WARN`、`LOG_ERROR`、`LOG_FATAL`），内置 `LogMessageVoidify` 避免 dangling-else 问题并保留级别短路求值。源码路径借助 `std::source_location` 与编译期 `-ffile-prefix-map` 裁剪为工程相对路径，行头统一为 `[src/net/EventLoop.cpp:72]`。
- **零分配热路径与前端硬上限背压**：前端使用免冗余清零的 4KB 栈上 `FixedBuffer`、`Timestamp::format_to` 零堆分配微秒格式化及 `<charconv>` `std::to_chars` 拼装日志行，单行超 4KB 时自动截断并落尾 `...[truncated]\n` 避免黏行。后端 `AsyncLogging` 维护 4MB 双缓冲交换；前端队列达到 25 块（100MB）硬上限时直接复用当前块，封顶突发内存占用，同时保留已入队上下文、背压丢弃计数告警与最新尾块或 FATAL 日志。
- **轮转与崩溃排空**：单文件达到配置阈值（默认 64MB）或跨自然日时自动切分，按 `max_backup_files`（默认 10）清理旧日志，清理时显式排除当前活跃文件以防时钟回拨误删。未初始化或停机后回退输出到 `stderr`；`LOG_FATAL` 触发 `abort()` 前先写 `stderr` 并同步排空积压缓冲与当前行，保持 `FILE*` 由后端线程独占且崩溃前上下文不丢。

### 5. 优雅停机（Graceful Shutdown）

- **信号事件化**：进程启动时先调用 `pthread_sigmask(SIG_BLOCK, ...)`，让日志后台线程与工作线程池统一屏蔽 `SIGINT`/`SIGTERM`，再由主事件循环通过 Linux `signalfd` 接收信号并在 `EPOLLET` 下循环读尽至 `EAGAIN`，避开传统异步信号处理函数的不可重入与死锁风险。
- **5 阶段排空流程**：
    1. `Accepter::stop()` 关闭监听套接字，拒绝新连接（`HttpServer::stop()` 断言运行在主循环线程）；
    2. 向所有 Sub-Reactor 广播 `initiate_graceful_shutdown(..., drain_timeout)`（`io_threads == 0` 单线程模式直接在主循环同步触发排空）；
    3. 各 IO 线程并行对本地连接执行 `force_close(drain_timeout)`：无积压数据或 `drain_timeout <= 0` 的立即关闭，有待发数据的切入 `kDisconnecting`，等待写缓冲排空或宽限期（`shutdown_drain_timeout_sec`，默认 5s）结束；
    4. 各 Sub-Reactor 退出主循环后再冲刷一轮残余 `pending_functors_`（关闭停机窗口内刚入队的新连接 `sockfd` 防泄漏），落盘 `stop looping` 后才触发完成回调，由最后一个退出循环的 Sub-Reactor（`fetch_sub(1, acq_rel) == 1`）通知 `main_loop` 退出；
    5. `main_loop` 退出后，在独立作用域内 `join()` 回收全部工作线程并完成对象析构，随后写入末行 `Shutdown complete`、冲刷日志并以退出码 0 结束，保证五阶段日志有序落盘且停机后不再输出到 `stderr`。
- **二次信号兜底**：排空过程中再次收到中断信号时调用 `pthread_sigmask(SIG_UNBLOCK, ...)` 恢复默认处理并强制退出，避免卡死。

---

## 目录结构

```text
.
├── CMakeLists.txt              # 根构建配置
├── CMakePresets.json           # 多构建模式预设（dev / release / asan / perf / tidy）
├── .clang-format               # 代码格式化配置
├── .clang-tidy                 # 静态分析规则集
├── LICENSE                     # Apache 2.0 许可证
├── README.md                   # 项目说明文档
├── cmake/                      # 模块化 CMake 脚本
│   ├── Ccache.cmake            # ccache 编译缓存挂接
│   ├── CompilerWarnings.cmake  # 编译器告警与 -Werror 配置
│   ├── Format.cmake            # clang-format 格式化与检查脚本
│   ├── Profiling.cmake         # 性能剖析与保留帧指针配置
│   ├── Sanitizers.cmake        # ASan / UBSan 检查配置
│   └── StaticAnalyzers.cmake   # clang-tidy 静态分析配置
├── include/                    # 公共头文件
│   ├── base/                   # 基础设施（时间戳、线程缓存、不可拷贝基类、异步日志）
│   │   ├── AsyncLogging.h      # 异步双缓冲落盘引擎
│   │   ├── CurrentThread.h     # 线程 TID 缓存
│   │   ├── Logger.h            # 前端日志单例门面与流式格式化
│   │   ├── NonCopyable.h       # 不可拷贝基类
│   │   └── Timestamp.h         # 微秒级时间戳
│   ├── net/                    # 网络层
│   │   ├── Accepter.h          # 监听套接字 RAII 封装
│   │   ├── Buffer.h            # 自动扩容读写缓冲区
│   │   ├── Channel.h           # 事件通道封装
│   │   ├── EpollPoller.h       # epoll 多路复用器与异常熔断
│   │   ├── EventLoop.h         # 事件循环（定时器、任务队列、Sub-Reactor 自治）
│   │   ├── EventLoopThreadPool.h # Sub-Reactor 线程池与负载均衡
│   │   ├── TcpConnection.h     # TCP 连接四态状态机与双轨超时
│   │   ├── TimerQueue.h        # timerfd + 索引 4 叉最小堆定时器队列
│   │   └── TimerWheel.h        # 动态散列时间轮
│   ├── http/                   # HTTP 协议层
│   │   ├── HttpContext.h       # 流式零拷贝 HTTP 请求解析状态机
│   │   ├── HttpServer.h        # HTTP 服务器主体与停机协调
│   │   └── ServerConfig.h      # 全局配置类与 getopt_long 解析器
│   └── version.hpp.in          # 版本号模板（构建期生成）
├── src/                        # 核心库实现（LeanWebServer::core）
│   ├── base/                   # 基础设施实现（Timestamp.cpp, Logger.cpp, AsyncLogging.cpp）
│   ├── net/                    # 网络层实现
│   └── http/                   # HTTP 层实现（HttpContext.cpp, HttpServer.cpp, ServerConfig.cpp）
├── app/                        # 应用程序入口
│   └── main.cpp                # 启动流程、信号屏蔽与优雅停机
└── tests/                      # 测试套件
    ├── CMakeLists.txt          # GoogleTest 自动发现构建
    ├── test_timestamp.cpp      # 时间戳与不可拷贝测试
    ├── test_logger.cpp         # 异步日志与吞吐基准测试
    ├── test_timer.cpp          # 定时器与时间轮单元测试
    ├── test_integration_timeout.cpp # 超时集成、状态机与优雅停机测试
    ├── test_server_config.cpp  # 配置与命令行解析单元测试
    └── scripts/                # 集成验收与压测脚本
        ├── run_smoke.sh        # 冒烟测试（HTTP/1.1、400 Bad Request、HTTP/1.0）
        ├── run_shutdown.sh     # 优雅停机耗时、退出码与五阶段日志有序性校验
        ├── run_timeout.sh      # 空闲连接超时剔除验证
        └── gen_load.cpp        # 并发负载生成器
```

---

## 环境要求

| 项目       | 要求                                                    |
| :--------- | :------------------------------------------------------ |
| 操作系统   | Linux（支持 `epoll`、`timerfd`、`signalfd`、`eventfd`） |
| C++ 编译器 | `clang++`（推荐）或 `g++`，支持 C++20                   |
| 构建系统   | CMake ≥ 3.25，Ninja（推荐）或 Make                      |
| 可选依赖   | GoogleTest（未安装时通过 FetchContent 自动拉取）        |

---

## 快速上手

### 1. 开发构建与运行

```bash
# 配置 Debug 开发环境（默认启用测试构建，生成 build/dev）
cmake --preset dev

# 编译所有目标
cmake --build --preset dev

# 运行服务器（基于标准 getopt 选项，如指定端口与工作线程数，支持 -h/--help 查看完整选项）
./build/dev/app/lean_web_server -p 9008 -t 15

# 客户端测试（直连本地，避免代理环境变量干扰）
curl --noproxy "*" -i http://127.0.0.1:9008/
```

### 2. 运行自动化测试（CTest）

`dev` 预设默认开启测试，运行全部 68 个单元与集成测试：

```bash
ctest --preset dev --output-on-failure
```

### 3. 内存与未定义行为检查（ASan + UBSan）

在 AddressSanitizer 与 UndefinedBehaviorSanitizer 下编译并运行测试，检查内存泄漏、越界与未定义行为：

```bash
cmake --preset asan
cmake --build --preset asan
ctest --preset asan --output-on-failure
```

### 4. 运行集成测试脚本

`build/dev` 构建完成后，可直接运行配套脚本：

```bash
# 1. 冒烟测试（验证 HTTP/1.1 Keep-Alive、畸形 400 校验、HTTP/1.0 短连接）
bash tests/scripts/run_smoke.sh ./build/dev/app/lean_web_server

# 2. 优雅停机测试（验证信号通知、退出码 0、零 stderr 泄漏与五阶段停机日志严格有序）
bash tests/scripts/run_shutdown.sh ./build/dev/app/lean_web_server

# 3. 编译受控负载生成器并进行压力测试
clang++ -std=c++20 -O2 tests/scripts/gen_load.cpp -o tests/scripts/gen_load -lpthread
./build/dev/app/lean_web_server -p 9008 -t 4 &
SERVER_PID=$!
tests/scripts/gen_load 9008 4 2   # 4 线程压测 2 秒
kill -TERM $SERVER_PID
wait $SERVER_PID
```

### 5. 性能剖析与火焰图（perf 预设）

```bash
cmake --preset perf
cmake --build --preset perf

# 启动服务并采集调用栈数据
./build/perf/app/lean_web_server &
SERVER_PID=$!
perf record -F 99 -g -p $SERVER_PID -- sleep 30

# 生成火焰图（配合 FlameGraph 脚本）
perf script | ./FlameGraph/stackcollapse-perf.pl | ./FlameGraph/flamegraph.pl > flamegraph.svg
```

---

## 性能基准指标

测试环境：Intel Core i7-11700（8 核 16 线程），Linux x86_64，本地回环（`127.0.0.1:9006`）。以下指标均对应当前版本的可复现测试命令或脚本：

| 测试场景           | 测试口径与复现方式                                                                                             | 实测结果                                                     | 说明                                                                |
| :----------------- | :------------------------------------------------------------------------------------------------------------- | :----------------------------------------------------------- | :------------------------------------------------------------------ |
| HTTP 并发吞吐      | Release，15 IO 线程，`wrk -t8 -c10000 -d60s --latency`，Keep-Alive 固定轻量 HTML 响应，连续 6 轮               | **504,596 – 535,183 QPS**（6 轮均值 **514,581 QPS**）        | Avg 9.38–10.02 ms，P99 11.75–20.67 ms，传输 96.73–102.59 MB/s       |
| 异步日志后端吞吐   | Debug，`tests_logger --gtest_filter=LoggerTest.L_BENCH_Throughput`，4 线程写 100 万行 95B 日志，连续 3 轮      | **5,464,480 – 5,555,555 行/秒**（均值约 **551 万行/秒**）    | 4MB 双缓冲换手，写盘脱离前端锁                                      |
| 异步日志端到端吞吐 | Debug，`tests_logger --gtest_filter=LoggerTest.L_BENCH_EndToEndFrontend`，4 线程 `LOG_INFO` 100 万行，3 轮     | **3,831,417 – 3,921,568 行/秒**（均值约 **389 万行/秒**）    | 零堆分配 `Timestamp::format_to` + 免 4KB 栈清零 + `std::to_chars`   |
| 定时器吞吐         | Debug，`tests_net --gtest_filter=TimerTest.T9_AddCancelThroughput`，5 万次 `run_after` + 5 万次 `cancel`，3 轮 | **1,960,784 – 2,173,913 ops/秒**（均值约 **209 万 ops/秒**） | `CLOCK_MONOTONIC` `timerfd` + 索引 4 叉最小堆 + 惰性校准            |
| 优雅停机延迟       | Release，15 IO 线程，`bash tests/scripts/run_shutdown.sh ./build/release/app/lean_web_server`，连续 3 轮       | **1 ms**（3 轮均为 `1ms`，退出码 0）                         | 按脚本整数毫秒截断，16/16 个 `EventLoop` 有序退出，零 `stderr` 泄漏 |
| 内存与安全检查     | `ctest --preset asan`（ASan + UBSan）与 `ctest --preset dev`                                                   | **68/68 通过**                                               | 0 失败，无内存泄漏与未定义行为告警                                  |

### `wrk` 10,000 并发长连接 6 轮实测明细

命令：`wrk -t8 -c10000 -d60s --latency http://127.0.0.1:9006/`

| 轮次    | 总请求数（60s） |            QPS | Avg 延迟 |     P50 |      P90 |      P99 | Transfer/sec |
| :------ | --------------: | -------------: | -------: | ------: | -------: | -------: | -----------: |
| 第 1 轮 |      32,159,393 | **535,182.84** |  9.38 ms | 9.52 ms | 10.54 ms | 11.89 ms |  102.59 MB/s |
| 第 2 轮 |      30,575,862 | **508,845.40** |  9.89 ms | 9.81 ms | 11.26 ms | 19.13 ms |   97.54 MB/s |
| 第 3 轮 |      30,324,814 | **504,595.87** | 10.02 ms | 9.87 ms | 11.27 ms | 20.67 ms |   96.73 MB/s |
| 第 4 轮 |      30,379,101 | **505,452.01** |  9.96 ms | 9.89 ms | 11.16 ms | 19.77 ms |   96.89 MB/s |
| 第 5 轮 |      31,589,973 | **525,667.48** |  9.54 ms | 9.64 ms | 10.57 ms | 11.75 ms |  100.76 MB/s |
| 第 6 轮 |      30,514,797 | **507,744.19** |  9.91 ms | 9.83 ms | 11.19 ms | 19.08 ms |   97.33 MB/s |

---

## 构建选项速查

| 选项                                 | 默认值                   | 说明                                            |
| :----------------------------------- | :----------------------- | :---------------------------------------------- |
| `LEAN_WEB_SERVER_BUILD_APPS`         | 顶层 `ON`                | 构建可执行程序（`lean_web_server`）             |
| `LEAN_WEB_SERVER_BUILD_TESTS`        | 顶层 `ON`，`dev` 中 `ON` | 构建 GoogleTest 单元与集成测试套件              |
| `LEAN_WEB_SERVER_ENABLE_WARNINGS`    | `ON`                     | 启用编译器告警（`-Wall -Wextra ...`）           |
| `LEAN_WEB_SERVER_WARNINGS_AS_ERRORS` | `OFF`                    | 将告警视为编译错误（`-Werror`）                 |
| `LEAN_WEB_SERVER_ENABLE_SANITIZERS`  | `OFF`                    | 启用 ASan（地址检查）与 UBSan（未定义行为检查） |
| `LEAN_WEB_SERVER_ENABLE_PROFILING`   | `OFF`                    | 启用性能剖析选项（保留帧指针与调试符号）        |
| `LEAN_WEB_SERVER_ENABLE_CLANG_TIDY`  | `OFF`                    | 编译期执行 Clang-Tidy 静态分析                  |
| `LEAN_WEB_SERVER_ENABLE_CCACHE`      | 顶层 `ON`                | 启用 ccache 编译缓存（系统已安装时生效）        |
| `LEAN_WEB_SERVER_INSTALL`            | 顶层 `ON`                | 启用可执行文件最小化安装规则                    |

---

## 许可证

本项目采用 [Apache 2.0 许可证](LICENSE)。
