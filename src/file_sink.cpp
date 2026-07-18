/**
 * @file file_sink.cpp
 * @brief 文件输出与日志滚动切割实现
 */

#include "asynclog/file_sink.h"
#include <sys/stat.h>   // mkdir, stat
#include <sys/types.h>  // mode_t
#include <cerrno>       // errno
#include <cstdio>       // rename, snprintf
#include <cstring>      // strerror
#include <ctime>        // time, localtime_r, strftime
#include <iostream>     // cerr (仅在初始化失败时使用)

// 跨平台 mkdir 兼容：Windows 只需要路径，POSIX 还需要权限模式
#ifdef _WIN32
#include <direct.h>     // _mkdir
#define ASYNCLOG_MKDIR(path, mode) _mkdir(path)
#else
#define ASYNCLOG_MKDIR(path, mode) mkdir(path, mode)
#endif

namespace asynclog {

// ============================================================================
// 构造函数
// ============================================================================

FileSink::FileSink(const std::string& log_dir,
                   const std::string& base_name,
                   size_t max_file_size,
                   bool daily_roll)
    : log_dir_(log_dir)
    , base_name_(base_name)
    , max_file_size_(max_file_size)
    , daily_roll_(daily_roll)
{
    ensure_log_dir();
    open_new_file();
}

void FileSink::open(const std::string& log_dir,
                    const std::string& base_name,
                    size_t max_file_size,
                    bool daily_roll)
{
    log_dir_       = log_dir;
    base_name_     = base_name;
    max_file_size_ = max_file_size;
    daily_roll_    = daily_roll;
    ensure_log_dir();
    open_new_file();
}

FileSink::~FileSink() {
    try {
        close();
    } catch (...) {
        // 析构函数静默吞异常
    }
}

// ============================================================================
// 目录操作
// ============================================================================

void FileSink::ensure_log_dir() {
    // mkdir 如果目录已存在会返回 -1 且 errno=EEXIST，这是正常的
    // 0755: rwxr-xr-x  (owner 可读写执行，group 和 others 只读执行)
    int ret = ASYNCLOG_MKDIR(log_dir_.c_str(), 0755);
    if (ret != 0 && errno != EEXIST) {
        std::cerr << "[FileSink] Failed to create log directory: " << log_dir_
                  << " (errno=" << errno << ": " << strerror(errno) << ")" << std::endl;
    }
}

// ============================================================================
// 文件操作
// ============================================================================

void FileSink::open_new_file() {
    current_file_path_ = make_log_path();

    // std::ios::trunc = 每次 init 全新开始，旧日志在切割时已归档，不留残留
    file_.open(current_file_path_, std::ios::trunc | std::ios::binary);

    if (!file_.is_open()) {
        std::cerr << "[FileSink] Failed to open log file: " << current_file_path_
                  << " (errno=" << errno << ": " << strerror(errno) << ")" << std::endl;
        return;
    }

    // 获取当前文件大小（用于判断是否达到大小切割阈值）
    struct stat st;
    if (stat(current_file_path_.c_str(), &st) == 0) {
        current_file_size_ = static_cast<size_t>(st.st_size);
    }

    // 记录创建时的日期（用于按天切割判断）
    file_create_day_ = today_day();
}

void FileSink::write(const char* data, size_t len) {
    if (len == 0) return;
    if (!file_.is_open()) return;

    // 写之前先检查是否需要切割
    if (should_roll()) {
        do_roll();
    }

    // 写入数据
    file_.write(data, static_cast<std::streamsize>(len));
    current_file_size_ += len;
}

void FileSink::flush() {
    if (file_.is_open()) {
        file_.flush();  // 将 C++ 流缓冲区刷入 OS 缓冲区
        // 注意：C++ 的 flush() 不保证数据落盘（只保证进入内核缓冲区）
        // 对日志场景来说这足够了——内核崩溃的情况极少。
        // 如果需要在每次 flush 后强制 fsync，生产环境可以用 fcntl + F_FULLFSYNC。
    }
}

void FileSink::close() {
    if (file_.is_open()) {
        flush();
        file_.close();
    }
}

// ============================================================================
// 切割逻辑
// ============================================================================

bool FileSink::should_roll() {
    // 检查 1：按大小切割
    if (current_file_size_ >= max_file_size_) {
        return true;
    }

    // 检查 2：按天切割
    if (daily_roll_) {
        int today = today_day();
        // file_create_day_ == 0 表示刚初始化，还没写入过，不切
        if (file_create_day_ != 0 && today != file_create_day_) {
            return true;
        }
    }

    return false;
}

void FileSink::do_roll() {
    // Step 1: 把所有数据刷到磁盘
    flush();

    // Step 2: 关闭当前文件
    file_.close();

    // Step 3: 生成新文件名（日期 + 可能的序号），重命名
    std::string date_str = today_str();
    int seq = 0;
    std::string roll_path;

    // 找第一个不存在的编号
    // 例如 server_2026-07-12.log → server_2026-07-12.1.log → .2.log ...
    do {
        roll_path = make_roll_path(date_str, seq);
        ++seq;
    } while (std::ifstream(roll_path).good());  // 文件存在 → 试下一个编号

    // rename 是原子操作（同一文件系统内），安全
    if (rename(current_file_path_.c_str(), roll_path.c_str()) != 0) {
        std::cerr << "[FileSink] Failed to rename log file: "
                  << current_file_path_ << " -> " << roll_path
                  << " (errno=" << errno << ")" << std::endl;
    }

    roll_count_++;

    // Step 4: 打开新的日志文件
    open_new_file();
}

// ============================================================================
// 路径生成
// ============================================================================

std::string FileSink::make_log_path() const {
    return log_dir_ + "/" + base_name_ + ".log";
}

std::string FileSink::make_roll_path(const std::string& date_str, int seq) const {
    std::string path = log_dir_ + "/" + base_name_ + "_" + date_str;
    if (seq > 0) {
        path += "." + std::to_string(seq);
    }
    path += ".log";
    return path;
}

// ============================================================================
// 日期工具
// ============================================================================

std::string FileSink::today_str() {
    // time(nullptr) 返回 Unix 时间戳（秒）
    std::time_t now = std::time(nullptr);

    // localtime_r 是线程安全版本的 localtime（结果存在调用者提供的 buffer 里）
    // localtime 返回内部 static buffer，多线程不安全！
    std::tm tm_buf;
    localtime_r(&now, &tm_buf);

    char buf[16];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d", &tm_buf);
    return std::string(buf);
}

int FileSink::today_day() {
    std::time_t now = std::time(nullptr);
    std::tm tm_buf;
    localtime_r(&now, &tm_buf);
    return tm_buf.tm_mday;  // 1-31
}

}  // namespace asynclog
