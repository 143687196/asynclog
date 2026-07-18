/**
 * @file logger.cpp
 * @brief Logger 单例实现 — 初始化、后端消费循环、信号处理、退出
 */

#include "asynclog/logger.h"
#include <cstdio>     // snprintf
#include <cstring>    // memset
#include <iostream>   // cerr

#ifdef _WIN32
  #include <windows.h>
#else
  #include <csignal>     // sigaction, sigemptyset, SIGINT, SIGTERM
  #include <sys/time.h>  // gettimeofday
#endif

namespace asynclog {

// ============================================================================
// 信号处理 — 只涉及文件内部的两个 static
// ============================================================================

// 信号处理函数必须是 C 风格的裸函数（POSIX 要求），只能访问 static/全局变量
// 所以放在这里做 static，不放在 Logger 类里

static std::atomic<bool> s_running{true};

#ifndef _WIN32
static void signal_handler(int /*sig*/) {
    // 信号安全规则：这里绝不能调 printf、malloc、cout、任何加锁操作
    // atomic<bool>::store() 在硬件上只是一条 LOCK XCHG 指令，永远安全
    s_running.store(false, std::memory_order_release);
}
#endif

static void setup_signal_handlers() {
#ifndef _WIN32
    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT,  &sa, nullptr);   // Ctrl+C
    sigaction(SIGTERM, &sa, nullptr);   // kill 默认信号
#endif
}

// ============================================================================
// 时间戳辅助 — 提取平台差异
// ============================================================================

#ifdef _WIN32
static void get_current_time(int& year, int& month, int& day,
                             int& hour, int& min, int& sec, int& ms) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    year = st.wYear; month = st.wMonth; day = st.wDay;
    hour = st.wHour; min = st.wMinute; sec = st.wSecond;
    ms   = st.wMilliseconds;
}
#else
static void get_current_time(int& year, int& month, int& day,
                             int& hour, int& min, int& sec, int& ms) {
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    struct tm tm_buf;
    localtime_r(&tv.tv_sec, &tm_buf);
    year = tm_buf.tm_year + 1900; month = tm_buf.tm_mon + 1;
    day  = tm_buf.tm_mday;
    hour = tm_buf.tm_hour; min = tm_buf.tm_min; sec = tm_buf.tm_sec;
    ms   = static_cast<int>(tv.tv_usec / 1000);
}
#endif

void Logger::append_timestamp(std::string& out) {
    int y, m, d, h, mi, s, ms;
    get_current_time(y, m, d, h, mi, s, ms);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "[%04d-%02d-%02d %02d:%02d:%02d.%03d] ",
                  y, m, d, h, mi, s, ms);
    out += buf;
}

// ============================================================================
// Logger 实现
// ============================================================================

void Logger::init(const Config& cfg) {
    if (initialized_.load(std::memory_order_relaxed)) {
        std::cerr << "[Logger] Already initialized" << std::endl;
        return;
    }

    config_ = cfg;

    // 1. 双缓冲
    buffer_.open(cfg.buffer_size);

    // 2. 文件输出
    sink_.open(cfg.log_dir, cfg.base_name, cfg.max_file_size, cfg.daily_roll);

    // 3. 信号处理
    setup_signal_handlers();

    // 4. 启动后端线程
    initialized_.store(true, std::memory_order_relaxed);
    backend_thread_ = std::thread(&Logger::backend_loop, this);

    // 5. 记录初始化完成
    LOG_INFO("AsyncLog initialized: {}/{}.log buffer={}KB max_size={}MB",
             cfg.log_dir, cfg.base_name,
             cfg.buffer_size / 1024,
             cfg.max_file_size / (1024 * 1024));
}

Logger::~Logger() {
    try {
        if (initialized_.load(std::memory_order_relaxed)) {
            shutdown();
        }
    } catch (...) {}
}

void Logger::shutdown() {
    if (!initialized_.load(std::memory_order_relaxed)) return;

    // 1. 设置停止标志，强制交换残留数据
    s_running.store(false, std::memory_order_release);
    buffer_.try_swap();

    // 2. 等待后端线程退出
    if (backend_thread_.joinable()) {
        backend_thread_.join();
    }

    // 3. 最后刷盘
    sink_.flush();
    sink_.close();

    initialized_.store(false, std::memory_order_relaxed);
}

// ============================================================================
// 后端消费循环
// ============================================================================

void Logger::consume_back_buffer() {
    auto& back = buffer_.back_buffer();
    size_t len = back.size.load(std::memory_order_acquire);
    if (len > 0) {
        sink_.write(back.cdata(), len);
        buffer_.clear_back();
    }
}

void Logger::backend_loop() {
    while (true) {
        buffer_.wait_for(config_.flush_interval_ms);

        consume_back_buffer();

        // 收到退出信号 → 强制清空所有残留数据
        if (!s_running.load(std::memory_order_acquire)) {
            buffer_.try_swap();      // 把 front 残留数据交换到 back
            consume_back_buffer();   // 消费掉
            if (buffer_.both_empty()) break;
        }
    }

    sink_.flush();
}

// ============================================================================
// 日志行拼接 — 从 log() 模板中提取出来，放在 .cpp 编译一次
// ============================================================================

void Logger::write_log_line(LogLevel lvl, const char* file, int line,
                            const std::string& msg) {
    std::string full;
    full.reserve(msg.size() + 64);

    // [2026-07-14 14:30:05.123] [INFO]  main.cpp:42  user alice login
    append_timestamp(full);
    full += "[";
    full += level_to_str(lvl);
    full += "] ";
    full += file;
    full += ":";
    full += std::to_string(line);
    full += "  ";
    full += msg;
    full += '\n';

    buffer_.write(full.data(), full.size());
}

}  // namespace asynclog
