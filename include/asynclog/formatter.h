/**
 * @file formatter.h
 * @brief 轻量级 {} 占位符格式化器
 *
 * ============================================================================
 * 设计目标
 * ============================================================================
 *
 * 提供类似 fmtlib/spdlog 的格式化体验： "hello {} value={}" 风格。
 * 纯 C++17 标准库实现，无第三方依赖。
 *
 * 不支持 fmtlib 的高级特性（如 {:04d} 格式控制、命名参数、编译期检查），
 * 只做基本的 {} 占位符替换。这已经满足日志库 95% 的需求。
 *
 * ============================================================================
 * 实现原理
 * ============================================================================
 *
 * 核心是 C++17 变参模板 + 编译期递归展开：
 *
 *   format("{} + {} = {}", 1, 2, 3)
 *     → 扫描 fmt 字符串
 *     → 遇到第一个 {} → 用 1 替换
 *     → 遇到第二个 {} → 用 2 替换
 *     → 遇到第三个 {} → 用 3 替换
 *     → 输出: "1 + 2 = 3"
 *
 * 处理边界情况：
 *   - 参数多于 {}：忽略多余参数
 *   - {} 多于参数：多余的 {} 保留原文
 *   - "{{" 和 "}}"：转义为单个 "{" 和 "}"
 *
 * ============================================================================
 * 参数类型如何转字符串？
 * ============================================================================
 *
 * 使用模板特化 + SFINAE：
 *   - int/long/double 等数值 → std::to_string()
 *   - const char* / std::string → 直接追加
 *   - bool → "true"/"false"
 *   - 其他类型 → 如果能用 std::to_string 就用，否则编译报错
 */

#ifndef ASYNCLOG_FORMATTER_H_
#define ASYNCLOG_FORMATTER_H_

#include <string>
#include <cstring>
#include <type_traits>
#include <utility>

namespace asynclog {

// ============================================================================
// 类型转换辅助函数 — 将任意类型转为字符串
// ============================================================================

// --- 字符串类型：直接追加 ---
inline void append_value(std::string& out, const std::string& val) { out += val; }
inline void append_value(std::string& out, std::string&& val)      { out += std::move(val); }
inline void append_value(std::string& out, const char* val)        { out += val; }
inline void append_value(std::string& out, char* val)              { out += val; }

// --- bool 类型：输出 true/false ---
inline void append_value(std::string& out, bool val) {
    out += val ? "true" : "false";
}

// --- 字符类型 ---
inline void append_value(std::string& out, char val) {
    out += val;
}

// --- 数值类型（用 SFINAE 匹配所有算术类型） ---
// enable_if_t<is_arithmetic_v<T> && !is_same_v<T, bool>, int> = 0
// 翻译："如果 T 是算术类型且不是 bool，启用此特化"
template<typename T>
std::enable_if_t<std::is_arithmetic<T>::value && !std::is_same<T, bool>::value>
append_value(std::string& out, T val) {
    out += std::to_string(val);
}

// --- 指针类型（输出地址） ---
inline void append_value(std::string& out, const void* val) {
    if (val == nullptr) {
        out += "null";
    } else {
        // 手动格式化成 0x... 格式
        char buf[20];
        std::snprintf(buf, sizeof(buf), "%p", val);
        out += buf;
    }
}

// ============================================================================
// 格式化核心 — 编译期递归展开变参
// ============================================================================

/**
 * 递归终止条件：没有更多参数了
 * 把 fmt 字符串中剩余部分全部追加到 out
 * （如果还有 {} 没被替换，就保留原文）
 */
inline void format_impl(std::string& out, const char* fmt) {
    out += fmt;
}

/**
 * 递归展开：每次处理一个 {}，消费一个参数
 *
 * @param out  输出缓冲区
 * @param fmt  格式字符串（从当前位置开始，每次递归前进）
 * @param first 当前要替换的参数
 * @param rest  剩余参数（递归传递）
 *
 * 算法流程：
 *   1. 在 fmt 中找下一个 "{}"
 *   2. "{}" 之前的内容 → 原样追加到 out
 *   3. first 转字符串 → 追加到 out（替换 "{}"）
 *   4. fmt 前进到 "{}" 之后（fmt = pos + 2）
 *   5. 递归调用，处理 rest...
 */
template<typename T, typename... Rest>
void format_impl(std::string& out, const char* fmt, T&& first, Rest&&... rest) {
    // 遍历 fmt，找下一个 {}
    const char* p = fmt;
    while (*p != '\0') {
        if (*p == '{' && *(p + 1) == '}') {
            // 找到 {}！先追加 {} 之前的内容
            out.append(fmt, static_cast<size_t>(p - fmt));

            // 把当前参数转字符串替换 {}
            append_value(out, std::forward<T>(first));

            // 递归处理剩余参数（fmt 前进 2 跳过 {}）
            format_impl(out, p + 2, std::forward<Rest>(rest)...);
            return;  // 重要：递归返回后就不再继续扫描了
        } else if (*p == '{' && *(p + 1) == '{') {
            // {{ 转义 → 输出一个 {
            out.append(fmt, static_cast<size_t>(p - fmt));
            out += '{';
            p += 2;
            fmt = p;
        } else if (*p == '}' && *(p + 1) == '}') {
            // }} 转义 → 输出一个 }
            out.append(fmt, static_cast<size_t>(p - fmt));
            out += '}';
            p += 2;
            fmt = p;
        } else {
            ++p;
        }
    }

    // fmt 扫描完毕也没有遇到未转义的 {}
    // 把剩余内容追加，所有参数被丢弃
    out += fmt;
}

// ============================================================================
// 公开接口
// ============================================================================

/**
 * 格式化字符串
 *
 * @param fmt  格式字符串，{} 为占位符
 * @param args 参数列表
 * @return 格式化后的字符串
 *
 * 示例：
 *   format("user {} from {}", "alice", "192.168.1.1")
 *   → "user alice from 192.168.1.1"
 *
 *   format("port={}, threads={}", 8888, 8)
 *   → "port=8888, threads=8"
 */
template<typename... Args>
std::string format(const char* fmt, Args&&... args) {
    std::string result;
    result.reserve(256);  // 预分配，大多数日志消息都在 256 字节内
    format_impl(result, fmt, std::forward<Args>(args)...);
    return result;
}

}  // namespace asynclog

#endif  // ASYNCLOG_FORMATTER_H_
