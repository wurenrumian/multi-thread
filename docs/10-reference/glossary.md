---
title: 术语表
description: 并发、内存模型、NUMA、绑核与系统性能术语的中英对照和一句话解释。
---

# 术语表

<span class="chapter-meta">10 / REFERENCE · 按主题分组</span>

首次出现的缩写会在这里给出全称。解释只求“够用”，深入内容请跳转到对应章节。

## 并发与同步

| 中文 | 英文 | 一句话解释 |
| --- | --- | --- |
| 并发 | concurrency | 多个任务在时间上重叠地推进，不要求同时执行 |
| 并行 | parallelism | 多个任务在同一时刻真正同时执行，需要多个执行单元 |
| 临界区 | critical section | 访问共享资源、必须互斥执行的一段代码 |
| 互斥量 | mutex | 保证同一时刻只有一个线程进入临界区的同步原语 |
| 自旋锁 | spinlock | 拿不到锁时忙等而不是睡眠的锁，适合极短临界区 |
| 条件变量 | condition variable | 让线程等待某个谓词成立，并由其他线程通知 |
| 信号量 | semaphore | 计数型许可，控制同时访问某资源的线程数 |
| 栅栏 | barrier | 让一组线程互相等待，全部到达后再一起继续 |
| 闩锁 | latch | 一次性的倒计数等待点，常用于“等 N 个任务完成” |
| 活锁 | livelock | 线程都在运行、都在重试，但整体没有进展 |
| 饥饿 | starvation | 某些线程长期拿不到资源或 CPU |
| 优先级反转 | priority inversion | 高优先级线程被低优先级线程持有的锁阻塞 |
| 惊群 | thundering herd | 一个事件唤醒大量线程，最终只有一个能工作 |
| 伪唤醒 | spurious wakeup | 条件变量在没有通知的情况下也可能返回 |

## 内存模型

| 中文 | 英文 | 一句话解释 |
| --- | --- | --- |
| 内存模型 | memory model | 规定多线程下读写可见性与重排规则的语言级契约 |
| 顺序一致 | sequential consistency | 所有线程看到同一全局操作顺序，最强也最贵 |
| 先行发生 | happens-before | 若 A happens-before B，则 A 的效果对 B 可见 |
| 同步于 | synchronizes-with | release 写与读到该值的 acquire 读之间建立的关系 |
| 获取/释放 | acquire/release | 一对语义：释放之前的写对获取之后的读可见 |
| 宽松序 | relaxed | 只保证原子性与修改顺序，不建立跨线程顺序 |
| 全序栅栏 | seq_cst fence | 强制全局单一顺序的栅栏 |
| 比较并交换 | compare-and-swap (CAS) | 原子地“读旧值、相等则写新值”，无锁算法的基础 |
| ABA 问题 | ABA problem | 值从 A 变 B 又变回 A，CAS 误以为没变过 |
| 数据竞争 | data race | 两个线程无同步地访问同一内存且至少一个写，属未定义行为 |
| 缓存行 | cache line | CPU 与内存之间传输的最小单位，通常 64 字节 |
| 伪共享 | false sharing | 不同线程写同一缓存行中的不同变量，引发无效化抖动 |
| 内存屏障 | memory barrier/fence | 限制编译器或 CPU 重排的指令 |

## NUMA 与内存

| 中文 | 英文 | 一句话解释 |
| --- | --- | --- |
| 非统一内存访问 | NUMA | 每个 CPU 有本地内存，访问远端内存更慢 |
| 节点 | NUMA node | 内核的分配单元：访问本地内存代价相同的一组 CPU 及其本地内存（通常对应一个 die，但不等于插槽） |
| 节点距离 | distance | 节点间访问代价的相对值，本地通常为 10 |
| 首次触碰 | first-touch | 物理页在第一次写时分配，落点取决于当时的线程 |
| 交错分配 | interleave | 把页轮流分配到各节点，追求带宽而非局部性 |
| 绑定内存 | membind | 把分配限制在指定节点 |
| 页面迁移 | page migration | 内核或用户态把页从一个节点搬到另一个节点 |
| 自动平衡 | NUMA balancing | 内核根据缺页/访问模式自动迁移页，有开销 |
| 大页 | huge page | 2 MB 或 1 GB 的页，减少 TLB 缺失与页表遍历 |
| 透明大页 | transparent huge page (THP) | 内核自动合并的大页，对应用透明 |
| 页表 | page table | 虚拟地址到物理地址的映射结构 |
| 转译后备缓冲 | TLB | 缓存页表项的硬件结构 |

## 调度与系统

| 中文 | 英文 | 一句话解释 |
| --- | --- | --- |
| CPU 亲和性 | CPU affinity | 限制线程只能在哪几个逻辑 CPU 上运行 |
| 处理器组 | processor group | Windows 上超过 64 个逻辑 CPU 时的分组机制 |
| 隔离核 | isolated CPU | 通过 `isolcpus` 从通用调度器中摘出的核 |
| 控制组 | cgroup | Linux 资源分组与限制机制，cpuset 控制器负责 CPU/内存节点 |
| 实时调度 | real-time scheduling | `SCHED_FIFO`/`SCHED_RR` 等优先于普通任务的策略 |
| 上下文切换 | context switch | 保存一个线程的寄存器/栈并恢复另一个线程 |
| 系统调用 | system call | 用户态请求内核服务的受控入口 |
| 陷入内核 | trap | 从用户态切换到内核态的动作 |
| 软中断 | softirq | 内核中延迟执行的中断下半部，如网络收包 |
| 中断亲和 | IRQ affinity | 指定某个硬件中断由哪些 CPU 处理 |
| 轮询 | busy polling | 不睡眠、持续检查状态，用 CPU 换延迟 |
| 尾延迟 | tail latency | p95/p99/p999 等高分位延迟，反映最慢的一批请求 |

## 性能与工具

| 中文 | 英文 | 一句话解释 |
| --- | --- | --- |
| 延迟 | latency | 单个操作从开始到完成的时间 |
| 吞吐 | throughput | 单位时间完成的工作量 |
| 带宽 | bandwidth | 单位时间可传输的数据量 |
| 采样分析 | sampling profiler | 周期性抓取调用栈，统计热点 |
| 插桩 | instrumentation | 在代码中埋点记录事件，精度高但有权衡 |
| 火焰图 | flame graph | 把采样栈聚合成可缩放的调用栈图 |
| 基准测试 | benchmark | 在受控条件下重复测量，用于比较与回归 |
| 预热 | warmup | 正式测量前让缓存、JIT、频率进入稳定状态 |
| 分位数 | percentile | p50/p95/p99，描述分布而非平均 |

## 库与运行时

| 中文 | 英文 | 一句话解释 |
| --- | --- | --- |
| 线程池 | thread pool | 复用固定数量线程执行任务的模式 |
| 工作窃取 | work stealing | 空闲线程从其他线程队列的另一端（最早入队的任务）偷任务，改善负载均衡 |
| 任务图 | task graph | 用依赖关系描述任务，由运行时调度 |
| 发送者/接收者 | sender/receiver | P2300 提出的异步执行模型，可组合、可取消 |
| 每核一线程 | thread-per-core | 每个核固定一个线程、不共享状态，Seastar 的核心模型 |
| 无共享 | share-nothing | 线程之间不共享可变数据，靠消息传递 |
| 内存分配器 | allocator | 管理堆内存的组件，决定碎片、锁竞争与 NUMA 落点 |
