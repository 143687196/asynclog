# AsyncLog — C++17 高性能异步日志库

[![C++17](https://img.shields.io/badge/C%2B%2B-17-blue)](https://en.cppreference.com/w/cpp/17)
[![Linux](https://img.shields.io/badge/platform-Linux-brightgreen)]()
[![License](https://img.shields.io/badge/license-MIT-green)](LICENSE)

**纯标准库实现，零第三方依赖。** 从底层实现工作窃取线程池、固定内存池、双缓冲等基础组件，构建一个百万条/秒吞吐量的异步日志系统。适合 C++ 服务端开发学习、实习简历项目、或作为轻量级日志方案直接使用。

---

## 目录

- [快速开始](#快速开始)
- [核心特性](#核心特性)
- [架构概览](#架构概览)
- [使用指南](#使用指南)
- [编译与测试](#编译与测试)
- [性能](#性能)
- [模块详解](#模块详解)
- [项目结构](#项目结构)
- [参考资料](#参考资料)

---

## 快速开始

```bash
git clone <your-repo-url>
cd AsyncLog
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
make -j$(nproc)
./tests/async_log_test
```

**在你的项目中使用：**

```cmake
# CMakeLists.txt
add_subdirectory(path/to/AsyncLog)
target_link_libraries(your_app asynclog pthread)
```

```cpp
#include "asynclog/logger.h"

int main() {
    asynclog::Logger::instance().init({
        .log_dir   = "./logs",
        .base_name = "myapp",
        .level     = asynclog::LogLevel::DEBUG,
    });

    LOG_INFO("server started on port {}", 8080);
    LOG_DEBUG("received {} bytes from {}", 1024, "192.168.1.1");

    asynclog::Logger::instance().shutdown();
}
```

---

## 核心特性

### 异步非阻塞
业务线程将日志写入内存缓冲区后立即返回（~7μs/条），后台线程异步落盘。相比同步写盘（1-5ms/条），延迟降低 100-700 倍。

### 双缓冲（Double Buffering）
两个 256KB 缓冲区交替工作。前端写入时后端同时消费，仅在 swap 瞬间加锁（~100ns）。内部实现了**背压机制**——写满后阻塞等待而非丢弃日志。

### 通用工作窃取线程池（独立可复用）
N 个 Worker，每个拥有本地任务队列 + 全局队列。空闲 Worker 随机窃取其他 Worker 的队尾任务。渐进式休眠策略（自旋 → yield → 休眠）。对外接口：`submit(fn, args...) → std::future<T>`。

### 固定内存池（Slab Allocator）
4 档位（256B / 512B / 1KB / 4KB），空闲链表 O(1) 分配回收。总计预分配 ~960KB。超过 4KB 的对象回退到系统 `malloc`。使用自旋锁而非 `std::mutex`——临界区仅两条指针操作（~10ns）。

### 日志滚动切割
- **按大小**：文件超过阈值自动切割
- **按天**：跨天后自动切割
- 旧文件重命名为 `<base>_YYYY-MM-DD.log`，同名自动加序号

### 信号优雅退出
捕获 SIGINT / SIGTERM / SIGHUP → 原子标志位 → 消费完剩余日志 → 刷盘 → 安全关闭。信号处理函数只做 `atomic<bool>::store()`，绝不调非信号安全的函数。

### 5 级分级日志
`DEBUG < INFO < WARN < ERROR < FATAL`，运行时可通过 `set_level()` 动态切换，低于当前级别的日志零开销跳过。

---

## 架构概览

```
 调用线程(1~N)                  后台线程(1)
      │                              │
      │ LOG_INFO("user {}", name)    │
      ▼                              │
   Formatter                         │
   ({} 占位符 → 实际值)               │
      │                              │
      ▼                              │
   DoubleBuffer::Front               │
   (加锁 → memcpy → 偏移+len)        │
      │                              │
      │    ════ swap ════►  DoubleBuffer::Back
      │                              │
      │                         FileSink::write()
      │                         (批量落盘 + 切割)
      │                              │
      │                         signal_handler
      │                         (优雅退出)
```

**关键数据流：**
1. 业务线程格式化日志 → 写前端缓冲区（~100ns）
2. 前端满 80% → swap → 唤醒后端
3. 后端读出整块（~256KB）→ 一次性 `fwrite` 到磁盘
4. 定期检查文件大小和日期 → 必要时切割归档

---

## 使用指南

### 初始化

```cpp
asynclog::Logger::Config cfg;
cfg.log_dir          = "./logs";        // 日志目录
cfg.base_name        = "myapp";         // 文件名前缀
cfg.level            = asynclog::LogLevel::DEBUG;
cfg.buffer_size      = 256 * 1024;      // 双缓冲单块大小（256KB）
cfg.max_file_size    = 100 * 1024 * 1024; // 切割阈值（100MB）
cfg.flush_interval_ms = 500;            // 后端超时唤醒间隔
asynclog::Logger::instance().init(cfg);
```

### 各级日志

```cpp
LOG_DEBUG("received {} bytes from {}", n, ip);           // 开发调试
LOG_INFO("server started on port {}", port);              // 正常运行
LOG_WARN("memory used {}%, threshold approach", pct);      // 警告
LOG_ERROR("failed to open file: {} (errno={})", f, err);  // 错误
LOG_FATAL("database connection lost");                    // 致命
```

### 运行时控制

```cpp
// 生产环境只输出 WARN 以上
Logger::instance().set_level(LogLevel::WARN);
// 此时 LOG_DEBUG 和 LOG_INFO 完全跳过，参数不参与求值
```

### 退出

```cpp
// 程序退出前调用，确保所有日志落盘
Logger::instance().shutdown();
// 或者依赖析构函数自动处理（不推荐——析构顺序不确定）
```

### 完整示例

```cpp
#include "asynclog/logger.h"

int main() {
    asynclog::Logger::instance().init({
        .log_dir = "./logs", .base_name = "app"
    });

    LOG_INFO("application started");

    // ... 业务逻辑，任意线程任意位置打日志 ...

    // Ctrl+C 或 kill 时会自动优雅退出
    // 也可手动调用：
    asynclog::Logger::instance().shutdown();
}
```

---

## 编译与测试

### 依赖

- **CMake** ≥ 3.12
- **GCC** ≥ 7 或 **Clang** ≥ 5
- **Linux**（使用了 POSIX 信号和 `gettimeofday`）
- 无需任何第三方库，仅链接 `pthread`

### 构建

```bash
# Release（推荐）
cmake .. -DCMAKE_BUILD_TYPE=Release

# Debug（含 AddressSanitizer）
cmake .. -DCMAKE_BUILD_TYPE=Debug
```

### 并发压力测试

```
=== AsyncLog Concurrent Test ===
Threads: 8 | Msg/thread: 100000 | Total: 800000

Written: 800000 in 0.73s
Draining backend...
Shutdown done.

=== Verification ===
Expected: 800001 | Actual: 800001  [PASS]
Malformed: 0                      [PASS]
Levels: D=199763 I=199337 W=200080 E=200821
Throughput: 1092896 msg/s

=== ALL TESTS PASSED ===
```

---

## 性能

| 指标 | 数值 | 说明 |
|------|------|------|
| 吞吐量 | **> 1,000,000 条/秒** | 8 线程并发，单后端线程 |
| 写入延迟 | ~7 μs/条 | 纯内存操作，不含磁盘 I/O |
| 内存占用 | ~1.5 MB | MemPool 960KB + DoubleBuffer 512KB |
| 数据完整性 | 100%（800K 条测试） | 0 丢失，0 损坏 |
| 并发安全 | 8 线程 × 5 轮连续通过 | 无死锁，无竞态 |

**吞吐量瓶颈分析：**

| 阶段 | 耗时 | 占比 |
|------|------|------|
| 格式化（format） | ~500ns | 7% |
| 写缓冲区（memcpy） | ~100ns | 1.5% |
| 后端写盘（fwrite） | ~50μs/批 | —（异步） |
| **总业务延迟** | **~7μs** | — |

真正的瓶颈在后端文件 I/O。但因为是异步的，**业务线程完全感知不到磁盘延迟**。

---

## 模块详解

### 1. Formatter（formatter.h, 188 行）

`{}` 占位符格式化。变参模板递归展开，每次处理一对 `{}`。支持 `{{` 和 `}}` 转义。类型适配用 SFINAE（`enable_if_t` 在编译期选择正确的 `append_value` 重载）。

### 2. MemPool（mem_pool.h/cpp, 365 行）

固定大小内存池。用侵入式链表（空闲块的前 8 字节复用为 next 指针）串联空闲块。自旋锁保护临界区（10ns vs mutex 的 100ns）。MultiPool 按请求大小路由到合适的档位。

### 3. FileSink（file_sink.h/cpp, 332 行）

文件输出与日志切割。TRUNC 模式打开文件（每次启动全新开始）。切割流程：flush → close → rename → open_new。支持 Windows/POSIX 跨平台兼容。

### 4. DoubleBuffer（double_buffer.h, 181 行）

双缓冲核心。两个对齐到 64 字节（避免 false sharing）的缓冲区。`do_swap()` 在交换前后端前等待后端消费完（背压）。`clear_back()` 主动唤醒等待 swap 的生产者。

### 5. ThreadPool（thread_pool.h/cpp, 513 行）

通用工作窃取线程池。三级任务获取：本地队头（无锁）→ 全局队列（加锁）→ 随机窃取队尾（只锁受害者）。渐进休眠：32 次自旋 → 224 次 yield → condition_variable。对外返回 `std::future<T>`。

### 6. Logger（logger.h/cpp, 522 行）

总调度层。单例（Meyer's Singleton，C++11 线程安全）。后端消费循环：wait_for → 消费 back buffer → 写盘 → 检查退出。时间戳用 `gettimeofday()` 获取毫秒精度。

---

## 项目结构

```
AsyncLog/
├── CMakeLists.txt
├── README.md
├── .gitignore
├── docs/
│   ├── design.md              # 详细设计文档（含概念科普）
│   └── devlog.md              # 开发过程记录（含 Bug 分析）
├── include/asynclog/
│   ├── logger.h               # 单例 Logger + 5 级日志宏
│   ├── thread_pool.h          # 通用工作窃取线程池
│   ├── mem_pool.h             # 固定内存池（4 档位 Slab）
│   ├── double_buffer.h        # 双缓冲 + 背压同步
│   ├── file_sink.h            # 文件输出 + 按天/大小切割
│   └── formatter.h            # {} 占位符格式化（header-only）
├── src/
│   ├── logger.cpp             # 后端消费循环 + 信号处理
│   ├── thread_pool.cpp        # Worker 主循环 + 窃取逻辑
│   ├── mem_pool.cpp           # 空闲链表 O(1) 分配/回收
│   ├── file_sink.cpp          # 写盘 / 切割 / 文件重命名
│   └── formatter.cpp          # Header-only 占位
└── tests/
    ├── CMakeLists.txt
    └── concurrent_test.cpp    # 800K 条并发压力测试
```

---

## 参考资料

- [spdlog](https://github.com/gabime/spdlog) — 工业级 C++ 日志库，本项目 API 风格参考
- [Java ForkJoinPool](https://docs.oracle.com/javase/8/docs/api/java/util/concurrent/ForkJoinPool.html) — 工作窃取调度器原型的参考
- [Linux signal safety](https://man7.org/linux/man-pages/man7/signal-safety.7.html) — 异步信号安全函数列表
- [jemalloc](https://jemalloc.net/) — 工业级内存分配器设计参考

---

> **注：** 这是一个学习型项目，核心价值在于亲手实现底层组件来理解它们的工作原理。生产环境请使用 spdlog/g3log 等经过充分验证的成熟方案。
