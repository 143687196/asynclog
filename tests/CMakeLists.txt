# ============================================================================
# AsyncLog — 测试目标
# ============================================================================

add_executable(async_log_test concurrent_test.cpp)
target_link_libraries(async_log_test asynclog pthread)
