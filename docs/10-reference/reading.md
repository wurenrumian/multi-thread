---
title: 延伸阅读
description: 并发、体系结构、NUMA 与性能工程的书籍、论文、标准和工程博客。
---

# 延伸阅读

<span class="chapter-meta">10 / REFERENCE · 按目的组织，不堆书单</span>

下面的材料按“解决什么问题”分组。一本书不需要从头读到尾；带着问题去读，收获最大。

## 想系统建立并发心智模型

| 材料 | 适合谁 | 怎么读 |
| --- | --- | --- |
| 《C++ Concurrency in Action》(2nd ed.), Anthony Williams | 所有 C++ 开发者 | 第 2–5 章精读；第 6–7 章（基于锁与无锁的数据结构）按需；第 9 章（高级线程管理）配合本站 09 章 |
| 《Computer Systems: A Programmer's Perspective》(CS:APP) | 想补系统基础 | 第 6 章（存储器层次）、第 8 章（异常控制流）、第 12 章（并发编程） |
| 《Operating Systems: Three Easy Pieces》(OSTEP) | 想理解调度、虚拟内存、锁的实现 | 免费在线；线程与并发部分配合本站 02/03 章 |
| cppreference: `std::memory_order` | 写无锁代码时 | 当手册查，不建议作为入门读物 |

## 想理解内存与 NUMA

| 材料 | 说明 |
| --- | --- |
| *What Every Programmer Should Know About Memory*, Ulrich Drepper | 体系结构层面的经典长文：缓存、TLB、NUMA、预取。读前几节即可建立数量级直觉 |
| *NUMA Deep Dive* 系列, Frank Denneman | 从服务器拓扑讲到 ESXi 的 NUMA 调度，工程视角强 |
| *Memory Systems: Cache, DRAM, Disk*, Bruce Jacob 等 | 想深入 DRAM/缓存协议时读，偏教材 |
| Linux 内核文档 `Documentation/admin-guide/numa_memory_policy.rst` | `mbind`/`set_mempolicy` 的权威语义 |
| `man 7 numa`、`man 8 numactl` | 命令与 API 的准确行为，比博客可靠 |

## 想理解调度与绑核

| 材料 | 说明 |
| --- | --- |
| Linux 内核文档 `Documentation/scheduler/` | CFS/EEVDF、调度域、负载均衡的第一手资料 |
| `man 7 sched`、`man 2 sched_setaffinity` | 调度策略与亲和性 API 的准确语义 |
| `man 7 cpuset`、cgroup v2 文档 | cpuset 控制器、`cpuset.cpus`/`cpuset.mems` |
| Windows 文档: *Processor Groups*、*NUMA Support* | 处理器组、`SetThreadGroupAffinity`、`VirtualAllocExNuma` |
| Intel 64 and IA-32 Architectures Optimization Manual | 缓存、预取、NUMA 的微架构细节，查具体型号时用 |

## 想学并发库

| 材料 | 说明 |
| --- | --- |
| oneTBB 官方文档与 `oneapi-src/oneTBB` 示例 | `parallel_for`、`task_arena`、`constraints` 的权威用法 |
| OpenMP 5.2/6.0 规范与 `OpenMP-Examples` 仓库 | 编译指示的完整语义，尤其是 affinity 与 task |
| Taskflow 文档 | 任务图、条件任务、可视化 |
| HPX 文档与论文集 | 分布式异步运行时，适合看设计而非照搬 |
| P2300R10 *std::execution* | Sender/Receiver 的标准化文本，读“设计与动机”部分 |
| Seastar 教程与 `seastar-dev` 邮件列表 | thread-per-core、share-nothing 的工程实践 |
| `moodycamel/ConcurrentQueue`、`rigtorp/SPSCQueue` 源码 | 比文章更能说明内存序与缓存行对齐 |

## 想学性能工程

| 材料 | 说明 |
| --- | --- |
| *Systems Performance*(2nd ed.), Brendan Gregg | 方法论、工具、实验设计；第 2、6、7 章最常用 |
| *BPF Performance Tools*, Brendan Gregg | `bpftrace` 与内核可观测性 |
| *The Art of Writing Efficient Programs*, Fedor Pikus | C++ 性能优化与测量，和本站主题高度重合 |
| *Performance Analysis and Tuning on Modern CPUs*, Denis Bakhvalov | 免费在线，覆盖 CPU 微架构、分析工具、优化案例 |
| `perf` 教程与 `perf c2c` 文档 | 伪共享与缓存行竞争的实测方法 |
| Intel VTune 用户指南 | 微架构分析、内存访问、线程并行性 |

## 标准与提案

| 文档 | 主题 |
| --- | --- |
| WG21 P0668R5 | 修订内存模型，理解 `memory_order` 的由来 |
| WG21 P2300R10 | `std::execution`（Sender/Receiver） |
| WG21 P0443R14 | 统一执行器提案（已被 P2300 取代，读历史背景） |
| WG21 P1202R2 | `std::jthread` 与协作取消 |
| C++20/23 标准草案（eel.is/c++draft） | `atomics.order`、`thread`、`latch` 的规范文本 |

## 工程博客与演讲

- **Preshing on Programming**：内存序、无锁、happens-before 的图解系列，入门最好用。
- **Jeff Preshing 的 lock-free 文章**：从原子操作讲到队列实现。
- **Brendan Gregg 的博客**：性能工具与火焰图。
- **Travis Downs 的博客**：缓存、SIMD、微基准的细节，适合进阶。
- **CppCon 的 "Back to Basics" 系列**：并发与内存模型的演讲录像。
- **One API / TBB 博客**：任务调度器与 NUMA 感知的工程实现。

::: tip 读法建议
先读能解释你当前 Bug 的那一篇，再补系统教材。不要从 *C++ Concurrency in Action* 第 1 页开始硬啃到第 9 章——大多数人会在第 5 章放弃。带着“我这个锁为什么慢”“这个原子操作为什么要 acquire”去读，效率高得多。
:::
