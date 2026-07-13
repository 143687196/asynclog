/**
 * @file logger.cpp
 * @brief Logger 单例实现 — 信号处理 + 后端消费循环 + 初始化/退出
 */

#include "asynclog/logger.h"
#include <cstring>    // strrchr
#include <iostream>   // cerr
#include <cstdio>     // snprintf

// 跨平台头文件
#ifdef _WIN32
  #include <windows.h>   // GetLocalTime for timestamp
  #define localtime_r(t, tm) localtime_s(tm, t)  // MinGW localtime_s vs POSIX localtime_r
#else
  #include <csignal>     // sigaction, sigemptyset, SIGINT, SIGTERM
  #include <sys/time.h>  // gettimeofday
#endif

namespace asynclog {

// ============================================================================
// 信号处理 — 全局状态
// ============================================================================

namespace signal_handler {

    std::atomic<bool> g_running{true};

#ifndef _WIN32
    // POSIX 信号处理函数
    // 只做一件事：设置原子标志位，不调用任何非信号安全的函数
    static void handler(int /*sig*/) {
        g_running.store(false, std::memory_order_release);
    }

    void setup() {
        struct sigaction sa;
        std::memset(&sa, 0, sizeof(sa));
        sa.sa_handler = handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;

        // SIGINT:  Ctrl+C
        // SIGTERM: kill 默认信号
        sigaction(SIGINT,  &sa, nullptr);
        sigaction(SIGTERM, &sa, nullptr);
    }
#else
    // Windows: 信号处理简化（MinGW 不完全支持 POSIX 信号）
    // 在 Windows 上通过 Ctrl+C 关闭时直接刷盘退出
    void setup() {
        // Windows 上的优雅退出通过 shutdown() 手动触发
        // signal() 在 Windows 上的行为与 POSIX 不同，这里不做注册
    }
#endif

}  // namespace signal_handler

// ============================================================================
// Logger 实现
// ============================================================================

void Logger::init(const Config& cfg) {
    if (started_.load(std::memory_order_acquire)) {
        std::cerr << "[Logger] Already initialized, ignoring duplicate init()" << std::endl;
        return;
    }

    cfg_ = cfg;

    // 1. 初始化双缓冲（用 unique_ptr 管理，因为 DoubleBuffer 不可拷贝/移动）
    double_buffer_ = std::make_unique<DoubleBuffer>(cfg_.buffer_size);

    // 2. 初始化文件输出
    file_cfg_.log_dir   = cfg_.log_dir;
    file_cfg_.base_name = cfg_.base_name;
    file_cfg_.max_file_size = cfg_.max_file_size;
    file_cfg_.daily_roll    = cfg_.daily_roll;
    file_sink_ = std::make_unique<FileSink>(file_cfg_);

    // 3. 注册信号处理
    signal_handler::setup();

    // 4. 启动后端消费线程
    started_.store(true, std::memory_order_release);
    backend_thread_ = std::thread(&Logger::backend_loop, this);

    // 5. 输出启动日志
    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "AsyncLog initialized: dir=%s/%s.log level=DEBUG buffer=%zuKB max_size=%zuMB",
                  cfg_.log_dir.c_str(), cfg_.base_name.c_str(),
                  cfg_.buffer_size / 1024,
                  cfg_.max_file_size / (1024 * 1024));
    log(LogLevel::INFO, "logger.cpp", 0, buf);
}

Logger::~Logger() {
    try {
        if (started_.load(std::memory_order_acquire)) {
            shutdown();
        }
    } catch (...) {
        // 析构函数不抛出异常
    }
}

void Logger::shutdown() {
    if (!started_.load(std::memory_order_acquire)) return;

    // 1. 标记停止
    signal_handler::g_running.store(false, std::memory_order_release);

    // 2. 强制 swap：把前端缓冲区残余数据交到后端
    if (double_buffer_) {
        double_buffer_->try_swap();
    }

    // 3. 等待后端线程结束
    if (backend_thread_.joinable()) {
        backend_thread_.join();
    }

    // 4. 刷盘并关闭文件
    if (file_sink_) {
        file_sink_->flush();
        file_sink_->close();
    }

    started_.store(false, std::memory_order_release);
}

// ============================================================================
// 后端消费循环 — 日志异步落盘的心脏
// ============================================================================

void Logger::backend_loop() {
    while (true) {
        // 阻塞等待：有数据 或 超时
        double_buffer_->wait_for(cfg_.flush_interval_ms);

        // 获取后端缓冲区并消费
        auto& back = double_buffer_->back_buffer();
        size_t len = back.size.load(std::memory_order_acquire);

        if (len > 0) {
            file_sink_->write(back.cdata(), len);
            double_buffer_->clear_back();
        }

        // 退出检查
        if (!signal_handler::is_running()) {
            // 尝试把 front 中残留的数据 swap 到 back
            double_buffer_->try_swap();

            // 再次消费 back（刚才 swap 过来的）
            auto& back2 = double_buffer_->back_buffer();
            size_t len2 = back2.size.load(std::memory_order_acquire);
            if (len2 > 0) {
                file_sink_->write(back2.cdata(), len2);
                double_buffer_->clear_back();
            }

            // 确认已全部清空
            if (double_buffer_->both_empty()) {
                break;
            }
        }
    }

    file_sink_->flush();
}

// ============================================================================
// 辅助方法
// ============================================================================

void Logger::append_timestamp(std::string& out) {
    char buf[64];  // 足够容纳完整时间戳 + 安全边距
    int ms = 0;

#ifdef _WIN32
    // Windows: 使用 GetLocalTime
    SYSTEMTIME st;
    GetLocalTime(&st);
    int year   = st.wYear;
    int month  = st.wMonth;
    int day    = st.wDay;
    int hour   = st.wHour;
    int min    = st.wMinute;
    int sec    = st.wSecond;
    ms         = st.wMilliseconds;
#else
    // POSIX: 使用 gettimeofday + localtime_r
    struct timeval tv;
    gettimeofday(&tv, nullptr);

    struct tm tm_buf;
    localtime_r(&tv.tv_sec, &tm_buf);

    int year   = tm_buf.tm_year + 1900;
    int month  = tm_buf.tm_mon  + 1;
    int day    = tm_buf.tm_mday;
    int hour   = tm_buf.tm_hour;
    int min    = tm_buf.tm_min;
    int sec    = tm_buf.tm_sec;
    ms         = static_cast<int>(tv.tv_usec / 1000);
#endif

    std::snprintf(buf, sizeof(buf),
                  "[%04d-%02d-%02d %02d:%02d:%02d.%03d] ",
                  year, month, day, hour, min, sec, ms);
    out += buf;
}

}  // namespace asynclog
