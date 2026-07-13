/**
 * @file file_sink.h
 * @brief 文件输出与日志滚动切割
 *
 * ============================================================================
 * 滚动切割 (Log Rotation)
 * ============================================================================
 *
 * 切割触发条件（满足任意一个即触发）：
 *   1. 按大小：当前文件超过 max_file_size（如 100MB）
 *   2. 按天：  文件创建日期 != 当前日期（过了午夜）
 *
 * 切割流程：
 *   do_roll():
 *     1. flush() — 把缓冲区刷到磁盘
 *     2. close() — 关闭旧文件
 *     3. 找可用的编号 rename("server.log", "server_2026-07-12.log")
 *        如果已存在 → "server_2026-07-12.1.log" → .2.log ...
 *     4. open_new_file() — 打开新的 server.log
 *
 * 为什么"先开新文件、成功后再关旧文件"？
 *   如果在切割过程中程序崩溃，至少旧文件是完好且已刷盘的。
 *
 * ============================================================================
 * 文件名规则
 * ============================================================================
 *
 * 当前写入:   ./logs/server.log
 * 历史文件:   ./logs/server_2026-07-12.log       (按天切)
 *            ./logs/server_2026-07-12.1.log       (同一天第2次切，按大小)
 *            ./logs/server_2026-07-12.2.log       (同一天第3次切)
 */

#ifndef ASYNCLOG_FILE_SINK_H_
#define ASYNCLOG_FILE_SINK_H_

#include <fstream>
#include <string>
#include <ctime>

namespace asynclog {

class FileSink {
public:
    struct Config {
        std::string log_dir     = "./logs";          // 日志目录
        std::string base_name   = "server";          // 文件名前缀
        size_t      max_file_size = 100 * 1024 * 1024; // 单文件最大字节，默认 100MB
        bool        daily_roll    = true;             // 是否启用按天切割
    };

    explicit FileSink(const Config& cfg);
    ~FileSink();

    // 禁止拷贝
    FileSink(const FileSink&) = delete;
    FileSink& operator=(const FileSink&) = delete;

    /**
     * 写入数据到日志文件
     * 内部自动检查切割条件，必要时先切割再写入
     *
     * @param data 数据指针
     * @param len  数据字节数
     */
    void write(const char* data, size_t len);

    /** 强制将缓冲区刷到磁盘（fsync 级别的保证） */
    void flush();

    /** 关闭文件 */
    void close();

    /** 当前日志文件路径（用于测试验证） */
    const std::string& current_path() const noexcept { return current_file_path_; }

    /** 历史文件数量 */
    size_t roll_count() const noexcept { return roll_count_; }

private:
    Config cfg_;
    std::ofstream file_;
    std::string current_file_path_;
    size_t current_file_size_{0};

    // 按天切割的状态：记录文件创建时是几号
    int file_create_day_{0};

    // 切割计数
    size_t roll_count_{0};

    /** 确保日志目录存在 */
    void ensure_log_dir();

    /** 创建并打开新的日志文件 */
    void open_new_file();

    /** 检查是否需要切割 */
    bool should_roll();

    /** 执行切割（关闭 + 重命名 + 开新文件） */
    void do_roll();

    /** 生成当前写入文件的完整路径：<log_dir>/<base_name>.log */
    std::string make_log_path() const;

    /**
     * 生成历史文件的完整路径
     * @param date_str 日期字符串，如 "2026-07-12"
     * @param seq      序号，0 表示不加序号
     */
    std::string make_roll_path(const std::string& date_str, int seq = 0) const;

    /** 获取今天的日期字符串 "YYYY-MM-DD" */
    static std::string today_str();

    /** 获取今天是几号（1-31） */
    static int today_day();
};

}  // namespace asynclog

#endif  // ASYNCLOG_FILE_SINK_H_
