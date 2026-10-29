---
title: 用 hwloc 描述拓扑
description: 用 hwloc-ls、hwloc-calc、hwloc-bind 与 hwloc API 读取 core/package/NUMA 关系，并把拓扑变成可执行的绑核方案。
---

# 用 hwloc 描述拓扑

<span class="chapter-meta">07 / AFFINITY · 约 15 分钟</span>

手写拓扑探测是件费力不讨好的事：Linux 要读 `sysfs` 和 `cpuid`，Windows 要调 `GetLogicalProcessorInformationEx`，容器里还要再判断一次"我到底能用哪些 CPU"。hwloc 把这些差异收进一棵统一的对象树，同一份代码既能在 Linux 上列出 NUMA 距离，也能在 Windows 上给出物理核与缓存的层次。这一页先讲对象模型，再把命令行工具和 API 用到能生成绑核方案为止。

## 对象树：从机器到逻辑处理器

hwloc 把一台机器描述成一棵有类型的树，父子关系就是"包含"关系：

```text
Machine
└── Package (socket)            ← 插槽，可能多个
    ├── NUMANode                ← 内存节点，距离矩阵在这里
    ├── L3Cache
    │   ├── L2Cache
    │   │   ├── L1dCache + L1iCache
    │   │   └── Core            ← 物理核
    │   │       ├── PU          ← 逻辑处理器（超线程）
    │   │       └── PU
    │   └── ...
    └── ...
```

几个必须分清的概念：

| 概念 | 含义 | 常见误用 |
| --- | --- | --- |
| 对象类型 | `HWLOC_OBJ_CORE`、`HWLOC_OBJ_PU` 等 | 把 `PU` 当成物理核，于是开了 2× 线程 |
| 逻辑索引 | 同类对象中从 0 开始的序号 | 当成 OS 的 CPU 编号 |
| `os_index` | 操作系统眼里的编号（如 Linux 的 CPU 号） | 在容器里直接拿它去 `sched_setaffinity` |
| `cpuset` | 该对象覆盖的 CPU 位图 | 以为一个 core 只对应一个 CPU |

**逻辑索引和 OS 编号不是一回事。** 把拓扑限制在允许集合之后，cgroup 只给 CPU 8–11 的容器里 `core 0` 的 `os_index` 就是 8；拿逻辑索引去绑核会绑错。

## 命令行四件套

| 命令 | 用途 | 典型用法 |
| --- | --- | --- |
| `lstopo` / `hwloc-ls` | 打印拓扑树（文本或图形） | `lstopo --of console`、`lstopo topo.png` |
| `hwloc-info` | 查单个对象的属性 | `hwloc-info core:2`、`hwloc-info --ancestors core:2` |
| `hwloc-calc` | 在"对象"和"CPU 集合"之间换算 | 求某个核集合覆盖哪些 CPU |
| `hwloc-bind` | 按对象或位图绑定并执行命令 | `hwloc-bind core:0-3 -- ./app` |

在本机 WSL2（14 逻辑 CPU、7 物理核）上的真实输出：

```text
$ hwloc-ls --of console
Machine (12GB total)
  Package L#0
    NUMANode L#0 (P#0 12GB)
    L3 L#0 (24MB)
      L2 L#0 (1280KB) + L1d L#0 (48KB) + L1i L#0 (32KB) + Core L#0
        PU L#0 (P#0)
        PU L#1 (P#1)
      L2 L#1 (1280KB) + L1d L#1 (48KB) + L1i L#1 (32KB) + Core L#1
        PU L#2 (P#2)
        PU L#3 (P#3)
```

`L#` 是逻辑索引，`P#` 是物理（OS）索引。这台机器一个 NUMA 节点、一个 package、7 个核，每核 2 个 PU。

`hwloc-calc` 是真正干活的那个。它把"我要哪些核"翻译成"内核能懂的 CPU 位图"：

```text
$ hwloc-calc -I core 0-7          # CPU 0-7 覆盖了哪些物理核
0,1,2,3
$ hwloc-calc -N pu 0-7            # CPU 0-7 里有几个逻辑处理器
8
$ hwloc-calc -N pu --no-smt 0-7   # 去掉超线程兄弟后还剩几个
4
$ hwloc-calc --cpuset-output-format list -I pu core:3
6,7
$ hwloc-calc -H core.package 0-7  # 核与 package 的对应关系
Core:0.Package:0 Core:1.Package:0 Core:2.Package:0 Core:3.Package:0
```

最后一条说明：这 8 个 CPU 都属于 package 0。换成双路机器，`-H package` 就能直接把线程按插槽分组，这是"按 NUMA 节点分片"最省事的写法。

单个对象的细节用 `hwloc-info` 查。在同一个核上：

```text
$ hwloc-info core:2
Core L#2
 type = Core
 logical index = 2
 os index = 2
 gp index = 19
 depth = 6
 sibling rank = 0
 children = 2
```

`logical index` 和 `os index` 在这里恰好都是 2，但 `gp index` 已经是 19——三个编号体系，用途完全不同。`children = 2` 表示这个核带两个超线程，正好对上 `hwloc-ls` 里的两个 PU。写绑核代码时只看 `os index` 和 `cpuset`，其余字段是给人看的。

`hwloc-bind` 负责执行：

```bash
hwloc-bind core:0 -- ./app              # 只用 core 0 的两个超线程
hwloc-bind pu:0 -- ./app                # 只用一颗逻辑 CPU
hwloc-bind --cpubind core:0-3 --membind node:0 -- ./app
hwloc-bind --get                        # 查看当前绑定：0x00003fff
```

`--cpubind` 管 CPU，`--membind` 管内存落点（后者属于[第 06 章](/06-numa/allocation)）。`hwloc-bind --get` 的输出是一个十六进制位图：`0x00003fff` 就是 14 个 CPU 全部允许。

## 用 API 生成绑核方案

命令行适合验证，真正要嵌进程序时用 API。下面这段代码做三件事：把拓扑限制在进程实际可用的 CPU 上、按"每物理核一颗逻辑 CPU"挑出目标、给每个线程绑定并回读验证。

```cpp
// topo_hwloc.cpp —— 跨平台拓扑探测；Linux 下链接 -lhwloc
#include <hwloc.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

namespace {

std::string bitmap_text(hwloc_const_cpuset_t set) {
  char* s = nullptr;
  hwloc_bitmap_asprintf(&s, set);
  std::string out = s ? s : "(null)";
  free(s);
  return out;
}

// 每个物理核挑一颗逻辑 CPU：跳过 SMT 兄弟
std::vector<hwloc_obj_t> pick_pus(hwloc_topology_t topo, int want) {
  const int depth = hwloc_get_type_depth(topo, HWLOC_OBJ_CORE);
  if (depth == HWLOC_TYPE_DEPTH_UNKNOWN) return {};
  std::vector<hwloc_obj_t> pus;
  const int nb = static_cast<int>(hwloc_get_nbobjs_by_depth(topo, depth));
  for (int i = 0; i < nb && static_cast<int>(pus.size()) < want; ++i) {
    hwloc_obj_t core = hwloc_get_obj_by_depth(topo, depth, i);
    for (hwloc_obj_t child = core ? core->first_child : nullptr; child;
         child = child->next_sibling) {
      if (child->type == HWLOC_OBJ_PU) {
        pus.push_back(child);
        break;
      }
    }
  }
  return pus;
}

}  // namespace

int main() {
  hwloc_topology_t topo = nullptr;
  hwloc_topology_init(&topo);
  // 关键：把拓扑限制在进程实际能用的 CPU 上，容器 / taskset 下才不会被
  // "整机有多少核"误导
  hwloc_topology_set_flags(topo, HWLOC_TOPOLOGY_FLAG_IS_THISSYSTEM |
                                    HWLOC_TOPOLOGY_FLAG_RESTRICT_TO_CPUBINDING);
  hwloc_topology_load(topo);

  std::printf("allowed cpuset: %s\n",
              bitmap_text(hwloc_topology_get_allowed_cpuset(topo)).c_str());
  std::printf("packages=%d numa_nodes=%d cores=%d pus=%d\n",
              hwloc_get_nbobjs_by_type(topo, HWLOC_OBJ_PACKAGE),
              hwloc_get_nbobjs_by_type(topo, HWLOC_OBJ_NUMANODE),
              hwloc_get_nbobjs_by_type(topo, HWLOC_OBJ_CORE),
              hwloc_get_nbobjs_by_type(topo, HWLOC_OBJ_PU));

  const int core_depth = hwloc_get_type_depth(topo, HWLOC_OBJ_CORE);
  for (int i = 0; i < std::min(4, hwloc_get_nbobjs_by_type(topo, HWLOC_OBJ_CORE)); ++i) {
    hwloc_obj_t core = hwloc_get_obj_by_depth(topo, core_depth, i);
    hwloc_obj_t pkg = hwloc_get_ancestor_obj_by_type(topo, HWLOC_OBJ_PACKAGE, core);
    std::printf("  core %2d (os_index %u, package %d): cpus %s\n", i, core->os_index,
                pkg ? static_cast<int>(pkg->os_index) : -1,
                bitmap_text(core->cpuset).c_str());
  }

  const std::vector<hwloc_obj_t> picks = pick_pus(topo, 4);
  std::printf("\nplan: %zu threads -> %zu physical cores\n", picks.size(), picks.size());

  std::vector<std::thread> threads;
  threads.reserve(picks.size());
  for (std::size_t i = 0; i < picks.size(); ++i) {
    threads.emplace_back([topo, pu = picks[i], i] {
      // HWLOC_CPUBIND_THREAD：只影响调用线程，而不是整个进程
      if (hwloc_set_cpubind(topo, pu->cpuset, HWLOC_CPUBIND_THREAD) != 0) {
        std::printf("  thread %zu: bind failed\n", i);
        return;
      }
      hwloc_cpuset_t bound = hwloc_bitmap_alloc();
      hwloc_cpuset_t where = hwloc_bitmap_alloc();
      hwloc_get_cpubind(topo, bound, HWLOC_CPUBIND_THREAD);
      volatile double acc = 0.0;
      for (int k = 0; k < 2'000'000; ++k) acc += static_cast<double>(k & 1023);
      hwloc_get_last_cpu_location(topo, where, HWLOC_CPUBIND_THREAD);
      std::printf("  thread %zu: bound %s -> running on cpu %d\n", i,
                  bitmap_text(bound).c_str(), hwloc_bitmap_first(where));
      hwloc_bitmap_free(bound);
      hwloc_bitmap_free(where);
    });
  }
  for (auto& t : threads) t.join();

  hwloc_topology_destroy(topo);
  return 0;
}
```

```bash
clang++ -std=c++23 -O2 -Wall -Wextra topo_hwloc.cpp -o topo_hwloc -lhwloc -pthread
./topo_hwloc
```

本机输出：

```text
allowed cpuset: 0x00003fff
packages=1 numa_nodes=1 cores=7 pus=14
  core  0 (os_index 0, package 0): cpus 0x00000003
  core  1 (os_index 1, package 0): cpus 0x0000000c
  core  2 (os_index 2, package 0): cpus 0x00000030
  core  3 (os_index 3, package 0): cpus 0x000000c0

plan: 4 threads -> 4 physical cores
  thread 0: bound 0x00000001 -> running on cpu 0
  thread 2: bound 0x00000010 -> running on cpu 4
  thread 3: bound 0x00000040 -> running on cpu 6
  thread 1: bound 0x00000004 -> running on cpu 2
```

线程打印顺序不固定，这是并发的正常现象。注意 `core 0` 的 `cpus` 是 `0x3`（两个超线程），而绑定用的是它的第一个 PU（`0x1`）——这就是"一核一线程"在代码里的样子。

取 NUMA 对象用同一个模式：`hwloc_get_nbobjs_by_type(topo, HWLOC_OBJ_NUMANODE)` 数节点，`hwloc_get_obj_by_type(..., HWLOC_OBJ_NUMANODE, i)->nodeset` 给出该节点覆盖的内存集合。绑 CPU 时如果还要限定内存落点，就配 `hwloc_set_membind`；内存策略本身属于[第 06 章](/06-numa/allocation)。

把同一份程序放进 `taskset -c 0-3` 再跑：

```text
allowed cpuset: 0x0000000f
packages=1 numa_nodes=1 cores=2 pus=4
plan: 2 threads -> 2 physical cores
```

`cores` 从 7 变成 2，`plan` 自动缩成 2 个线程。**如果没有 `RESTRICT_TO_CPUBINDING`，hwloc 会报告整机的 14 个 CPU**，程序就会给 4 个线程分配 4 个核，其中两个根本不允许使用，绑定直接失败。这是容器里用 hwloc 最常见的坑。

## 方案生成：从"几核"到"哪几核"

有了拓扑，绑核方案就变成一个分配问题：先决定开多少线程，再把每个线程映射到一组 CPU。三种常见策略：

| 策略 | 做法 | 适合 |
| --- | --- | --- |
| 均分到 package | 按 `package` 分组，线程平分到每个 package，再在组内按 core 递增 | 多路机器，避免跨 socket 抢带宽 |
| 连续核 | 取 `core:0..N-1` | 单路机器、简单可控；注意可能和中断/系统线程撞车 |
| 隔核取 | 每隔一个物理核取一个（如 0、2、4、6） | 想避开 SMT 兄弟又不想处理拓扑细节 |

连续核和隔核取的区别在超线程机器上很直观：本机 CPU 0–7 只覆盖 4 个物理核（`hwloc-calc -I core 0-7` 给出 `0,1,2,3`），所以"给 8 个线程分 8 个 CPU"实际只用了 4 个核。用 `-N pu --no-smt` 先算清"真实并行度"，再决定线程数，是最省事的做法。

生成方案时还要给系统留核：中断、日志、网络收包都需要 CPU。低延迟场景常见的比例是"数据面 N 核、系统面 1–2 核"，具体见[隔离核与 cgroup](./isolation)。

## 陷阱与边界

::: warning 逻辑索引不是 CPU 号
`hwloc_get_obj_by_type(topo, HWLOC_OBJ_CORE, 2)->os_index` 才是 OS 编号；`HWLOC_OBJ_CORE` 的 2 只是"第 3 个核"。容器里两者经常不相等。
:::

- **拓扑 XML 会过期。** `hwloc-ls --of xml > topo.xml` 适合离线分析，但换机器、改 BIOS（关超线程）、改 cgroup 之后必须重新生成。
- **默认不禁用"不允许"的对象。** 有些版本/配置下 `hwloc_topology_load` 仍会列出被 cgroup 排除的 PU；要么用 `RESTRICT_TO_CPUBINDING`，要么每次都核对 `hwloc_topology_get_allowed_cpuset`。
- **`hwloc-calc` 的输入是"位置"，不是"线程"。** `hwloc-calc core:0-3` 返回位图；想要线程绑上去，仍要调 `hwloc_set_cpubind`。
- **`hwloc_set_cpubind` 影响的是调用线程还是整个进程**，取决于 `HWLOC_CPUBIND_THREAD`/`HWLOC_CPUBIND_PROCESS` 标志；多线程程序里必须显式传 `THREAD`，不要依赖默认值。
- **NUMA 距离不一定有。** 单节点机器、虚拟机和部分 Windows 配置下，`hwloc-info numa:0` 只能给出节点自身，没有距离矩阵；先确认 `hwloc_get_nbobjs_by_type(topo, HWLOC_OBJ_NUMANODE) > 1`，再谈距离。
- **不要把 hwloc 当成调度器。** 它只回答"拓扑长什么样"和"怎么绑"，不做负载均衡。

## Windows 上的 hwloc

hwloc 有 Windows 后端，能识别处理器组（`Group` 对象）、物理核与缓存层次，`hwloc-ls` 也能在 Windows 上跑。但要说清楚边界：

- **NUMA 与距离信息取决于系统与版本**，不要假设与 Linux 输出等价；跨组拓扑的表达也和 Linux 不同。
- **P/E 核不会出现在标准对象类型里**。较新的 hwloc（WSL2 上实测的 2.14）已经提供 `hwloc-calc --cpukind` 参数，但某个平台后端是否填充它，要自己验证。
- **线程级绑定在非 Linux 平台上受限**：hwloc 头文件明确写着 `HWLOC_CPUBIND_THREAD` 不能在非 Linux 系统上使用。Windows 上只能用进程级绑定，线程级要回到 `SetThreadGroupAffinity`。
- **本机没有安装 Windows 版 hwloc**，上面这段是行为预期，不是实测结论。要在 Windows 上做严格验证，请用 [Windows 绑核](./windows) 里的 `GetLogicalProcessorInformationEx`，它给出的 `EfficiencyClass` 是权威来源。

因此实践建议是：**在 Linux 上用 hwloc 做拓扑发现，把结果（CPU 位图或核编号）导出；Windows 侧用原生 API 复核一遍**。跨平台抽象能省掉大部分工作，但不能省掉"在目标机器上验证"这一步：同一份输出在不同后端上的字段含义可能不同，尤其是组号和 `os_index`。

## 小结

- hwloc 用 `Machine → Package → NUMANode → Cache → Core → PU` 的对象树统一描述拓扑，逻辑索引与 OS 编号必须分开看。
- `hwloc-ls` 看结构，`hwloc-calc` 做换算，`hwloc-bind` 做执行；三者配合能在不写代码的情况下验证绑核方案。
- API 侧的关键是 `hwloc_topology_set_flags(... IS_THISSYSTEM | RESTRICT_TO_CPUBINDING)`，否则容器里会看到整机 CPU。
- 用 `HWLOC_OBJ_CORE` + 每个核的第一个 PU 生成"一核一线程"方案，比按 CPU 编号硬编码稳。
- Windows 支持存在但边界模糊：NUMA 距离与 cpukind 不要假设，关键结论回到原生 API 复核。
- hwloc 只负责"看清拓扑、把线程放上去"，不负责"防止别的线程进来"；后者是隔离核与 cpuset 的事。
