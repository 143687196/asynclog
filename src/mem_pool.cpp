/**
 * @file mem_pool.cpp
 * @brief 固定内存池实现
 */

#include "asynclog/mem_pool.h"
#include <cstdlib>    // std::malloc, std::free
#include <cstring>    // std::memset
#include <algorithm>  // std::max

namespace asynclog {

// ============================================================================
// MemPool 实现
// ============================================================================

MemPool::MemPool(size_t block_size, size_t total_bytes)
    : block_size_(std::max(block_size, sizeof(FreeNode))),  // 块至少能放下一个指针
      total_blocks_(total_bytes / block_size_)
{
    // 用 malloc 一次申请一整块连续内存。
    // 为什么不用 new？new 会调用构造函数，这里只需要原始内存。
    raw_memory_ = static_cast<uint8_t*>(std::malloc(block_size_ * total_blocks_));
    if (raw_memory_ == nullptr) {
        throw std::bad_alloc();
    }

    // 初始化为 0，方便调试（非必须，但不影响性能——只做一次）
    std::memset(raw_memory_, 0, block_size_ * total_blocks_);

    init_free_list();
    free_count_.store(total_blocks_, std::memory_order_relaxed);
}

MemPool::~MemPool() {
    std::free(raw_memory_);
    raw_memory_ = nullptr;
    free_list_ = nullptr;
}

void MemPool::init_free_list() noexcept {
    // 遍历整个内存区域，把每个块链接到下一个
    free_list_ = reinterpret_cast<FreeNode*>(raw_memory_);
    FreeNode* current = free_list_;

    for (size_t i = 0; i < total_blocks_ - 1; ++i) {
        // 下一个块在当前块之后 block_size_ 字节处
        FreeNode* next_block = reinterpret_cast<FreeNode*>(
            raw_memory_ + (i + 1) * block_size_
        );
        current->next = next_block;
        current = next_block;
    }
    // 最后一个块
    current->next = nullptr;
}

void MemPool::spin_lock() noexcept {
    while (lock_.test_and_set(std::memory_order_acquire)) {
        // 自旋等待——CPU 空转循环直到获取锁
        // 在 x86 上，test_and_set 底层是 LOCK XCHG 指令
        // 临界区只有两条指针赋值，等待时间极短（几个 CPU 周期）
        //
        // 生产优化：可以在循环体内加一条 _mm_pause() (PAUSE 指令)
        // 来减少 CPU 流水线浪费和功耗，但这里为了纯标准库，省略
    }
}

void MemPool::spin_unlock() noexcept {
    lock_.clear(std::memory_order_release);
}

void* MemPool::allocate() noexcept {
    spin_lock();

    if (free_list_ == nullptr) {
        // 池耗尽——所有块都在使用中
        spin_unlock();
        return nullptr;
    }

    // 从空闲链表头部摘下一个块
    FreeNode* node = free_list_;
    free_list_ = node->next;
    free_count_.fetch_sub(1, std::memory_order_relaxed);

    spin_unlock();
    return static_cast<void*>(node);
}

void MemPool::deallocate(void* ptr) noexcept {
    if (ptr == nullptr) return;

    spin_lock();

    // 把归还的块插入空闲链表头部（最快，O(1)）
    FreeNode* node = static_cast<FreeNode*>(ptr);
    node->next = free_list_;
    free_list_ = node;
    free_count_.fetch_add(1, std::memory_order_relaxed);

    spin_unlock();
}

// ============================================================================
// MultiPool 实现
// ============================================================================

// 构造函数：根据典型日志场景预分配各档位内存
MultiPool::MultiPool()
    // 256B 块 × 256 个 = 64KB   (短日志、元数据节点)
    : pool_256_(256,   64 * 1024)
    // 512B 块 × 256 个 = 128KB  (普通日志，最多)
    , pool_512_(512,  128 * 1024)
    // 1KB 块 × 256 个  = 256KB  (较长日志)
    , pool_1k_(1024,  256 * 1024)
    // 4KB 块 × 128 个  = 512KB  (超长日志，较少)
    , pool_4k_(4096,  512 * 1024)
{
    // 总计预分配约 960KB
    // 对于每秒 10 万条日志的极端场景，这个池够用
}

void* MultiPool::allocate(size_t size) {
    // 按请求大小路由到最合适的池——选"能装下的最小块"
    if (size <= 256) {
        void* ptr = pool_256_.allocate();
        if (ptr) return ptr;  // 池中有可用块
        // 如果这个池耗尽了，fall through 尝试更大池
    }
    if (size <= 512) {
        void* ptr = pool_512_.allocate();
        if (ptr) return ptr;
    }
    if (size <= 1024) {
        void* ptr = pool_1k_.allocate();
        if (ptr) return ptr;
    }
    if (size <= 4096) {
        void* ptr = pool_4k_.allocate();
        if (ptr) return ptr;
    }

    // 所有池都耗尽或超过 4KB，回退到系统 malloc
    // 这种情况极少——通常是异常长的日志
    fallback_count_.fetch_add(1, std::memory_order_relaxed);
    return std::malloc(size);
}

void MultiPool::deallocate(void* ptr, size_t size) {
    if (ptr == nullptr) return;

    // 根据大小归还到对应池
    if (size <= 256) {
        pool_256_.deallocate(ptr);
    } else if (size <= 512) {
        pool_512_.deallocate(ptr);
    } else if (size <= 1024) {
        pool_1k_.deallocate(ptr);
    } else if (size <= 4096) {
        pool_4k_.deallocate(ptr);
    } else {
        // 回退分配的，用 free 释放
        std::free(ptr);
    }
}

size_t MultiPool::total_allocated() const noexcept {
    return (pool_256_.total_blocks()  - pool_256_.free_count())
         + (pool_512_.total_blocks()  - pool_512_.free_count())
         + (pool_1k_.total_blocks()   - pool_1k_.free_count())
         + (pool_4k_.total_blocks()   - pool_4k_.free_count());
}

size_t MultiPool::fallback_count() const noexcept {
    return fallback_count_.load(std::memory_order_relaxed);
}

}  // namespace asynclog
