/**
 * @file double_buffer.h
 * @brief 双缓冲 — 日志系统读写分离的核心
 *
 * ============================================================================
 * 设计演进
 * ============================================================================
 *
 * 第一版尝试用 fetch_add 实现无锁多生产者写，但遇到了 "stale buffer" 问题：
 * 线程 A 在 buffer 0 上预留空间后，buffer 0 被 swap 为 back buffer，
 * 线程 A 仍向 buffer 0 写入 → 与后端线程消费冲突 → 数据损坏。
 *
 * 第二版改用轻量写锁序列化所有 write 调用。写路径的临界区只有：
 *   读 offset → memcpy(约100字节) → 更新 offset
 * 总耗时约 50-100ns，8 个线程竞争也不会成为瓶颈（日志不是 CPU 密集型）。
 *
 * 真正慢的是磁盘 I/O（后端线程），写锁对此没有影响。
 */

#ifndef ASYNCLOG_DOUBLE_BUFFER_H_
#define ASYNCLOG_DOUBLE_BUFFER_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <vector>

namespace asynclog {

class DoubleBuffer {
public:
    static constexpr size_t CACHE_LINE = 64;

    // 单个缓冲区，对齐到缓存行避免 false sharing
    struct alignas(CACHE_LINE) Buffer {
        std::vector<char> data;
        std::atomic<size_t> size{0};
        size_t capacity{0};

        Buffer() = default;
        Buffer(const Buffer&) = delete;
        Buffer& operator=(const Buffer&) = delete;

        bool empty() const noexcept {
            return size.load(std::memory_order_relaxed) == 0;
        }
        void clear() noexcept {
            size.store(0, std::memory_order_relaxed);
        }
        const char* cdata() const noexcept { return data.data(); }
    };

    /** 默认构造：创建空缓冲区，需调用 open() 后才可用 */
    DoubleBuffer() = default;

    /** 构造并立即分配缓冲区 */
    explicit DoubleBuffer(size_t capacity, size_t swap_threshold = 0);

    DoubleBuffer(const DoubleBuffer&) = delete;
    DoubleBuffer& operator=(const DoubleBuffer&) = delete;

    /** 分配缓冲区（仅在默认构造后调用） */
    void open(size_t capacity, size_t swap_threshold = 0);

    // ===== 生产者接口（多线程安全，内部用轻量锁序列化） =====

    /** 写入数据到前端缓冲区，线程安全 */
    bool write(const char* data, size_t len) noexcept;

    /** 手动触发 swap（如定时器到期） */
    void try_swap();

    // ===== 消费者接口（仅后端线程调用） =====

    Buffer& back_buffer() noexcept       { return buffers_[backIndex()]; }
    const Buffer& back_buffer() const noexcept { return buffers_[backIndex()]; }
    void clear_back() noexcept;
    bool both_empty() const noexcept {
        return buffers_[0].empty() && buffers_[1].empty();
    }

    /** 等待后端有数据可消费，或超时（毫秒） */
    bool wait_for(size_t timeout_ms);

private:
    Buffer buffers_[2];
    std::atomic<int> front_idx_{0};
    size_t swap_threshold_;

    // 写锁：序列化所有 write() 调用，临界区只有几十纳秒
    std::mutex write_mtx_;

    // swap 同步：一个线程执行 swap，交换前后端后唤醒后端
    std::mutex swap_mtx_;
    std::condition_variable cv_;   // 双向信号：swap通知后端 / clear通知swap等待者

    int backIndex() const noexcept {
        return 1 - front_idx_.load(std::memory_order_acquire);
    }

    /** 交换前后端缓冲区（内部持 swap_mtx_ 等待后端消费完） */
    void do_swap();
};

// ============================================================================
// 内联实现
// ============================================================================

inline DoubleBuffer::DoubleBuffer(size_t capacity, size_t swap_threshold) {
    open(capacity, swap_threshold);
}

inline void DoubleBuffer::open(size_t capacity, size_t swap_threshold) {
    buffers_[0].data.resize(capacity);
    buffers_[0].capacity = capacity;
    buffers_[1].data.resize(capacity);
    buffers_[1].capacity = capacity;
    buffers_[0].size.store(0, std::memory_order_relaxed);
    buffers_[1].size.store(0, std::memory_order_relaxed);
    front_idx_.store(0, std::memory_order_relaxed);
    swap_threshold_ = (swap_threshold > 0 && swap_threshold < capacity)
                      ? swap_threshold : capacity * 80 / 100;
}

inline bool DoubleBuffer::write(const char* data, size_t len) noexcept {
    if (len > buffers_[0].capacity) return false;

    // 写锁保护：确保同一时刻只有一个线程操作前端缓冲区
    // 临界区：读 offset → memcpy(约 100ns) → 更新 offset
    std::lock_guard<std::mutex> lock(write_mtx_);

    int idx = front_idx_.load(std::memory_order_relaxed);
    Buffer& front = buffers_[idx];
    size_t offset = front.size.load(std::memory_order_relaxed);

    // 空间不够则 swap 换一块缓冲区
    if (offset + len > front.capacity) {
        do_swap();
        idx = front_idx_.load(std::memory_order_relaxed);
        offset = buffers_[idx].size.load(std::memory_order_relaxed);
    }

    std::memcpy(front.data.data() + offset, data, len);
    front.size.store(offset + len, std::memory_order_release);

    // 超过阈值触发 swap
    if (offset + len >= swap_threshold_) {
        do_swap();
    }
    return true;
}

inline void DoubleBuffer::try_swap() {
    int idx = front_idx_.load(std::memory_order_relaxed);
    if (buffers_[idx].size.load(std::memory_order_relaxed) > 0) {
        do_swap();
    }
}

inline void DoubleBuffer::do_swap() {
    // swap 同步锁：保护前后端切换
    std::unique_lock<std::mutex> lock(swap_mtx_);

    // 背压：等待后端消费完旧 back buffer
    int back_idx = 1 - front_idx_.load(std::memory_order_relaxed);
    cv_.wait(lock, [this, back_idx] {
        return buffers_[back_idx].empty();
    });

    // 交换前后端身份
    int old = front_idx_.load(std::memory_order_relaxed);
    front_idx_.store(1 - old, std::memory_order_release);

    // 唤醒后端消费
    cv_.notify_one();
}

inline void DoubleBuffer::clear_back() noexcept {
    buffers_[backIndex()].clear();
    cv_.notify_one();  // 唤醒可能在 do_swap() 中等待的生产者
}

inline bool DoubleBuffer::wait_for(size_t timeout_ms) {
    std::unique_lock<std::mutex> lock(swap_mtx_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [this] {
        return !buffers_[backIndex()].empty();
    });
}

}  // namespace asynclog

#endif  // ASYNCLOG_DOUBLE_BUFFER_H_
