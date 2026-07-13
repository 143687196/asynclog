/**
 * @file logger.h
 * @brief 异步日志系统主入口 — 单例 Logger + 对外日志宏
 *
 * ============================================================================
 * 架构概览
 * ============================================================================
 *
 *   Logger (单例，总调度)
 *     ├── Formatter::format()   — {} 占位符解析
 *     ├── MemPool               — 固定内存池（备用于未来 LogNode 分配）
 *     ├── DoubleBuffer          — 无锁双缓冲（前端写 / 后端读）
 *     ├── FileSink              — 文件写盘 + 滚动切割
 *     └── 后端消费线程           — 从 DoubleBuffer 取数据 → FileSink
 *
 * ============================================================================
 * 单例模式 — Meyer's Singleton
 * ============================================================================
 *
 * C++11 起，函数内 static 局部变量的初始化是线程安全的！
 * 编译器保证：如果多个线程同时首次进入 instance()，只有一个线程执行
 * 构造函数，其他线程阻塞等待构造完成。
 *
 *   Logger& Logger::instance() {
 *       static Logger s_instance;  // ← C++11 保证线程安全
 *       return s_instance;
 *   }
 *
 * 这比传统的 double-checked locking (DCL) 简洁且正确得多。
 *
 * ============================================================================
 * 后端消费循环
 * ============================================================================
 *
 * Logger 启动后会创建一个后台线程，循环执行：
 *
 *   while (running):
 *       wait_for_data(500ms timeout)
 *       data = back_buffer.data()
 *       file_sink.write(data)
 *       clear_back()
 *
 * 每当 DoubleBuffer swap 时，后端线程被唤醒 → 取 back buffer → 写盘。
 * 500ms 超时确保即使没有 swap（日志量很少），数据也能及时落盘。
 *
 * ============================================================================
 * 信号优雅退出
 * ============================================================================
 *
 * 收到 SIGINT/SIGTERM → 信号处理函数设置 g_running = false（原子操作）
 * → 后端消费循环检测到 running==false && 缓冲区空 → 退出 → flush → close
 *
 * 关键：退出条件是 "running==false AND 缓冲区为空"，两者缺一不可。
 * 确保收到退出信号后，所有已提交的日志都能被消费完。
 */

#ifndef ASYNCLOG_LOGGER_H_
#define ASYNCLOG_LOGGER_H_

#include "asynclog/double_buffer.h"
#include "asynclog/file_sink.h"
#include "asynclog/formatter.h"
#include "asynclog/mem_pool.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <ctime>
#include <string>
#include <thread>
#include <sys/time.h>   // gettimeofday

namespace asynclog {

// ============================================================================
// 日志级别
// ============================================================================

/**
 * 日志级别从低到高排列。设置级别后，低于该级别的日志会被宏静默丢弃。
 *
 * 使用场景：
 *   DEBUG — 开发调试，输出变量值、函数调用栈
 *   INFO  — 正常业务事件（用户登录、连接建立）
 *   WARN  — 恢复性异常（接近资源上限、重试成功）
 *   ERROR — 非恢复性异常（请求失败、文件不存在）
 *   FATAL — 致命错误，程序即将退出（数据库连接断开）
 */
enum class LogLevel : int {
    DEBUG = 0,
    INFO  = 1,
    WARN  = 2,
    ERROR = 3,
    FATAL = 4,
    OFF   = 5   // 关闭所有日志输出
};

/** 将日志级别转为可读字符串 */
inline const char* level_to_str(LogLevel level) {
    switch (level) {
        case LogLevel::DEBUG: return "DEBUG";
        case LogLevel::INFO:  return "INFO";
        case LogLevel::WARN:  return "WARN";
        case LogLevel::ERROR: return "ERROR";
        case LogLevel::FATAL: return "FATAL";
        default:              return "?";
    }
}

// ============================================================================
// 信号处理
// ============================================================================

/**
 * 信号处理模块
 *
 * 为什么单独拿出来而不是放在 Logger 里？
 *   信号处理函数必须是 C 风格的裸函数（不能是成员函数），且只能访问
 *   全局/静态变量。所以 g_running 必须是一个全局/命名空间级别的变量。
 */
namespace signal_handler {
    extern std::atomic<bool> g_running;

    /** 注册 SIGINT 和 SIGTERM 的信号处理函数 */
    void setup();

    /** 检查是否应该继续运行 */
    inline bool is_running() {
        return g_running.load(std::memory_order_acquire);
    }
}  // namespace signal_handler

// ============================================================================
// Logger 单例
// ============================================================================

class Logger {
public:
    struct Config {
        std::string log_dir        = "./logs";
        std::string base_name      = "server";
        LogLevel    level          = LogLevel::DEBUG;
        size_t      buffer_size    = 256 * 1024;          // 双缓冲单块大小
        size_t      max_file_size  = 100 * 1024 * 1024;   // 单文件最大 100MB
        bool        daily_roll     = true;
        size_t      flush_interval_ms = 500;              // 后端超时唤醒间隔
    };

    /** Meyer's Singleton — C++11 线程安全 */
    static Logger& instance() {
        static Logger s_instance;
        return s_instance;
    }

    /**
     * 初始化日志系统
     *
     * 必须在程序启动时调用，且只能调用一次。
     * 会：创建日志目录 → 打开日志文件 → 注册信号处理 → 启动后端线程
     */
    void init(const Config& cfg);

    /** 优雅关闭：等待后端线程消费完剩余日志后退出 */
    void shutdown();

    /** 运行时动态修改日志级别 */
    void set_level(LogLevel level) noexcept {
        level_.store(level, std::memory_order_release);
    }

    LogLevel level() const noexcept {
        return level_.load(std::memory_order_acquire);
    }

    /**
     * 核心日志方法 — 被 LOG_* 宏调用
     *
     * 流程：
     *   1. 级别检查（低于当前级别 → 直接返回）
     *   2. 格式化（占位符替换）
     *   3. 组装完整日志行：[时间戳] [级别] 文件名:行号 消息
     *   4. 写入 DoubleBuffer 前端
     *
     * @param level 日志级别
     * @param file  源文件名（__FILE__ 宏自动填充）
     * @param line  源文件行号（__LINE__ 宏自动填充）
     * @param fmt   格式字符串
     * @param args  可变参数
     */
    template<typename... Args>
    void log(LogLevel level, const char* file, int line, const char* fmt, Args&&... args);

private:
    Logger() = default;
    ~Logger();

    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    // ===== 内部组件 =====
    Config                  cfg_;
    std::atomic<LogLevel>   level_{LogLevel::DEBUG};
    std::unique_ptr<DoubleBuffer> double_buffer_;  // unique_ptr: init 时构造
    FileSink::Config        file_cfg_;
    std::unique_ptr<FileSink> file_sink_;          // init 时创建
    std::thread             backend_thread_;
    std::atomic<bool>       started_{false};

    // ===== 辅助方法 =====
    void backend_loop();
    void build_log_line(std::string& out, LogLevel level,
                        const char* file, int line,
                        const char* msg);
    static void append_timestamp(std::string& out);
};

// ============================================================================
// 日志宏 — 用户唯一需要关心的接口
// ============================================================================

/**
 * 使用示例：
 *   LOG_DEBUG("user {} connected from {}", name, ip);
 *   LOG_INFO("server started on port {}", port);
 *   LOG_WARN("memory usage {}%, approaching limit", pct);
 *   LOG_ERROR("failed to open file: {} (errno={})", path, errno);
 *   LOG_FATAL("database connection lost, shutting down");
 *
 * 宏展开后做了两件事：
 *   1. 检查当前日志级别，低于门限的话什么都不执行（零开销）
 *   2. 调用 Logger::log()，自动传入 __FILE__ 和 __LINE__
 *
 * do { ... } while(0) 的作用：
 *   确保宏在任何控制流上下文中都是一个"语句"，例如：
 *     if (cond) LOG_INFO("x");  // 不加 do-while 会语法错误
 *     else do_something();
 */

#define LOG_DEBUG(fmt, ...)                                                     \
    do {                                                                        \
        if (::asynclog::Logger::instance().level() <= ::asynclog::LogLevel::DEBUG) \
            ::asynclog::Logger::instance().log(                                 \
                ::asynclog::LogLevel::DEBUG, __FILE__, __LINE__, fmt, ##__VA_ARGS__); \
    } while(0)

#define LOG_INFO(fmt, ...)                                                      \
    do {                                                                        \
        if (::asynclog::Logger::instance().level() <= ::asynclog::LogLevel::INFO) \
            ::asynclog::Logger::instance().log(                                 \
                ::asynclog::LogLevel::INFO, __FILE__, __LINE__, fmt, ##__VA_ARGS__); \
    } while(0)

#define LOG_WARN(fmt, ...)                                                      \
    do {                                                                        \
        if (::asynclog::Logger::instance().level() <= ::asynclog::LogLevel::WARN) \
            ::asynclog::Logger::instance().log(                                 \
                ::asynclog::LogLevel::WARN, __FILE__, __LINE__, fmt, ##__VA_ARGS__); \
    } while(0)

#define LOG_ERROR(fmt, ...)                                                     \
    do {                                                                        \
        if (::asynclog::Logger::instance().level() <= ::asynclog::LogLevel::ERROR) \
            ::asynclog::Logger::instance().log(                                 \
                ::asynclog::LogLevel::ERROR, __FILE__, __LINE__, fmt, ##__VA_ARGS__); \
    } while(0)

#define LOG_FATAL(fmt, ...)                                                     \
    do {                                                                        \
        if (::asynclog::Logger::instance().level() <= ::asynclog::LogLevel::FATAL) \
            ::asynclog::Logger::instance().log(                                 \
                ::asynclog::LogLevel::FATAL, __FILE__, __LINE__, fmt, ##__VA_ARGS__); \
    } while(0)

// ============================================================================
// Logger::log 模板实现（必须在头文件中）
// ============================================================================

template<typename... Args>
void Logger::log(LogLevel lvl, const char* file, int line, const char* fmt, Args&&... args) {
    // 1. 格式化：{} 占位符 → 实际字符串
    std::string msg = format(fmt, std::forward<Args>(args)...);

    // 2. 组装完整日志行
    //    格式：[2026-07-13 14:30:05.123] [INFO]  main.cpp:42  user alice login
    std::string full_log;
    full_log.reserve(msg.size() + 64);
    append_timestamp(full_log);           // "[2026-07-13 14:30:05.123] "
    full_log += "[";
    full_log += level_to_str(lvl);
    full_log += "] ";
    full_log += file;                     // "main.cpp"
    full_log += ":";
    full_log += std::to_string(line);      // "42"
    full_log += "  ";
    full_log += msg;
    full_log += '\n';

    // 3. 写入双缓冲前端（无锁操作）
    double_buffer_->write(full_log.data(), full_log.size());
}

}  // namespace asynclog

#endif  // ASYNCLOG_LOGGER_H_
