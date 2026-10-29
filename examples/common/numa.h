// numa.h —— NUMA 节点查询的最小封装
//
// Windows：GetNumaHighestNodeNumber / GetNumaProcessorNodeEx /
//          GetNumaNodeProcessorMaskEx，全部来自 kernel32，无需第三方库。
// Linux  ：本示例不引入 libnuma，因此 current_numa_node() 返回 -1（未知），
//          numa_node_count() 返回 1。降级是显式的：调用方拿到 -1 就知道
//          “这台机器上我查不到”，而不是被悄悄告知“节点 0”。
//          Linux 上要真实节点号，用 libnuma 的 numa_node_of_cpu(sched_getcpu())
//          （docs/09-practice/numa-pipeline.md 末尾给了替换写法），或者读
//          /sys/devices/system/node/node*/cpulist 自己推。
//
// 单节点机器（大多数笔记本、部分云主机）上，所有 CPU 都属于节点 0；
// 这时跨节点投递的代码路径不会被执行，示例会打印“降级”提示。
#pragma once

#include <cstdint>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace guide {

// NUMA 节点个数（至少 1）。Windows 上用“最高节点号 + 1”，
// 节点号可能是稀疏的，所以这个值可能大于真实节点数；只用于决定循环上界。
inline unsigned numa_node_count() {
#if defined(_WIN32)
  ULONG highest = 0;
  if (GetNumaHighestNodeNumber(&highest) == 0) {
    return 1;
  }
  return static_cast<unsigned>(highest) + 1;
#elif defined(__linux__)
  return 1;  // 见文件头：没有 libnuma 时的降级
#else
  return 1;
#endif
}

// 当前线程所在 CPU 的 NUMA 节点；未知返回 -1。
inline int current_numa_node() {
#if defined(_WIN32)
  PROCESSOR_NUMBER proc{};
  GetCurrentProcessorNumberEx(&proc);
  USHORT node = 0;
  if (GetNumaProcessorNodeEx(&proc, &node) == 0) {
    return -1;
  }
  if (node == 0xFFFF) {  // 文档里表示“这颗 CPU 不属于任何节点”
    return -1;
  }
  return static_cast<int>(node);
#elif defined(__linux__)
  return -1;  // 见文件头
#else
  return -1;
#endif
}

// 节点 node 上的处理器掩码（Windows 处理器组 0 的 64 位掩码）。
// Linux 降级：节点 0 视为“全部 CPU”，其它节点返回 0。
inline std::uint64_t node_cpu_mask(unsigned node) {
#if defined(_WIN32)
  GROUP_AFFINITY ga{};
  if (GetNumaNodeProcessorMaskEx(static_cast<USHORT>(node), &ga) == 0) {
    return 0;
  }
  return static_cast<std::uint64_t>(ga.Mask);
#else
  return node == 0 ? ~std::uint64_t{0} : 0;
#endif
}

}  // namespace guide
