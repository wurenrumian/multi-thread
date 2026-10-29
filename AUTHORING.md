# 写作规范（所有章节 agent 必读）

本文件是整个站点的**唯一风格与边界约定**。开始写之前完整读一遍；写作过程中随时回来查。

## 1. 项目与目标

仓库：`D:\Project\thread`。VitePress 站点在 `docs/`，可编译示例在 `examples/`。

目标读者：**会写现代 C++（C++17 起），但还没有真正掌控线程与机器**的工程师。他们可能正在做后端服务、数据库、网关、音视频、量化交易，或者准备系统方向面试。

站点要回答的不是“API 怎么调用”，而是：

> 这段并发代码为什么正确？为什么快/慢？线程跑在哪颗核？数据落在哪个 NUMA 节点？我如何测量并证明？

文风：**结论先行、机制解释、代码验证、承认边界**。不写“众所周知”“显然”“只需简单几行”。不堆砌名词。每个性能断言要么给出机制，要么给出测量方法。

## 2. 硬性边界

- **只写分配给你的目录**。不要修改 `docs/.vitepress/`、`docs/index.md`、`docs/guide/`、`docs/10-reference/`、`package.json`、`scripts/`、`AUTHORING.md`、根目录文件。
- 不要运行 `npm install`、`npm run build`、`npm run dev`。不要启动服务器。
- 不要跑 `git` 写操作（commit、checkout、reset）。可以 `git status` 查看。
- 除了被分配 `examples/` 的 agent，不要创建或修改 `examples/` 下的文件；正文中的代码片段必须是自包含的。
- 不要删除别人已经写好的文件。不要写 TODO、占位符、“待补充”。
- 不要写 `docs/10-reference/` 的内容，正文里需要速查时链接过去即可。

## 3. 文件与命名

- 每个文件必须以下面的 frontmatter 开头：

```yaml
---
title: 页面标题
description: 一句话说明本页解决什么问题（会用于 SEO 与搜索结果）
---
```

- 正文第一行是 `# 标题`，紧接着一行章节标记：

```html
<span class="chapter-meta">02 / STD THREAD · 约 12 分钟</span>
```

- 文件名必须与分配清单完全一致，全部小写、连字符分隔。
- 章节目录的 `index.md` 是导读页，必须包含：本章解决的问题、章节地图表格、读完能做到什么、前置知识。

## 4. 页面结构模板

非导读页按下面的骨架组织，允许根据主题调整小节名，但不要缺项：

1. **开篇结论**（2–4 句）：这页解决什么问题，最重要的结论是什么。
2. **机制/原理**：为什么是这样，必要时画图。
3. **最小示例**：完整、可编译（或明确标注平台限制）。
4. **陷阱与边界**：真实项目里的错误用法、平台差异、未定义行为。
5. **测量/验证**（性能相关页面必写）：怎么证明你的判断，命令或代码。
6. **小结**：3–5 条可带走的事实，不要重复全文。

篇幅：普通页 **1800–3500 个汉字**（不含代码）；导读页 800–1500 字。宁可写透一个点，不要泛泛铺开十个点。

每个非导读页至少要有 **一个表格、一张图（Mermaid 或 ASCII）或一段可测量的输出** 中的两项。

## 5. 代码规范

- 统一 C++23，默认在 Windows clang（MSYS2 clang64，libc++）下编译；Linux 专有代码必须标注。
- 代码块必须带语言标签：`cpp`、`bash`、`powershell`、`cmake`、`text`。
- 示例要能独立编译：该有的 `#include` 要写全；确实省略时在代码块上一句说明“省略 include”。
- 使用 RAII，不用裸 `new/delete`；不用 `using namespace std;`；`std::` 写全。
- 涉及 Windows API 时，文件顶部统一：

```cpp
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
```

- Windows 绑核用 `SetThreadAffinityMask` / `SetThreadGroupAffinity` / `SetThreadIdealProcessorEx`；NUMA 用 `GetNumaHighestNodeNumber`、`GetNumaNodeProcessorMaskEx`、`VirtualAllocExNuma`。说明“亲和性是约束，不是独占；调度器仍会时间片轮转”。
- Linux 绑核用 `sched_setaffinity` / `pthread_setaffinity_np` / `taskset`；NUMA 用 `numactl`、`mbind`、`set_mempolicy`、`move_pages`。
- 不要在代码里写“这里会崩”“大概能跑”这种模糊注释。要么解释原因，要么删掉。
- 不要在示例里伪造 benchmark 结果。可以写“在 i7-13650HX 上量级约为 …”，并注明这是量级参考。

## 6. 性能数字的写法

- 用**量级和区间**，不写看似精确的假数据：例如“L1 命中约 4–5 个周期，L3 约 40–70 个周期，本地 DRAM 约 80–120 ns，跨 NUMA 节点通常是本地的 1.5–2 倍”。
- 给出测量条件：CPU 型号、编译选项、是否绑核、数据规模。
- 引用外部结论时写出处（书名、论文、厂商文档），不要编造链接。
- 区分**延迟（latency）**、**吞吐（throughput）**、**尾延迟（p99/p999）**，不要混用。

## 7. 格式约定

- 站内链接：同章用相对路径 `./thread`，跨章用绝对路径 `/06-numa/topology`；**不要带 `.md` 后缀**。
- 外链正常写，不要伪造 URL。
- 提示框：

```md
::: tip 实践建议
...
:::

::: warning 常见陷阱
...
:::

::: danger 未定义行为
...
:::
```

- 折叠内容用 `<details><summary>...</summary> ... </details>`。
- 数学公式用 `$...$` / `$$...$$`。
- Mermaid 用 ```` ```mermaid ````；节点文字含括号、斜杠时加引号，避免解析失败。
- 表格用于对比，不要把所有内容都塞进表格。
- 中文与英文/数字之间加空格；专有名词首次出现给英文原文，例如“伪共享（false sharing）”。
- 标点用中文全角；代码、命令、文件名用反引号。

## 8. 全站分工与去重边界

| 章 | 只负责 | 不要深挖 |
| --- | --- | --- |
| 01 | 概念、成本模型、何时不该并发 | 具体 API 细节 |
| 02 | 标准库设施的语义与用法 | 内存序的形式化证明、库生态 |
| 03 | happens-before、内存序、无锁结构、伪共享的代码视角 | 缓存一致性硬件细节（留给 08） |
| 04 | 并发运行时/任务库的模型与选型 | 单个库的完整 API 手册 |
| 05 | 队列、分配器、SIMD、数值、网络、性能工具 | 重复 04 的运行时内容 |
| 06 | 内存放在哪个 NUMA 节点 | CPU 绑核 API（留给 07） |
| 07 | 线程跑在哪颗核、调度与隔离 | 内存分配策略（留给 06） |
| 08 | 缓存/TLB/带宽/IO/中断的硬件与内核机制 | 无锁算法实现（留给 03） |
| 09 | 综合实战与基准方法 | 重新讲一遍 API |

跨章引用用链接，不要在正文里复制另一章的大段内容。

## 9. 各章页面清单与必写要点

### 01-foundations（5 篇）

- `index.md`：本章地图；并发/并行/异步/并行的区别；成本直觉；学习顺序。
- `concurrency-vs-parallelism.md`：并发是结构、并行是执行；Amdahl 与 Gustafson；延迟与吞吐；何时并发反而更慢；I/O 密集 vs CPU 密集。
- `processes-threads-fibers.md`：地址空间、线程共享/私有状态、内核线程 vs 用户态纤程、协程（C++20 coroutine）边界、上下文切换保存了什么；进程间通信一句带过并给链接。
- `cost-model.md`：线程创建/销毁、上下文切换、系统调用、原子操作、缓存未命中、跨 NUMA 访存的量级表；用 `std::chrono` 写一个可跑的测量示例；说明测量噪声与绑核。
- `when-not-to-thread.md`：线程数超过核数的代价、阻塞调用、锁竞争、内存放大、调试成本；替代方案：批处理、事件循环、协程、任务库；给决策清单。

### 02-std-thread（9 篇）

- `index.md`：原语选型矩阵（互斥量/原子/条件变量/future/latch/信号量）；C++11→20→23 的演进；常见组合。
- `thread.md`：`std::thread` 生命周期、join/detach 风险、异常安全、`jthread` 与 `stop_token` 的协作取消、线程参数传递（引用/移动）、`hardware_concurrency` 的误导性。
- `mutex.md`：`mutex`/`recursive_mutex`/`shared_mutex`/`timed_mutex`、`lock_guard`/`unique_lock`/`scoped_lock`、死锁四条件与 `std::lock`、锁粒度、锁竞争测量、`shared_mutex` 的读多写少陷阱。
- `condition-variable.md`：等待谓词、虚假唤醒、丢失唤醒、通知时机、与原子/队列配合的生产者-消费者；`wait_for` 与超时；销毁顺序。
- `atomic.md`：`atomic<T>`、`is_lock_free`、`fetch_add`/`compare_exchange`、ABA 引子、`atomic_flag` 自旋锁、`atomic_ref`（C++20）、什么时候原子比锁更慢。
- `futures.md`：`promise`/`future`/`packaged_task`/`async`、`std::async` 的启动策略陷阱、异常传播、`shared_future`、future 析构阻塞、没有 continuation 的限制。
- `coordination.md`：`latch`、`barrier`、`counting_semaphore`/`binary_semaphore` 的适用场景；分阶段并行、资源计数、与条件变量的取舍；C++20 实现注意。
- `stop-token.md`：`stop_source`/`stop_token`/`stop_callback`、合作式取消、`jthread` 自动请求停止、回调里的死锁风险、取消延迟。
- `thread-local.md`：`thread_local` 的初始化/析构顺序、每线程缓存、与线程池复用的脏状态、Windows TLS 与 `thread_local` 的性能差异、替代方案（显式上下文）。

### 03-memory-model（6 篇）

- `index.md`：为什么需要内存模型；编译器/CPU 重排；顺序一致 vs 实际硬件；本章地图。
- `happens-before.md`：sequenced-before、synchronizes-with、happens-before 的传递；用 `release/acquire` 建立发布-订阅；一个“看似正确”的双检锁反例。
- `memory-order.md`：六种 `memory_order` 的语义、允许/禁止的重排、`relaxed` 的计数器、`seq_cst` 的全序与 fence、性能差异的量级；用表格总结；给出选择决策树。
- `atomics-in-depth.md`：CAS 循环、`compare_exchange_weak` 与 spurious failure、ABA 问题与 tagged pointer、无锁栈实现及回收难题（hazard pointer/epoch 一句带过）、`atomic_ref`、对齐与 `is_always_lock_free`。
- `false-sharing.md`：缓存行、相邻变量、`alignas(64)`、per-thread 计数器、`hardware_destructive_interference_size`、Windows/Linux 上的验证方法；给可跑的对比示例。
- `hazards.md`：数据竞争的定义与 TSan 报告解读、死锁/活锁/饥饿、锁顺序反转、异常安全、静态初始化顺序、信号处理中的并发限制；排查清单。

### 04-runtimes（7 篇）

- `index.md`：任务并行 vs 数据并行 vs 流水线；选型矩阵（学习成本、移植性、NUMA 支持、调度模型）；“先用标准库，再考虑运行时”的原则。
- `tbb.md`：`parallel_for`/`parallel_reduce`/`task_group`/`flow::graph`、`concurrent_queue`、`task_arena` 与 `constraints`（NUMA 节点）、全局控制与嵌套；work-stealing 调度器的心智模型；Windows clang64 安装与 CMake 链接。
- `openmp.md`：`#pragma omp parallel for`、`reduction`、`schedule(static/dynamic/guided)`、`collapse`、`num_threads`、`OMP_PROC_BIND`/`OMP_PLACES`、任务与依赖、false sharing；编译命令与 `omp_get_thread_num` 示例；适合科学计算/循环并行的原因。
- `taskflow.md`：任务图、依赖、`Executor`、条件任务、work-stealing、可视化；header-only 集成；与 TBB flow graph 的差异；适合 DAG 流水线。
- `hpx.md`：分布式/异步模型、`future`/`async`/`dataflow`、locality、executor、组件；成熟度与适用场景；不要为了“分布式”三个字硬上。
- `stdexec.md`：P2300 Sender/Receiver 模型、scheduler、`sync_wait`、组合子、`std::execution` 标准化进度（C++26）、libc++/MSVC 支持现状；与 `std::async` 的本质差异；示例用 `stdexec` 库并标注可选依赖。
- `seastar.md`：share-nothing、thread-per-core、每个核一个 reactor、future/continuation、`smp::configure`、NUMA 与绑核、hugepage、DPDK；适用与不适用场景；为什么它把 06/07 的内容变成默认前提。

### 05-infra-libs（7 篇）

- `index.md`：基础设施库地图；什么该自己写、什么该用库；许可证与 ABI 提醒。
- `lockfree-queues.md`：SPSC/MPSC/MPMC 的差别；`moodycamel::ConcurrentQueue` 的批量 API 与内存序；`rigtorp/SPSCQueue` 的缓存行对齐；Boost.Lockfree 的容量限制；伪共享与 ABA；选型表。
- `allocators.md`：glibc malloc 的 arena/锁问题；jemalloc/tcmalloc/mimalloc/snmalloc 的差异；NUMA 感知分配（`numa_alloc_onnode`、mimalloc 的 NUMA 支持、jemalloc `percpu_arena`）；分配器指标与替换方法；不要盲目全局替换。
- `simd.md`：自动向量化、`-march=native` 的风险、Google Highway 的可移植向量、xsimd、`std::simd`（C++26）现状；数据布局 AoS→SoA；用 Highway 写一个点积示例；AVX-512 降频与跨平台。
- `numerics.md`：Eigen（表达式模板、对齐、多线程后端）、oneDNN（原 MKL-DNN）、oneMKL、BLAS 调用；什么时候该用库而不是手写循环；线程数与嵌套并行。
- `networking.md`：Reactor vs Proactor；Asio 的 `io_context`、strand、协程；libuv 的事件循环；io_uring 的完成模型；与线程池/绑核的配合；不要把网络库当并发库。
- `profiling.md`：Tracy 的 zone/frame 插桩、perf 的采样、VTune 的微架构视图、Superluminal 的低开销采样；采样 vs 插桩；如何读火焰图；工具选择表；给出一段 Tracy 集成示例。

### 06-numa（6 篇）

- `index.md`：NUMA 是什么、为什么存在、UMA 的局限；本地/远程访问延迟与带宽；本章地图；单节点机器如何做实验（WSL2/模拟）。
- `topology.md`：socket/die/node/core 的关系、距离矩阵、`numactl --hardware`、`lscpu`、Windows `GetNumaHighestNodeNumber`/`GetNumaNodeProcessorMaskEx`、hwloc 拓扑图；SMT 与节点内共享缓存。
- `first-touch.md`：缺页时才分配物理页、first-touch 策略、初始化线程决定落点、memset/并行初始化、内存池预热；一个“为什么我的内存在远端”的完整示例。
- `allocation.md`：`numactl --membind/--interleave`、`mbind`、`set_mempolicy`、`move_pages`、`numa_alloc_onnode`、Windows `VirtualAllocExNuma`；interleave 的适用场景；THP 与 NUMA 的交互；分配器与 NUMA。
- `scheduling.md`：NUMA balancing 的工作方式与代价、`numa_balancing` 开关、自动迁移的误判、线程与内存的“同节点”原则、NUMA-aware 线程池、Seastar/TBB 的做法；给配置建议。
- `measurement.md`：`numastat`、`/proc/<pid>/numa_maps`、`perf mem`/`perf c2c`、VTune 内存访问分析、带宽测试；如何判断“跨节点比例”；一次完整的诊断流程。

### 07-affinity（6 篇）

- `index.md`：为什么绑核；迁移的代价（缓存/TLB 冷启动）；绑核不是万能药；Linux/Windows 差异；本章地图。
- `linux.md`：`sched_setaffinity`、`pthread_setaffinity_np`、`taskset`、`numactl --physcpubind`、`sched_getcpu`；CPU 编号与拓扑；容器里的可见 CPU；代码示例与验证。
- `windows.md`：处理器组（>64 逻辑 CPU）、`SetThreadAffinityMask`、`SetThreadGroupAffinity`、`SetThreadIdealProcessorEx`、`GetCurrentProcessorNumberEx`；P/E 核异构与 Intel Thread Director；本机 20 线程单组示例；权限与限制。
- `hwloc.md`：`hwloc-ls`、`lstopo`、`hwloc-calc`、`hwloc-bind`、API 获取 core/package/NUMA 对象；跨平台拓扑抽象；用 hwloc 生成绑核方案。
- `isolation.md`：`isolcpus`、`nohz_full`、`rcu_nocbs`、cgroup v2 `cpuset.cpus`/`cpuset.mems`、systemd `AllowedCPUs`/`CPUAffinity`/`NUMAPolicy`；容器与 Kubernetes CPU manager；隔离核上仍要处理中断。
- `realtime.md`：`SCHED_FIFO`/`SCHED_RR`/`SCHED_DEADLINE`、`chrt`、RT throttling、优先级反转与优先级继承、`PTHREAD_PRIO_INHERIT`、Windows `REALTIME_PRIORITY_CLASS` 的风险；什么时候不该用实时优先级。

### 08-systems（7 篇）

- `index.md`：从 CPU 到内存到 IO 的层次；延迟金字塔；本章地图；性能问题的分层定位法。
- `cache.md`：L1/L2/L3、私有/共享、MESI/MESIF、store buffer、缓存行 64B、预取器、带宽与容量的权衡；用 `perf stat` 或 VTune 读 cache-miss；与 03 伪共享的分工。
- `tlb-hugepages.md`：虚拟地址翻译、页表层级、TLB 命中/缺失、page walk、2MB/1GB 大页、THP、`madvise`、Windows large pages 与权限；大页的代价（内存浪费、分配延迟）。
- `memory-bandwidth.md`：单核 vs 全核带宽、内存通道、NUMA 带宽、STREAM 类测试、读写不对称、非临时存储、带宽受限与延迟受限的区分；如何判断“已经打满带宽”。
- `io.md`：阻塞 IO、`epoll` 边缘/水平触发、`io_uring` 的 SQ/CQ 与 registered buffers、Windows IOCP、`mmap`、零拷贝、page cache；IO 与线程模型的组合。
- `interrupts.md`：IRQ 亲和、`/proc/interrupts`、RPS/RFS、NAPI、软中断与 `ksoftirqd`、busy polling、DPDK；中断打满一个核的症状与处理；`nohz_full` 的配合。
- `toolbox.md`：`perf stat/record/report/c2c`、VTune、Tracy、`numastat`、`mpstat`、`pidstat`、`strace`、`bpftrace`、火焰图；采样频率与开销；一次完整的“从现象到证据”的案例。

### 09-practice（6 篇 + 示例代码）

- `index.md`：实战目标；如何跑示例；每个项目的验收标准；不要直接抄进生产。
- `thread-pool.md`：固定线程池的设计（任务队列、条件变量、停止、异常、future 返回）；一个完整实现；线程数选择；绑核与 NUMA 的接入点；常见 bug。
- `work-stealing.md`：每线程双端队列、Chase-Lev 思路、victim 选择、窃取粒度、负载均衡与缓存局部性；一个简化实现与测试；与 TBB/Taskflow 的关系。
- `numa-pipeline.md`：生产者-消费者流水线、每节点本地队列、跨节点投递的代价、批量与背压；在单节点机器上的降级实验；用 `numastat` 验证。
- `low-latency.md`：p99/p999、抖动来源、忙等 vs 阻塞、隔离核、大页、内存锁定、预分配、日志与锁的取舍；一个低延迟服务的骨架与测量方法。
- `benchmarking.md`：warmup、重复次数、分位数、异常值、频率/睿频/调度噪声、绑核、统计检验、报告模板；如何避免“测了个寂寞”。

### 10-reference（由协调者写，其他 agent 不要改）

`index.md`、`checklist.md`、`glossary.md`、`reading.md`。

## 10. 验收清单

完成前逐条检查：

- [ ] 分配的文件全部存在，文件名完全一致。
- [ ] 每个文件有 `title` 和 `description` frontmatter，正文以 `# 标题` 开始。
- [ ] 没有 TODO/占位符/空小节。
- [ ] 所有站内链接指向的页面存在（不确定时用相对路径链接到本章已有页面，或链接到 `/guide/`）。
- [ ] 代码块有语言标签；C++ 代码在 Windows clang + C++23 下语法成立（Linux 专有代码已标注）。
- [ ] 每个性能数字都有条件或量级说明，没有伪造 benchmark。
- [ ] 至少包含规定数量的表格/图/可测量输出。
- [ ] 没有修改分配范围之外的文件。
- [ ] 运行 `node scripts/check-links.mjs`，自己负责的链接没有报错（全站其他章节可能尚未完成，忽略不属于你的报错）。

完成后在 `worker_done` 中报告：写了哪些文件、总字数、验证方式、已知限制。
