/**
 * @file logger.h
 * @brief 异步日志系统主入口 — 单例 Logger + 对外日志宏
 *
 * Logger (单例，总调度)
 *   ├── format()          — {} 占位符解析 (formatter.h)
 *   ├── DoubleBuffer      — 双缓冲（前端写 / 后端读）
 *   ├── FileSink          — 文件写盘 + 滚动切割
 *   └── 后端消费线程       — 从 DoubleBuffer 取数据 → FileSink 落盘
 *
 * 单例：Meyer's Singleton（C++11 起函数内 static 是线程安全的）
 * 信号：SIGINT/SIGTERM → 原子标志 → 消费完剩余日志 → 安全退出
 */

#ifndef ASYNCLOG_LOGGER_H_
#define ASYNCLOG_LOGGER_H_

#include "asynclog/double_buffer.h"
#include "asynclog/file_sink.h"
#include "asynclog/formatter.h"

#include <atomic>
#include <string>
#include <thread>

namespace asynclog {

// ============================================================================
// 日志级别
// ============================================================================

/**
 * DEBUG: 开发调试    INFO: 正常运行    WARN: 警告
 * ERROR: 错误        FATAL: 致命（程序即将退出）
 * 运行时可通过 set_level() 动态切换，低于当前级别的日志零开销跳过
 */
enum class LogLevel : int {
    DEBUG = 0,
    INFO  = 1,
    WARN  = 2,
    ERROR = 3,
    FATAL = 4,
    OFF   = 5
};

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
// Logger 单例
// ============================================================================

class Logger {
public:
    /**
     * 初始化参数。7 个字段都有默认值，最简单只需 init({})。
     *
     * log_dir   — 日志目录，默认 "./logs"
     * base_name — 文件名前缀，默认 "server" → "server.log"
     * level     — 最低输出级别，默认 DEBUG（输出所有）
     * buffer_size — 双缓冲单块大小（字节），默认 256KB
     * max_file_size — 切割阈值（字节），0 表示不按大小切割，默认 100MB
     * daily_roll — 是否按天切割，默认 true
     * flush_interval_ms — 后端超时唤醒间隔（毫秒），默认 500
     */
    struct Config {
        std::string log_dir        = "./logs";
        std::string base_name      = "server";
        LogLevel    level          = LogLevel::DEBUG;
        size_t      buffer_size    = 256 * 1024;
        size_t      max_file_size  = 100 * 1024 * 1024;
        bool        daily_roll     = true;
        size_t      flush_interval_ms = 500;
    };

    /** Meyer's Singleton — C++11 保证多线程安全 */
    static Logger& instance() {
        static Logger s_instance;
        return s_instance;
    }

    /** 初始化日志系统。程序启动时调用一次，不能重复调用 */
    void init(const Config& cfg);

    /** 优雅关闭：消费完所有剩余日志 → 刷盘 → 关文件 */
    void shutdown();

    /** 运行时修改日志级别 */
    void set_level(LogLevel level) noexcept {
        level_.store(level, std::memory_order_relaxed);
    }

    LogLevel level() const noexcept {
        return level_.load(std::memory_order_relaxed);
    }

    /**
     * 核心日志方法 — 被 LOG_* 宏调用
     * @param level 日志级别
     * @param file  源文件名（__FILE__ 自动填充）
     * @param line  行号（__LINE__ 自动填充）
     * @param fmt   格式字符串，{} 为占位符
     * @param args  零个或多个参数
     */
    template<typename... Args>
    void log(LogLevel level, const char* file, int line, const char* fmt, Args&&... args);

private:
    Logger() = default;
    ~Logger();

    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    // ===== 内部组件 =====
    Config                config_;
    std::atomic<LogLevel> level_{LogLevel::DEBUG};
    DoubleBuffer          buffer_;
    FileSink              sink_;
    std::thread           backend_thread_;
    std::atomic<bool>     initialized_{false};

    // ===== 后端线程 =====
    void backend_loop();

    // ===== 辅助 — 字符串拼接 + 写缓冲（在 .cpp 实现） =====
    void write_log_line(LogLevel level, const char* file, int line, const std::string& msg);
    void consume_back_buffer();

    // ===== 辅助 — 时间戳（在 .cpp 实现） =====
    static void append_timestamp(std::string& out);
};

// ============================================================================
// 日志宏 — 用户唯一需要关心的接口
// ============================================================================

/**
 * 使用示例：
 *   LOG_INFO("server started on port {}", 8080);
 *   LOG_ERROR("failed to open file: {} (errno={})", path, errno);
 *
 * 宏展开做了两件事：
 *   1. 检查日志级别，低于门限的零开销跳过（参数不求值）
 *   2. 调用 Logger::log()，自动传入 __FILE__ 和 __LINE__
 *
 * do { ... } while(0) 确保宏在任何 if/else 上下文中都是一个安全语句
 * ##__VA_ARGS__ 是 GNU 扩展：当可变参数为空时，前面的逗号自动消失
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
// Logger::log 模板实现（必须在头文件中——因为是模板）
// ============================================================================

template<typename... Args>
void Logger::log(LogLevel lvl, const char* file, int line, const char* fmt, Args&&... args) {
    // 格式化 + 拼接 + 写入
    write_log_line(lvl, file, line, format(fmt, std::forward<Args>(args)...));
}

}  // namespace asynclog

#endif  // ASYNCLOG_LOGGER_H_
