---
layout: home
title: C++ 并发与系统性能
titleTemplate: false
hero:
  name: C++ 并发与系统性能
  text: 从 std::thread 到 NUMA 与绑核
  tagline: 一本可编译、可测量、可落地的中文并发性能手册。不只讲 API，更讲线程最终跑在哪颗核、内存落在哪个节点。
  image:
    src: /hero.svg
    alt: 双路 NUMA 拓扑与线程绑核示意图
  actions:
    - theme: brand
      text: 开始学习
      link: /guide/
    - theme: alt
      text: 搭建环境
      link: /guide/setup
features:
  - icon: "①"
    title: 先建立成本直觉
    details: 线程创建、上下文切换、原子操作、跨 NUMA 访存，各自贵多少？先会算账，再谈优化。
  - icon: "②"
    title: 标准库打底
    details: thread、jthread、mutex、condition_variable、atomic、future、latch、barrier、stop_token 的取舍与陷阱。
  - icon: "③"
    title: 库生态与选型
    details: oneTBB、OpenMP、Taskflow、HPX、Seastar、stdexec，以及无锁队列、分配器、SIMD、网络与性能工具。
  - icon: "④"
    title: 落到硬件
    details: NUMA first-touch、cpuset/isolcpus、Windows 处理器组、hwloc、大页、带宽与中断，一条完整的性能链路。
---

<div class="stat-strip">
  <div><span class="num">10</span><span class="lab">章 · 从语义到硬件</span></div>
  <div><span class="num">60+</span><span class="lab">篇可独立阅读的文章</span></div>
  <div><span class="num">C++23</span><span class="lab">Windows clang 可编译示例</span></div>
  <div><span class="num">2</span><span class="lab">平台 · Linux / Windows</span></div>
</div>

<div class="curriculum">
  <h2>Curriculum · 课程结构</h2>
  <div class="curriculum-grid">
    <a class="curriculum-card" href="./01-foundations/">
      <span class="kicker">01 / Foundations</span>
      <h3>并发基础与成本模型</h3>
      <p>分清并发与并行、线程与协程，建立“每次同步都有价格”的直觉。</p>
      <div class="tags"><span>context switch</span><span>cost model</span></div>
    </a>
    <a class="curriculum-card" href="./02-std-thread/">
      <span class="kicker">02 / Standard Library</span>
      <h3>C++ 标准并发设施</h3>
      <p>把 thread、mutex、atomic、future、latch 用对，知道每个原语该在什么场景出现。</p>
      <div class="tags"><span>C++20/23</span><span>RAII</span><span>stop_token</span></div>
    </a>
    <a class="curriculum-card" href="./03-memory-model/">
      <span class="kicker">03 / Memory Model</span>
      <h3>内存模型与无锁编程</h3>
      <p>happens-before、六种 memory_order、CAS 与 ABA、伪共享，以及怎么证伪自己的假设。</p>
      <div class="tags"><span>happens-before</span><span>false sharing</span></div>
    </a>
    <a class="curriculum-card" href="./04-runtimes/">
      <span class="kicker">04 / Runtimes</span>
      <h3>并发运行时与任务库</h3>
      <p>oneTBB、OpenMP、Taskflow、HPX、stdexec、Seastar 的模型差异与选型矩阵。</p>
      <div class="tags"><span>TBB</span><span>P2300</span><span>thread-per-core</span></div>
    </a>
    <a class="curriculum-card" href="./05-infra-libs/">
      <span class="kicker">05 / Infrastructure</span>
      <h3>高性能基础设施库</h3>
      <p>无锁队列、内存分配器、SIMD、数值库、事件循环与 Tracy 性能分析。</p>
      <div class="tags"><span>moodycamel</span><span>mimalloc</span><span>Highway</span></div>
    </a>
    <a class="curriculum-card" href="./06-numa/">
      <span class="kicker">06 / NUMA</span>
      <h3>NUMA 架构</h3>
      <p>节点距离、first-touch、mbind/numactl、NUMA 感知分配器与自动平衡的代价。</p>
      <div class="tags"><span>first-touch</span><span>numactl</span></div>
    </a>
    <a class="curriculum-card" href="./07-affinity/">
      <span class="kicker">07 / Affinity</span>
      <h3>绑核与调度</h3>
      <p>Linux/Windows 亲和性 API、hwloc、cgroup cpuset、isolcpus、实时调度与优先级反转。</p>
      <div class="tags"><span>sched_setaffinity</span><span>cpuset</span></div>
    </a>
    <a class="curriculum-card" href="./08-systems/">
      <span class="kicker">08 / Systems</span>
      <h3>系统与硬件</h3>
      <p>缓存层次、TLB 与大页、内存带宽、epoll/io_uring、中断与网卡，以及性能工具箱。</p>
      <div class="tags"><span>cache line</span><span>io_uring</span></div>
    </a>
    <a class="curriculum-card" href="./09-practice/">
      <span class="kicker">09 / Practice</span>
      <h3>动手实战</h3>
      <p>线程池、work-stealing、NUMA 流水线、低延迟案例与可复现的基准测试。</p>
      <div class="tags"><span>thread pool</span><span>benchmark</span></div>
    </a>
    <a class="curriculum-card" href="./10-reference/checklist">
      <span class="kicker">10 / Reference</span>
      <h3>速查与延伸</h3>
      <p>上线前检查清单、术语对照、论文与书籍，方便随时回来查。</p>
      <div class="tags"><span>checklist</span><span>glossary</span></div>
    </a>
  </div>
</div>

<div class="curriculum-note">
  <div class="inner">
    <strong>阅读方式：</strong>第一次接触并发，按 01 → 02 → 03 → 06 → 07 顺序读；要解决线上性能问题，直接从 06、07、08 的“测量”小节进入，再回头补内存模型。所有示例默认使用 <code>clang++ -std=c++23</code>，NUMA 多节点实验需要 Linux 或 WSL2。
  </div>
</div>

