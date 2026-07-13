/**
 * @file formatter.cpp
 * @brief 格式化器实现（模板方法在头文件中，此文件仅确保编译单元存在）
 *
 * Formatter 是 header-only 的——所有实现都在 formatter.h 的模板和方法中。
 * 这个文件的存在是为了：
 *   1. 确保 CMake 构建链完整（每个 .h 有一个对应的 .cpp 参与编译）
 *   2. 可以在未来放置非模板的辅助函数
 */

#include "asynclog/formatter.h"

// 当前所有功能均通过 formatter.h 的模板函数提供
// 无需在此实现额外逻辑
