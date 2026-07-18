# AsyncLog API 参考手册

> 列出项目中每一个对外接口和内部接口的声明、作用、以及它们之间的调用关系。

---

## 目录

1. [总览：外部接口 vs 内部接口](#总览外部接口-vs-内部接口)
2. [外部接口（用户只需要知道这些）](#外部接口)
3. [内部接口（模块间调用）](#内部接口)
4. [调用关系全景图](#调用关系全景图)
5. [每个模块的完整接口清单](#每个模块的完整接口清单)
6. [宏接口](#宏接口)

---

## 总览：外部接口 vs 内部接口

```
┌─────────────────────────────────────────────┐
│  外部接口（用户代码调用的）                   │
│  LOG_DEBUG  LOG_INFO  LOG_WARN  LOG_ERROR   │
│  LOG_FATAL                                  │
│  Logger::instance()  Logger::init()         │
│  Logger::shutdown()  Logger::set_level()    │
│  ThreadPool::submit()                       │
└─────────────────────────────────────────────┘
                    │
                    │ 内部调用
                    ▼
┌─────────────────────────────────────────────────┐
│  内部接口（模块之间互相调用的）                   │
│  DoubleBuffer::write()  DoubleBuffer::do_swap() │
│  FileSink::write()      FileSink::do_roll()     │
│  Formatter::format()                            │
│  MemPool::allocate()    MultiPool::allocate()   │
│  setup_signal_handlers() (内部 static)              │
└─────────────────────────────────────────────────┘
```

**你只需要记住 5 个宏 + 1 个类就能用这个日志库。** 其他所有接口都是内部实现细节。

---

## 外部接口

### 日志宏（5 个）

用户代码只接触这 5 个宏，不需要了解任何内部实现。

```cpp
// 声明                                                              // 用途
#define LOG_DEBUG(fmt, ...)   // 调试日志：变量值、调用栈、开发阶段     // 最低级别，生产环境通常关闭
#define LOG_INFO(fmt, ...)    // 信息日志：连接、断开、启动等正常事件   // 默认级别
#define LOG_WARN(fmt, ...)    // 警告日志：接近限制、降级、重试成功     // 需要关注但不紧急
#define LOG_ERROR(fmt, ...)   // 错误日志：请求失败、文件打不开         // 需要立刻处理
#define LOG_FATAL(fmt, ...)   // 致命日志：数据库挂了、程序即将退出     // 最高级别
```

**参数**：
- `fmt`：格式字符串，`{}` 为占位符，如 `"user {} from {}"`
- `...`：零个或多个参数，类型可以不同，自动匹配

**展开后内部调用链**：

```
LOG_INFO("port={}", 8080)
  → Logger::instance().level()               // 检查级别，不满足直接跳过
  → Logger::instance().log(INFO, __FILE__, __LINE__, "port={}", 8080)
      → format("port={}", 8080)             // 格式化：替换 {}
      → write_log_line(...)                 // 拼接时间戳+级别+消息 → buffer_.write()
```

### Logger 单例（1 个类，4 个公共方法）

用户只需要跟这个类打交道。

```cpp
class Logger {
public:
    // ===== 生命周期 =====

    static Logger& instance();
    // 获取全局唯一实例。C++11 保证多线程安全。
    // 用法：Logger::instance().xxx()

    void init(const Config& cfg);
    // 初始化日志系统。程序启动时调用一次。
    // 参数 Config 包含：log_dir, base_name, level, buffer_size, max_file_size, flush_interval_ms

    void shutdown();
    // 优雅关闭。消费完所有剩余日志 → 刷盘 → 关文件。
    // 程序退出前调用。也可不调——析构函数会自动处理。

    // ===== 运行时控制 =====

    void set_level(LogLevel level);
    // 动态修改日志级别。低于此级别的 LOG_* 宏零开销跳过。
    // 例：set_level(LogLevel::WARN) → DEBUG 和 INFO 都不输出了

    LogLevel level() const;
    // 获取当前日志级别
};
```

**Logger 内部直接持有所有组件**：

```
Logger 持有:
  ├── DoubleBuffer buffer_                    // 双缓冲（直接成员）
  ├── FileSink sink_                           // 文件输出（直接成员）
  └── std::thread backend_thread_              // 后端线程

Logger 调用（不持有）:
  ├── format()              // formatter.h 的全局函数
  └── gettimeofday()        // POSIX 系统调用
```

### ThreadPool（1 个类，4 个公共方法）

独立于日志系统，可以拿到任何项目里单独用。

```cpp
class ThreadPool {
public:
    explicit ThreadPool(size_t num_threads = std::thread::hardware_concurrency());
    // 创建线程池。num_threads 默认 = CPU 核数

    template<typename F, typename... Args>
    auto submit(F&& f, Args&&... args) -> std::future<decltype(f(args...))>;
    // 提交任务。返回 future，可调用 .get() 阻塞等结果，也可 fire-and-forget

    void stop();
    // 优雅停止：等待所有已提交任务执行完再退出

    void stop_now();
    // 立即停止：清空所有队列，每个 worker 处理完手头任务后退出

    size_t worker_count() const;
    // 返回 worker 数量

    size_t pending_tasks() const;
    // 返回当前排队中的任务总数（全局队列 + 所有本地队列）
};
```

### 其他可能被外部用到的类

**MemPool / MultiPool**：虽然当前 Logger 没主动用它（日志用栈上的 `std::string`），但作为独立组件可以直接拿去用：

```cpp
class MemPool {
public:
    MemPool(size_t block_size, size_t total_bytes);
    void* allocate() noexcept;        // O(1) 取一个块
    void  deallocate(void* p) noexcept; // O(1) 归还
    size_t block_size() const;
    size_t free_count() const;
};

class MultiPool {
public:
    void* allocate(size_t size);                 // 自动选合适档位
    void  deallocate(void* ptr, size_t size);     // 归还到对应档位
    size_t fallback_count() const;                // 回退到系统 malloc 的次数
};
```

---

## 内部接口

### 模块间调用关系速查

```
Logger::init()
  ├── buffer_.open(cfg.buffer_size)
  ├── sink_.open(cfg.log_dir, cfg.base_name, cfg.max_file_size, cfg.daily_roll)
  ├── setup_signal_handlers()
  └── std::thread(backend_loop)

Logger::log(level, file, line, fmt, args...)
  ├── format(fmt, args...)                    // formatter.h
  └── write_log_line(level, file, line, msg)  // 拼接 + 写 buffer_

Logger::backend_loop()
  ├── buffer_.wait_for(ms)     // 阻塞等待数据
  ├── consume_back_buffer()    // 取 back → sink_.write() → clear_back()
  ├── s_running.load()         // 检查是否该退出
  └── buffer_.both_empty()     // 确认清空

Logger::shutdown()
  ├── s_running = false
  ├── buffer_.try_swap()       // 强制交换残留数据
  ├── backend_thread_.join()
  ├── sink_.flush()
  └── sink_.close()

DoubleBuffer::write(data, len)
  ├── lock(write_mtx_)               // 序列化写入
  └── do_swap()                      // 满 80% 触发

DoubleBuffer::do_swap()
  ├── lock(swap_mtx_)
  ├── cv_.wait(...)                  // 等待后端消费完
  └── cv_.notify_one()               // 唤醒后端

DoubleBuffer::wait_for(ms)
  ├── lock(swap_mtx_)
  └── cv_.wait_for(...)              // 等待前端 swap 产生数据

FileSink::write(data, len)
  ├── should_roll()                  // 检查切割条件
  └── do_roll()                      // 触发切割

FileSink::do_roll()
  ├── flush()
  ├── close()
  ├── rename(...)                    // POSIX
  └── open_new_file()
```

---

## 调用关系全景图

```
                             ┌──────────────────┐
                             │     用户代码      │
                             └──────┬───────────┘
                                    │
                    LOG_INFO("user {} login", name)
                                    │
                                    ▼
                             ┌──────────────────┐
                             │    LOG_* 宏       │  logger.h (5 个宏)
                             │  检查级别 → 转发  │
                             └──────┬───────────┘
                                    │
                                    ▼
                    ┌───────────────────────────────────┐
                    │        Logger::instance()         │  logger.h
                    │                                   │
                    │  init() ──→ buffer_.open()      │──→ double_buffer.h
                    │         ──→ sink_.open()        │──→ file_sink.h
                    │         ──→ setup_signal_handlers│──→ logger.cpp
                    │         ──→ 启动 backend_loop    │
                    │                                   │
                    │  log()  ──→ format()              │──→ formatter.h
                    │        ──→ write_log_line()       │──→ logger.cpp
                    │                                   │
                    │  backend_loop() ──→ wait_for()    │──→ double_buffer.h
                    │                ──→ consume_back() │──→ logger.cpp
                    │                ──→ s_running.load │──→ logger.cpp
                    │                                   │
                    │  shutdown() ──→ s_running=false   │──→ logger.cpp
                    │            ──→ try_swap()         │──→ double_buffer.h
                    │            ──→ flush()/close()    │──→ file_sink.h
                    └───────────────────────────────────┘
                                    │
          ┌─────────────────────────┼─────────────────────────┐
          │                         │                         │
          ▼                         ▼                         ▼
┌──────────────────┐    ┌───────────────────┐    ┌──────────────────┐
│   DoubleBuffer   │    │     FileSink      │    │    Formatter     │
│  double_buffer.h │    │   file_sink.h     │    │   formatter.h    │
│                  │    │                   │    │                  │
│ write()          │    │ write()           │    │ format()         │
│ try_swap()       │    │ flush()           │    │ format_impl()    │
│ do_swap()        │    │ close()           │    │ append_value()   │
│ wait_for()       │    │ should_roll()     │    │                  │
│ back_buffer()    │    │ do_roll()         │    │                  │
│ clear_back()     │    │ open_new_file()   │    │                  │
│ both_empty()     │    │ today_str()       │    │                  │
│                  │    │ today_day()       │    │                  │
│ 依赖:            │    │                   │    │ 依赖:            │
│  std::mutex      │    │ 依赖:             │    │  纯模板，无依赖   │
│  std::atomic     │    │  POSIX API        │    │                  │
│  std::condition_ │    │  (mkdir,rename,   │    │                  │
│    variable      │    │   stat,localtime) │    │                  │
└──────────────────┘    └───────────────────┘    └──────────────────┘

┌──────────────────┐    ┌───────────────────┐
│     MemPool      │    │    ThreadPool     │
│   mem_pool.h     │    │  thread_pool.h    │
│                  │    │                   │
│ allocate()       │    │ submit()          │
│ deallocate()     │    │ stop()            │
│ spin_lock()      │    │ stop_now()        │
│ MultiPool:       │    │ worker_loop()     │
│   allocate(size) │    │ try_pop_local()   │
│   deallocate()   │    │ try_pop_global()  │
│                  │    │ try_steal()       │
│ 依赖:            │    │                   │
│  std::atomic_flag│    │ 依赖:             │
│  std::malloc     │    │  std::thread      │
│                  │    │  std::mutex       │
│                  │    │  std::condition_  │
│                  │    │    variable       │
│                  │    │  std::future      │
│                  │    │  std::packaged_   │
│                  │    │    task           │
└──────────────────┘    └───────────────────┘

        MemPool 和 ThreadPool 是独立组件——Logger 不调用它们。
        Logger 当前用栈上的 std::string，不经过 MemPool。
        Logger 只需要一条后端线程，不经过 ThreadPool。
```

---

## 每个模块的完整接口清单

### DoubleBuffer（double_buffer.h）

**全项目最重要的同步组件。前端写 + 后端读，swap 时交换身份。**

```cpp
class DoubleBuffer {
public:
    // ===== 构造 =====
    explicit DoubleBuffer(size_t capacity = 256*1024, size_t swap_threshold = 0);
    // capacity: 单块缓冲区字节数
    // swap_threshold: 触发 swap 的阈值（默认 80% capacity）

    // ===== 生产者接口（业务线程调用，多线程安全）=====
    bool write(const char* data, size_t len) noexcept;
    // 将数据写入当前前端缓冲区。内部用 write_mtx_ 序列化。
    // 返回 false 表示单条数据超过 capacity（极少发生）

    void try_swap();
    // 手动触发 swap（如定时器到期、shutdown 时调用）

    // ===== 消费者接口（仅后端线程调用）=====
    Buffer& back_buffer() noexcept;
    // 获取后端缓冲区引用（读数据）

    void clear_back() noexcept;
    // 消费完后清空后端缓冲区，同时唤醒等待 swap 的生产者

    bool both_empty() const noexcept;
    // 两个缓冲区都为空？（用于判断是否可以安全退出）

    bool wait_for(size_t timeout_ms);
    // 阻塞等待后端有数据，或超时（毫秒）。后端线程空闲时调用
};
```

**内部调用关系**：
```
write() ──→ do_swap()     （满 80% 或空间不够时）
try_swap() ──→ do_swap()
shutdown() 中 ──→ try_swap() → do_swap()
backend_loop() ──→ wait_for() → back_buffer() → clear_back()
```

---

### FileSink（file_sink.h）

**文件 I/O 层，对外提供写入和切割功能。**

```cpp
class FileSink {
public:
    struct Config {
        std::string log_dir = "./logs";          // 日志目录
        std::string base_name = "server";         // 文件名前缀
        size_t max_file_size = 100*1024*1024;      // 切割阈值（字节）
        bool daily_roll = true;                    // 是否按天切割
    };

    explicit FileSink(const Config& cfg);
    // 构造时会创建日志目录 + 打开日志文件（TRUNC 模式）

    void write(const char* data, size_t len);
    // 写数据到日志文件。每次写入前检查切割条件，满足则先切再写

    void flush();
    // 将 C++ 流缓冲区刷入内核缓冲区（不保证落盘，但足够日志场景）

    void close();
    // 关闭文件（先 flush）

    const std::string& current_path() const noexcept;
    // 返回当前日志文件的完整路径（用于测试验证）

    size_t roll_count() const noexcept;
    // 返回历史切割次数

private:
    void ensure_log_dir();         // mkdir -p logs/
    void open_new_file();          // 打开新日志文件
    bool should_roll();            // 检查是否需要切割
    void do_roll();                // 执行切割流程
    std::string make_log_path() const;               // "./logs/server.log"
    std::string make_roll_path(const std::string& date, int seq) const;  // 归档路径
    static std::string today_str();                  // "2026-07-14"
    static int today_day();                          // 1-31
};
```

**内部调用关系**：
```
构造 ──→ ensure_log_dir() ──→ open_new_file()
write() ──→ should_roll() ──→ do_roll() ──→ flush() → close() → rename() → open_new_file()
                                                                   POSIX       ↓
                                                                    │   open_new_file()
                                                                    │   → make_log_path()
                                                                    │   → stat() 获取文件大小
                                                                    │   → today_day()
```

---

### Formatter（formatter.h）

**纯模板，header-only。将格式字符串 + 参数变成最终字符串。**

```cpp
// ===== 全局函数 =====

template<typename... Args>
std::string format(const char* fmt, Args&&... args);
// 唯一对外接口。"hello {} value={}" + (1, 2) → "hello 1 value=2"

// ===== 内部辅助（不直接调用）=====

template<typename T, typename... Rest>
void format_impl(std::string& out, const char* fmt, T&& first, Rest&&... rest);
// 递归展开：每次处理一个 {}、一个参数

void format_impl(std::string& out, const char* fmt);
// 递归终止：没有参数了，剩余 fmt 原样追加

// ===== 类型转换辅助（SFINAE 选择重载）=====

void append_value(std::string& out, const std::string& val);   // string
void append_value(std::string& out, const char* val);          // C 字符串
void append_value(std::string& out, bool val);                 // bool → "true"/"false"
void append_value(std::string& out, char val);                 // 单字符

template<typename T>
enable_if_t<is_arithmetic_v<T> && !is_same_v<T, bool>>
append_value(std::string& out, T val);                          // 数值 → to_string()

void append_value(std::string& out, const void* val);           // 指针 → "0x..."
```

**调用链**：
```
Logger::log() ──→ format(fmt, args...)
                     ──→ format_impl(out, fmt, first, rest...)
                            ├── 扫描 "{}"
                            ├── append_value(out, first)   // 替换
                            └── format_impl(out, p+2, rest...)  // 递归
                                  └── ...递归直到没有参数...
                                        └── format_impl(out, fmt)  // 终止
```

---

### MemPool / MultiPool（mem_pool.h/cpp）

**独立内存分配器，Logger 当前未主动使用，预留用于 LogNode 分配。**

```cpp
// ===== 单个尺寸的池 =====
class MemPool {
public:
    MemPool(size_t block_size, size_t total_bytes);

    void* allocate() noexcept;          // O(1) 从链表头取一块
    void  deallocate(void* ptr) noexcept; // O(1) 归还到链表头

    size_t block_size() const noexcept;
    size_t total_blocks() const noexcept;
    size_t free_count() const noexcept;  // 空闲块数（用于监控）
    bool   empty() const noexcept;       // 池耗尽？
    bool   full() const noexcept;        // 池全空？

private:
    void init_free_list() noexcept;      // 遍历内存，串联所有空闲块
    void spin_lock() noexcept;           // 自旋锁：while(test_and_set()){}
    void spin_unlock() noexcept;         // flag.clear()
};

// ===== 多尺寸池（对外推荐使用）=====
class MultiPool {
public:
    MultiPool();  // 预分配 4 个档位，总计 ~960KB

    void* allocate(size_t size);
    // 选"能装下的最小块"：<=256→256B池  <=512→512B池  <=1K→1K池  <=4K→4K池  >4K→malloc

    void deallocate(void* ptr, size_t size);
    // 按 size 归还到对应池，>4K 的调 free

    size_t total_allocated() const noexcept;  // 当前已分配块数
    size_t fallback_count() const noexcept;   // 回退 malloc 的次数
};
```

---

### ThreadPool（thread_pool.h/cpp）

**独立通用组件，日志系统不使用。**

```cpp
class ThreadPool {
public:
    explicit ThreadPool(size_t num_threads = std::thread::hardware_concurrency());

    template<typename F, typename... Args>
    auto submit(F&& f, Args&&... args) -> std::future<decltype(f(args...))>;
    // 提交任务。返回 future，可以 .get() 阻塞等结果

    void stop();       // 优雅停止：等所有任务完成
    void stop_now();   // 立即停止：清空队列
    size_t worker_count() const noexcept;
    size_t pending_tasks() const noexcept;

private:
    struct Worker {
        std::thread thread;
        std::deque<std::function<void()>> local_queue;
        std::mutex mtx;
        size_t idle_count = 0;
    };

    void worker_loop(size_t worker_id);   // Worker 主循环（核心）
    bool try_pop_local(size_t wid, std::function<void()>& task);   // 从自己的队列取
    bool try_pop_global(std::function<void()>& task);              // 从全局队列取
    bool try_steal(size_t thief_id, std::function<void()>& task);  // 偷别人的
};
```

**Worker 主循环调用链**：
```
worker_loop()
  ├── try_pop_local()     → 成功 → 执行任务 → continue
  ├── try_pop_global()    → 成功 → 执行任务 → continue
  ├── try_steal()         → 成功 → 执行任务 → continue
  └── 全失败 → idle_count++ → 渐进休眠
```

---

### Logger 内部（logger.cpp）

**信号处理和 Logger 内部函数（均在 logger.cpp 中实现）：**

```cpp
// ===== 信号处理（logger.cpp 内部 static）=====
static std::atomic<bool> s_running{true};       // 全局运行标志

static void signal_handler(int sig);             // POSIX 信号处理函数（static C 函数）
static void setup_signal_handlers();             // 注册 SIGINT/SIGTERM 处理器
static void get_current_time(int& y, int& m, ...); // 获取当前时间（#ifdef 区分平台）

// ===== Logger 私有方法 =====
class Logger {
private:
    void backend_loop();
    // 后端消费线程的主循环。
    // 循环体：wait_for → consume_back_buffer() → 检查退出

    void write_log_line(LogLevel lvl, const char* file, int line, const std::string& msg);
    // 拼接完整日志行（时间戳 + 级别 + 文件:行号 + 消息），写入 buffer_

    void consume_back_buffer();
    // 取后端缓冲区 → sink_.write() → buffer_.clear_back()

    static void append_timestamp(std::string& out);
    // 向 out 追加 "[2026-07-14 14:30:05.123] " 格式的时间戳
    // 内部调用 get_current_time() → snprintf

    // ===== 私有成员 =====
    Config                config_;
    std::atomic<LogLevel> level_{LogLevel::DEBUG};
    DoubleBuffer          buffer_;              // 直接成员（不再是 unique_ptr）
    FileSink              sink_;                // 直接成员
    std::thread           backend_thread_;
    std::atomic<bool>     initialized_{false};
};
```

---

## 宏接口

```cpp
#define LOG_DEBUG(fmt, ...)
#define LOG_INFO(fmt, ...)
#define LOG_WARN(fmt, ...)
#define LOG_ERROR(fmt, ...)
#define LOG_FATAL(fmt, ...)
```

**宏展开后的等价伪代码**（以 `LOG_INFO` 为例）：

```cpp
LOG_INFO("port={}", 8080);

// 展开为：
do {
    if (Logger::instance().level() <= LogLevel::INFO)   // 级别检查，不满足就跳过
        Logger::instance().log(
            LogLevel::INFO,     // 日志级别
            __FILE__,           // 预处理器展开为 "main.cpp"
            __LINE__,           // 预处理器展开为 42
            "port={}",          // 格式字符串
            8080                // 可变参数
        );
} while(0)  // do-while 保证宏在任何 if/else 上下文中都是安全的
```

**`##__VA_ARGS__` 的作用**：当可变参数为空时（如 `LOG_INFO("hello")`），`##` 会让前面的逗号消失，避免 `log(INFO, file, line, "hello", )` 这种语法错误。

---

## 接口关系速记表

| 你调用 | 它内部调用 |
|--------|-----------|
| `LOG_INFO("x={}", 1)` | `Logger::instance().level()` → `Logger::log()` → `format()` → `write_log_line()` → `buffer_.write()` |
| `Logger::instance().init(cfg)` | `buffer_.open()` → `sink_.open()` → `setup_signal_handlers()` → `std::thread(backend_loop)` |
| `Logger::instance().shutdown()` | `s_running=false` → `buffer_.try_swap()` → `backend_thread_.join()` → `sink_.flush()+close()` |
| `buffer_->write(data, len)` | `lock(write_mtx_)` → memcpy → 可选 `do_swap()` |
| `buffer_->do_swap()` | `lock(swap_mtx_)` → `cv_.wait(back empty)` → `front_idx_.store(new)` → `cv_.notify_one()` |
| `sink_->write(data, len)` | `should_roll()` → 可选 `do_roll()` → `ofstream::write()` |
| `sink_->do_roll()` | `flush()` → `close()` → `rename()` → `open_new_file()` |
| `ThreadPool::submit(f, args)` | `packaged_task` → `global_queue_.push_back()` → `cv_.notify_one()` |
