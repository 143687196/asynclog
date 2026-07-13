/**
 * @file thread_pool.h
 * @brief 通用工作窃取线程池 (Work-Stealing ThreadPool)
 *
 * ============================================================================
 * 为什么需要线程池？
 * ============================================================================
 *
 * 线程的创建和销毁有开销：
 *   - 内核要分配栈空间（默认 8MB/线程）
 *   - 要初始化内核数据结构（task_struct / PCB）
 *   - 频繁创建/销毁会导致内核态上下文切换开销
 *
 * 线程池的核心思想是"复用"：预创建 N 个线程常驻内存，来任务就分配，
 * 做完不销毁，回去等下一个任务。就像银行柜员不会每来一个客户就招一个人。
 *
 * ============================================================================
 * 工作窃取 (Work-Stealing) 原理
 * ============================================================================
 *
 * 最简单的线程池设计：一个全局任务队列 + N 个 worker 竞争取任务。
 * 问题：所有 worker 都去同一个队列抢任务，竞争激烈（大量锁操作）。
 *
 * 工作窃取的改进：
 *   - 每个 worker 有自己的"本地队列"
 *   - 自己产生的新任务放进本地队列（不加锁）
 *   - 取任务时先从自己队列取（不加锁）
 *   - 自己的队列空了 → 从全局队列取
 *   - 全局也空了 → 随机选一个其他 worker，从它的本地队列"偷"一个任务
 *
 * 窃取为什么从队尾偷？
 *   - 自己取：从队头取（FIFO）→ LIFO 也行，但 FIFO 更公平
 *   - 别人偷：从队尾偷 → 这样自己和窃取者操作不同的位置，竞争最小
 *   - 当只有一个任务时，自己取和窃取不会冲突
 *
 * ============================================================================
 * 本项目中的应用
 * ============================================================================
 *
 * 在 AsyncLog 中，后端只有 1 条线程负责写文件，窃取几乎不会触发。
 * 这个线程池的"通用性"是为了展示设计能力——它可以用在任何需要并行
 * 任务执行的场景中（如 HTTP 服务器的请求处理、数据处理流水线等）。
 *
 * ============================================================================
 * C++ 标准库方案对比
 * ============================================================================
 *
 * C++17 标准库没有线程池。std::async 每次调用都可能创建新线程。
 * 这就是为什么需要自己实现——同时也是面试高频系统设计题。
 */

#ifndef ASYNCLOG_THREAD_POOL_H_
#define ASYNCLOG_THREAD_POOL_H_

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <random>
#include <thread>
#include <vector>
#include <cassert>

namespace asynclog {

class ThreadPool {
public:
    /**
     * @param num_threads worker 线程数，默认 = CPU 核心数
     *
     * 为什么默认用 CPU 核心数？
     *   线程池处理的是 CPU 密集型任务（格式化、压缩等），超过核心数
     *   的线程只会增加上下文切换开销。如果是 I/O 密集型任务，可以设大一些。
     */
    explicit ThreadPool(size_t num_threads = std::thread::hardware_concurrency());
    ~ThreadPool();

    // 禁止拷贝和移动
    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;
    ThreadPool(ThreadPool&&) = delete;
    ThreadPool& operator=(ThreadPool&&) = delete;

    /**
     * 提交一个任务到线程池
     *
     * @param f  可调用对象（函数、lambda、函数对象）
     * @param args 参数列表
     * @return std::future<返回类型> — 调用者可以通过 .get() 等待结果
     *
     * 使用示例：
     *   auto future = pool.submit([](int x) { return x * 2; }, 42);
     *   int result = future.get();  // 阻塞等待，result = 84
     *
     *   pool.submit([]() { LOG_INFO("fire and forget"); });  // 不关心返回值
     *
     * =========================================================================
     * std::packaged_task + std::future 原理
     * =========================================================================
     *
     * packaged_task 包装一个可调用对象，使其返回值能通过 future 获取。
     * future 内部有一个"共享状态"（shared state），由 packaged_task 写入，
     * future 读取。调用 future.get() 时：
     *   - 如果结果还没好 → 阻塞当前线程直到结果就绪
     *   - 如果结果已就绪 → 立即返回
     *
     * 在日志场景中，通常不关心返回值（fire-and-forget），但通用线程池
     * 应该提供这项能力。
     */
    template<typename F, typename... Args>
    auto submit(F&& f, Args&&... args)
        -> std::future<typename std::result_of<F(Args...)>::type>;

    /**
     * 优雅停止：等待所有已提交的任务完成后退出
     * 调用后不能再 submit，所有正在执行的 task 会执行完毕
     */
    void stop();

    /**
     * 立即停止：丢弃未执行的任务（正在执行的任务不会被打断）
     */
    void stop_now();

    /** 返回 worker 数量 */
    size_t worker_count() const noexcept { return workers_.size(); }

    /** 返回当前排队的任务总数（含全局和所有本地队列） */
    size_t pending_tasks() const noexcept;

private:
    /**
     * 单个 Worker 的状态
     *
     * 设计要点：
     *   - local_queue 是本 worker 私有的，只有两个访问者：
     *       1. 自己（从队头 pop_front）—— 无锁
     *       2. 其他 worker 窃取（从队尾 pop_back）—— 需要加 mtx
     *
     *   - idle_count 用于判断是否需要休眠：连续 N 次没拿到任务 →
     *     让出 CPU（condition_variable::wait），避免空转浪费 CPU。
     *
     *   - Worker 持有 thread 对象而非 thread 指针：thread 本身就是移动语义的
     *     handle，sizeof(std::thread) 很小，不需要用指针间接。
     */
    struct Worker {
        std::thread thread;
        std::deque<std::function<void()>> local_queue;
        std::mutex mtx;           // 保护 local_queue（仅在窃取时加锁）
        size_t idle_count = 0;    // 连续空闲次数（用于休眠判断）
    };

    // worker 数组，unique_ptr 是因为 Worker 含 mutex，不能拷贝
    std::vector<std::unique_ptr<Worker>> workers_;

    // 全局任务队列：当调用者不是 pool 内部线程时，任务放入这里
    std::deque<std::function<void()>> global_queue_;
    mutable std::mutex global_mtx_;

    std::atomic<bool> running_{true};
    std::atomic<size_t> active_tasks_{0};   // 正在执行的任务数

    std::condition_variable cv_;             // 有任务时唤醒空闲 worker

    // 随机数生成器，用于选择窃取目标
    std::mt19937 rng_{std::random_device{}()};

    /**
     * 每个 worker 的主循环
     *
     * worker_loop 是线程池的心脏。每个 worker 线程启动后进入这个循环，
     * 不断尝试获取任务并执行，直到 running_ 变为 false。
     *
     * 任务获取的优先级（核心算法）：
     *   1. 从本地队列取（无锁，最快）
     *   2. 从全局队列取（加锁，竞争较少——只有外部提交和空闲 worker 才走这里）
     *   3. 从其他 worker 窃取（加单个 worker 的锁，竞争最小）
     *   4. 都空了 → idle_count++ → 考虑休眠
     */
    void worker_loop(size_t worker_id);

    /** 从本地队列队头取任务（自己用，无锁） */
    bool try_pop_local(size_t worker_id, std::function<void()>& task);

    /** 从全局队列取任务 */
    bool try_pop_global(std::function<void()>& task);

    /**
     * 从其他 worker 窃取任务
     *
     * 策略：随机选一个 victim（自己除外），从它的本地队列队尾偷。
     *
     * 为什么随机选而不是轮询？
     *   轮询可能导致多个小偷同时盯上同一个 victim，增加竞争。
     *   随机分散了窃取压力。
     *
     * @param thief_id 小偷自己的 ID
     * @param task     偷到的任务（输出参数）
     * @return true 表示偷到了
     */
    bool try_steal(size_t thief_id, std::function<void()>& task);
};

// ============================================================================
// 模板方法实现（必须在头文件中）
// ============================================================================

template<typename F, typename... Args>
auto ThreadPool::submit(F&& f, Args&&... args)
    -> std::future<typename std::result_of<F(Args...)>::type>
{
    using ReturnType = typename std::result_of<F(Args...)>::type;

    // Step 1: 用 packaged_task 包装用户的可调用对象
    // shared_ptr 是因为 packaged_task 不可拷贝，需要包装一层
    auto task = std::make_shared<std::packaged_task<ReturnType()>>(
        std::bind(std::forward<F>(f), std::forward<Args>(args)...)
    );

    // Step 2: 在任务执行前先拿到 future
    std::future<ReturnType> result = task->get_future();

    // Step 3: 包装成无参无返回值的统一格式（线程池内部类型统一）
    auto wrapper = [task]() {
        (*task)();  // 执行用户函数，返回值写入 shared state
    };

    // Step 4: 放入队列
    // 注意：这里简化处理——所有外部提交都放进全局队列。
    // 完整的实现应该判断调用者是否是 pool 内部的 worker：
    //   - 是 → 放入该 worker 的本地队列（无锁）
    //   - 否 → 放入全局队列
    // 这里用一个折中方案：始终放全局队列。
    // 对本项目的日志场景没有性能影响（日志业务用 fire-and-forget，
    // 不依赖 submit 接口）。
    {
        std::lock_guard<std::mutex> lock(global_mtx_);
        if (!running_.load(std::memory_order_relaxed)) {
            // 线程池已停止，不接受新任务
            throw std::runtime_error("ThreadPool: submit on stopped pool");
        }
        global_queue_.push_back(std::move(wrapper));
    }

    cv_.notify_one();  // 唤醒一个空闲 worker
    return result;
}

}  // namespace asynclog

#endif  // ASYNCLOG_THREAD_POOL_H_
