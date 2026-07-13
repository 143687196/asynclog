/**
 * @file concurrent_test.cpp
 * @brief 异步日志系统并发压力测试
 *
 * 测试场景：
 *   8 个写线程 × 100,000 条/线程 = 800,000 条日志
 *   随机级别 + 随机参数，验证日志完整性
 *
 * 构建与运行：
 *   cd build && cmake .. && make -j$(nproc)
 *   ./tests/async_log_test
 */

#include "asynclog/logger.h"
#include <atomic>
#include <chrono>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <random>
#include <string>
#include <thread>
#include <vector>

using namespace asynclog;

int main() {
    const int THREADS    = 8;
    const int MSG_PER    = 100000;
    const int TOTAL      = THREADS * MSG_PER;

    std::cout << "\n=== AsyncLog Concurrent Test ===" << std::endl;
    std::cout << "Threads: " << THREADS
              << " | Msg/thread: " << MSG_PER
              << " | Total: " << TOTAL << std::endl << std::endl;

    // 1. 初始化
    Logger::Config cfg;
    cfg.log_dir          = "./logs";
    cfg.base_name        = "test";
    cfg.level            = LogLevel::DEBUG;
    cfg.buffer_size      = 256 * 1024;
    cfg.max_file_size    = 500 * 1024 * 1024;  // 500MB, 避免测试中触发切割
    cfg.flush_interval_ms = 100;
    Logger::instance().init(cfg);

    // 2. 多线程并发写日志
    std::atomic<int> written{0};
    auto t0 = std::chrono::steady_clock::now();

    std::vector<std::thread> threads;
    threads.reserve(THREADS);

    for (int tid = 0; tid < THREADS; ++tid) {
        threads.emplace_back([&, tid]() {
            std::mt19937 rng(static_cast<unsigned>(tid + 42));
            std::uniform_int_distribution<int> ldist(0, 3);
            std::uniform_int_distribution<int> idist(1, 10000);
            std::uniform_int_distribution<int> ipdist(1, 254);

            for (int i = 0; i < MSG_PER; ++i) {
                int lvl = ldist(rng);
                int uid = idist(rng);
                int a = ipdist(rng), b = ipdist(rng);
                int c = ipdist(rng), d = ipdist(rng);

                switch (lvl) {
                    case 0:
                        LOG_DEBUG("T{} msg#{}: pkt user {}", tid, i, uid);
                        break;
                    case 1:
                        LOG_INFO("T{}: user {} from {}.{}.{}.{}",
                                 tid, uid, a, b, c, d);
                        break;
                    case 2:
                        LOG_WARN("T{}: user {} timeout {}s",
                                 tid, uid, i % 3600);
                        break;
                    case 3:
                        LOG_ERROR("T{}: refused user {} "
                                  "{}.{}.{}.{}:{} r{}",
                                  tid, uid, a, b, c, d,
                                  8080 + (i % 100), i % 5);
                        break;
                }
                written.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    for (auto& t : threads) t.join();

    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - t0).count();
    double secs = elapsed / 1000.0;

    std::cout << "Written: " << written.load()
              << " in " << std::fixed << std::setprecision(2)
              << secs << "s" << std::endl;

    // 3. 等待后端消费 + 优雅退出
    std::cout << "Draining backend..." << std::endl;
    std::this_thread::sleep_for(std::chrono::seconds(3));
    Logger::instance().shutdown();
    std::cout << "Shutdown done." << std::endl;

    // 4. 验证日志文件
    std::cout << "\n=== Verification ===" << std::endl;

    std::string path = cfg.log_dir + "/" + cfg.base_name + ".log";
    std::ifstream f(path);

    int lines = 0, dc = 0, ic = 0, wc = 0, ec = 0, bad = 0;
    std::string line;

    while (std::getline(f, line)) {
        ++lines;
        if (line.size() < 30 || line[0] != '[') { ++bad; continue; }
        if (line.find("[DEBUG]") != std::string::npos)      ++dc;
        else if (line.find("[INFO]") != std::string::npos)  ++ic;
        else if (line.find("[WARN]") != std::string::npos)  ++wc;
        else if (line.find("[ERROR]") != std::string::npos) ++ec;
    }

    int expected = TOTAL + 1;
    bool pass = (lines == expected && bad == 0);

    std::cout << "Expected: " << expected
              << " | Actual: " << lines
              << " [" << (lines == expected ? "PASS" : "FAIL") << "]"
              << std::endl;
    std::cout << "Malformed: " << bad
              << " [" << (bad == 0 ? "PASS" : "FAIL") << "]"
              << std::endl;
    std::cout << "Levels: D=" << dc << " I=" << ic
              << " W=" << wc << " E=" << ec << std::endl;
    std::cout << "Throughput: "
              << (secs > 0 ? static_cast<int>(TOTAL / secs) : 0)
              << " msg/s" << std::endl;
    std::cout << "\n=== " << (pass ? "ALL TESTS PASSED" : "TEST FAILED")
              << " ===" << std::endl;

    return pass ? 0 : 1;
}
