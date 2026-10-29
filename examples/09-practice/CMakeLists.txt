# 09-practice：全书唯一必须构建并跑通的示例章。
#
# 所有目标都通过 guide_add_example() 注册（定义在 examples/CMakeLists.txt），
# 因此会自动继承 guide_common 的 include 路径、C++23 与告警选项。
#
# 只依赖标准库与平台 API（Win32 / POSIX），不引入第三方库。
# 每个用例都设置了 60 秒超时：示例本身都是亚秒到几秒级的。

set(GUIDE_PRACTICE_TARGETS
  thread_pool
  work_stealing
  numa_pipeline
  low_latency
  benchmark)

foreach(target IN LISTS GUIDE_PRACTICE_TARGETS)
  guide_add_example(${target})
  set_tests_properties(${target} PROPERTIES TIMEOUT 60)
endforeach()

# Linux / 其它 POSIX 平台需要显式链接 pthread；
# MinGW（MSYS2 clang64）下 libc++ 已按需拉入 winpthread，不需要额外处理。
if(UNIX)
  find_package(Threads REQUIRED)
  foreach(target IN LISTS GUIDE_PRACTICE_TARGETS)
    target_link_libraries(${target} PRIVATE Threads::Threads)
  endforeach()
endif()
