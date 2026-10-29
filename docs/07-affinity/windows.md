---
title: Windows 绑核
description: 处理器组、SetThreadGroupAffinity、理想处理器与 P/E 核：在 Windows 上把线程钉到指定逻辑 CPU，并知道它的边界。
---

# Windows 绑核

<span class="chapter-meta">07 / AFFINITY · 约 18 分钟</span>

Windows 的亲和性用"处理器组 + 64 位掩码"表达：线程属于某一个组，组内用位图指定允许的逻辑 CPU。超过 64 个逻辑 CPU 的机器会被切成多个组，一个线程不能同时跨组。这一页在一台 20 逻辑核（6 P + 8 E）的 i7-13650HX 上把 API 跑通，并给出实测的 P/E 差异和几个反直觉的边界行为。

## 处理器组：64 是一个硬边界

一个 `KAFFINITY` 是 64 位，所以一个处理器组最多容纳 64 个逻辑 CPU。超过之后，系统把 CPU 切成 group 0、group 1……组号由系统在启动时划分，热添加 CPU 后也可能变化，代码里不要写死。

```text
group 0: cpu 0 .. cpu 63      group 1: cpu 0 .. cpu N     ← 组内编号从 0 重新开始
          ↑ 线程 A 在这里                ↑ 线程 B 在这里
          线程 A 的掩码管不到 group 1，反之亦然
```

由此带来几条必须记住的规则：

- **线程在任一时刻只属于一个组。** `SetThreadGroupAffinity` 可以把线程搬到另一个组，但搬过去之后它就不在老组里了。
- **进程的亲和性掩码是"默认值"。** 新线程继承创建者的亲和性；`SetProcessAffinityMask` 改的是这个默认值，并会收窄已有线程。
- **跨组并行要靠多个线程。** 想在 128 个逻辑 CPU 上跑满，就得有线程分布在两个组里，每组各自绑核。
- **32 位进程每组最多 32 个逻辑处理器。** 这是 32 位 `DWORD_PTR` 的限制，不是硬件限制。

::: warning `GetSystemInfo` 只告诉你当前组
`SYSTEM_INFO::dwNumberOfProcessors` 返回的是**当前进程所在组**的逻辑 CPU 数。在 96 核机器上，一个普通进程很可能看到 64。要拿全局数量，用 `GetActiveProcessorCount(ALL_PROCESSOR_GROUPS)`。
:::

## 本机拓扑：14 核 20 线程

`GetLogicalProcessorInformationEx(RelationProcessorCore, ...)` 返回每个物理核的信息：`GroupMask` 给出该核上的逻辑 CPU（超线程兄弟会同时置位），`EfficiencyClass` 给出相对算力，`LTP_PC_SMT` 标志表示是否开启超线程。在本机（i7-13650HX）上的实测输出：

```text
processor groups: 1, logical cpus: 20
  group 0 mask 0x0003 smt=1 efficiency=1
  group 0 mask 0x000c smt=1 efficiency=1
  group 0 mask 0x0030 smt=1 efficiency=1
  group 0 mask 0x00c0 smt=1 efficiency=1
  group 0 mask 0x0300 smt=1 efficiency=1
  group 0 mask 0x0c00 smt=1 efficiency=1
  group 0 mask 0x1000 smt=0 efficiency=0
  group 0 mask 0x2000 smt=0 efficiency=0
  ...
cores: 14 (efficiency>0: 6, efficiency==0: 8)
```

把它读成一张表：

| 物理核 | 逻辑 CPU | 超线程 | EfficiencyClass | 类型 |
| --- | --- | --- | --- | --- |
| core 0–5 | 0–11（每核两个） | 是 | 1 | P-core |
| core 6–13 | 12–19（每核一个） | 否 | 0 | E-core |

这解释了为什么"20 个逻辑 CPU"不能当成"20 个可用核"：P 核有 6 个物理核、12 个逻辑 CPU，E 核有 8 个物理核、8 个逻辑 CPU。要做一核一线程，只能挑 14 颗逻辑 CPU 当目标（每核一颗），而不是把 20 个编号都分出去。

## 几个 API 的分工

| API | 语义 | 生效方式 | 什么时候用 |
| --- | --- | --- | --- |
| `SetThreadAffinityMask` | 旧接口，`DWORD_PTR` 掩码 | 硬约束，但受限于单组 | 单组、CPU 数 ≤ 64 的简单场景 |
| `SetThreadGroupAffinity` | `GROUP_AFFINITY{Group, Mask}` | 硬约束，可跨组迁移线程 | **推荐**；需要明确组号时唯一选择 |
| `SetThreadIdealProcessorEx` | `PROCESSOR_NUMBER` | 软提示，调度器可忽略 | 想"偏好某核"但保留迁移自由 |
| `GetCurrentProcessorNumberEx` | 返回 `PROCESSOR_NUMBER` | 只读 | 采样、验证、日志 |
| `GetThreadGroupAffinity` | 回读当前组与掩码 | 只读 | 设置后校验，别信返回值 |
| `SetThreadSelectedCpuSets` | CPU Sets（软亲和） | 调度器可覆盖 | 想让系统在性能与能效间自行取舍 |

硬亲和（前两个）会让线程**只能**在掩码内运行；软亲和只是给调度器一个偏好。选哪个取决于你要的是"确定性"还是"性能"：低延迟要确定性，通用服务交给调度器通常更好。

## 完整示例

下面的程序枚举核、按"每核一颗逻辑 CPU"生成方案、给每个线程绑核并测量一段固定负载，最后演示理想处理器提示。它在 clang 22 + C++23（MSYS2 clang64）下通过 `-fsyntax-only`，并在本机运行。

```cpp
// pin_windows.cpp —— Windows 专用：处理器组、硬亲和、理想处理器与 P/E 核
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

namespace {

struct CoreInfo {
  WORD group = 0;
  KAFFINITY mask = 0;   // 该核上的逻辑处理器，SMT 兄弟会同时置位
  BYTE efficiency = 0;  // 越大越"性能核"；只在同一台机器内可比较
  bool smt = false;
};

std::string cpu_text(WORD group, BYTE number) {
  return "g" + std::to_string(group) + "/cpu" + std::to_string(number);
}

std::vector<CoreInfo> enumerate_cores() {
  DWORD len = 0;
  ::GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
  std::vector<unsigned char> buffer(len);
  auto* info = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data());
  if (!::GetLogicalProcessorInformationEx(RelationProcessorCore, info, &len)) return {};

  std::vector<CoreInfo> cores;
  for (std::size_t off = 0; off < len;) {
    auto* e = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data() + off);
    CoreInfo c;
    c.group = e->Processor.GroupMask[0].Group;
    c.mask = e->Processor.GroupMask[0].Mask;
    c.efficiency = e->Processor.EfficiencyClass;
    c.smt = (e->Processor.Flags & LTP_PC_SMT) != 0;
    cores.push_back(c);
    off += e->Size;
  }
  return cores;
}

// 把调用线程钉到某一组内的一颗逻辑 CPU；失败返回 false
bool pin_this_thread(WORD group, BYTE number) {
  if (number >= 64) return false;  // 一个组的位宽是 64
  GROUP_AFFINITY ga{};
  ga.Group = group;
  ga.Mask = static_cast<KAFFINITY>(1) << number;
  return ::SetThreadGroupAffinity(::GetCurrentThread(), &ga, nullptr) != FALSE;
}

PROCESSOR_NUMBER make_cpu(WORD group, BYTE number) {
  PROCESSOR_NUMBER pn{};
  pn.Group = group;
  pn.Number = number;
  return pn;
}

double run_workload(std::size_t iters) {
  auto t0 = std::chrono::steady_clock::now();
  std::uint64_t acc = 1;
  for (std::size_t i = 0; i < iters; ++i) {
    acc = acc * 6364136223846793005ull + 1442695040888963407ull;
    acc ^= acc >> 33;
  }
  auto t1 = std::chrono::steady_clock::now();
  if (acc == 42) std::printf(" ");  // 防止整段被优化掉
  return std::chrono::duration<double, std::nano>(t1 - t0).count();
}

}  // namespace

int main() {
  std::printf("processor groups: %lu, logical cpus: %lu\n",
              static_cast<unsigned long>(::GetActiveProcessorGroupCount()),
              static_cast<unsigned long>(::GetActiveProcessorCount(ALL_PROCESSOR_GROUPS)));

  const std::vector<CoreInfo> cores = enumerate_cores();
  std::size_t perf = 0;
  for (const CoreInfo& c : cores) {
    perf += c.efficiency > 0 ? 1 : 0;
    std::printf("  group %u mask 0x%04llx smt=%d efficiency=%u\n", c.group,
                static_cast<unsigned long long>(c.mask), c.smt ? 1 : 0, c.efficiency);
  }
  std::printf("cores: %zu (efficiency>0: %zu, efficiency==0: %zu)\n", cores.size(), perf,
              cores.size() - perf);

  // 每个物理核挑第一颗逻辑 CPU（跳过 SMT 兄弟），两种核各取两颗对比
  std::vector<PROCESSOR_NUMBER> hot;
  std::vector<PROCESSOR_NUMBER> cool;
  for (const CoreInfo& c : cores) {
    const auto first = static_cast<BYTE>(std::countr_zero(c.mask));
    (c.efficiency > 0 ? hot : cool).push_back(make_cpu(c.group, first));
  }
  std::vector<PROCESSOR_NUMBER> picks(hot.begin(), hot.begin() + std::min<std::size_t>(2, hot.size()));
  picks.insert(picks.end(), cool.begin(), cool.begin() + std::min<std::size_t>(2, cool.size()));

  std::printf("\n%-10s %-10s %-10s %-9s\n", "request", "effective", "migrations", "ns/iter");
  const int workers = static_cast<int>(picks.size());
  std::vector<std::thread> threads;
  threads.reserve(static_cast<std::size_t>(workers));
  for (int i = 0; i < workers; ++i) {
    threads.emplace_back([picks, i] {
      const PROCESSOR_NUMBER want = picks[static_cast<std::size_t>(i)];
      const std::string want_text = cpu_text(want.Group, want.Number);
      if (!pin_this_thread(want.Group, want.Number)) {
        std::printf("%-10s pin failed: %lu\n", want_text.c_str(), ::GetLastError());
        return;
      }
      PROCESSOR_NUMBER first{};
      ::GetCurrentProcessorNumberEx(&first);
      constexpr std::size_t kIters = 8'000'000;
      const double ns = run_workload(kIters);
      PROCESSOR_NUMBER last{};
      ::GetCurrentProcessorNumberEx(&last);
      const int migrations = (last.Group != first.Group || last.Number != first.Number) ? 1 : 0;
      const std::string last_text = cpu_text(last.Group, last.Number);
      std::printf("%-10s %-10s %-10d %.2f\n", want_text.c_str(), last_text.c_str(), migrations,
                  ns / static_cast<double>(kIters));
    });
  }
  for (auto& t : threads) t.join();

  // 硬亲和之后仍可给调度器提示：理想处理器只是"优先考虑"
  if (picks.size() >= 2) {
    PROCESSOR_NUMBER prev{};
    ::SetThreadIdealProcessorEx(::GetCurrentThread(), &picks.at(1), &prev);
    std::printf("\nideal hint -> %s (prev %s)\n",
                cpu_text(picks.at(1).Group, picks.at(1).Number).c_str(),
                cpu_text(prev.Group, prev.Number).c_str());
  }
  return 0;
}
```

```powershell
clang++ -std=c++23 -O2 -Wall -Wextra pin_windows.cpp -o pin_windows.exe
.\pin_windows.exe
```

本机输出（省略拓扑部分）：

```text
request    effective  migrations ns/iter
g0/cpu2    g0/cpu2    0          1.34
g0/cpu0    g0/cpu0    0          1.68
g0/cpu13   g0/cpu13   0          2.24
g0/cpu12   g0/cpu12   0          2.72

ideal hint -> g0/cpu2 (prev g0/cpu2)
```

`migrations` 都是 0，说明硬亲和生效了。表里行的顺序不固定——线程各自完成、各自打印，`request` 列的排列只是完成顺序。更重要的是后两行：**同一份代码，钉在 E 核（cpu12/13）上比钉在 P 核上慢**。连续跑多次，P 核落在 1.3–1.7 ns/iter，E 核落在 2.2–4.1 ns/iter，比值大致在 1.5–3 倍之间；绝对值随睿频、后台负载和测量时长浮动。

::: warning 别把这组数字当基准
上面的比值来自一个纯寄存器依赖链，反映的是单线程执行速度，不是你的业务代码。真实负载如果受缓存或带宽限制，P/E 的差距可能更小；如果依赖高频率，差距可能更大。**结论只有一条：P/E 异构机器上，"绑到哪个核"本身就是一个性能决策。**
:::

## 权限与限制

亲和性不是特权操作：普通用户可以设置自己进程内线程的亲和性，不需要管理员。但它的边界比很多人想的更细：

| 行为 | 实测结果（本机） | 解释 |
| --- | --- | --- |
| 进程掩码设为 `0x3` 后，`SetThreadAffinityMask(0x4)` | 失败，`ERROR_INVALID_PARAMETER` (87) | 旧接口要求掩码是进程掩码的子集 |
| 同一状态下 `SetThreadGroupAffinity(mask=0x4)` | **成功**，且进程掩码被放宽成 `0xfffff` | 新接口不受进程掩码限制（本机行为，换系统版本需重测） |
| `SetThreadGroupAffinity` 传空掩码 | 返回成功，线程恢复成全组掩码 | 空掩码等于"清除限制"，必须回读校验 |
| 理想处理器设到亲和掩码之外 | 失败，`ERROR_GEN_FAILURE` (31) | 理想处理器要在当前允许集合里 |
| 组号越界（group 3） | 失败，`ERROR_INVALID_PARAMETER` | 组号必须存在 |

两条实践结论：**绑定后一定用 `GetThreadGroupAffinity` 回读**，不要只看 `BOOL`；**不要在一个程序里混用 `SetThreadAffinityMask` 和 `SetThreadGroupAffinity`**，它们的约束和副作用不一致。

还有几条容易忽略的限制：

- **亲和性不独占。** 即使把线程钉在 CPU 5，CPU 5 上仍会跑同一掩码下的其他线程和系统线程；调度器照样按时间片轮转。
- **线程不能跨组。** 一组掩码只有 64 位，想要 128 个 CPU 的并行度必须开两组线程。
- **`SetProcessAffinityMask` 是粗粒度工具。** 它会收窄已有线程，适合在启动时限制整个进程，不适合做每线程调度。
- **Windows 没有 `isolcpus` 的等价物。** Job 对象的 CPU 速率控制是限流，不是隔离；想要"这颗核只跑我的线程"，只能靠不把别的线程放进去，外加把中断挪走（Windows 侧的中断亲和由驱动和 `Interrupt Affinity Policy` 工具控制，可配置性远不如 Linux）。
- **实时优先级是另一回事。** 它改变的是抢占顺序，不是"跑在哪颗核"，风险见[实时调度与优先级](./realtime)。

## P/E 核与 Thread Director

从 12 代酷睿开始，Intel 在硬件里提供 Thread Director：核心会反馈每个线程的运行特征（是计算密集还是等待内存），Windows 11 的调度器据此把线程放到 P 核或 E 核。Linux 侧对应的机制是 ITMT 与调度器的大小核支持。

这带来一个直接的后果：**硬亲和会覆盖调度器的判断**。默认情况下，系统可能把短时突发的线程丢到 P 核、把后台线程压到 E 核；一旦你把线程钉在 cpu12（E 核），无论它多重，都只能在 E 核上跑。

所以绑核前先问两个问题：

1. 这台机器是不是异构的？用 `EfficiencyClass`、`cpu_capacity` 或 `lscpu` 的型号信息确认，不要假设。
2. 我要的是"稳定"还是"最快"？要稳定就把关键线程钉在 P 核；要最快，可能交给 Thread Director 更好。

另一个方向是**主动把后台线程压到 E 核**：日志、压缩、GC 辅助线程绑到 E 核，把 P 核留给延迟敏感路径。这在 Windows 上可以用硬亲和实现，也可以用 EcoQoS（`SetThreadInformation` + `THREAD_POWER_THROTTLING_EXECUTION_SPEED`）让系统倾向于 E 核。前者确定，后者省事。

## 验证与观测

```powershell
# 1. 看进程级亲和性掩码（64 位机器上是 64 位掩码）
(Get-Process notepad).ProcessorAffinity

# 2. 改进程级亲和性（粗粒度：会影响该进程已经存在的线程）
(Get-Process notepad).ProcessorAffinity = [IntPtr]0x3

# 3. 线程级放置：Process Explorer 里看 Threads 标签，或用 WPR 采集调度事件
wpr -start CPU -filemode
wpr -stop cpu.etl
```

用 `wpr` 采到的 ETL 在 Windows Performance Analyzer 里能看到每个线程的运行区间和 CPU 号，这是最常用的手段。任务管理器不行，它只给聚合后的占用率。

程序内的验证手段就是示例里的 `GetCurrentProcessorNumberEx`：采样几千次，统计出现的 CPU 集合。如果集合只有一个元素，硬亲和生效；如果出现别的 CPU，先检查是不是回读时被放宽了。

## 小结

- Windows 的亲和性是"组 + 64 位掩码"，超过 64 个逻辑 CPU 必须分组，线程不能跨组。
- `SetThreadGroupAffinity` 是推荐接口；`SetThreadAffinityMask` 适合单组简单场景，两者混用会有意外副作用。
- `SetThreadIdealProcessorEx` 只是提示，硬亲和之后它仍可设置，但不能超出当前掩码。
- 绑定后回读 `GetThreadGroupAffinity`，空掩码会静默恢复成默认值。
- 在 P/E 异构机器上，绑错核的代价是实打实的：本机实测 E 核比 P 核慢 1.5–3 倍。
- 亲和性是约束，不是独占；也不是隔离——Windows 没有 `isolcpus` 的等价物。
