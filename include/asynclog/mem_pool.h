/**
 * @file mem_pool.h
 * @brief 固定内存池 — 高频日志场景下的高效内存分配方案
 *
 * ============================================================================
 * 为什么需要内存池？
 * ============================================================================
 *
 * 在高频日志场景（每秒数万条）中，每条日志都需要分配内存来存储格式化后的
 * 字符串。直接用 new/delete（底层是 malloc/free）有两个问题：
 *
 * 1. malloc 是通用分配器，内部有复杂的空闲链表和碎片整理逻辑，耗时不可预测
 * 2. 频繁分配/释放小块内存导致"内存碎片"——空闲内存总量够，但东一块西一块
 *    凑不出连续块，最终导致分配失败
 *
 * 内存池的解决思路：
 *   预分配一大块连续内存 → 切成固定大小的小块 → 用空闲链表串联
 *   alloc: 从链表头摘下一个块（O(1)，纯用户态操作）
 *   free:  把块插回链表头（O(1)，纯用户态操作）
 *
 * 整个过程没有任何系统调用，比 malloc 快 5-10 倍。
 *
 * ============================================================================
 * 多尺寸档位设计
 * ============================================================================
 *
 * 日志消息大小不一（短消息几十字节，长的可能几 KB），单个 block_size
 * 不能适配所有场景。本项目支持 4 个档位：
 *
 *   Pool_256  → 256B/块  (短日志、元数据)
 *   Pool_512  → 512B/块  (普通日志)
 *   Pool_1K   → 1KB/块   (较长日志)
 *   Pool_4K   → 4KB/块   (超长日志)
 *
 * 分配时选"能装下的最小档"，减少内部碎片。
 *
 * ============================================================================
 * 自旋锁 vs 互斥锁
 * ============================================================================
 *
 * 临界区只有两条指针赋值操作（从链表摘下一个节点），耗时约 5-10 纳秒。
 * std::mutex 的 lock/unlock 涉及系统调用（futex），耗时约 50-100 纳秒。
 * 这种情况下自旋锁（spinlock）更快——忙等几个 CPU 周期 vs 陷入内核态。
 *
 * 但自旋锁有前提：临界区必须极短，且持有锁的线程不会被抢占。本项目符合。
 */

#ifndef ASYNCLOG_MEM_POOL_H_
#define ASYNCLOG_MEM_POOL_H_

#include <atomic>
#include <cstddef>   // size_t
#include <cstdint>   // uint8_t
#include <vector>
#include <new>       // std::bad_alloc

namespace asynclog {

// ============================================================================
// 固定块内存池（单个尺寸）
// ============================================================================
class MemPool {
public:
    /**
     * @param block_size  每个块的大小（字节）
     * @param total_bytes 预分配的总字节数（会被向上取整到 block_size 的倍数）
     *
     * 示例: MemPool(512, 65536) → 128 个 512 字节的块，占用 64KB
     */
    MemPool(size_t block_size, size_t total_bytes);
    ~MemPool();

    // 禁止拷贝和移动（管理裸内存，移动语义复杂且不必要）
    MemPool(const MemPool&) = delete;
    MemPool& operator=(const MemPool&) = delete;
    MemPool(MemPool&&) = delete;
    MemPool& operator=(MemPool&&) = delete;

    /**
     * 分配一个块
     * @return 指向块的指针，如果池已耗尽返回 nullptr
     * 时间复杂度：O(1)
     * 线程安全
     */
    void* allocate() noexcept;

    /**
     * 归还一个块
     * @param ptr 由 allocate() 返回的指针，不能为 nullptr
     * 时间复杂度：O(1)
     * 线程安全
     */
    void deallocate(void* ptr) noexcept;

    // ===== 查询接口 =====
    size_t block_size()  const noexcept { return block_size_; }
    size_t total_blocks() const noexcept { return total_blocks_; }
    size_t free_count()  const noexcept { return free_count_.load(std::memory_order_relaxed); }
    bool   empty()       const noexcept { return free_count_.load(std::memory_order_relaxed) == 0; }
    bool   full()        const noexcept { return free_count_.load(std::memory_order_relaxed) == total_blocks_; }

private:
    /**
     * 空闲链表的节点 — 复用块内存本身
     *
     * 技巧：每个空闲块的前 8 字节用来存放指向下一个空闲块的指针。
     * 当块被分配出去后，这 8 字节就被用户数据覆盖了，不浪费空间。
     * 这就是"侵入式链表"——链表节点嵌入在数据结构内部而非独立分配。
     */
    struct FreeNode {
        FreeNode* next;
    };

    // 确保 FreeNode 足够大，能存放一个指针。C++17 的 static_assert 检查。
    static_assert(sizeof(FreeNode) <= sizeof(uintptr_t) + 8,
                  "FreeNode size check");

    uint8_t*    raw_memory_;    // 一整块连续内存的起始地址
    FreeNode*   free_list_;     // 空闲链表头
    size_t      block_size_;    // 每个块的大小
    size_t      total_blocks_;  // 总块数
    std::atomic<size_t> free_count_;  // 空闲块计数（用于监控）

    /**
     * 自旋锁 — 用 std::atomic_flag 实现
     *
     * std::atomic_flag 是 C++ 唯一保证"始终是无锁"的原子类型。
     * test_and_set() 返回旧值并设置为 true，是一个原子的 TAS 操作。
     * 如果旧值是 true，说明别人持锁，我们在循环里忙等（spin）。
     */
    std::atomic_flag lock_ = ATOMIC_FLAG_INIT;

    void spin_lock()   noexcept;
    void spin_unlock() noexcept;

    /**
     * 初始化空闲链表
     * 遍历整块内存，把每个块串起来：
     *   [块0] → [块1] → [块2] → ... → [块N-1] → nullptr
     */
    void init_free_list() noexcept;
};

// ============================================================================
// 多尺寸内存池 — 根据分配大小自动路由到合适的池
// ============================================================================
class MultiPool {
public:
    MultiPool();
    ~MultiPool() = default;

    MultiPool(const MultiPool&) = delete;
    MultiPool& operator=(const MultiPool&) = delete;

    /**
     * 分配内存
     * @param size 请求的字节数
     * @return 指向内存块的指针
     *
     * 路由策略：选择 block_size >= size 的最小池
     *   0   ~ 256B → Pool_256
     *   257B ~ 512B → Pool_512
     *   513B ~ 1KB  → Pool_1K
     *   1KB  ~ 4KB  → Pool_4K
     *   > 4KB       → 回退到系统 new（大日志极少，不值得预分配）
     */
    void* allocate(size_t size);
    void  deallocate(void* ptr, size_t size);

    // ===== 统计接口 =====
    size_t total_allocated() const noexcept;   // 所有池的总分配次数
    size_t fallback_count()  const noexcept;   // 回退到系统 new 的次数

private:
    // 4 个尺寸档位
    MemPool pool_256_;
    MemPool pool_512_;
    MemPool pool_1k_;
    MemPool pool_4k_;

    std::atomic<size_t> fallback_count_{0};   // 超过 4KB 的分配次数
};

}  // namespace asynclog

#endif  // ASYNCLOG_MEM_POOL_H_
