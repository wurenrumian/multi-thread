---
title: 速查索引
description: 调优检查清单、术语表和延伸阅读入口。
---

# 速查与延伸

<span class="chapter-meta">10 / REFERENCE · 随时回来查</span>

这一章不按顺序读。它存在的意义是：当你正在线上排障、写 code review，或者想不起某个术语的准确含义时，能在 30 秒内找到答案。

<div class="path-grid">
  <a class="path-card" href="./checklist">
    <h3>调优检查清单</h3>
    <p>并发代码上线前、性能优化前后、绑核与 NUMA 配置变更前的逐项检查。</p>
    <span class="route">→ 打开清单</span>
  </a>
  <a class="path-card" href="./glossary">
    <h3>术语表</h3>
    <p>happens-before、伪共享、first-touch、cpuset、TLB、NUMA balancing 等术语的中英对照与一句话解释。</p>
    <span class="route">→ 查术语</span>
  </a>
  <a class="path-card" href="./reading">
    <h3>延伸阅读</h3>
    <p>书籍、论文、标准提案与工程博客。按“先读什么、解决什么问题”组织，不堆书单。</p>
    <span class="route">→ 继续深入</span>
  </a>
  <a class="path-card" href="../08-systems/toolbox">
    <h3>性能工具箱</h3>
    <p>perf、VTune、Tracy、numastat、bpftrace 的命令速查与适用场景。</p>
    <span class="route">→ 看工具</span>
  </a>
</div>

## 遇到问题时的定位顺序

性能问题不要从“加线程”开始。按下面的顺序排除，通常能在前三步找到原因：

1. **算法与数据规模**：复杂度是否已经错了？有没有不必要的拷贝？
2. **锁与同步**：是否有长临界区、锁竞争、条件变量惊群？
3. **缓存与伪共享**：热点数据是否在同一缓存行被多个核写？
4. **NUMA**：内存是否落在远端节点？线程与内存是否同节点？
5. **绑核与调度**：线程是否在迁移？是否和中断、其他进程抢核？
6. **IO 与系统**：是否被 page cache、软中断、网卡队列拖住？
7. **硬件带宽**：内存带宽、PCIe 带宽是否已经打满？

前一步没有证据，不要跳到下一步。每一步该用什么工具，见[第 08 章工具箱](/08-systems/toolbox)。

