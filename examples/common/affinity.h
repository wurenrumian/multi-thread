// affinity.h —— 绑核与“我现在在哪颗核上”的最小封装
//
// Windows：SetThreadAffinityMask（处理器组 0）、GetCurrentProcessorNumber。
// Linux  ：sched_setaffinity、sched_getcpu。
//
// 边界：
//   * 超过 64 个逻辑 CPU 的 Windows 机器存在多个处理器组，这里的 pin_to() 只覆盖
//     组 0，cpu >= 64 时返回 false。多组场景要用 SetThreadGroupAffinity /
//     SetThreadSelectedCpuSets，见 docs/07-affinity/windows.md。
//   * 亲和性是**约束**不是独占：其他线程仍可被调度到同一颗核上，除非你在
//     Linux 上用 isolcpus / cpuset 把它隔离出去。
//   * 绑核失败不是错误路径上的灾难：调用方应当把它当作“可能没生效”，并打印结果。
#pragma once

#include <cstdint>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__linux__)
#include <sched.h>
#include <unistd.h>
#endif

namespace guide {

// 当前线程正在哪颗逻辑 CPU 上执行。读的是内核/系统记录的“上次运行位置”，
// 读完到用它之间线程仍可能被迁移。
inline unsigned current_cpu() {
#if defined(_WIN32)
  return static_cast<unsigned>(GetCurrentProcessorNumber());
#elif defined(__linux__)
  const int cpu = sched_getcpu();
  return cpu < 0 ? 0u : static_cast<unsigned>(cpu);
#else
  return 0u;
#endif
}

// 进程可用的逻辑 CPU 列表（Windows 为处理器组 0；Linux 为 sched_getaffinity 结果，
// 容器里会自动反映 cpuset 限制）。
inline std::vector<unsigned> available_cpus() {
  std::vector<unsigned> cpus;
#if defined(_WIN32)
  const DWORD n = GetActiveProcessorCount(0);
  cpus.reserve(n);
  for (DWORD i = 0; i < n; ++i) {
    cpus.push_back(static_cast<unsigned>(i));
  }
#elif defined(__linux__)
  cpu_set_t set;
  CPU_ZERO(&set);
  if (sched_getaffinity(0, sizeof(set), &set) == 0) {
    for (int i = 0; i < CPU_SETSIZE; ++i) {
      if (CPU_ISSET(i, &set)) {
        cpus.push_back(static_cast<unsigned>(i));
      }
    }
  }
  if (cpus.empty()) {
    cpus.push_back(0u);
  }
#else
  cpus.push_back(0u);
#endif
  return cpus;
}

// 把当前线程钉到 cpu。返回是否成功；失败时线程仍按默认策略调度。
inline bool pin_to(unsigned cpu) {
#if defined(_WIN32)
  if (cpu >= 64) {
    return false;  // 处理器组边界，见文件头
  }
  const DWORD_PTR mask = static_cast<DWORD_PTR>(1) << cpu;
  return SetThreadAffinityMask(GetCurrentThread(), mask) != 0;
#elif defined(__linux__)
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(static_cast<int>(cpu), &set);
  return sched_setaffinity(0, sizeof(set), &set) == 0;
#else
  (void)cpu;
  return false;
#endif
}

// 解除绑核：恢复成“进程允许的全部 CPU”。
inline bool unpin() {
#if defined(_WIN32)
  DWORD_PTR process_mask = 0;
  DWORD_PTR system_mask = 0;
  if (GetProcessAffinityMask(GetCurrentProcess(), &process_mask, &system_mask) == 0) {
    return false;
  }
  return SetThreadAffinityMask(GetCurrentThread(), process_mask) != 0;
#elif defined(__linux__)
  cpu_set_t set;
  CPU_ZERO(&set);
  for (const unsigned cpu : available_cpus()) {
    CPU_SET(static_cast<int>(cpu), &set);
  }
  return sched_setaffinity(0, sizeof(set), &set) == 0;
#else
  return false;
#endif
}

}  // namespace guide
