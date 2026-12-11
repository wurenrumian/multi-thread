---
title: 高性能基础设施库
description: 队列、分配器、SIMD、数值库、网络与性能工具的基础设施地图，以及“自己写还是用库”的判断方法。
---

# 高性能基础设施库

<span class="chapter-meta">05 / INFRASTRUCTURE · 约 8 分钟</span>

这一章不教 API，教判断：某个问题是不是早就有人解决过、那个方案的代价是什么、把它引进程序后你额外要负责什么。答案都能沿同一条数据通路给出——队列把数据从一个线程交到另一个线程，分配器决定数据落在哪块内存，SIMD 与数值库决定一次能算多少，网络库决定你在等 CPU 还是等 IO，性能工具决定你凭什么相信前面的判断。

## 1. 一条数据通路，五个位置

```mermaid
flowchart LR
  P["生产者线程"] --> Q["队列<br/>lockfree-queues"]
  Q --> C["消费者线程"]
  C --> A["分配器<br/>allocators"]
  A --> S["计算<br/>simd · numerics"]
  S --> N["网络与事件循环<br/>networking"]
  N --> O["观测<br/>profiling"]
  O -.->|"证据回流，改写上面的选择"| P
```

| 环节 | 解决的问题 | 页面 | 用错时的症状 |
| --- | --- | --- | --- |
| 队列 | 线程之间怎么交接，谁等谁 | [无锁队列](./lockfree-queues) | 空转烧满一个核、p99 尖刺 |
| 分配 | 内存从哪来、释放到哪个核 | [内存分配器](./allocators) | 线程一多吞吐就掉、RSS 只涨不落 |
| 计算 | 一条指令算几个数、结果能否复现 | [SIMD](./simd) / [数值库](./numerics) | 手写循环只有库的十分之一 |
| IO | 谁在内核里等，完成通知怎么回来 | [网络与事件循环](./networking) | 一条慢请求拖住整批连接 |
| 观测 | 你凭什么说它变快了 | [性能分析工具](./profiling) | 平均延迟降了，p999 翻倍 |

五个位置不是并列的，而是有依赖：队列的设计取决于节点从哪分配，分配器的行为取决于线程跑在哪颗核，而所有结论都要靠观测闭环。阅读顺序就是上图顺序。

::: tip 与 04 章的分工
04 章讲**运行时**：谁决定“这段代码在哪个线程上跑”。本章讲**组件**：这些线程用什么队列通信、内存从哪个池子拿、循环怎么被向量化。选运行时回 [04 章](/04-runtimes/)；问“TBB 里该用哪个队列”，看本章。
:::

## 2. 什么该自己写

判断标准三条，缺一条别自己写：

1. **不变量能一句话说清**。SPSC 队列的不变量是“`head_ ≤ tail_ ≤ head_ + Capacity`”，两条不等式而已。
2. **正确性可以被工具验证**。能在 TSan 下跑通、能写随机压力测试，才算“我能证明它对”。
3. **出问题时你定位得动**。第三方库崩在模板展开的第 40 层，你只能提 issue；自己的 80 行代码，可以在任意一行打断点。

| 组件 | 自己写的代价 | 用库的代价 | 建议 |
| --- | --- | --- | --- |
| SPSC 环形队列 | 80 行，两条不变量 | 少了针对自家访问模式的调优 | **值得自己写** |
| MPMC 队列 | 内存回收（ABA、hazard pointer）几乎必错 | 吞吐不如手工特化，但正确 | **用库，别写** |
| 通用分配器 | 数年工程量，还要管对齐、大页、NUMA | 构建与 ABI 约束 | **用库**，且先测量 |
| 定长对象池 | 几百行，能用 | 与全局分配器策略冲突 | **自己写** |
| 点积、归约 | 通常够用，瓶颈是带宽 | 抽象层可能多一次拷贝 | **先看编译器报告** |
| 矩阵乘、卷积、FFT | 分块、打包、微内核、多线程 | 运行时分发、初始化开销 | **用库，不要碰** |
| 网络事件循环 | 平台差异极大（epoll / IOCP / io_uring） | 抽象层有开销 | **用库** |
| 性能分析器 | 不可能 | 观察者效应、学习成本 | **用工具** |

## 3. 引入一个库的真实代价

选型表只写“性能好”，隐掉的都是账单：**构建**、**ABI**、**许可证**、**可观测性**、**升级**。

### ABI：最容易在交付前夜爆炸

本教程的环境是 MSYS2 **clang64**：MinGW-w64 运行库 + libc++，target 为 `x86_64-w64-windows-gnu`。它与 MSVC 编出的 `.lib`/`.dll` **二进制不兼容**——符号修饰、异常表、`std::string` 布局全不一样。不要把 MSVC 版 TBB、oneDNN、MKL 链接进 clang64 程序，也不要反过来。Linux 上还要区分 libstdc++ 与 libc++，`_GLIBCXX_USE_CXX11_ABI=0` 会让 `std::string` 换一种布局，混链时链接器不报错，运行时才炸。

::: warning header-only 不等于零代价
header-only 只免掉“链接哪个 `.lib`”，没免掉 ODR。同一个头文件在两个翻译单元里用不同宏展开（一个定义了 `TRACY_ENABLE`、另一个没有），就是 ODR 违规：能链接、能跑、行为未定义。把配置宏集中到 CMake 的 `target_compile_definitions` 里，是唯一可靠的做法。
:::

### 许可证

下表按常见发行版整理，**引入前仍要自己看一眼仓库里的 LICENSE**，条款会随版本变。

| 库 | 许可证 | 需要注意 |
| --- | --- | --- |
| `moodycamel::ConcurrentQueue` | BSD-2-Clause | 保留版权声明 |
| `rigtorp/SPSCQueue`、`MPMCQueue` | MIT | 同上 |
| Boost（含 Asio、Lockfree） | Boost Software License 1.0 | 宽松，无需公开衍生代码 |
| jemalloc | BSD-2-Clause | 宽松 |
| tcmalloc（Abseil 版） | Apache-2.0 | 含专利授权，注意 NOTICE；gperftools 里的老版本是 BSD-3-Clause |
| mimalloc、snmalloc、libuv | MIT | 宽松 |
| Google Highway、oneDNN | Apache-2.0 | 同上 |
| xsimd、Tracy | BSD-3-Clause | 多一条“不得用作者名义背书” |
| Eigen | MPL2 | 文件级 copyleft，链接不受影响 |
| oneMKL | 接口层 Apache-2.0，二进制另有条款 | 商用前确认，别只看仓库 |

## 4. 选型表

| 需求 | 首选 | 备选 | 不要用 | 理由 |
| --- | --- | --- | --- | --- |
| 一进一出、低延迟 | 手写 SPSC 环形 | `rigtorp::SPSCQueue` | 任何 MPMC | 两个索引就能证明正确 |
| 多生产者、单消费者、批量 | moodycamel + producer token | `boost::lockfree::spsc_queue` 每线程一个 | 加锁的 `std::queue` | 批量接口摊薄原子操作 |
| 多对多、元素小、量极大 | `moodycamel::ConcurrentQueue` | `rigtorp::MPMCQueue` | Boost.Lockfree 无界配置 | 节点分配会变成“等分配器” |
| 高频小对象、多线程 | jemalloc / mimalloc / tcmalloc | 自写定长池 | 不测量就换全局 `operator new` | 争用与碎片是两个问题 |
| 跨 x86/ARM 的向量代码 | Google Highway | xsimd | 裸 intrinsics 散落全项目 | 运行时分发 + 可移植抽象 |
| 只要自动向量化 | 改布局 + `-march=x86-64-v3` | Eigen `Array` | `-march=native` 进 CI 产物 | 要可复现的基线 |
| 卷积、大矩阵乘 | oneDNN / OpenBLAS | oneMKL | 自写分块微内核 | 布局转换与 JIT 是护城河 |
| 高并发网络服务 | Asio + C++20 协程 | libuv | 每连接一线程 | 事件循环把状态机写直 |
| Linux 极致 IO 吞吐 | io_uring | epoll | 在 Windows 找等价物 | 完成模型减少系统调用 |
| 帧级时序与抖动 | Tracy + Superluminal | `perf record` / ETW | 只看 CPU 占用率 | 抖动常常是“没在跑” |

## 5. 章节地图

| 页面 | 解决什么问题 | 你能带走的东西 |
| --- | --- | --- |
| [无锁队列](./lockfree-queues) | SPSC/MPSC/MPMC 怎么选，内存序怎么写 | 可编译的 SPSC 环形队列，一张选型表 |
| [内存分配器](./allocators) | 默认分配器哪里慢，换哪个 | 四个分配器的差异表，替换与测量步骤 |
| [分配器的设计维度](./allocator-design) | 八个设计抉择怎么互相牵制，路线怎么组合 | 八层决策表，三条选型路线 |
| [SIMD](./simd) | 自动向量化的边界，库补什么 | AoS→SoA 的改法，Highway 与纯标准库两版 |
| [数值库](./numerics) | 何时必须用库，线程数怎么配 | Eigen/oneDNN/BLAS 的边界与嵌套并行 |
| [网络与事件循环](./networking) | Reactor 与 Proactor 的差别 | Asio 三件套、io_uring 模型、背压清单 |
| [性能分析工具](./profiling) | 采样还是插桩，火焰图怎么读 | Tracy 集成模板，工具选择表 |

## 6. 读完能做到什么

- 看到一个并发瓶颈，先判断它属于“交接”“分配”“计算”“IO”“观测”哪一类，再翻对应页面，而不是先搜“最快的无锁队列”。
- 写出带缓存行分离、每处 `memory_order` 都能说出理由的 SPSC 队列，并知道什么时候该换成现成的库。
- 判断分配器替换值不值得做，用分配次数、RSS、p99 证明结论。
- 读懂 `-Rpass=loop-vectorize` 的拒绝理由，知道改布局通常比换 intrinsics 更有效。

## 7. 前置知识

[02 章](/02-std-thread/) 的原子、互斥量、条件变量、`thread_local`——本章默认你会用。[03 章](/03-memory-model/) 的 happens-before 与 `memory_order`——队列那页直接建立在这上面，不复习就看不懂为什么 `relaxed` 够用而 `seq_cst` 是浪费。还需要一点编译器常识：`-O2` 与 `-O3` 的区别、什么是内联和别名分析。

时间紧就先读 [无锁队列](./lockfree-queues) 与 [性能分析工具](./profiling)：前者是本章唯一需要亲手写代码的地方，后者决定后面所有判断的可信度。
