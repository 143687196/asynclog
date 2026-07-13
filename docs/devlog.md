# AsyncLog 开发过程记录

> 记录从需求分析到交付的完整过程，重点包括设计决策的理由、遇到的并发 Bug 及修复方案。

---

## 一、项目背景

### 1.1 起点

现有聊天室项目（chatroom-v2）使用 spdlog 的同步模式输出日志。每条日志调用都会阻塞当前线程执行 `fwrite()` 系统调用。在 epoll 单线程事件循环的架构下，日志 I/O 直接拖慢所有客户端的响应速度。

spdlog 本身支持异步模式（通过 `spdlog::init_thread_pool()` + `async_logger`），改动只需 5 行代码。但这里的目标不是"让聊天室变快"，而是**亲手实现一个异步日志引擎来理解底层原理**，同时为简历补充一个能体现系统编程能力的基础组件项目。

### 1.2 目标设定

| 维度 | 要求 |
|------|------|
| 语言标准 | C++17，纯标准库，零第三方依赖 |
| 代码规模 | ~1000 行（不含注释），含详细注释 ~2300 行 |
| 功能完整度 | 非 demo，能直接用于小型服务端项目 |
| 可展示性 | 模块化设计，每个组件可独立讲解 |

---

## 二、系统设计

### 2.1 整体架构

```
调用线程(1..N)                    后台线程(1)
     │                                │
     │ LOG_INFO("user {}", name)       │
     ▼                                │
  Formatter ({} 占位符解析)             │
     │                                │
     ▼                                │
  DoubleBuffer::Front                 │
  (加写锁 → memcpy → 更新偏移)         │
     │                                │
     │  ──── swap ────►  DoubleBuffer::Back
     │                                │
     │                           FileSink::write()
     │                           (批量写盘 + 切割检查)
     │                                │
     │                           signal_handler
     │                           (SIGINT/SIGTERM → 优雅退出)
```

### 2.2 模块划分

| 模块 | 文件 | 职责 | 依赖 |
|------|------|------|------|
| Formatter | `formatter.h` | `{}` 占位符解析，变参模板展开 | 无 |
| MemPool | `mem_pool.h/cpp` | 固定大小内存块分配器，O(1)  freelist | 无 |
| FileSink | `file_sink.h/cpp` | 文件打开/写入/切割/重命名 | 无 |
| DoubleBuffer | `double_buffer.h` | 双缓冲读写分离，背压同步 | 无 |
| ThreadPool | `thread_pool.h/cpp` | 通用工作窃取线程池 | 无 |
| Logger | `logger.h/cpp` | 单例总调度，后端循环，信号处理 | 全部以上 |

### 2.3 为什么每个模块可以独立存在

这是刻意设计的——让你在简历上可以写"实现了一个通用工作窃取线程池"，而不只是"写了个日志库"。

- **Formatter**：任何需要格式化输出的场景都能用
- **MemPool**：高频对象分配场景都能用（网络包缓冲、游戏实体等）
- **DoubleBuffer**：任何多生产者-单消费者数据流都能用
- **ThreadPool**：任何并行任务执行都能用
- **FileSink**：日志专用的文件管理逻辑
- **Logger**：串联全部组件的编排层

---

## 三、实现过程

### 3.1 Formatter（第 1 步，~188 行）

**实现思路：**

解析流程：
1. 在格式字符串中逐字符扫描找 `{}`
2. `{}` 前的内容原样追加到输出缓冲区
3. 用当前参数替换 `{}`：数值 → `std::to_string()`，字符串 → 直接追加，bool → `"true"/"false"`
4. `/dev/null` 将 fmt 指针前进 2（跳过 `{}`），递归处理剩余参数
5. 没有参数时，剩余内容原样追加（多余的 `{}` 保留原文）

**设计决策 — 为什么用递归展开而不是折叠表达式？**

C++17 的折叠表达式（`(out += ... += args)`）更简洁，但不能在处理每个参数的同时扫描格式字符串中的位置。递归展开能自然地在每次迭代中处理"一部分 fmt + 一个参数"的模式。

**类型适配用 SFINAE：**
```cpp
template<typename T>
std::enable_if_t<std::is_arithmetic<T>::value && !std::is_same<T, bool>::value>
append_value(std::string& out, T val) {
    out += std::to_string(val);
}
```
`enable_if_t<条件>` 在编译期决定是否启用这个重载。条件为 false 时，这个函数模板被排除——编译器去找下一个匹配的重载。这就是 SFINAE（Substitution Failure Is Not An Error）。

### 3.2 MemPool（第 2 步，~365 行）

**实现思路：**

1. 用 `std::malloc` 申请一整块连续内存（例如 64KB）
2. 按 block_size 切成 N 个块
3. 用"侵入式链表"串联空闲块——每个空闲块的前 8 字节存放 `next` 指针
4. `allocate()`：从链表头摘下一个块（O(1)）
5. `deallocate()`：归还到链表头（O(1)）

**关键设计 — 为什么用自旋锁不用 std::mutex？**

临界区只有两条指针赋值操作：
```cpp
FreeNode* node = free_list_;      // ~1ns
free_list_ = node->next;          // ~1ns
```

总耗时约 5-10 纳秒。`std::mutex::lock()` 在最坏情况下会通过 futex 系统调用陷入内核态，耗时 50-100 纳秒。自旋锁在这里快 5-10 倍。

使用 `std::atomic_flag` 实现自旋锁：
```cpp
while (lock_.test_and_set(std::memory_order_acquire)) {
    // 忙等——CPU 空转直到获取锁
    // x86 上编译为 LOCK XCHG 指令
}
```

**多档位设计：**

日志消息大小不一：短的消息 ~50 字节，带完整错误堆栈的可能 > 1KB。单个 block_size 无法适配所有场景。

方案：4 个尺寸档位，分配时选"能装下的最小块"：
- Pool_256（256B × 256 个 = 64KB）—— 短日志、元数据
- Pool_512（512B × 256 个 = 128KB）—— 普通日志
- Pool_1K（1KB × 256 个 = 256KB）—— 较长日志
- Pool_4K（4KB × 128 个 = 512KB）—— 超长日志

总计预分配 ~960KB。

### 3.3 FileSink（第 3 步，~332 行）

**实现思路：**

1. `open_new_file()`：创建/打开日志文件
2. `write()`：写入数据前检查切割条件，必要时先切再写
3. `do_roll()`：flush → close → rename → open_new
4. 按天切割：`file_create_day_ != today` 时触发
5. 按大小切割：`current_file_size_ >= max_file_size` 时触发

**跨平台适配：**

这个文件是跨平台问题最集中的地方：

| POSIX API | Windows 替代 | 解决方案 |
|-----------|-------------|---------|
| `mkdir(path, mode)` | `_mkdir(path)` | `#ifdef _WIN32` 宏 |
| `localtime_r()` | `localtime_s()` | `-Dlocaltime_r(t, tm) localtime_s(tm, t)` |
| `gettimeofday()` | `GetLocalTime()` | `#ifdef _WIN32` 分支 |
| `strerror()` | `strerror()` | 需要用 `#include <cstring>` 而非 `std::strerror` |

**遇到的 Bug — APPEND 模式导致日志膨胀和丢数据（P0）**

**现象：** 用户连续运行 5 次测试，第 2-5 次每次都丢数万条日志，且越丢越多。

**根因：**
```cpp
// Bug 代码
file_.open(path, std::ios::app | std::ios::binary);  // APPEND 模式！
```

1. 第一次运行 → test.log = 80MB ✅
2. 第二次运行 → 往同一个文件追加 80MB → 文件变成 160MB
3. 此时 `current_file_size_` 读到 80MB（旧文件大小）
4. 第一条日志写入后 `should_roll()` 返回 true（80MB > 50MB 阈值）
5. `do_roll()` 执行 close → rename → open_new，中间有空窗
6. 空窗期间 `!file_.is_open()` → 数据**静默丢弃**

**修复：**
```cpp
// 修复后
file_.open(path, std::ios::trunc | std::ios::binary);  // TRUNC 模式！
```

每次 init 全新开始。旧日志在切割时已归档到 `test_YYYY-MM-DD.log`。

**经验教训：** APPEND 模式在"每次启动新建日志"的场景下是错误的。APPEND 适用于守护进程重启后续写同一文件。对于有切割机制的日志系统，TRUNC 是正确选择。

### 3.4 DoubleBuffer（第 4 步，~181 行）

这是整个异步日志系统最核心的组件——性能和数据完整性的关键都在这里。

**实现思路：**

两个 256KB 缓冲区，front_idx_ 标识当前前缓冲：
- 写线程操作 `buffers_[front_idx_]`（前端）
- 后端线程操作 `buffers_[1 - front_idx_]`（后端）
- swap 瞬间交换 front_idx_

**第一版设计：无锁多生产者写（fetch_add）**

思路：多个写线程通过 `fetch_add` 原子操作在不同偏移处并行写入。

```cpp
// 第一版（有 Bug）
size_t offset = front.size.fetch_add(len, std::memory_order_acq_rel);
std::memcpy(front.data.data() + offset, data, len);
```

**遇到的 Bug — Stale Buffer（P0，数据损坏）**

**现象：** 800,000 条测试消息，文件里只有 15,000 条，870 条格式损坏。

**根因分析（花费约 2 小时定位）：**

1. 线程 A 读取 `front_idx_ = 0`，在 buffer[0] 上用 `fetch_add` 预留空间 → 返回 offset = 1000
2. 线程 B 也读 `front_idx_ = 0`，在 buffer[0] 上预留 → 返回 offset = 1100
3. 线程 B 的写入超过阈值 → 调用 `do_swap()` → front_idx_ 变为 1
4. **buffer[0] 现在是 BACK buffer！**
5. 线程 A 仍在 buffer[0].data + 1000 处 `memcpy` → **写到后端正在读的缓冲区**
6. 后端消费 buffer[0] 时读到不完整/损坏的数据 → 870 行 malformed

**根因总结：** `fetch_add` 只是原子地获取偏移量，但无法保证"在完成 memcpy 之前，这个 buffer 不会改变身份"。换句话说，**读取 front_idx 和完成写入之间存在 TOCTOU 竞态**（Time-Of-Check-Time-Of-Use）。

**修复：第二版 — 轻量写锁**

```cpp
// 修复后
std::lock_guard<std::mutex> lock(write_mtx_);  // 序列化所有写入
int idx = front_idx_.load(...);
size_t offset = front.size.load(...);
std::memcpy(front.data.data() + offset, data, len);
front.size.store(offset + len, ...);
```

**设计取舍分析：**

| 方案 | 写入延迟 | 并发度 | 正确性 |
|------|---------|--------|--------|
| fetch_add 无锁 | ~20ns | 完美并行 | ❌ 有竞态 |
| write_mtx_ 轻量锁 | ~100ns | 串行化 | ✅ 正确 |

100ns vs 20ns —— 差了 5 倍，但这 100ns 在日志场景中微不足道。真正的瓶颈是磁盘 I/O（毫秒级），不是内存拷贝。**在这里，"正确但稍慢"远比"快但有 bug"有价值。**

**背压机制（Back Pressure）**

`do_swap()` 在交换前后端之前，必须等待后端消费完旧 back buffer：

```cpp
void do_swap() {
    std::unique_lock<std::mutex> lock(swap_mtx_);
    // 等待后端消费完
    cv_.wait(lock, [this, back_idx] {
        return buffers_[back_idx].empty();
    });
    // 现在可以安全交换了
    front_idx_.store(1 - old, std::memory_order_release);
    cv_.notify_one();  // 唤醒后端
}
```

如果后端消费速度跟不上前端写入速度，写线程会在这里**阻塞**。这正是日志系统的正确行为——可以慢，但不能丢。

**退出时的残留数据处理**

后端退出循环时，front buffer 中可能还有未达到 swap 阈值的数据（最后几千条日志）。如果不处理，这些数据就丢了。

修复：shutdown 时主动 `try_swap()` → 后端循环的退出分支再消费一次：

```cpp
if (!signal_handler::is_running()) {
    double_buffer_->try_swap();        // 强制交换残留数据
    auto& back = double_buffer_->back_buffer();
    if (back.size > 0) {
        file_sink_->write(back.cdata(), back.size());
        double_buffer_->clear_back();
    }
    if (double_buffer_->both_empty()) break;
}
```

### 3.5 ThreadPool（第 5 步，~513 行）

**实现思路：**

1. N 个 Worker（N = `hardware_concurrency()`），每个有独立的 `std::deque` 本地队列
2. `submit(f, args...)` → `std::packaged_task` 包装 → `std::future` 返回
3. Worker 主循环取任务的三级优先级：
   - 优先从**本地队列队头**取（无锁）
   - 其次从**全局队列**取（加锁）
   - 最后从**其他 Worker 队尾窃取**（只锁受害者）
4. 渐进式休眠：忙等 32 次 → `sched_yield` 224 次 → `condition_variable::wait`

**关键设计 — 为什么从队尾窃取？**

这是 Work-Stealing 算法的核心：

```
自己取任务 (pop_front)     别人偷任务 (pop_back)
       ↓                          ↓
  ┌─────────────────────────────┐
  │ task1  task2  task3  task4  │
  └─────────────────────────────┘
```

当队列只有一个任务时，pop_front 和 pop_back 操作的是**不同元素**——完全无竞争。

**为什么随机选 victim 而不是轮询？**

轮询（Round-Robin）会让多个小偷同时盯上同一个 victim，增加锁竞争。随机选择分散了窃取压力。每次窃取用 `std::mt19937` 生成随机 victim ID。

**为什么用 `std::packaged_task` 而非裸 `std::function`？**

`packaged_task` 可以让 `submit` 返回 `std::future`，调用者可以：
- `.get()` 阻塞等待结果
- `.wait()` 非阻塞检查
- 完全不关心（fire-and-forget）

对于一个通用线程池，这项能力是必须的——即使在本项目的日志场景中从未使用过。

### 3.6 Logger（第 6 步，~522 行）

**实现思路：**

Logger 是所有组件的编排层。它本身不做复杂的事情——把各个模块串起来：

1. `init()`：创建 DoubleBuffer → 创建 FileSink → 注册信号 → 启动后端线程
2. `log()`（模板，头文件中）：格式化 → 组装日志行 → 写入 DoubleBuffer 前端
3. `backend_loop()`：等待数据 → 消费 → 写盘 → 检查退出
4. `shutdown()`：设停止标志 → 强制 swap → join 后端 → 刷盘

**信号处理的设计约束：**

POSIX 规定信号处理函数只能调用"异步信号安全"的函数。安全的：`write()`、`_exit()`、`atomic` 操作。不安全的：`printf`、`malloc`、`std::cout`、**任何加锁操作**。

如果在持有锁时被信号中断，信号处理函数尝试获取同一把锁 → **死锁**。

因此信号处理函数只做一件事：
```cpp
static void handler(int) {
    g_running.store(false, std::memory_order_release);
}
```
其余所有操作在当前正常的线程上下文中完成。

**时间戳生成：**

高精度日志需要毫秒级时间戳。使用 `gettimeofday()`（微秒精度）而非 `time()`（秒精度）：
```
[2026-07-13 14:30:05.123] [INFO]  main.cpp:42  user alice login
                         ↑
                    毫秒精度
```

### 3.7 并发测试（第 7 步，~143 行）

**测试设计：**

```
8 个写线程 × 100,000 条 = 800,000 条日志
  - 随机级别（DEBUG/INFO/WARN/ERROR）
  - 随机参数（用户 ID、IP 地址、端口）
  - 不同程度的格式化参数数量（3/5/3/8 个参数）

验证：
  - 总行数 == 800,001（含一条初始化日志）
  - 无格式损坏行
  - 级别分布合理（各约 1/4）
```

**遇到的 Bug — 多次运行越漏越多（P0）**

**现象：** 第 1 次运行 PASS 800,001 行，第 2 次 771,800 行，逐次递减。

**根因：** 双重问题叠加：

1. FileSink 使用 `std::ios::app` 打开文件 → 每次运行追加到旧文件（80MB → 160MB → 240MB）
2. 测试里 `max_file_size = 50MB`，旧文件已超过阈值 → 第一条日志就触发 `do_roll()`
3. 切割空窗期数据被丢弃
4. 文件越大，切得越早，丢得越多

详见 3.3 节 FileSink 的 Bug 记录。

**最终测试结果：**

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

连续 5 次运行全部 PASS，吞吐量稳定在 107-114 万条/秒。

---

## 四、关键经验教训

### 4.1 无锁编程比看起来难很多

4 个并发 Bug 中有 3 个与无锁/少锁设计相关。没有经过充分的并发测试（多线程 + 压力 + 多次运行），这些 Bug 很容易被遗漏。

### 4.2 背压是必要的

异步系统的天然倾向是"越快越好"，但如果没有背压机制，生产者跑太快会把消费者压垮。对于日志系统，"慢但可靠" > "快但丢数据"。

### 4.3 跨平台比预想的麻烦

即使是"纯标准库"C++17，文件操作、信号处理、时间函数仍然依赖 POSIX API。如果要支持 Windows，需要在多个位置加 `#ifdef` 分支。当前代码已在关键位置添加了兼容性处理。

### 4.4 测试要模拟真实场景

单线程、少量消息的测试能发现语法错误。只有多线程 + 大数据量 + 连续运行才能暴露并发竞态。本项目中，800,000 条消息 × 8 线程 × 5 次连续运行，一共触发了全部 3 个 P0 Bug。

---

## 五、代码统计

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
| **总计** | | | **~2322** |

纯逻辑代码（去掉注释和空行）约 1100-1200 行。

---

## 六、已知局限

| 局限 | 说明 | 改进方向 |
|------|------|---------|
| Windows 信号 | `sigaction` 是 POSIX 专有，Windows 下仅做空实现 | 使用 Windows Console Handler |
| 单后端线程 | 当前只有一条线程写文件 | 多 Sink 并行写（普通日志 + 错误日志分离） |
| 无日志压缩 | 历史切割文件不压缩 | 集成 zlib 做 gzip 压缩 |
| 无网络 Sink | 仅支持文件输出 | 抽象 Sink 接口，支持 TCP/UDP 远程日志 |
| Formatter 简单 | 不支持 `{:04d}` 等格式控制 | 解析 `{:` 扩展语法 |
| MemPool 固定档位 | 大对象（>4KB）回退到 malloc | 动态档位或直接用 jemalloc |

---

## 七、开发时间线

| 日期 | 阶段 | 耗时 |
|------|------|------|
| 07-12 | 需求分析 + 设计方案 | 2h |
| 07-12 | 写设计文档 docs/design.md | 1.5h |
| 07-13 | Formatter 实现 | 0.5h |
| 07-13 | MemPool 实现 | 1h |
| 07-13 | FileSink 实现 | 1h |
| 07-13 | DoubleBuffer 实现 | 1h |
| 07-13 | ThreadPool 实现 | 1.5h |
| 07-13 | Logger 实现 | 1h |
| 07-13 | 并发测试 + Bug 修复 | 3h |
| 07-13 | README + 文档完善 | 1h |
| **总计** | | **~13.5h** |
