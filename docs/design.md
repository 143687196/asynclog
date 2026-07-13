# AsyncLog 异步日志库 — 设计文档

> 一个独立、完整的 Linux C++17 异步日志库，纯标准库实现，无第三方依赖。

---

## 目录

1. [项目背景](#1-项目背景)
2. [概念科普](#2-概念科普)
3. [整体架构](#3-整体架构)
4. [模块设计](#4-模块设计)
   - [4.1 Formatter — {} 格式化器](#41-formatter--格式化器)
   - [4.2 MemPool — 固定内存池](#42-mempool--固定内存池)
   - [4.3 FileSink — 文件输出与滚动切割](#43-filesink--文件输出与滚动切割)
   - [4.4 DoubleBuffer — 双缓冲](#44-doublebuffer--双缓冲)
   - [4.5 ThreadPool — 工作窃取线程池](#45-threadpool--工作窃取线程池)
   - [4.6 Logger — 单例与后端消费循环](#46-logger--单例与后端消费循环)
5. [并发测试方案](#5-并发测试方案)
6. [面试问答](#6-面试问答)
7. [实际代码统计](#7-实际代码统计)

---

## 1. 项目背景

### 1.1 同步日志的问题

传统同步日志：
```
业务线程 → 格式化 → fwrite() → 等待磁盘 → 返回
                              ↑
                     这里可能耗时 1-5 毫秒
```

在高并发服务（如聊天室、HTTP 服务器）中，日志是最频繁的磁盘 I/O 操作。每条日志都阻塞当前线程等待磁盘，直接拖慢所有业务。

### 1.2 异步日志的思路

```
业务线程：  格式化 → 放入内存缓冲区 → 立即返回（微秒级）
后台线程：  从缓冲区取数据 → 批量 write() → 落盘
```

打个比方：去餐厅点餐，把订单给前台就可以回去坐着等。前台 = 缓冲区，厨房 = 后台线程。

### 1.3 本项目解决的问题

| 问题 | 解决方案 | 对应模块 |
|------|---------|---------|
| 业务线程被磁盘 I/O 阻塞 | 异步架构 | Logger + DoubleBuffer |
| 单条写盘系统调用开销大 | 批量刷盘：攒够 256KB 一次写 | DoubleBuffer |
| 多线程并发写数据竞争 | 写锁序列化（临界区 ~100ns） | DoubleBuffer |
| 内存分配成为新瓶颈 | 预分配固定块 + 空闲链表 O(1) | MemPool |
| 日志文件无限变大 | 按天 / 按大小自动切割 | FileSink |
| kill/Ctrl+C 丢日志 | 信号捕获 → 消费完剩余 → 退出 | Logger 信号处理 |

---

## 2. 概念科普

### 2.1 双缓冲

**问题**：一个缓冲区被多线程读写 → 必须加锁 → 锁是性能杀手。

**方案**：两块缓冲区。业务线程写 A，后台线程读 B。A 满了就 swap，通知后台来处理。swap 的瞬间才加锁（纳秒级）。

```
  业务线程写 Front          后台线程读 Back
      ↓                         ↓
  ┌─────────┐    swap     ┌─────────┐
  │ Buffer A │ ←────────→ │ Buffer B │
  └─────────┘              └─────────┘
```

**注意**：第一版设计尝试用 `fetch_add` 做无锁多生产者写，遇到了 "stale buffer" 竞态（详见 4.4 节），最终改为轻量写锁方案。虽然多了一层锁，但临界区只有 ~100ns，在日志场景中完全可以接受。

### 2.2 工作窃取线程池

**问题**：频繁创建/销毁线程开销大（内核分配栈、初始化 PCB）。

**方案**：预创建 N 个线程，常驻内存，来任务就分配。

**"窃取"**：每个 Worker 有本地队列。自己的任务放自己队列（无锁）。空闲的 Worker 从别人的队尾"偷"任务。自己和偷的人操作不同端，几乎无竞争。

**本项目中的实际使用**：后端写日志只需要 1 条线程，不需要线程池。但 ThreadPool 被设计为**独立通用组件**，可以脱离日志系统在任何需要并行执行的地方使用。

### 2.3 固定内存池

**问题**：`new`/`delete` 是通用分配器，内部逻辑复杂。高频分配小块内存 → 耗时不可预测 + 内存碎片。

**方案**：预分配一大块连续内存，切成固定大小块，用空闲链表串联。`allocate()` 从链表头摘一块（O(1)），`deallocate()` 插回链表头（O(1)）。纯用户态操作，零系统调用。

**多档位**：日志消息大小不一，单一块尺寸会浪费。4 个档位（256B / 512B / 1KB / 4KB），分配时选"能装下的最小块"。

### 2.4 日志滚动切割

**问题**：不切割，日志文件无限变大（几十 GB），打不开。

**方案**：两个触发条件：
- 文件超过 N 字节 → 切
- 日期变了（过了午夜）→ 切

切割时：`flush → close → rename("myapp.log" → "myapp_2026-07-13.log") → open_new`。同名已存在就加序号 `.1.log`。

### 2.5 信号优雅退出

**问题**：Ctrl+C / kill 时程序立刻终止 → 内存缓冲区里的日志丢了。

**方案**：信号处理函数只做 `atomic<bool>::store(false)`。后端循环检测到这个标志 → 消费完所有剩余日志 → 刷盘 → 退盘。

**为什么不能做更多？** POSIX 规定信号处理函数只能调"异步信号安全"的函数。`printf`、`malloc`、`std::cout`、加锁 → 都不安全。如果在持锁时被信号中断，信号处理函数再拿同一把锁 → 死锁。

---

## 3. 整体架构

### 3.1 数据流

```
  调用线程 (1..N)                       后台线程 (1)
       │                                     │
       │ LOG_INFO("user {} login", name)      │
       ▼                                     │
    Formatter::format()                       │
    ({} 占位符 → 实际值)                      │
       │                                     │
       ▼                                     │
    Logger::log()                             │
    (组装: 时间戳 + 级别 + 文件:行 + 消息)     │
       │                                     │
       ▼                                     │
    DoubleBuffer::write()                     │
    (加写锁 → memcpy → 更新偏移)              │
       │                                     │
       │  ════ swap ════►  DoubleBuffer::Back
       │                                     │
       │                                FileSink::write()
       │                                (批量落盘 + 切割检查)
       │                                     │
       │                                signal_handler
       │                                (优雅退出)
```

### 3.2 组件依赖

```
Logger (单例总调度)
  ├── Formatter      ({} 占位符解析)
  ├── DoubleBuffer   (双缓冲读写分离)
  ├── FileSink       (文件写盘 + 切割)
  └── SignalHandler  (信号捕获 + 原子标志)

MemPool   — 独立，当前未被 Logger 主动使用（预留用于 LogNode 分配）
ThreadPool — 独立通用组件，日志后端不需要它，可脱离日志系统复用
```

**设计说明**：MemPool 和 ThreadPool 是独立组件。MemPool 目前内置于 Logger 但未主动调用——日志字符串用 `std::string` 在栈上分配，不需要从池取。ThreadPool 完全不参与日志处理，它的存在是为了证明"我能写一个通用线程池"。

### 3.3 生命周期

```
[程序启动]
    │
    ▼
Logger::instance().init(cfg)
    ├── 创建 DoubleBuffer (256KB × 2)
    ├── 创建 FileSink (打开日志文件, TRUNC 模式)
    ├── 注册 SIGINT / SIGTERM
    └── 启动后端线程
    │
    ▼
[正常运行] 业务线程打日志…日志写入前端缓冲区 → 满 80% swap → 后端落盘…
    │
    ▼
Ctrl+C / kill
    │
    ▼
signal_handler: g_running = false  (原子操作, 唯一做的事)
    │
    ▼
后端循环检测 !g_running
    → try_swap() 强制交换前端残留数据
    → 消费后端缓冲区
    → both_empty() → break
    │
    ▼
FileSink::flush() + close()
    │
    ▼
[程序退出]
```

---

## 4. 模块设计

### 4.1 Formatter — {} 格式化器

**文件**：`include/asynclog/formatter.h`（188 行）

**职责**：把 `"user {} login from {}"` + 参数变成 `"user alice login from 192.168.1.1"`。

**实现方式**：变参模板 + 递归展开。

```
算法：
1. 在 fmt 中逐字符扫描找 "{}"
2. "{}" 之前的内容 → 原样追加到输出
3. 当前参数 → 转字符串追加（替换 "{}"）
4. fmt 前进 2（跳过 "{}"），递归处理剩余参数
5. 递归终止（无参数）：剩余 fmt 原样追加
```

**类型转换**：通过 SFINAE（`std::enable_if_t`）在编译期选择正确的重载：

| 参数类型 | 转换方式 |
|---------|---------|
| `int`, `long`, `double` 等算术类型 | `std::to_string()` |
| `const char*`, `std::string` | 直接追加 |
| `bool` | `"true"` / `"false"` |
| `char` | 单字符追加 |
| 指针 | `snprintf("%p")` 格式化为 `0x...` |

**支持特性**：
- `{{` → 输出 `{`
- `}}` → 输出 `}`
- 参数多于 `{}` → 忽略多余参数
- `{}` 多于参数 → 保留原文 `{}`

**设计决策 — 为什么用递归而不是折叠表达式？**

C++17 折叠表达式 `(out += ... += args)` 更简洁，但不能在每个参数展开时同步扫描格式字符串。递归展开自然地把"一段 fmt + 一个参数"耦合在一起。

### 4.2 MemPool — 固定内存池

**文件**：`include/asynclog/mem_pool.h`（186 行）+ `src/mem_pool.cpp`（179 行）

**职责**：O(1) 分配/回收固定大小内存块，避免频繁 malloc 导致的内存碎片。

**实现方式**：

1. `std::malloc` 申请一整块连续内存（例如 64KB）
2. 切成 N 个 block_size 小块
3. 用**侵入式链表**串联空闲块：每个空闲块的前 8 字节存放 `next` 指针
4. 分配：从链表头摘下一块（2 条指针赋值）
5. 回收：插回链表头（2 条指针赋值）

```
预分配:  ┌────┬────┬────┬────┬────┬────┬────┬────┐
         │ B0 │ B1 │ B2 │ B3 │ B4 │ B5 │ B6 │ B7 │
         └────┴────┴────┴────┴────┴────┴────┴────┘

空闲链表: head → B0 → B2 → B5 → NULL
          B0 被分配 → head → B2 → B5 → NULL
          B0 被释放 → head → B0 → B2 → B5 → NULL
```

**锁的选择 — 自旋锁 vs mutex**：

临界区只有 2 条指针赋值（~10ns）。`std::mutex` 在最坏情况下会通过 futex 系统调用陷入内核态（~100ns）。用 `std::atomic_flag` 实现自旋锁：

```cpp
void spin_lock() noexcept {
    while (lock_.test_and_set(std::memory_order_acquire)) {
        // CPU 空转，等待锁释放
    }
}
```

只有临界区极短（< 100ns）的场景适合自旋锁。本项目恰好满足。

**多档位 MultiPool**：

| 档位 | 块大小 | 块数 | 总内存 | 适用场景 |
|------|--------|------|--------|---------|
| Pool_256 | 256B | 256 | 64KB | 短日志、元数据 |
| Pool_512 | 512B | 256 | 128KB | 普通日志（最多） |
| Pool_1K | 1KB | 256 | 256KB | 较长日志 |
| Pool_4K | 4KB | 128 | 512KB | 超长日志 |

总计预分配 ~960KB。超过 4KB 的请求回退到 `std::malloc`。

**当前使用状态**：MemPool 已集成在 `MultiPool` 中，但日志字符串使用栈上的 `std::string`，当前未主动调用。它作为"未来优化"（分配 LogNode 时用）和"可展示组件"存在。

### 4.3 FileSink — 文件输出与滚动切割

**文件**：`include/asynclog/file_sink.h`（123 行）+ `src/file_sink.cpp`（209 行）

**职责**：日志文件写入、按天/大小切割、旧文件归档。

**实现方式**：

1. `open_new_file()`：以 `std::ios::trunc` 模式打开（每次 init 全新开始）
2. `write()`：写之前调 `should_roll()` 检查切割条件
3. `do_roll()`：flush → close → rename → open_new
4. `close()`：在程序退出或切割时关闭文件

**切割条件**：
```
should_roll():
    if (current_file_size >= max_file_size):   → true (按大小)
    if (daily_roll && today != file_create_day): → true (按天)
    return false
```

**切割流程**：
```
do_roll():
    1. flush()                          // 刷盘
    2. close()                          // 关旧文件
    3. seq = 0                          // 找可用编号
    4. while exists(roll_name(seq)): seq++
    5. rename("myapp.log", "myapp_2026-07-13.1.log")
    6. open_new_file()                  // 创建新 myapp.log
```

**文件名规则**：
```
当前写入:   ./logs/myapp.log
历史归档:   ./logs/myapp_2026-07-13.log       (按天)
           ./logs/myapp_2026-07-13.1.log       (同一天多次切)
```

**跨平台兼容**：

| POSIX API | Windows 替代 | 处理方式 |
|-----------|-------------|---------|
| `mkdir(path, mode)` | `_mkdir(path)` | `#ifdef _WIN32` |
| `localtime_r()` | `localtime_s()` | 宏映射 |
| `gettimeofday()` | `GetLocalTime()` | `#ifdef _WIN32` 分支 |

**重要设计决策 — TRUNC 而非 APPEND**：

第一版用 `std::ios::app`（追加模式）。这导致每次运行追加到旧文件，文件越来越大，第一条日志就触发切割。切割空窗期（close → rename → open_new）数据被静默丢弃。

修复为 `std::ios::trunc`（覆盖模式）。每次 init 创建全新日志文件。旧数据已在切割时归档，不会丢失。

### 4.4 DoubleBuffer — 双缓冲

**文件**：`include/asynclog/double_buffer.h`（181 行）

**职责**：异步日志的核心——多生产者写入前端缓冲区，单消费者从后端读取，swap 时切换身份。

**数据结构**：

```cpp
class DoubleBuffer {
    struct alignas(64) Buffer {   // 64 字节对齐，避免 false sharing
        std::vector<char> data;   // 实际数据
        std::atomic<size_t> size; // 当前写入偏移
        size_t capacity;
    };
    Buffer buffers_[2];
    std::atomic<int> front_idx_{0};  // 当前前端索引
    std::mutex write_mtx_;           // 写锁
    std::mutex swap_mtx_;            // swap 同步锁
    std::condition_variable cv_;     // 前后端通知
};
```

**写入路径**：

```
write(data, len):
    lock(write_mtx_)                    // 序列化所有写操作
    idx = front_idx_.load()
    offset = front.size.load()
    if (offset + len > capacity):
        do_swap()                       // 换一块空缓冲区
        idx = new_front_idx
        offset = 0
    memcpy(front.data + offset, data)   // 拷入数据
    front.size = offset + len
    if (offset + len >= threshold):
        do_swap()                       // 超过阈值，触发 swap
    unlock(write_mtx_)
```

**swap 与背压**：

```
do_swap():
    lock(swap_mtx_)
    // 背压：等待后端消费完旧 back buffer
    cv_.wait(swap_mtx_, [&] { return back_buffer.empty(); })
    // 交换前后端身份
    front_idx_.store(1 - old)
    cv_.notify_one()  // 唤醒后端线程
    unlock(swap_mtx_)
```

**设计演进 — 从无锁到轻量锁**：

**第一版（有 Bug）**：使用 `fetch_add` 做无锁多生产者并行写入。

```cpp
// 第一版（已废弃）
size_t offset = front.size.fetch_add(len);  // 原子预留空间
memcpy(front.data + offset, data, len);      // 并行写入不同偏移
```

Bug：线程 A 在 buffer[0] 上用 `fetch_add` 预留空间后，swap 发生，buffer[0] 变为 back buffer。线程 A 仍往 buffer[0] 写入 → 与正在读 buffer[0] 的后端线程冲突 → 数据损坏。

**根因**：`fetch_add` 能原子地获取偏移，但无法保证"在 memcpy 完成前，buffer 身份不变"。这是 TOCTOU 竞态（Time-Of-Check-Time-Of-Use）。

**第二版（当前实现）**：用 `write_mtx_` 轻量锁序列化所有写操作。

| 指标 | fetch_add 无锁 | write_mtx_ 轻量锁 |
|------|---------------|-------------------|
| 单次写入延迟 | ~20ns | ~100ns |
| 并发度 | 完美并行 | 串行 |
| 正确性 | ❌ Stale buffer 竞态 | ✅ 正确 |

100ns 的延迟在日志场景中毫无感觉（真正的瓶颈是毫秒级的磁盘 I/O）。**"正确但稍慢"远好于"快但有 Bug"。**

**缓存行对齐**：

`alignas(64)` 确保两个 Buffer 落在不同 CPU 缓存行，消除 False Sharing（两个核心操作不同变量，却因为共享同一缓存行而互相失效）。

### 4.5 ThreadPool — 工作窃取线程池

**文件**：`include/asynclog/thread_pool.h`（254 行）+ `src/thread_pool.cpp`（259 行）

**职责**：通用线程池，支持任务提交、异步执行、结果获取。独立于日志系统，可单独复用。

**类结构**：

```cpp
class ThreadPool {
    struct Worker {
        std::thread thread;
        std::deque<std::function<void()>> local_queue;  // 本地任务队列
        std::mutex mtx;           // 仅在窃取时加锁
        size_t idle_count = 0;    // 连续空闲计数
    };
    std::vector<std::unique_ptr<Worker>> workers_;
    std::deque<std::function<void()>> global_queue_;     // 全局队列
    mutable std::mutex global_mtx_;
    std::atomic<bool> running_{true};
    std::condition_variable cv_;
};
```

**Worker 主循环**（三级任务获取优先级）：

```
worker_loop(worker_id):
    while (running_):
        // 优先级 1：从本地队列队头取（无锁）
        if (try_pop_local()):    执行任务; continue

        // 优先级 2：从全局队列取（加锁）
        if (try_pop_global()):   执行任务; continue

        // 优先级 3：随机偷别人的队尾
        if (try_steal()):        执行任务; continue

        // 全空：渐进休眠
        idle_count++
        if (idle_count < 32):      纯自旋（低延迟）
        elif (idle_count < 256):   sched_yield（省电）
        else:                      cv_.wait_for(1ms)（休眠）
```

**窃取算法**：

```
try_steal(thief_id):
    victim = workers_[random(0, N-1)]   // 随机选
    if (victim == self): 换一个
    lock(victim.mtx)                     // 只锁受害者
    task = victim.local_queue.back()    // 从队尾偷
    victim.local_queue.pop_back()
    unlock(victim.mtx)
```

**为什么从队尾偷？** 自己从队头取（FIFO），别人从队尾偷（LIFO）。单任务时取和偷操作不同位置，完全无锁冲突。这是 Java ForkJoinPool 的经典设计。

**为什么随机选 victim？** 轮询会让多个小偷同时盯同一个目标 → 锁竞争。随机分散压力。

**submit 接口**：

```cpp
template<typename F, typename... Args>
auto submit(F&& f, Args&&... args) -> std::future<decltype(f(args...))> {
    auto task = std::make_shared<std::packaged_task<ReturnType()>>(
        std::bind(std::forward<F>(f), std::forward<Args>(args)...)
    );
    auto future = task->get_future();
    // 包装成 void() → 放入全局队列 → 唤醒 worker
    global_queue_.push_back([task] { (*task)(); });
    cv_.notify_one();
    return future;
}
```

**为什么用 `std::packaged_task` + `std::future`？** 调用者可以选择：
- `future.get()` 阻塞等待结果
- 直接丢弃 future，fire-and-forget
- 用 `future.wait_for()` 超时等待

通用线程池应该提供这项能力，即使当前日志场景只用了 fire-and-forget。

**当前使用状态**：ThreadPool 在 Logger 中未被使用。日志后端只需要单条线程。它作为**独立可复用组件**存在——可以直接拿到其他项目中使用。

### 4.6 Logger — 单例与后端消费循环

**文件**：`include/asynclog/logger.h`（305 行）+ `src/logger.cpp`（217 行）

**职责**：将所有模块串联为完整的日志系统。单例模式 + 后端线程管理 + 信号处理。

**单例 — Meyer's Singleton**：

```cpp
static Logger& instance() {
    static Logger s_instance;  // C++11 保证线程安全初始化
    return s_instance;
}
```

C++11 起，函数内 static 局部变量的初始化是线程安全的：多个线程同时首次进入 `instance()`，只有一个执行构造，其余阻塞等待。

**对外 API — 日志宏**：

```cpp
#define LOG_INFO(fmt, ...)
    do {
        if (Logger::instance().level() <= LogLevel::INFO)
            Logger::instance().log(LogLevel::INFO, __FILE__, __LINE__, fmt, ##__VA_ARGS__);
    } while(0)
```

设计要点：
- 级别检查在宏内 → 不满足级别的日志完全不执行（参数不求值，零开销）
- `do {} while(0)` → 确保宏在任何控制流上下文中都是一个语句
- `##__VA_ARGS__` → GCC/Clang 的 GNU 扩展，处理零参数情况
- `__FILE__` / `__LINE__` → 预处理器自动替换为调用位置

**核心 — log() 模板方法**：

```cpp
template<typename... Args>
void Logger::log(LogLevel lvl, const char* file, int line,
                 const char* fmt, Args&&... args) {
    // 1. {} 占位符 → 实际字符串
    std::string msg = format(fmt, std::forward<Args>(args)...);

    // 2. 组装完整日志行: [时间戳] [级别] 文件:行号 消息
    std::string full_log;
    append_timestamp(full_log);  // "[2026-07-13 14:30:05.123] "
    full_log += "[" + level_str + "] ";
    full_log += file + ":" + std::to_string(line) + "  ";
    full_log += msg + '\n';

    // 3. 写入双缓冲前端
    double_buffer_->write(full_log.data(), full_log.size());
}
```

**后端消费循环**：

```
backend_loop():
    while (true):
        wait_for(flush_interval_ms)  // 等待数据或超时

        back = back_buffer()
        if (back 有数据):
            file_sink.write(back.data, back.size)
            clear_back()

        if (!is_running()):          // 收到退出信号
            try_swap()               // 强制交换前端残留
            再次消费 back
            if (both_empty()): break // 确认全部清空

    file_sink.flush()
```

**信号处理**：

```cpp
// 信号处理函数：只做原子写，绝不调非信号安全的函数
static void handler(int) {
    g_running.store(false, std::memory_order_release);
}

// 注册
struct sigaction sa;
sa.sa_handler = handler;
sigaction(SIGINT,  &sa, nullptr);   // Ctrl+C
sigaction(SIGTERM, &sa, nullptr);   // kill
```

**关键设计 — 为什么退出条件是 `!is_running() && both_empty()` 而非仅 `!is_running()`？**

收到退出信号后，front buffer 中可能还有未达到 swap 阈值的数据（最后几千条日志）。仅检查 `!is_running()` 会导致这些数据丢失。`both_empty()` 确保两端缓冲区都被消费干净。

**时间戳 — 毫秒精度**：

`gettimeofday()` 提供微秒精度，格式化为 `[2026-07-13 14:30:05.123]`。比 `time()` 的秒精度更适合日志场景。

---

## 5. 并发测试方案

### 5.1 测试设计

```
场景: 8 线程 × 100,000 条 = 800,000 条日志
  - 随机级别 (DEBUG/INFO/WARN/ERROR, 各约 25%)
  - 随机参数 (用户 ID, IP 地址, 端口号, 会话时长)
  - 每条消息约 60-120 字节
  - 不同格式字符串 (3/5/3/8 个 {} 占位符)

验证:
  1. 总行数 = 800,001 (含一条 init 日志)
  2. 0 行格式损坏 (每行必须以 [YYYY-MM-DD HH:MM:SS.mmm] 开头)
  3. 级别分布合理 (各约 200,000)
  4. 连续 5 次运行全部 PASS (排除偶发竞态)

环境:
  - Linux, GCC 13.3.0
  - Release 构建 (-O2 -DNDEBUG)
  - 缓冲区 256KB, flush 间隔 100ms
```

### 5.2 实际测试结果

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

5 次连续运行全部 PASS，吞吐量稳定在 107-114 万条/秒。

---

## 6. 面试问答

> 如果把 AsyncLog 写在简历上，以下是面试官最可能追问的问题。每个问题都配有完整的回答思路。

---

### Q1: 异步日志为什么比同步快？什么场景下同步反而更好？

**回答要点**：

异步快的原因是**把磁盘 I/O 从业务线程剥离**。同步日志每条都阻塞等 `fwrite()` 返回（1-5ms），异步只需 `memcpy` 到内存缓冲区（~100ns），快 100-700 倍。

同步反而更好的场景：
- **调试崩溃**：程序 crash 时异步队列里的日志可能还没落盘，丢失了最有价值的最后几行。同步日志 crash 前最后一条一定在文件里。
- **极低延迟系统**：异步的 condition_variable 唤醒有调度延迟（几十微秒），同步直接写盘确定性更高。
- **单线程简单程序**：异步的设计复杂度不值得。

**本项目如何处理 crash 场景**：信号处理 + `shutdown()` 强制 swap + 消费残留 → 尽可能减少丢失。但 SIGKILL（kill -9）无法捕获，此时任何异步日志都得丢。

---

### Q2: 双缓冲和环形队列哪个更适合日志？你的 DoubleBuffer 经历了两版设计，分别遇到什么问题？

**回答要点**：

**适用性对比**：

| | 双缓冲 (Double Buffer) | 环形队列 (Ring Buffer) |
|------|------|------|
| 写入粒度 | 批量（256KB 整块） | 单条 |
| 变长消息支持 | 自然（memcpy 到连续空间） | 需分片或预分配最大空间 |
| 系统调用次数 | 少（320 次 swap → 320 次 write） | 多（每条入一次队） |
| 并发模型 | 批量读，适合多生产者 | SPSC 完美，MPSC 复杂 |

日志的本质是"攒一大块再写"——双缓冲更自然。

**第一版（fetch_add 无锁）失败经历**：

用 `fetch_add` 原子操作在多线程间分配偏移量，并行 memcpy。看起来"无锁且完美并行"，但存在** stale buffer 竞态**——线程 A 在 buffer[0] 上预留空间后，swap 把 buffer[0] 变成了 back buffer，线程 A 仍往里面写 → 与后端消费冲突 → 数据损坏。

这个 Bug 教我：**原子操作不等于线程安全。操作的时序和上下文同样重要。**

**第二版（write_mtx_ 轻量锁）**：

序列化写入，每条 ~100ns。看似退步，但正确性 100%。100ns 在毫秒级的磁盘 I/O 面前毫无影响。**性能优化的第一步永远是做对，第二步才是做快。**

---

### Q3: DoubleBuffer 的背压机制是什么？为什么要背压？

**回答要点**：

如果生产者（写线程）比消费者（后端线程）快，前端 buffer 会不断被写满 → swap → 写满新前端 → 再 swap。但后端可能还没消费完上一块。此时 `do_swap()` 在条件变量上等待后端清空旧 back buffer 才能继续 swap。**这就是背压——生产者被消费者节奏拖慢**。

**为什么要背压？** 因为没有背压的话，只能丢数据——前端写满了，后端还没消费完旧数据，swap 不能做，新数据无处可写。日志系统**可以慢，不能丢**。

**生产级扩展**：可以加一个"溢出策略"——写满后丢弃新日志而非阻塞，用于允许丢少量日志换取低延迟的场景。

---

### Q4: 工作窃取线程池中，为什么从队尾窃取？什么时候窃取会失败？

**回答要点**：

自己从队头取（pop_front），别人从队尾偷（pop_back）。这样当队列只有一个任务时，取和偷操作不同元素——完全无锁冲突。这是 Java ForkJoinPool 和 C++ Taskflow 的经典设计。

窃取失败发生在：
1. 所有 Worker 的本地队列都为空 + 全局队列也为空 → 没任务可偷
2. 连续失败后进入休眠，等新任务被 submit 时由 `cv_.notify_one()` 唤醒

**本项目中的窃取几乎不会触发**——因为日志不需要线程池，ThreadPool 是作为独立通用组件存在的。

---

### Q5: 为什么 MemPool 用自旋锁而 DoubleBuffer 用 std::mutex？

**回答要点**：

| | 自旋锁 (MemPool) | std::mutex (DoubleBuffer) |
|------|------|------|
| 临界区长度 | ~10ns（两条指针赋值） | 不确定——swap 可能等后端消费（ms 级） |
| 等待代价 | CPU 空转几纳秒 | 内核休眠不耗 CPU |
| 适合场景 | 临界区极短 | 临界区长或不确定 |

**自旋锁原理**：`while (lock_.test_and_set()) {}` —— x86 上这是一条 `LOCK XCHG` 指令，纯用户态。临界区只有两条指针赋值，等待者最多转几圈就能拿到锁。

**mutex 原理**：无竞争时只需一次原子操作；有竞争时通过 futex 系统调用将线程标记为休眠，内核不再调度它。适合 swap 这种可能要等毫秒级的操作——等待期间 CPU 可以用于其他线程。

**核心判断标准**：临界区时间 < 锁开销（~100ns）→ 自旋锁。临界区时间 > 锁开销 → mutex。

---

### Q6: 信号处理函数里能做什么、不能做什么？为什么？

**回答要点**：

**安全**：`write()`、`_exit()`、`signal()`、`atomic` 操作
**不安全**：`printf()`、`malloc()`、`std::cout`、**任何加锁操作**、`std::string` 操作

**原因**（以死锁为例）：
1. 业务线程持有 mutex A
2. 信号到达，中断业务线程
3. 信号处理函数尝试获取 mutex A → 死锁（线程被自己中断，等自己释放锁）

本项目的处理：信号处理函数只做 `g_running.store(false)` — 一条 `LOCK XCHG` 指令，无锁，无条件，永远安全。

**为什么 `volatile sig_atomic_t` 不够而要用 `std::atomic`？**
- `volatile` 不保证原子性（32 位平台上读写 64 位值可能被拆成两条指令）
- `sig_atomic_t` 只保证原子读写，不保证内存顺序
- `std::atomic<bool>` 同时保证原子性 + 内存顺序（`memory_order_release/acquire` 建立 happens-before 关系）

---

### Q7: 日志切割时程序崩溃了怎么办？如何保证不丢不重复？

**回答要点**：

切割流程：`flush → close（旧文件）→ rename → open_new（新文件）→ write`

**各阶段崩溃分析**：

| 崩溃阶段 | 后果 | 丢失？ |
|---------|------|--------|
| flush 前 | 数据在内核缓冲区 | 可能丢（文件系统 journal 可能恢复） |
| close 后、rename 前 | 旧文件已完整关闭 | 一条不丢 |
| rename 后、open_new 前 | 旧文件已安全归档 | 一条不丢，但新日志暂无法写入 |
| open_new 后 | 新文件就位 | 一条不丢 |

**保证不重复**：rename 是原子操作（同一文件系统内），不会出现"新旧文件指向同一数据"的情况。

**当前局限**：日志可能比写入晚最多 `flush_interval_ms`（500ms）才刷盘，crash 时最近 500ms 的日志可能还在内核缓冲区。`fsync` 可以解决但会显著降低吞吐量（每次刷盘都是系统调用）。

---

### Q8: FileSink 为什么用 TRUNC 模式而不是 APPEND？

**回答要点**：

第一版用了 `std::ios::app`（追加模式），遇到了严重 Bug：

1. 第一次运行 → `test.log` = 80MB
2. 第二次运行 → APPEND 打开，`current_file_size_` = 80MB
3. 首次 write → `should_roll()` 返回 true（80MB > 50MB 阈值）
4. 切割空窗期（close → rename → open_new）→ 数据丢失

而且文件越来越大，切割触发越来越早，丢失越来越多——连续运行 5 次越漏越多。

修复为 `std::ios::trunc`：每次 init 全新开始，旧日志已在切割时归档到 `test_YYYY-MM-DD.log`。APPEND 适用于守护进程重启续写同一文件的场景，不适合"每次启动新建"的模式。

---

### Q9: ThreadPool 析构时如果还有未完成的任务怎么办？

**回答要点**：

```cpp
~ThreadPool() {
    try { stop(); } catch (...) {}
}

void stop() {
    running_.store(false);   // 1. 停止标志
    cv_.notify_all();        // 2. 唤醒所有休眠的 worker
    for (auto& w : workers_) // 3. join 所有线程
        w->thread.join();
}
```

RAII 保证：析构时 `stop()` 等待所有已提交任务执行完毕。如果用户忘记手动 `stop()`，析构自动处理。已提交的任务一定被执行完，不会残留。

**极端情况**：如果某个任务死循环，`stop()` 永远不返回 → 析构卡住 → 整个程序挂起。这是调用者的责任——提交的任务必须能在合理时间内完成。

---

### Q10: Meyer's Singleton 为什么是线程安全的？跟 DCLP 比有什么优势？

**回答要点**：

```cpp
static Logger& instance() {
    static Logger s_instance;  // ← 关键：C++11 保证线程安全
    return s_instance;
}
```

**C++11 标准保证**：函数内 static 局部变量的初始化是线程安全的。多个线程同时首次进入 → 只有一个执行构造函数 → 其余阻塞等待。编译器自动插入同步代码，不需要手写锁。

**Double-Checked Locking Pattern (DCLP) 的问题**：

```cpp
// DCLP —— 在 C++11 之前就是错的
if (!instance_) {              // 第一次检查（无锁）
    lock();
    if (!instance_) {          // 第二次检查（持锁）
        instance_ = new Singleton();  // 问题在这里！
    }
    unlock();
}
```

`new Singleton()` 分三步：(1) 分配内存 (2) 调构造函数 (3) 赋值给 instance_。编译器和 CPU 可能重排 (2) 和 (3) 的顺序 → 另一个线程在 (3) 完成、(2) 还没完成时通过第一个 `if (!instance_)` 检查 → 拿到一个**未构造完成的对象** → 未定义行为。

C++11 的 static 局部变量机制由编译器/标准库正确实现了所有内存屏障，完全避开了 DCLP 的坑。

---

### Q11: DoubleBuffer 的 `alignas(64)` 是干什么的？

**回答要点**：

`alignas(64)` 将两个 Buffer 强制对齐到 64 字节边界。x86 L1 缓存行是 64 字节。

**False Sharing（假共享）**：两个 Buffer 如果在同一缓存行，CPU 0 写 Buffer[0] 时独占该缓存行 → CPU 1 读 Buffer[1] 时缓存行被标记为失效 → CPU 1 必须从内存重新加载 → 性能下降。明明操作不同变量，却因为共享缓存行而互相拖累。

`alignas(64)` 确保两个 Buffer 各自占独立缓存行，消除 False Sharing。

---

### Q12: 这个项目用了哪些 C++17 特性？

| 特性 | 位置 | 用途 |
|------|------|------|
| `std::atomic<T>` | 全局 | 无锁标志位（`g_running`、`front_idx_`、`free_count_`） |
| `std::atomic_flag` | mem_pool.h | 自旋锁实现（`test_and_set`） |
| `alignas` | double_buffer.h | 缓存行对齐，消除 false sharing |
| `std::enable_if_t` (SFINAE) | formatter.h | 编译期根据参数类型选择 `append_value` 重载 |
| `if constexpr` | (可选) | 可用于替代 SFINAE 做编译期分支 |
| 折叠表达式 | (可选) | 变参展开的替代写法 |
| `std::hardware_destructive_interference_size` | (可选) | 替代硬编码的 64 |
| `std::make_unique` | logger.h/cpp | unique_ptr 安全构造 |
| `std::result_of` | thread_pool.h | `submit` 返回值类型推导 |
| `std::forward` + 变参模板 | 多处 | 完美转发，可变参数展开 |

---

### Q13: 如果后端写盘失败了（磁盘满、权限不足）怎么处理？

**回答要点**：

**当前处理**：`open_new_file()` 失败时输出 `std::cerr`（初始化阶段的 fallback），`write()` 时如果 `!file_.is_open()` 则直接返回（静默丢弃）。这是最简处理——适合学习项目。

**生产级改进**：
1. 写失败 → 重试 N 次（指数退避）
2. 仍失败 → 换备用目录（如 `/var/log/fallback/`）
3. 还是不行 → 写 `stderr` 或 `syslog` 兜底
4. **绝对不能因为日志写失败而崩业务进程**（日志是辅助系统，业务是主系统）

当前代码已遵循第 4 点——写日志失败不会抛异常、不会 abort、不会影响业务。

---

### Q14: 为什么 MemPool 的 FreeNode 要把 next 指针放在块内存内部？

**回答要点**：

这是**侵入式链表**（Intrusive Linked List）——链表节点的 `next` 指针复用空闲块本身的内存。

```cpp
struct FreeNode {
    FreeNode* next;  // 放在块的前 8 字节
};
```

**优势**：
1. **零额外内存开销**：不需要为链表节点单独分配内存。空闲块本身就是节点。
2. **更好的缓存局部性**：遍历空闲链表时，next 指针和数据在同一块中。

**代价**：
1. 块正在被使用时，前 8 字节被用户数据覆盖（没关系——只有空闲块才需要在链表里）
2. 块大小必须 ≥ `sizeof(FreeNode)`（`block_size >= 8` 恒成立）

---

### Q15: 这个项目跟 spdlog 的差距在哪里？

**回答要点**：

| 维度 | AsyncLog | spdlog |
|------|---------|--------|
| 代码量 | ~1100 行 | ~10 万行 |
| 格式化 | 基础 {} 替换 | fmtlib 完整支持 {:04d}、命名参数、编译期检查 |
| Sink 类型 | 仅文件 | 文件/控制台/syslog/TCP/UDP/自定义 |
| 异步模式 | 单后端线程 | 线程池 + 队列 + 溢出策略 |
| 平台支持 | Linux（+ 部分 Windows 兼容） | Linux/Windows/macOS/Android |
| 模式 | 仅异步 | 同步 + 异步 |
| 自定义格式 | 固定格式 | 完全可配置 pattern |
| 第三方依赖 | **零** | fmtlib（编译时嵌入，不算运行时依赖） |

**本项目的定位不是替代 spdlog**，而是通过学习 spdlog 的设计思路，亲手实现它的核心机制来理解底层原理。

---

## 7. 实际代码统计

| 模块 | 头文件 | 源文件 | 合计 |
|------|--------|--------|------|
| formatter | 188 | 14 | 202 |
| mem_pool | 186 | 179 | 365 |
| file_sink | 123 | 209 | 332 |
| double_buffer | 181 | 0 | 181 |
| thread_pool | 254 | 259 | 513 |
| logger | 305 | 217 | 522 |
| CMakeLists (×2) | — | — | 64 |
| concurrent_test | — | 143 | 143 |
| **总计** | **1237** | **1021** | **~2322** |

纯逻辑代码（去掉注释和空行）约 1100-1200 行。

---

> 每个模块单独看都只解决一个小问题。拆开读，读一个理解一个，别急着一下全搞懂。代码里每个方法都有详细注释说明"为什么这么做"。
