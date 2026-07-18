# AsyncLog 异步日志库 — 设计文档

> 一个独立、完整的 Linux C++17 异步日志库，纯标准库实现，无第三方依赖。
> 目标：通过亲手实现底层组件（工作窃取线程池、内存池、双缓冲）理解高性能服务端基础技术。

---

## 目录

- [AsyncLog 异步日志库 — 设计文档](#asynclog-异步日志库--设计文档)
  - [目录](#目录)
  - [1. 项目背景与动机](#1-项目背景与动机)
    - [1.1 同步日志的问题](#11-同步日志的问题)
    - [1.2 异步日志的思路](#12-异步日志的思路)
    - [1.3 本项目要解决的问题](#13-本项目要解决的问题)
  - [2. 概念科普：为什么需要这些技术](#2-概念科普为什么需要这些技术)
    - [2.1 双缓冲 (Double Buffering)](#21-双缓冲-double-buffering)
    - [2.2 工作窃取线程池 (Work-Stealing ThreadPool)](#22-工作窃取线程池-work-stealing-threadpool)
    - [2.3 固定内存池 (Fixed Memory Pool)](#23-固定内存池-fixed-memory-pool)
    - [2.4 日志滚动切割 (Log Rotation)](#24-日志滚动切割-log-rotation)
    - [2.5 信号优雅退出](#25-信号优雅退出)
  - [3. 整体架构](#3-整体架构)
    - [3.1 数据流全景](#31-数据流全景)
    - [3.2 组件依赖关系](#32-组件依赖关系)
    - [3.3 生命周期](#33-生命周期)
  - [4. 模块详细设计](#4-模块详细设计)
    - [4.1 日志级别与对外 API](#41-日志级别与对外-api)
    - [4.2 双缓冲 (DoubleBuffer)](#42-双缓冲-doublebuffer)
    - [4.3 通用工作窃取线程池 (ThreadPool)](#43-通用工作窃取线程池-threadpool)
    - [4.4 固定内存池 (MemPool)](#44-固定内存池-mempool)
    - [4.5 格式化器 (Formatter)](#45-格式化器-formatter)
    - [4.6 文件输出与滚动切割 (FileSink)](#46-文件输出与滚动切割-filesink)
    - [4.7 信号处理优雅退出](#47-信号处理优雅退出)
    - [4.8 单例 Logger 与后端消费循环](#48-单例-logger-与后端消费循环)
  - [5. 文件结构](#5-文件结构)
  - [6. 并发测试方案](#6-并发测试方案)
    - [6.1 测试设计](#61-测试设计)
    - [6.2 预期输出示例](#62-预期输出示例)
  - [7. 面试知识点索引](#7-面试知识点索引)

---

## 1. 项目背景与动机

### 1.1 同步日志的问题

在一个网络服务（如聊天室、HTTP 服务器）中，日志是最频繁的 I/O 操作之一。传统做法是每条日志直接写入文件或终端：

```
业务线程执行 → 格式化消息 → 调用 write()/fwrite() → 操作系统将数据写入磁盘 → 返回
                                                          ↑
                                                   这里可能耗时数毫秒
```

**核心矛盾**：`write()` 系统调用会阻塞当前线程，直到数据被内核接收。在机械硬盘上，一次 `write()` 可能耗时 1-5 毫秒。如果你的服务每秒处理 10000 个请求，每条请求打一条日志，那日志 I/O 就会占用 10-50 秒的 CPU 等待时间。实际上业务线程大部分时间都浪费在等磁盘上。

### 1.2 异步日志的思路

"异步"在这里的含义是：**业务线程不再直接写磁盘，而是把日志消息放进一块内存缓冲区后就立即返回**。由一个专门的后台线程负责从缓冲区取出数据、写入磁盘。

```
业务线程：  格式化 → 放入队列/缓冲区 → 立刻返回（纳秒/微秒级）
后台线程：  从缓冲区取数据 → write() 到磁盘（可慢慢做，不影响业务）
```

打个比方：你去餐厅点餐，你只需要把订单告诉前台就可以回去坐着等，不需要自己进厨房炒菜。"前台"就是缓冲区，"厨房"就是后台写盘线程。

### 1.3 本项目要解决的问题

| 问题 | 解决方案 |
|------|---------|
| 业务线程被磁盘 I/O 阻塞 | 异步架构：前端投递 + 后端落盘 |
| 单条写盘效率低（频繁系统调用） | 批量刷盘：攒够一整个缓冲区再 write() |
| 频繁 new/delete 导致内存碎片 | 固定内存池：预分配 + O(1) 分配回收 |
| 只有一个刷盘线程，大流量时来不及写 | 通用线程池：多线程并行处理 |
| 日志文件无限变大，无法管理 | 按天/按大小自动切割，旧文件自动重命名 |
| kill/Ctrl+C 时内存中的日志丢失 | 信号捕获 → 消费完剩余日志 → 安全退出 |

---

## 2. 概念科普：为什么需要这些技术

> 如果你刚接触这些概念，先看这一节。每个技术都解释了"是什么、解决什么问题、一句话原理"。

### 2.1 双缓冲 (Double Buffering)

**问题**：假设只有一个缓冲区，业务线程往里面写数据，后台线程同时从里面读数据——这会产生竞争：读写到同一块内存，需要频繁加锁。锁是性能杀手。

**方案**：用两块缓冲区 A 和 B。
- 业务线程始终往 A 写（不需要锁，因为后台线程不会碰 A）
- 后台线程始终从 B 读（不需要锁，因为业务线程不会碰 B）
- A 写满了 → 交换 A 和 B 的身份 → 通知后台线程来消费
- 交换的那一瞬间才需要加锁，这个时间极短（就是交换两个指针）

```
  业务线程写入               后台线程消费
      ↓                         ↓
  ┌───────────┐    swap     ┌───────────┐
  │  Buffer A │ ←───────→   │  Buffer B │
  │  (前缓冲)  │             │  (后缓冲) │
  └───────────┘             └───────────┘
```

**性能关键**：99.9% 的时间里两端完全无锁，只在 swap 的瞬间有极短的锁。

### 2.2 工作窃取线程池 (Work-Stealing ThreadPool)

**问题**：创建/销毁线程有开销（每次创建线程，内核要分配栈空间、初始化 PCB），如果每次都临时创建线程去做一个小任务，开销比任务本身还大。

**方案**：预先创建好 N 个线程（N = CPU 核数），让它们一直活着等待任务。

**"工作窃取"又是什么？** 如果每个线程有一个自己的任务队列：
- 自己产生的新任务放进自己的本地队列（无锁）
- 做任务时会不断往自己队列里加子任务
- 别的线程空闲了怎么办？它从本地队列尾偷一个——这就是"窃取"
- 窃取是从队尾拿，自己从队头取，这样两者也不会冲突

```
  Worker 1               Worker 2 (空闲)        Worker 3
  ┌──────────┐            ┌──────────┐           ┌──────────┐
  │ task task │ steal     │ (空闲)   │           │ task     │
  │   ↑   ↓   │ ◄──────── │          │           │          │
  │  自己取   │            │  偷一个做 │           │          │
  └──────────┘            └──────────┘           └──────────┘
```

**为什么要自己实现？** 线程池是面试中最高频的系统设计题之一。实际上本项目在日志后端只需要 1-2 个线程做文件写入，"窃取"几乎不会触发。但一个通用的工作窃取线程池是一个很好的设计能力证明。

### 2.3 固定内存池 (Fixed Memory Pool)

**问题**：C++ 的 `new`/`delete`（底层调用 `malloc`/`free`）是通用分配器，要处理各种大小的请求，内部有复杂的空闲链表和碎片整理逻辑。在高频日志场景（每秒数万条），内存分配会成为新的瓶颈。而且频繁分配小块内存会导致"内存碎片"——空闲内存总量够，但东一块西一块凑不出一个连续块。

**方案**：预分配一大块连续内存，切成固定大小的小块（比如 512 字节），用空闲链表串联起来。

```
预分配一块大内存：
┌────┬────┬────┬────┬────┬────┬────┬────┐
│ 块1 │ 块2 │ 块3 │ 块4 │ 块5 │ 块6 │ 块7 │ 块8 │  ... 共 N 个块
└────┴────┴────┴────┴────┴────┴────┴────┘

空闲链表（Free List）：
  head → [块1].next → [块3].next → [块5].next → NULL

alloc(): 从链表头摘下一个块 → O(1)
free():   把块插回链表头 → O(1)
```

用掉了的块不再出现在链表里，释放后重新串回去。整个过程没有任何系统调用，纯用户态操作。

**多尺寸支持**：日志消息有大有小（短的几十字节，长的可能几 KB），一个尺寸不够用。本项目支持 4 个档位：256B / 512B / 1024B / 4096B，分配时选"能装下的最小档"。

### 2.4 日志滚动切割 (Log Rotation)

**问题**：不做切割，一个日志文件会无限变大（可能几十 GB），想打开看一眼最近的日志要加载整个文件。

**方案**：两种触发条件满足其一就切：
1. **按大小**：文件超过 N 字节（如 100MB）→ 新建文件
2. **按天**：日期变了（过了午夜）→ 新建文件

**切割时的文件重命名**：`server.log` → `server_2026-07-11.log`。如果同名已存在（同一天切了多次），加数字后缀：`.1.log`、`.2.log` …

### 2.5 信号优雅退出

**问题**：用户按 `Ctrl+C`（发 SIGINT 信号）或 `kill`（发 SIGTERM 信号）时，程序可能立刻终止，内存缓冲区里还没写入磁盘的日志就丢了。

**方案**：捕获信号 → 设置一个原子标志位 → 后台线程发现标志位变化 → 把缓冲区里剩余的日志全部写盘 → 关闭文件 → 程序退出。

这里的难点是：信号处理函数里**不能做复杂操作**（不是信号安全的）。所以信号处理函数只做一件事：把 `g_running` 设为 `false`。其余所有操作——刷盘、关文件——全部在正常的线程上下文中完成。

---

## 3. 整体架构

### 3.1 数据流全景

```
                          ┌─────────────────────────┐
  调用线程 (1..N)          │      AsyncLog Core       │        后台线程
                          │                          │
  LOG_INFO("{}登录", id)  │  Formatter               │
       │                  │    │ 格式化为字符串        │
       ▼                  │    ▼                      │
  MemPool.alloc()  ────── │  LogNode (内存池分配)     │
       │                  │    │                      │
       ▼                  │    ▼                      │
  DoubleBuffer::Front ─── │  FrontBuffer (写入)       │
                          │    │                      │
                          │    │ (swap 触发条件)       │
                          │    │  - Front >= 256KB    │
                          │    │  - 超过 500ms        │
                          │    ▼                      │
                          │  BackBuffer (消费)  ──────│→ FileSink::write()
                          │                           │   → 检查切割条件
                          │  ThreadPool (可选加速)    │   → fwrite() 落盘
                          │                           │
                          │  signal_handler()         │
                          │  → g_running = false      │→ 消费完剩余日志
                          │                           │   → flush()
                          │                           │   → close()
                          └─────────────────────────┘
```

### 3.2 组件依赖关系

```
Logger (单例，总调度)
  │
  ├── Formatter     ({} 占位符解析)
  ├── MemPool       (高效内存分配)
  ├── DoubleBuffer  (无锁读写缓冲)
  ├── ThreadPool    (可选的并行处理)
  ├── FileSink      (文件写盘 + 切割)
  └── SignalHandler (优雅退出)
```

### 3.3 生命周期

```
[程序启动]
    │
    ▼
Logger::instance().init(config)     ← 初始化所有子系统
    │
    ▼
setup_signals()                     ← 注册 SIGINT / SIGTERM
    │
    ▼
[正常运行] 业务线程打日志…
    │
    ▼
Ctrl+C / kill 信号到达
    │
    ▼
g_running = false                   ← 信号处理函数（原子操作）
    │
    ▼
Logger 后端线程消费完剩余日志       ← 检查 g_running + 缓冲区为空
    │
    ▼
FileSink::flush() + close()         ← 安全落盘
    │
    ▼
[程序退出]
```

---

## 4. 模块详细设计

### 4.1 日志级别与对外 API

**日志级别**（5 级，从低到高）：

```
DEBUG  → 开发调试信息（变量值、调用栈）
INFO   → 一般运行信息（连接、断开、启动成功）
WARN   → 警告（接近限制、降级处理）
ERROR  → 错误（请求失败、文件打不开）
FATAL  → 致命（数据库挂了、必须退出）
```

**对外宏接口**（用户无需关心内部实现）：

```cpp
// 使用时只需要这样写：
LOG_DEBUG("received {} bytes from {}", 1024, "192.168.1.1");
LOG_INFO("server started on port {}", 8888);
LOG_WARN("memory usage {}%, approaching limit", 85);
LOG_ERROR("failed to open file: {} (errno={})", path, errno);
LOG_FATAL("database connection lost, shutting down");

// 设置日志级别：低于该级别的日志会被静默丢弃（宏内部检查，零开销）
Logger::instance().set_level(LogLevel::INFO);
// 此时所有 LOG_DEBUG(...) 不会进入任何处理流程
```

**宏的实现思路**（内部）：

```cpp
// 简化示意，实际代码会包含更多细节
#define LOG_DEBUG(fmt, ...)                                          \
    do {                                                             \
        if (asynclog::Logger::instance().level() <= asynclog::LogLevel::DEBUG) \
            asynclog::Logger::instance().log(LogLevel::DEBUG, fmt, ##__VA_ARGS__); \
    } while(0)
```

**为什么用宏而不是直接调用函数？**
- 宏可以拿到 `__FILE__` 和 `__LINE__`（编译器在预处理阶段自动替换）
- 级别检查放在宏里，不满足级别的日志**完全不执行**，连参数求值都省了（零开销）

### 4.2 双缓冲 (DoubleBuffer)

**数据结构**：

```cpp
class DoubleBuffer {
    struct alignas(64) Buffer {       // alignas(64) 确保两个 Buffer 在不同缓存行
        std::vector<char> data;       // 实际数据存储
        std::atomic<size_t> size{0};  // 当前写入位置
        static constexpr size_t CAPACITY = 256 * 1024;  // 256KB
    };

    Buffer buffers_[2];
    std::atomic<int> front_idx_{0};   // 当前前端缓冲区索引 (0 或 1)
    std::mutex swap_mtx_;             // 仅 swap 时使用
    std::condition_variable cv_;      // 唤醒后端线程
};
```

**关键操作**：

```
write(data, len):
    1. idx = front_idx_.load()                  // 读取当前前端索引（无锁）
    2. memcpy(buffers_[idx].data + size, data, len)  // 写入
    3. buffers_[idx].size += len                // 更新写入位置（原子）
    4. if (size > THRESHOLD) try_swap()         // 超过阈值则尝试交换

swap():
    1. lock(swap_mtx_)                          // 仅此处有锁
    2. old = front_idx_.exchange(1 - old)       // 原子交换前/后台缓冲
    3. unlock(swap_mtx_)
    4. cv_.notify_one()                         // 唤醒后端线程
```

**性能分析**：
- 写入路径：两次原子操作 + 一次 memcpy，无锁
- swap 路径：仅持锁几纳秒（交换一个 int），前端写入几乎不受影响
- 为什么 256KB？平衡内存占用和唤醒频率。太小 → 频繁唤醒 → 上下文切换开销；太大 → 内存占用高 + 日志延迟大

### 4.3 通用工作窃取线程池 (ThreadPool)

这是本项目最"硬核"的组件，也是面试中最容易被问到的部分。

**类结构**：

```cpp
class ThreadPool {
public:
    explicit ThreadPool(size_t num_threads = std::thread::hardware_concurrency());
    ~ThreadPool();  // 等待所有任务完成

    // 提交任务，返回 future 用于获取结果
    template<typename F, typename... Args>
    auto submit(F&& f, Args&&... args) -> std::future<decltype(f(args...))>;

    void stop();    // 优雅停止，等待所有任务完成
    void stop_now(); // 立即停止，丢弃未完成任务

    size_t worker_count() const;

private:
    struct Worker {
        std::thread thread;
        std::deque<std::function<void()>> local_queue;  // 本地任务队列
        std::mutex mtx;        // 保护本地队列（仅在窃取时加锁）
        size_t idle_count{0};   // 连续空闲次数
    };

    std::vector<std::unique_ptr<Worker>> workers_;
    std::deque<std::function<void()>> global_queue_;   // 全局任务队列
    std::mutex global_mtx_;

    std::atomic<bool> running_{true};
    std::atomic<size_t> active_tasks_{0};
    std::condition_variable cv_;  // 全局提交时唤醒空闲线程

    // 每个 worker 的主循环
    void worker_loop(size_t worker_id);

    // 尝试从本地队列获取任务
    bool try_pop_local(size_t worker_id, std::function<void()>& task);

    // 尝试从全局队列获取任务
    bool try_pop_global(std::function<void()>& task);

    // 尝试从其他 worker 窃取任务
    bool try_steal(size_t thief_id, std::function<void()>& task);
};
```

**Worker 主循环逻辑**（这是线程池最核心的部分）：

```
worker_loop(worker_id):
    while (running_):
        if (try_pop_local(worker_id, task)):     // 1. 先看自己的队列
            执行 task
            idle_count = 0
            continue

        if (try_pop_global(task)):               // 2. 再看全局队列
            执行 task
            idle_count = 0
            continue

        if (try_steal(worker_id, task)):         // 3. 偷别人的
            执行 task
            idle_count = 0
            continue

        // 所有队列都空了
        idle_count++
        if (idle_count > 1000):  // 连续空闲太久，让出 CPU
            wait on cv_ for 1ms

    // running_ == false: 清理所有队列中剩余的任务
```

**窃取算法**：

```
try_steal(thief_id):
    选择被窃取的 worker_id = random(0, num_workers-1)
    victim = workers_[victim_id]
    lock(victim.mtx)                           // 只锁这一个 worker
    if (victim.local_queue.empty()):
        unlock; return false
    task = victim.local_queue.back()           // 从队尾偷（LIFO）
    victim.local_queue.pop_back()
    unlock
    return true
```

窃取从队尾拿，自己取从队头拿（FIFO）——这样当只有一个任务时，自己取和窃取不会竞争。窃取时也只锁被偷的那个 worker 的本地队列，不影响其他 worker。

**submit 实现**：

```cpp
template<typename F, typename... Args>
auto submit(F&& f, Args&&... args) -> std::future<decltype(f(args...))> {
    // 用 packaged_task 包装，返回 future
    using ReturnType = decltype(f(args...));
    auto task = std::make_shared<std::packaged_task<ReturnType()>>(
        std::bind(std::forward<F>(f), std::forward<Args>(args)...)
    );
    auto future = task->get_future();

    // 包装成 void() 函数放入队列
    auto wrapper = [task]() { (*task)(); };

    // TODO: 获取当前线程对应的 worker，放入其本地队列
    // 如果当前线程不是 pool 的 worker，放入全局队列

    cv_.notify_one();  // 唤醒一个空闲 worker
    return future;
}
```

**为什么 submit 返回 std::future？**
- `future` 让调用方可以选择同步等待任务完成（调用 `.get()`），也可以异步不管（fire-and-forget）
- 在日志场景中，业务线程通常发了就不管了（fire-and-forget），但通用线程池保留这个能力

### 4.4 固定内存池 (MemPool)

**设计要点**：

```cpp
class MemPool {
public:
    // 预分配 total_bytes 字节，切成 block_size 大小的块
    MemPool(size_t block_size, size_t total_bytes);
    ~MemPool();

    void* allocate();     // O(1) 从空闲链表取一个块
    void  deallocate(void* ptr);  // O(1) 归还到空闲链表

    size_t block_size() const;
    size_t free_count() const;

private:
    struct FreeNode {
        FreeNode* next;  // 下一个空闲块（复用块内存的前 8 字节）
    };

    void*  raw_memory_;       // 一整块连续内存的起始地址
    FreeNode* free_list_;     // 空闲链表头指针
    size_t block_size_;
    size_t total_blocks_;
    std::atomic<size_t> free_count_;

    // 轻量自旋锁（临界区只有指针操作，比 std::mutex 快）
    std::atomic_flag lock_ = ATOMIC_FLAG_INIT;
    void spin_lock();
    void spin_unlock();
};
```

**allocate 实现**：

```cpp
void* MemPool::allocate() {
    spin_lock();
    if (free_list_ == nullptr) {
        spin_unlock();
        return nullptr;  // 池耗尽
    }
    FreeNode* node = free_list_;
    free_list_ = node->next;  // 从链表头摘下一个
    free_count_--;
    spin_unlock();
    return static_cast<void*>(node);
}
```

**deallocate 实现**：

```cpp
void MemPool::deallocate(void* ptr) {
    if (ptr == nullptr) return;
    spin_lock();
    FreeNode* node = static_cast<FreeNode*>(ptr);
    node->next = free_list_;  // 插回链表头
    free_list_ = node;
    free_count_++;
    spin_unlock();
}
```

**多尺寸内存池 (MultiPool)**：

```cpp
class MultiPool {
    // 4 个不同尺寸的 pool
    MemPool pool_256_{256,   64 * 1024};    // 256 个块
    MemPool pool_512_{512,  128 * 1024};    // 256 个块
    MemPool pool_1k_{1024,  256 * 1024};    // 256 个块
    MemPool pool_4k_{4096,  512 * 1024};    // 128 个块

public:
    void* allocate(size_t size) {
        if (size <= 256)  return pool_256_.allocate();
        if (size <= 512)  return pool_512_.allocate();
        if (size <= 1024) return pool_1k_.allocate();
        if (size <= 4096) return pool_4k_.allocate();
        return ::operator new(size);  // 超大对象，回退到系统分配
    }

    void deallocate(void* ptr, size_t size) {
        // ... 根据 size 路由到对应的 pool
    }
};
```

### 4.5 格式化器 (Formatter)

负责把 `"user {} login from {}"` + 参数 `("alice", "192.168.1.1")` 变成字符串 `"user alice login from 192.168.1.1"`。

**实现思路**：

```cpp
class Formatter {
public:
    // 核心方法：格式化字符串，结果写入 output
    template<typename... Args>
    static void format(std::string& output, const char* fmt, Args&&... args);

private:
    // 将单个参数转为字符串，追加到 output
    template<typename T>
    static void append_arg(std::string& output, const T& arg);
};

// 递归展开可变参数
template<typename T, typename... Rest>
void format_impl(std::string& out, const char* fmt, const T& first, Rest&&... rest) {
    // 1. 在 fmt 中找下一个 {}
    // 2. 把 {} 之前的内容直接追加到 out
    // 3. 把 first 转成字符串追加到 out
    // 4. 递归处理剩余参数
}

// 递归终止条件：没有更多参数了
void format_impl(std::string& out, const char* fmt) {
    // 把剩余的 fmt（不再有 {}）原样追加
}
```

**支持的参数类型**：通过模板自动适配。支持 `int`、`long`、`double`、`const char*`、`std::string`、`bool` 等。转字符串使用 `std::to_string` 和 `operator<<`。

**为什么不用 fmtlib？**
- 这个项目定位是"学习底层原理"，依赖第三方就不符合目标了
- 自己实现一个简单的 `{}` 解析器也就 60-80 行，用 C++17 的折叠表达式可以很简洁
- 生产环境当然应该用 fmtlib/spdlog

### 4.6 文件输出与滚动切割 (FileSink)

```cpp
class FileSink {
public:
    struct Config {
        std::string log_dir  = "./logs";         // 日志目录
        std::string base_name = "server";         // 文件名前缀
        size_t max_file_size = 100 * 1024 * 1024; // 100MB
        bool daily_roll = true;                    // 是否按天切割
    };

    explicit FileSink(const Config& cfg);
    ~FileSink();

    void write(const char* data, size_t len);  // 写入（内部处理切割）
    void flush();   // 手动刷盘
    void close();

private:
    Config cfg_;
    std::ofstream file_;
    std::string current_file_path_;
    size_t current_file_size_{0};
    int current_day_{0};  // 文件的创建日期（日 of 月）

    void open_new_file();                     // 打开新文件
    bool should_roll();                       // 检查是否需要切割
    void do_roll();                           // 执行切割
    std::string make_filename();              // 生成文件名
    std::string roll_filename(int seq = 0);   // 生成切割后的文件名
};
```

**should_roll 逻辑**：

```cpp
bool FileSink::should_roll() {
    if (current_file_size_ >= cfg_.max_file_size)   // 超过大小限制
        return true;
    if (cfg_.daily_roll) {
        int today = current_day_of_month();         // 获取今天是几号
        if (today != current_day_ && current_day_ != 0)
            return true;
    }
    return false;
}
```

**do_roll 切割流程**：

```
do_roll():
    1. flush()                                      // 先刷盘
    2. file_.close()                                // 关旧文件
    3. int seq = 0
    4. while (exists(roll_filename(seq))): seq++    // 找可用的编号
    5. rename(current_file_path_, roll_filename(seq)) // 重命名旧文件
    6. open_new_file()                              // 创建新日志文件
```

**文件名规则**：
```
当前写入:   ./logs/server.log
历史切割:   ./logs/server_2026-07-11.log          (按天切)
           ./logs/server_2026-07-11.1.log          (同一天第2次切)
           ./logs/server_2026-07-11.2.log          (同一天第3次切)
```

### 4.7 信号处理优雅退出

```cpp
// signal.cpp
namespace asynclog {

static std::atomic<bool> g_running{true};

// 信号处理函数 — 必须在信号上下文中安全执行
// 规则：只能做以下操作
//   1. 写入 volatile sig_atomic_t 或 atomic<bool>
//   2. 调用 _exit() / abort()
//   3. 调用 signal() 重新注册
// 本项目只做第 1 种
static void signal_handler(int sig) {
    // 不调用任何非信号安全的函数（不 printf，不 malloc，不加锁）
    g_running.store(false, std::memory_order_release);
}

void setup_signals() {
    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    sigaction(SIGINT,  &sa, nullptr);   // Ctrl+C
    sigaction(SIGTERM, &sa, nullptr);   // kill 命令默认信号

    // 不捕获 SIGKILL（无法捕获，内核强制杀死）
    // 不捕获 SIGSEGV（段错误也应该让程序崩溃，方便调试）
}

bool is_running() {
    return g_running.load(std::memory_order_acquire);
}

}  // namespace asynclog
```

**后端消费线程的退出检查**（与双缓冲配合）：

```cpp
// logger.cpp 的后端消费循环
void Logger::backend_loop() {
    while (true) {
        // 等待数据或超时
        double_buffer_.wait_for(100ms);

        // 消费 back buffer
        auto& back = double_buffer_.back_buffer();
        if (!back.empty()) {
            file_sink_.write(back.data(), back.size());
            back.clear();
        }

        // 检查退出条件：收到信号 且 没有剩余数据
        if (!SignalHandler::is_running() && double_buffer_.both_empty()) {
            break;  // 退出循环
        }
    }

    // 安全退出：刷盘 + 关文件
    file_sink_.flush();
    file_sink_.close();
}
```

**关键设计**：退出条件是 `!is_running() && both_empty()`，而不是仅仅 `!is_running()`。这确保了收到退出信号后，所有已提交的日志都会被处理完再退出，不会丢数据。

### 4.8 单例 Logger 与后端消费循环

**Logger 是总调度器**，把所有组件串联起来：

```cpp
class Logger {
public:
    static Logger& instance();  // 单例

    struct Config {
        std::string log_dir   = "./logs";
        std::string base_name = "server";
        LogLevel    level     = LogLevel::DEBUG;
        size_t      buffer_size = 256 * 1024;  // 双缓冲单块大小
        size_t      max_file_size = 100 * 1024 * 1024;
        size_t      flush_interval_ms = 500;
        size_t      backend_threads = 1;  // 文件写入线程数（通常 1 就够）
    };

    void init(const Config& cfg);
    void shutdown();

    void set_level(LogLevel level);
    LogLevel level() const;

    // 核心日志方法（被宏调用）
    template<typename... Args>
    void log(LogLevel level, const char* file, int line,
             const char* fmt, Args&&... args);

private:
    Config cfg_;
    LogLevel level_{LogLevel::DEBUG};

    MultiPool mem_pool_;
    DoubleBuffer double_buffer_;
    FileSink file_sink_;

    std::thread backend_thread_;  // 后端消费线程
    std::atomic<bool> started_{false};
};
```

**log() 方法实现**：

```cpp
template<typename... Args>
void Logger::log(LogLevel lvl, const char* file, int line,
                 const char* fmt, Args&&... args) {
    if (lvl < level_) return;  // 级别过滤

    // 1. 格式化：将 fmt + args 变成字符串
    std::string msg;
    msg.reserve(256);
    Formatter::format(msg, fmt, std::forward<Args>(args)...);

    // 2. 构建完整日志行
    // 格式: [2026-07-12 14:30:05.123] [INFO]  main.cpp:42  user alice login from 192.168.1.1
    std::string full_log;
    full_log.reserve(msg.size() + 64);
    append_timestamp(full_log);          // "[2026-07-12 14:30:05.123] "
    append_level(full_log, lvl);         // "[INFO] "
    append_source(full_log, file, line); // "main.cpp:42  "
    full_log += msg;
    full_log += '\n';

    // 3. 写入双缓冲（前端）
    double_buffer_.write(full_log.data(), full_log.size());
}
```

---

## 5. 文件结构

```
AsyncLog/
├── CMakeLists.txt                 # 顶层构建文件
├── README.md                      # 项目说明 + 设计亮点
├── docs/
│   └── design.md                  # 本设计文档
├── include/
│   └── asynclog/
│       ├── logger.h               # Logger 单例 + 对外宏 + LogEvent
│       ├── thread_pool.h          # 通用工作窃取线程池
│       ├── mem_pool.h             # 固定内存池 + 多尺寸池
│       ├── double_buffer.h        # 双缓冲
│       ├── file_sink.h            # 文件输出 + 滚动切割
│       └── formatter.h            # {} 格式化器
├── src/
│   ├── logger.cpp                 # Logger::init / backend_loop / shutdown
│   ├── thread_pool.cpp            # Worker 主循环 + 窃取逻辑
│   ├── mem_pool.cpp               # allocate / deallocate / 初始化
│   ├── file_sink.cpp              # 写盘 / 切割 / 重命名
│   └── formatter.cpp              # 格式化实现
└── tests/
    ├── CMakeLists.txt             # 测试构建
    └── concurrent_test.cpp        # 多线程并发写 + 吞吐量统计 + 完整性校验
```

**预估代码行数**：

| 文件 | 行数 |
|------|------|
| thread_pool.h | ~120 |
| thread_pool.cpp | ~100 |
| mem_pool.h | ~45 |
| mem_pool.cpp | ~55 |
| double_buffer.h | ~65 |
| file_sink.h | ~50 |
| file_sink.cpp | ~80 |
| formatter.h | ~40 |
| formatter.cpp | ~50 |
| logger.h | ~80 |
| logger.cpp | ~120 |
| CMakeLists.txt (×2) | ~30 |
| concurrent_test.cpp | ~110 |
| **合计** | **~945** |

---

## 6. 并发测试方案

### 6.1 测试设计

```
测试场景：模拟高并发服务端日志写入
├── N 条写线程 (N = 4/8/16，可配置)
│   └── 每个线程循环 M 次 (M = 100,000)
│       └── 每次随机选择一个日志级别
│           └── 调用 LOG_DEBUG / LOG_INFO / LOG_WARN / LOG_ERROR
│               └── 格式化参数随机变化（ID、用户名、IP 等）
│
├── 1 条监控线程
│   └── 每秒打印一次：总写入数、队列积压、内存池使用率
│
├── 1 条信号触发线程
│   └── 等待写入线程完成 → 发 SIGTERM → 检查退出过程
│
└── 验证阶段
    ├── 1. 读回日志文件，逐行解析
    ├── 2. 统计总行数是否 == 预期总行数
    ├── 3. 验证每条日志的级别和时间戳格式正确
    └── 4. 输出吞吐量统计（条/秒、MB/秒）
```

### 6.2 预期输出示例

```
=== AsyncLog Concurrent Test ===
Threads: 8 | Messages per thread: 100000 | Total: 800000
[00:01] Submitted: 125000 | Pool usage: 12% | Queue backlog: 3
[00:02] Submitted: 256000 | Pool usage: 18% | Queue backlog: 2
...
[00:08] All threads finished writing
[00:08] Signal SIGTERM sent, waiting for graceful shutdown...
[00:08] Shutdown complete. Flushed 800000 messages.

=== Verification ===
File: ./logs/server_test.log
Expected lines: 800000 | Actual lines: 800000  [PASS]
Level distribution: DEBUG=200034 INFO=199987 WARN=200012 ERROR=199967
Throughput: 183,456 msgs/sec (21.4 MB/sec)
Integrity check: [PASS] All lines well-formed

=== Test Result: ALL PASSED ===
```

---

## 7. 面试知识点索引

如果你在简历上写这个项目，下面这些是面试官可能会追问的点——每个都应该能讲清楚：

| 知识点 | 对应模块 | 典型面试问题 |
|--------|---------|------------|
| 异步 vs 同步 | Logger | "异步日志为什么比同步快？什么场景同步反而更好？" |
| 双缓冲 | DoubleBuffer | "双缓冲和环形队列 (ring buffer) 的取舍？为什么选双缓冲？" |
| 无锁编程 | DoubleBuffer | "你的 write() 路径真的无锁吗？swap 时会不会丢数据？" |
| 工作窃取 | ThreadPool | "窃取算法为什么从队尾取？什么时候窃取会失败？" |
| 内存池 | MemPool | "和 jemalloc/tcmalloc 的差距在哪？内存池有什么缺点？" |
| 自旋锁 vs 互斥锁 | MemPool | "什么时候用自旋锁，什么时候用 mutex？" |
| 信号安全 | Signal | "信号处理函数里能做什么，不能做什么？为什么？" |
| 日志切割 | FileSink | "切割时程序崩溃了怎么办？如何保证不丢不重复？" |
| RAII | 全部 | "ThreadPool 析构时如果还有任务没完成，应该怎么做？" |
| C++17 特性 | 全部 | "用了哪些 C++17 特性？std::string_view、折叠表达式、if constexpr..." |
| 单例模式 | Logger | "单例的线程安全问题？Meyer's Singleton 原理？" |
| 缓存行对齐 | DoubleBuffer | "为什么 Buffer 要 alignas(64)？false sharing 是什么？" |

---

> **最后的话**：每个模块看起来复杂，但拆开看都很简单——它们只是在解决一个具体的小问题。不要让术语吓住，代码实现了理解了也就那么回事。先写出来跑通，再回来对照这个文档看，就全通了。
