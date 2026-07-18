/**
 * @file file_sink.h
 * @brief 文件输出与日志滚动切割
 *
 * 切割触发条件（满足任意一个即触发）：
 *   1. 按大小：当前文件超过 max_file_size（如 100MB）
 *   2. 按天：  文件创建日期 != 当前日期
 *
 * 切割流程：flush → close → rename 归档 → 打开新文件
 *
 * 文件名规则：
 *   当前：  ./logs/server.log
 *   归档：  ./logs/server_2026-07-14.log      (按天)
 *          ./logs/server_2026-07-14.1.log      (同一天多次切)
 */

#ifndef ASYNCLOG_FILE_SINK_H_
#define ASYNCLOG_FILE_SINK_H_

#include <fstream>
#include <string>
#include <ctime>

namespace asynclog {

class FileSink {
public:
    /** 默认构造：不打开任何文件，需调用 open() 后才可用 */
    FileSink() = default;

    /**
     * 构造并立即打开日志文件
     * @param log_dir       日志目录，如 "./logs"
     * @param base_name     文件名前缀，如 "server"
     * @param max_file_size 单文件最大字节，超过则切割，0 表示不按大小切割
     * @param daily_roll    是否按天切割
     */
    FileSink(const std::string& log_dir,
             const std::string& base_name,
             size_t max_file_size,
             bool daily_roll);
    ~FileSink();

    // 不可拷贝，不可移动（持有 ofstream）
    FileSink(const FileSink&) = delete;
    FileSink& operator=(const FileSink&) = delete;

    /**
     * 打开日志文件（仅在默认构造后调用）
     * 参数含义同构造函数
     */
    void open(const std::string& log_dir,
              const std::string& base_name,
              size_t max_file_size,
              bool daily_roll);

    /** 写入数据，内部自动检查切割条件 */
    void write(const char* data, size_t len);

    /** 刷盘 */
    void flush();

    /** 关闭文件 */
    void close();

    /** 当前日志文件路径（用于测试验证） */
    const std::string& current_path() const noexcept { return current_file_path_; }

    /** 已切割归档次数 */
    size_t roll_count() const noexcept { return roll_count_; }

private:
    std::string   log_dir_       = "./logs";
    std::string   base_name_     = "server";
    size_t        max_file_size_ = 100 * 1024 * 1024;
    bool          daily_roll_    = true;

    std::ofstream file_;
    std::string   current_file_path_;
    size_t        current_file_size_ = 0;
    int           file_create_day_   = 0;   // 文件创建时是几号
    size_t        roll_count_        = 0;

    void ensure_log_dir();
    void open_new_file();
    bool should_roll();
    void do_roll();
    std::string make_log_path() const;
    std::string make_roll_path(const std::string& date_str, int seq = 0) const;
    static std::string today_str();
    static int today_day();
};

}  // namespace asynclog

#endif  // ASYNCLOG_FILE_SINK_H_
