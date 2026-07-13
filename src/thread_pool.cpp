/**
 * @file thread_pool.cpp
 * @brief 通用工作窃取线程池实现
 */

#include "asynclog/thread_pool.h"
#include <chrono>

namespace asynclog {

// ============================================================================
// 构造与析构
// ============================================================================

ThreadPool::ThreadPool(size_t num_threads) {
    // 至少 1 个 worker，最多 CPU 核心数 × 2
    // 对于 I/O 密集型任务可以超过核心数，对于 CPU 密集型任务等于核心数最优
    if (num_threads == 0) {
        num_threads = 1;
    }

    workers_.reserve(num_threads);
    for (size_t i = 0; i < num_threads; ++i) {
        auto w = std::make_unique<Worker>();
        w->thread = std::thread(&ThreadPool::worker_loop, this, i);
        workers_.push_back(std::move(w));
    }
}

ThreadPool::~ThreadPool() {
    // 析构时自动停止（等待任务完成）
    // 捕获所有异常——析构函数不应抛出异常
    try {
        stop();
    } catch (...) {
        // 静默处理，让程序安全退出
    }
}

// ============================================================================
// 停止方法
// ============================================================================

void ThreadPool::stop() {
    // Step 1: 设置停止标志
    running_.store(false, std::memory_order_release);

    // Step 2: 唤醒所有可能在 wait 的 worker
    cv_.notify_all();

    // Step 3: 等待所有 worker 线程结束
    for (auto& w : workers_) {
        if (w->thread.joinable()) {
            w->thread.join();
        }
    }
}

void ThreadPool::stop_now() {
    // 立即停止：先设置标志，再清空所有队列
    running_.store(false, std::memory_order_release);

    // 清空全局队列
    {
        std::lock_guard<std::mutex> lock(global_mtx_);
        global_queue_.clear();
    }

    // 清空所有本地队列（虽然 running_=false 后 worker 不会再取任务，
    // 但为了清晰，显式清空）
    for (auto& w : workers_) {
        std::lock_guard<std::mutex> lock(w->mtx);
        w->local_queue.clear();
    }

    cv_.notify_all();

    for (auto& w : workers_) {
        if (w->thread.joinable()) {
            w->thread.join();
        }
    }
}

// ============================================================================
// 查询
// ============================================================================

size_t ThreadPool::pending_tasks() const noexcept {
    size_t count = 0;

    // 全局队列中的任务数
    {
        std::lock_guard<std::mutex> lock(global_mtx_);
        count += global_queue_.size();
    }

    // 各本地队列中的任务数
    for (auto& w : workers_) {
        std::lock_guard<std::mutex> lock(w->mtx);
        count += w->local_queue.size();
    }

    return count;
}

// ============================================================================
// Worker 主循环 — 线程池的核心
// ============================================================================

void ThreadPool::worker_loop(size_t worker_id) {
    // 三个空闲阈值：
    //   IDLE_SPIN_MAX    — 纯忙等（CPU 空转），适用于极短等待
    //   IDLE_YIELD_MAX   — 让出 CPU 时间片但不休眠
    //   超过 YIELD_MAX   — 进入 condition_variable::wait（真正休眠）
    constexpr size_t IDLE_SPIN_MAX  = 32;    // 忙等 32 次
    constexpr size_t IDLE_YIELD_MAX = 256;   // yield 224 次后休眠

    while (true) {
        std::function<void()> task;

        // ===== 优先级 1：从本地队列取（无锁） =====
        if (try_pop_local(worker_id, task)) {
            active_tasks_.fetch_add(1, std::memory_order_relaxed);
            task();  // 执行！
            active_tasks_.fetch_sub(1, std::memory_order_relaxed);
            workers_[worker_id]->idle_count = 0;
            continue;
        }

        // ===== 优先级 2：从全局队列取 =====
        if (try_pop_global(task)) {
            active_tasks_.fetch_add(1, std::memory_order_relaxed);
            task();
            active_tasks_.fetch_sub(1, std::memory_order_relaxed);
            workers_[worker_id]->idle_count = 0;
            continue;
        }

        // ===== 优先级 3：偷别人的任务 =====
        if (try_steal(worker_id, task)) {
            active_tasks_.fetch_add(1, std::memory_order_relaxed);
            task();
            active_tasks_.fetch_sub(1, std::memory_order_relaxed);
            workers_[worker_id]->idle_count = 0;
            continue;
        }

        // ===== 优先级 4：没任务了 =====
        // 检查是否需要退出
        if (!running_.load(std::memory_order_acquire)) {
            // 退出前再检查一次所有队列，确保没有遗漏的任务
            // （stop() 可能在检查 running 和取任务之间被调用）
            if (try_pop_local(worker_id, task) ||
                try_pop_global(task) ||
                try_steal(worker_id, task)) {
                active_tasks_.fetch_add(1, std::memory_order_relaxed);
                task();
                active_tasks_.fetch_sub(1, std::memory_order_relaxed);
                workers_[worker_id]->idle_count = 0;
                continue;
            }
            break;  // 真的没任务了，退出
        }

        // 渐进式休眠策略（适应不同负载模式）：
        //   - 前 32 次纯自旋（低延迟，适合任务间隔极短的突发）→ 浪费 CPU，极快响应
        //   - 32~256 次 sched_yield（中等延迟，适合中等间隔）→ 不浪费 CPU 但保持响应
        //   - 超过 256 次 → condition_variable::wait（高延迟，适合长时间空闲）
        //     真正休眠，不消耗 CPU。通过 cv_.notify_one() 唤醒。
        auto& w = workers_[worker_id];
        w->idle_count++;

        if (w->idle_count < IDLE_SPIN_MAX) {
            // 纯自旋——不间断循环
            continue;
        } else if (w->idle_count < IDLE_YIELD_MAX) {
            // 让出 CPU 时间片给其他线程，但保持可运行状态
            // 比自旋省电，比休眠唤醒快（不需要内核态切换）
            std::this_thread::yield();
            continue;
        } else {
            // 真正休眠——通过 condition_variable 等待
            // 内部调用 futex(2)，将线程标记为不可运行，CPU 完全不调度它
            // 被 cv_.notify_one() 或 cv_.notify_all() 唤醒
            std::unique_lock<std::mutex> lock(global_mtx_);
            cv_.wait_for(lock, std::chrono::milliseconds(1), [this] {
                return !running_.load(std::memory_order_acquire) ||
                       !global_queue_.empty();
            });
            // 从休眠中醒来，下一轮循环重新尝试获取任务
        }
    }
}

// ============================================================================
// 任务获取方法
// ============================================================================

bool ThreadPool::try_pop_local(size_t worker_id, std::function<void()>& task) {
    auto& w = workers_[worker_id];
    if (w->local_queue.empty()) {
        return false;
    }

    // 从自己的队列取任务——不需要加锁！
    // 自己是唯一从队头取的人（其他人窃取是从队尾，操作不同位置）
    task = std::move(w->local_queue.front());
    w->local_queue.pop_front();
    return true;
}

bool ThreadPool::try_pop_global(std::function<void()>& task) {
    std::lock_guard<std::mutex> lock(global_mtx_);
    if (global_queue_.empty()) {
        return false;
    }
    task = std::move(global_queue_.front());
    global_queue_.pop_front();
    return true;
}

bool ThreadPool::try_steal(size_t thief_id, std::function<void()>& task) {
    size_t num_workers = workers_.size();
    if (num_workers <= 1) {
        return false;  // 只有自己，没得偷
    }

    // 随机选择窃取目标（均匀分布，避免多个小偷盯同一个 victim）
    // 分布范围：[0, num_workers)，取模
    std::uniform_int_distribution<size_t> dist(0, num_workers - 1);

    // 最多尝试 num_workers 次（避免死循环）
    for (size_t attempt = 0; attempt < num_workers; ++attempt) {
        size_t victim_id = dist(rng_);
        if (victim_id == thief_id) {
            continue;  // 不偷自己
        }

        auto& victim = workers_[victim_id];
        std::lock_guard<std::mutex> lock(victim->mtx);

        if (victim->local_queue.empty()) {
            continue;  // 这个 victim 也没任务，试下一个
        }

        // 从队尾偷——这是关键设计！
        // 自己从队头取（pop_front），别人偷从队尾取（pop_back）
        // 两者操作不同位置，即使同时发生也不会冲突
        // 这也是为什么本地队列用 deque 而不是 vector——需要两端操作
        task = std::move(victim->local_queue.back());
        victim->local_queue.pop_back();
        return true;
    }

    return false;  // 所有 worker 都偷了一遍，全空
}

}  // namespace asynclog
