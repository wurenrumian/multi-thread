---
title: 性能分析工具
description: 采样与插桩的区别、Tracy 的 zone/frame 插桩、perf 采样与火焰图、VTune 的微架构视图、Superluminal 的低开销采样，以及工具选择表。
---

# 性能分析工具

<span class="chapter-meta">05 / INFRASTRUCTURE · 约 22 分钟</span>

先用采样找“哪里热”，再用插桩看“谁在等谁”，最后用微架构计数器解释“为什么热”。顺序反了就会得到两种典型的错误结论：只看采样，你会把“等锁”误判成“这段代码慢”；只看插桩，你会被自己插的点带偏，因为没插的地方永远不出现。这一页把三类工具的分工讲清楚，并给出一份可以直接抄的 Tracy 集成模板。

## 1. 采样 vs 插桩

| 维度 | 采样（sampling） | 插桩（instrumentation） |
| --- | --- | --- |
| 原理 | 定期中断，记录当前指令指针与调用栈 | 在每个函数/代码块入口出口打时间戳 |
| 开销 | 1 kHz 时通常 1%–5% | 每 zone 几十纳秒，密度高时可达 10% 以上 |
| 时间分辨率 | 受采样周期限制（1 ms 级） | 纳秒级，能看到微秒级事件 |
| 覆盖 | 全局，未插桩的代码也看得到 | 只覆盖你插过的地方 |
| 偏差 | 短函数可能一次都没被采到 | 观测者效应：代码膨胀、缓存行为改变 |
| 擅长回答 | “时间花在哪个函数/调用栈” | “这一帧里各阶段各花了多久、谁在等谁” |
| 代表工具 | perf、VTune Hotspots、Superluminal、ETW | Tracy、手动 `chrono` 打点、VTune 的 task 分析 |

一句话：**采样回答“哪里”，插桩回答“多少”和“顺序”**。想证明“优化有效”，两者都要——采样证明热点真的移走了，插桩证明延迟分布真的变好了。

## 2. Tracy：帧级与任务级时序

Tracy 是客户端/服务端结构：你的程序里嵌一个采集端，GUI 通过网络连上来实时看。它最擅长的场景是“每帧/每请求都要在预算内完成”的实时系统——游戏、音视频、交易。

| 宏 / API | 作用 | 注意 |
| --- | --- | --- |
| `ZoneScoped` | 给当前作用域计时，名字自动取自函数名 | 最常用，零参数 |
| `ZoneScopedN("name")` | 自定义名字 | 名字是常量字符串，不要拼字符串 |
| `ZoneScopedC(color)` | 带颜色，便于在时间线上区分模块 | 颜色用 `tracy::Color::Red` 一类常量 |
| `FrameMark` | 标记一帧结束 | 有帧概念的程序必须加，否则时间线无法按帧聚合 |
| `FrameMarkStart/End` | 手动标记帧边界 | 一帧跨多个线程时用 |
| `TracyPlot("name", value)` | 记录一条数值曲线 | 队列深度、批大小、延迟分位数 |
| `TracyMessage(text, size)` | 在时间线上打一条消息 | 记录“切换到 X 模式”这类状态 |
| `TracyLockable(type, name)` | 包装互斥量，记录等待时间 | 定位锁竞争最直接的手段 |
| `TracyAlloc` / `TracyFree` | 记录分配 | 看你自己的分配器行为，不是替代 heaptrack |

集成分三步：加库、加编译定义、插桩。

```cmake
# 可选依赖：Tracy（BSD-3-Clause），未随仓库构建。
# 把 tracy 源码放到 third_party/tracy，或者用 FetchContent 拉取。
add_subdirectory(third_party/tracy)
target_link_libraries(app PRIVATE TracyClient)
target_compile_definitions(app PRIVATE TRACY_ENABLE)
# 只在需要时采集，减少常驻开销：
# target_compile_definitions(app PRIVATE TRACY_ON_DEMAND)
```

```cpp
// 承接上面的 CMake 配置。整套 API 在没有 TRACY_ENABLE 时展开为空，
// 所以插桩代码可以留在生产构建里。
#include <tracy/Tracy.hpp>

#include <chrono>
#include <cstdint>
#include <thread>

void step(int i) {
  ZoneScopedN("step");
  TracyPlot("step.index", static_cast<std::int64_t>(i));
  std::this_thread::sleep_for(std::chrono::microseconds(200));
}

int main() {
  for (int frame = 0; frame < 120; ++frame) {
    ZoneScopedN("frame");
    for (int i = 0; i < 8; ++i) {
      step(i);
    }
    FrameMark;  // 一帧结束，Tracy 会按帧统计
  }
}
```

读 Tracy 的时间线时看三样东西：**帧的分布**（有没有突然变长的一帧）、**zone 的嵌套**（谁包含了谁）、**线程间的等待**（一个 zone 结束后另一条线程才开始，说明有交接）。Tracy 支持在时间线上标注锁等待与上下文切换（需要在支持的平台上启用），这正是“采样看不到”的部分。

::: warning 插桩的密度是个平衡
`ZoneScoped` 本身的成本在几十纳秒量级，但它会阻止内联、增加代码体积、改变分支预测。把一个百万次调用的函数插上 zone，测出来的就不再是原来的程序。原则是：**插在“阶段”边界上（请求、批、帧、任务），不要插在“语句”边界上。**
:::

## 3. perf：Linux 上的默认答案

```bash
# 采样：999 Hz，带调用栈
perf record -F 999 -g -- ./app
perf report --stdio          # 文本界面；直接 perf report 是 TUI

# 计数：一次跑完看总量
perf stat -e cycles,instructions,branches,branch-misses,cache-misses ./app

# 火焰图：采样 + 折叠 + 渲染
perf script | stackcollapse-perf.pl | flamegraph.pl > flame.svg
```

`perf stat` 的输出形如（下面的数字只是格式示意，实际值随程序变化）：

```text
   1,234,567,890      cycles
     987,654,321      instructions      #    0.80  insn per cycle
      12,345,678      branches
       1,234,567      branch-misses     #   10.00% of all branches
```

三个数字最有用：

- **IPC（每周期指令数）**。低于 1 通常意味着在等（内存、分支、依赖链）；高于 2 说明前端喂得动、执行单元吃得饱。它是“继续看哪一类事件”的路标，不是分数。
- **branch-misses 比例**。超过 5% 就值得看代码里的分支是否可预测（虚函数、`std::function`、按类型分派的 switch）。
- **cache-misses 与 cache-references 的比值**。单看绝对值没有意义，要看比值和趋势。

注意：容器和 WSL2 里硬件事件常常不可用（`perf stat` 会报 “not supported”），只保留软件事件。需要精确的 PMU 数据就上裸金属。`perf_event_paranoid` 限制普通用户采样，`sysctl kernel.perf_event_paranoid=2` 是常见默认值。

## 4. VTune：把“为什么慢”拆到微架构

VTune 的价值在于它把硬件计数器组织成了**可操作的维度**，而不是丢给你一堆事件名。

```bash
# Windows 与 Linux 命令一致，只是可执行文件名不同
vtune -collect hotspots -result-dir r_hot -- ./app
vtune -collect memory-access -result-dir r_mem -- ./app
vtune -report summary -result-dir r_hot
```

| 分析类型 | 回答的问题 | 典型指标 | 对应动作 |
| --- | --- | --- | --- |
| Hotspots | 哪个函数/调用栈最热 | CPU time、自顶向下调用树 | 先改这里，别的地方改了也看不见 |
| Microarchitecture | 为什么这段代码吃不满流水线 | IPC、前端/后端绑定、端口压力 | 后端内存绑定 → 改布局；前端绑定 → 减代码体积/分支 |
| Memory Access | 内存在哪一层慢 | L1/L2/L3 命中率、DRAM 带宽、NUMA 远端比例 | 分块、预取、改数据布局、绑核绑节点 |
| Threading | 线程为什么没并行起来 | 等锁时间、伪共享、迁移次数 | 减锁粒度、缓存行对齐、绑核 |
| I/O | IO 栈的瓶颈在哪 | 队列深度、每操作延迟 | 批量、异步化、减少拷贝 |

读微架构视图的正确方式：**先看“后端绑定”里是内存还是核**。如果是内存绑定，改指令没用，去改数据布局和分块；如果是核绑定（计算端口饱和），才轮到换指令集或减少运算。这个判断顺序能省掉大量无效优化。

## 5. Superluminal：Windows 上的低开销采样

Superluminal 是商业工具，定位很明确：**采样 + 上下文切换追踪**，不需要改代码，开销低到可以挂在接近生产的环境里。它最强的地方是时间线——你能直接看到某条线程“为什么没在跑”：被抢占、在等锁、还是在等 IO。

- 适合：延迟抖动、线程饥饿、优先级反转这类“CPU 占用率看着不高但就是慢”的问题。
- 不适合：需要精确到微秒以下的阶段耗时（那要用 Tracy 或手动打点）。
- 替代品：Windows Performance Recorder + Analyzer（免费，基于 ETW，信息全但学习曲线陡）。

Windows 上没有 `perf`，所以工具链是：**ETW/WPA 看系统层（调度、IO、中断），VTune 看微架构，Superluminal 看线程时间线，Tracy 看应用内的阶段**。四者不互相替代。

## 6. 怎么读火焰图

```text
   ┌──────────────────────────────────────────────────────┐
   │                     main（全部样本）                  │
   ├───────────────┬──────────────────┬───────────────────┤
   │  parse        │  compute         │  write            │
   ├───────┬───────┼────────┬─────────┼─────────┬─────────┤
   │ lex   │ alloc │ gemm   │ fft     │ encode  │ syscall │
   │ ▲平台 │ ▲平台 │        │ ▲平台   │         │ ▲平台   │
   └───────┴───────┴────────┴─────────┴─────────┴─────────┘

   宽度 = 该函数占的样本比例；「▲平台」= 没有子节点的宽块，才是自耗
```

三条规则：

1. **横轴是样本数（也就是时间占比），不是调用顺序**。左右相邻不代表先后，只代表它们在同一个父节点下。
2. **宽度 = 包含该函数的样本比例**，不是它自己消耗的时间。看“平台”（顶部平坦的宽块）才是自耗；中间层的宽块只是“它调用的东西很贵”。
3. **找不到的才最重要**。如果火焰图里 `malloc` 很宽，说明问题在分配；如果整张图很平、没有明显热点，说明瓶颈在等（锁、IO、调度），这时候要开 off-CPU 分析（`perf sched`、Superluminal 的上下文切换视图），而不是继续盯着 CPU 火焰图。

## 7. 工具选择表

| 你要回答的问题 | Linux | Windows | 开销 |
| --- | --- | --- | --- |
| 哪个函数最热 | `perf record -g` / VTune Hotspots | VTune Hotspots、Superluminal | 低 |
| 为什么这段代码吃不满流水线 | `perf stat` + VTune 微架构 | VTune Microarchitecture | 中 |
| 内存在哪一层慢、是否跨节点 | `perf mem`、`perf c2c`、VTune Memory Access | VTune Memory Access | 中 |
| 线程为什么没并行 | `perf sched`、`perf lock` | Superluminal、WPA | 低–中 |
| 每帧/每请求各阶段耗时 | Tracy、手动 `chrono` | Tracy、ETW 自定义事件 | 取决于插桩密度 |
| 谁在分配、分配多大 | `heaptrack`、`perf record` 看 `malloc` | ETW 堆事件、`TracyAlloc` | 中–高 |
| 抖动 / 尾延迟来源 | `perf sched`、`bpftrace` | Superluminal、WPA | 低 |

## 8. 陷阱

- **没有基线就开始优化**。先测当前版本，记录 p50/p99、IPC、分配次数；否则你无法证明改动有效，也无法发现回退。
- **在 Debug 构建上分析**。`-O0` 的代码形态和线上完全不同，热点会跑到别的函数上去。
- **把 profiler 的数字当绝对值**。采样有偏差（skid）、插桩有观测者效应；只看相对变化和趋势。
- **忽略频率与绑核**。睿频、降频、线程迁移会让同一份代码两次跑出 20% 的差异。绑核 + 固定频率（如果允许）是可比性的前提。
- **只测平均值**。p99 才是用户感知到的东西；平均延迟下降而 p999 翻倍，是典型的“优化失败”。

## 9. 小结

- 采样找位置，插桩量时长，微架构计数器解释原因；三者顺序不能反。
- Tracy 的价值在帧与任务的时间线，插桩要插在阶段边界而不是语句边界。
- `perf stat` 先看 IPC，再看分支误预测与缓存命中率；它们指向下一类要查的事件。
- VTune 的读法是“先分内存绑定还是核绑定”，这决定了你该改布局还是改指令。
- 火焰图的宽度是包含时间，不是自耗时间；图很平时该去看 off-CPU。
- 任何结论都要有基线、有绑核、有分位数。
