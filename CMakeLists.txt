# ============================================================================
# AsyncLog — Linux C++17 异步日志库
# ============================================================================
# 纯标准库实现，无第三方依赖
# 构建要求：CMake >= 3.12，GCC >= 8 或 Clang >= 7（需支持 C++17）
#
# 构建方法：
#   mkdir build && cd build && cmake .. && make -j$(nproc)
#   运行测试：./async_log_test
# ============================================================================

cmake_minimum_required(VERSION 3.12)
project(AsyncLog
    VERSION 1.0.0
    DESCRIPTION "A high-performance async logging library with work-stealing thread pool"
    LANGUAGES CXX
)

# ==================== C++17 标准 ====================
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# ==================== 编译选项 ====================
add_compile_options(-Wall -Wextra -Wpedantic)

# Debug 模式下启用更多检查
if(CMAKE_BUILD_TYPE STREQUAL "Debug" OR NOT CMAKE_BUILD_TYPE)
    add_compile_options(-g -O0 -fsanitize=address -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address)
else()
    add_compile_options(-O2 -DNDEBUG)
endif()

# ==================== 头文件路径 ====================
include_directories(${CMAKE_SOURCE_DIR}/include)

# ==================== 源文件 ====================
set(ASYNC_LOG_SOURCES
    src/mem_pool.cpp
    src/thread_pool.cpp
    src/formatter.cpp
    src/file_sink.cpp
    src/logger.cpp
)

# ==================== 库目标 ====================
add_library(asynclog STATIC ${ASYNC_LOG_SOURCES})

# 使用此库的项目只需链接 asynclog 和 pthread
target_link_libraries(asynclog PUBLIC pthread)

# ==================== 安装规则 ====================
install(TARGETS asynclog ARCHIVE DESTINATION lib)
install(DIRECTORY include/asynclog DESTINATION include)

# ==================== 子目录 ====================
add_subdirectory(tests)
