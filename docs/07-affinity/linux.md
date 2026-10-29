---
title: Linux 绑核
description: 用 sched_setaffinity、pthread_setaffinity_np、taskset、numactl 把线程钉在指定 CPU 上，并处理 CPU 编号、SMT 兄弟与容器边界。
---

# Linux 绑核

<span class="chapter-meta">07 / AFFINITY · 约 16 分钟</span>

Linux 的亲和性是**每线程**的一份 CPU 位图（`cpu_set_t`），内核在唤醒和负载均衡时都不会把线程放到掩码之外。要绑得对，得先搞清楚三件事：逻辑 CPU 编号与物理核的映射、进程实际允许的 CPU 集合、以及"设置成功"和"真的生效"之间的差别。这一页给出可直接编译的示例，并在 WSL2 上跑出真实输出。

## 亲和性在内核里是什么

每个任务（`task_struct`）有一个 `cpus_mask`。调度器选核时只在 `cpus_mask ∩ cgroup cpuset` 里挑，负载均衡器也不会把任务搬出这个交集。所以：

- **亲和性是约束。** 线程只会在这几位上跑，但一位掩码不保证独占，那颗核照样跑别的任务。
- **它不是沙箱。** 进程可以自己把掩码放宽（上限是 cgroup cpuset），`taskset` 只是设置初始值。
- **它是每线程的。** 同一个进程里，一个线程绑 CPU 0，另一个绑 CPU 1，互不影响。

`sched_getcpu()` 读的是当前 CPU 编号。glibc 在可用时走 vDSO + rseq，成本是几个纳秒，可以放心放进循环里做采样；没有 rseq 时退化成系统调用，成本上升到几百纳秒，这时不要在热路径里频繁调用。

## CPU 编号与拓扑

Linux 的逻辑 CPU 编号是内核枚举出来的连续整数，**和物理核不是一一对应**。SMT 打开时，一对兄弟线程是两个逻辑 CPU、一个物理核。`lscpu -e` 直接给出映射关系：

```text
$ lscpu -e
CPU NODE SOCKET CORE L1d:L1i:L2:L3 ONLINE
  0    0      0    0 0:0:0:0          yes
  1    0      0    0 0:0:0:0          yes
  2    0      0    1 1:1:1:0          yes
  3    0      0    1 1:1:1:0          yes
  4    0      0    2 2:2:2:0          yes
```

CPU 0 和 CPU 1 的 `CORE` 都是 0，说明它们是同一物理核的两个超线程。想直接问内核，可以读 sysfs：

```bash
cat /sys/devices/system/cpu/cpu0/topology/thread_siblings_list   # 0,1
cat /sys/devices/system/cpu/cpu0/topology/core_id                # 0
```

一条实用规则：**要做"一核一线程"，就取每对 `thread_siblings_list` 里的第一个**，而不是取编号相邻的两个。在 0、1 上各起一个线程，等于让两个线程抢同一个物理核。

### 大小核在 Linux 侧不一定看得见

同一台 i7-13650HX，Windows 侧能枚举出 6 个 P 核 + 8 个 E 核（见 [Windows 绑核](./windows)），WSL2 里却是另一幅图景：`lscpu` 只报告 7 个核、每核 2 个超线程，`MAXMHZ` 为空，`/sys/devices/system/cpu/cpu12/cpu_capacity` 和 `cpu0` 一样都是 1024。虚拟化层没有把大小核的算力差异透传给 guest，`taskset` 自然也就无法"挑 P 核"。

裸金属上判断依据会多一些：`/sys/devices/system/cpu/cpu*/cpu_capacity` 会出现不对称的算力值（P 核更大），`lscpu -e=CPU,CORE,MAXMHZ` 的 `MAXMHZ` 列也能参考。但这些都只是**线索**，不是保证。在混合架构上要稳定跑在 P 核，靠的是显式绑定加隔离，并在目标机器上实测确认，而不是靠"编号看起来像 P 核"。

## 接口一览

| 层次 | 接口 | 作用范围 | 典型用途 |
| --- | --- | --- | --- |
| 系统调用 | `sched_setaffinity(pid, size, mask)` | `pid` 指定的线程；`pid=0` 是调用线程 | 库内部、需要精确控制 |
| POSIX 封装 | `pthread_setaffinity_np(thread, size, mask)` | 指定 `pthread_t` | 线程池给 worker 绑核 |
| 创建时指定 | `pthread_attr_setaffinity_np(attr, size, mask)` | 新线程出生即生效 | 避免"先跑后绑"的窗口 |
| 查询 | `sched_getaffinity` / `sched_getcpu` | 位图 / 当前 CPU 号 | 校验与采样 |
| 命令行 | `taskset -c 0-3 ./app` | 进程及其子线程的初始掩码 | 快速实验 |
| 命令行 | `numactl --physcpubind=0-3 ./app` | 同上，可和内存策略一起用 | NUMA 相关实验 |
| 配额 | cgroup v2 `cpuset.cpus` | 整个 cgroup 的任务 | 容器、服务分区（见 [隔离核与 cgroup](./isolation)） |

`pthread_setaffinity_np` 不是 POSIX 标准函数，名字里的 `_np` 就是 "non-portable"：主流 Linux C 库提供它，其它平台不保证有。跨平台代码请用 [hwloc](./hwloc) 或平台宏隔离。

## 完整示例

下面这个程序做四件事：读出进程当前允许的 CPU 集合；给每个 worker 绑一颗不同的 CPU；统计线程实际跑过的 CPU 变化次数；最后试探一次"越过当前集合"的绑定。

```cpp
// pin_linux.cpp —— Linux 专用（sched_setaffinity / sched_getcpu）
#ifndef __linux__
#error "本示例使用 Linux 专有接口，Windows 请改用 SetThreadGroupAffinity"
#endif
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

std::vector<int> allowed_cpus() {
  cpu_set_t set;
  CPU_ZERO(&set);
  if (::sched_getaffinity(0, sizeof(set), &set) != 0) {  // 0 == 调用线程
    std::perror("sched_getaffinity");
    std::exit(1);
  }
  std::vector<int> cpus;
  for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
    if (CPU_ISSET(cpu, &set)) cpus.push_back(cpu);
  }
  return cpus;
}

std::string cpuset_text(const cpu_set_t& set) {
  std::string out;
  int run_start = -1;
  for (int cpu = 0; cpu <= CPU_SETSIZE; ++cpu) {
    const bool in = cpu < CPU_SETSIZE && CPU_ISSET(cpu, &set);
    if (in && run_start < 0) run_start = cpu;
    if (!in && run_start >= 0) {
      if (!out.empty()) out += ',';
      out += std::to_string(run_start);
      if (cpu - 1 > run_start) out += '-' + std::to_string(cpu - 1);
      run_start = -1;
    }
  }
  return out;
}

// 把调用线程限制在单颗 CPU 上；成功返回 0，失败返回 errno
int pin_this_thread(int cpu) {
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(cpu, &set);
  return ::sched_setaffinity(0, sizeof(set), &set) == 0 ? 0 : errno;
}

struct Sample {
  int requested = -1;
  int effective = -1;
  int migrations = 0;
  double ns_per_iter = 0.0;
};

Sample run_worker(int cpu, int iters) {
  Sample s;
  s.requested = cpu;
  if (const int err = pin_this_thread(cpu); err != 0) {
    std::printf("  cpu %2d: sched_setaffinity failed: %s\n", cpu, std::strerror(err));
    return s;
  }
  std::vector<double> table(1024, 1.0);
  int last = ::sched_getcpu();
  const auto t0 = std::chrono::steady_clock::now();
  double acc = 0.0;
  for (int i = 0; i < iters; ++i) {
    acc += table[static_cast<std::size_t>(i) & 1023u];
    if (const int now = ::sched_getcpu(); now != last) {
      ++s.migrations;
      last = now;
    }
  }
  const auto t1 = std::chrono::steady_clock::now();
  s.effective = last;
  s.ns_per_iter = std::chrono::duration<double, std::nano>(t1 - t0).count() / iters;
  if (acc == 42.0) std::printf(" ");  // 防止累加被优化掉
  return s;
}

}  // namespace

int main() {
  cpu_set_t self;
  CPU_ZERO(&self);
  ::sched_getaffinity(0, sizeof(self), &self);
  const std::vector<int> cpus = allowed_cpus();
  std::printf("allowed cpus: %s (%zu)\n", cpuset_text(self).c_str(), cpus.size());

  const int workers = static_cast<int>(std::min<std::size_t>(cpus.size(), 4));
  constexpr int kIters = 2'000'000;

  std::vector<Sample> results(static_cast<std::size_t>(workers));
  std::vector<std::thread> threads;
  threads.reserve(static_cast<std::size_t>(workers));
  for (int i = 0; i < workers; ++i) {
    threads.emplace_back([&results, &cpus, i] { results[i] = run_worker(cpus[i], kIters); });
  }
  for (auto& t : threads) t.join();

  std::printf("%-8s %-10s %-11s %-8s\n", "request", "effective", "migrations", "ns/iter");
  for (const Sample& s : results) {
    std::printf("%-8d %-10d %-11d %.2f\n", s.requested, s.effective, s.migrations, s.ns_per_iter);
  }

  // 亲和性不是沙箱：能不能把掩码设到当前集合之外，取决于那个 CPU 是否存在、
  // 以及 cgroup cpuset 是否拦着
  const int outside = cpus.back() + 1;
  const long conf = ::sysconf(_SC_NPROCESSORS_CONF);
  if (outside < CPU_SETSIZE) {
    const int err = pin_this_thread(outside);
    std::printf("pin cpu %d (%s) -> %s\n", outside, outside < conf ? "exists" : "does not exist",
                err == 0 ? "ok" : std::strerror(err));
  }
  return 0;
}
```

编译与运行（clang 或 gcc 都可以，`-pthread` 不能少）。代码开头的 `#error` 是平台守卫：这段代码在 Windows 上会主动编译失败，而不是给出一个"能编过但绑错"的假象：

```bash
clang++ -std=c++23 -O2 -Wall -Wextra pin_linux.cpp -o pin_linux -pthread
./pin_linux
```

在 WSL2（Fedora 44，14 个逻辑 CPU，7 核 × 2 超线程）上的输出：

```text
allowed cpus: 0-13 (14)
request  effective  migrations  ns/iter
0        0          0           1.80
1        1          0           1.85
2        2          0           1.80
3        3          0           1.80
pin cpu 14 (does not exist) -> Invalid argument
```

`migrations` 全为 0，说明线程确实没离开过自己的 CPU。同一份程序用 `taskset -c 0-3` 限制后：

```text
allowed cpus: 0-3 (4)
request  effective  migrations  ns/iter
0        0          0           1.80
1        1          0           1.81
2        2          0           1.80
3        3          0           1.84
pin cpu 4 (exists) -> ok
```

最后一行是关键：CPU 4 存在、但被 `taskset` 排除在外，进程却能把掩码重新放宽并成功。**这说明 `taskset` 只是设定初始亲和性，不是权限边界。** 真正的强制隔离在 cgroup cpuset，或者干脆用隔离核。

### 输出怎么读

- `request` 与 `effective` 一致，说明设置成功且线程没有漂走；只要有一个对不上，就说明掩码没生效或被内核裁剪了。
- `migrations` 为 0 是"单核绑定"的直接证据。注意采样只在循环里发生，线程如果在两次采样之间被迁移又迁回来，这个计数会漏掉；要严格证明，用 `perf sched` 或 `ps -L` 的 `PSR` 序列。
- `ns/iter` 不是基准测试。四个线程抢同一批 CPU、频率随负载波动，这列只能用来确认"线程确实在干活"，不能拿来比较不同绑核方案。要做对比，得固定频率、拉长测量时间、看分位数。

## 容器里"看见"的 CPU

容器或 `taskset` 限制之后，`sched_getaffinity` 返回的是**裁剪后**的集合，所以示例里的 `allowed cpus` 会变成 `0-3 (4)`。不要用下面这些方式判断并行度：

| 写法 | 能否反映限制 | 说明 |
| --- | --- | --- |
| `sched_getaffinity` | 能 | 推荐；启动时读一次存下来 |
| `nproc` | 能 | 对应当前进程的亲和性掩码 |
| `sysconf(_SC_NPROCESSORS_ONLN)` | 不能 | 返回整机在线 CPU 数 |
| `std::thread::hardware_concurrency()` | 不能 | 同上，容器里会高估 |
| `cat /sys/fs/cgroup/cpu.max` | 部分 | 这是 CPU 带宽配额，不是核数 |

`docker run --cpus=2` 只写 `cpu.max`（配额），不会改变亲和性，`nproc` 仍然是全部 CPU；`docker run --cpuset-cpus=0-3` 才设 `cpuset.cpus`。两者在调度行为上完全不同：前者能被调度到任意核，只是每 100 ms 最多用 200 ms CPU 时间；后者只能在 0–3 上跑。

## 接到线程池上

真实项目里绑核不是"给每个线程写死一个号"，而是把拓扑映射到 worker 上。线程数与核数的关系决定了映射方式：

| 线程数 vs 物理核数 | 映射方式 | 说明 |
| --- | --- | --- |
| 相等 | 一线程一核，按 `thread_siblings_list` 每核取第一个 | 最容易预测，延迟型服务的默认选择 |
| 更少 | 取前 N 个核，剩下的核留给系统与中断 | 别把线程分散到"每隔几核取一个"，那会让中断更难避开 |
| 更多 | 不要 1:1；按核分组，每核 2–3 个线程共享一个核集合 | 线程数超过物理核时，绑单核只会让同核线程互相抢占 |

实现上有两个细节值得写进代码：

1. **CPU 列表只算一次。** 启动时用 `sched_getaffinity` 拿到允许集合，再按 `thread_siblings_list` 过滤出"每核第一个"，之后所有 worker 从这个列表取号。运行中重复读 sysfs 既慢又可能拿到不一致的结果。
2. **绑核失败要能看见。** 别把 `sched_setaffinity` 的返回值 `(void)` 掉；容器里 CPU 数变少、`taskset` 限制、cgroup 更新都可能让某个号突然不可用。

如果是 work-stealing 之类需要动态平衡的线程池，**不要绑单核**：任务没法从闲线程偷到忙线程的核上，绑核直接废掉了调度器的负载均衡。这类场景正确的做法是绑一个核集合（例如每个 NUMA 节点一组），让池内线程在集合内自由迁移。

## 陷阱与边界

::: warning 先起线程再绑，总有一个窗口
`std::thread` 没有亲和性参数。如果在父线程里 `emplace_back` 之后再绑，新线程可能已经在别的核上执行了一段，缓存白热了一次。要么在线程函数第一行绑，要么用 `pthread_create` + `pthread_attr_setaffinity_np`。
:::

- **`EINVAL` 的两种含义。** CPU 编号不存在，或请求的掩码与 cgroup cpuset 没有交集。两者都返回 `EINVAL`，别把它当成"权限不足"。
- **`EPERM` 很少见但存在。** 修改别的进程的亲和性需要权限；改自己的线程不需要。
- **`CPU_SETSIZE` 默认是 1024。** 超过这个数量的机器要用 `CPU_ALLOC`/`CPU_ALLOC_SIZE` 动态分配位图；手写 `1 << cpu` 在 32 位 `int` 上，`cpu == 31` 就已经是未定义行为。
- **`pthread_setaffinity_np` 传 0 不是"调用线程"。** `pthread_t` 为 0 时调用会失败或作用到错误的线程；要绑当前线程请用 `sched_setaffinity(0, ...)` 或 `pthread_self()`。
- **绑到 SMT 兄弟。** 两个线程绑 0 和 1，看着是两颗 CPU，其实是一个物理核，吞吐常常不如绑 0 和 2。
- **`numactl --physcpubind` 与 `--cpunodebind` 不同。** 前者绑具体 CPU 列表，后者绑"整个节点的 CPU 集合"，节点里通常包含多颗核。

## 验证绑核真的生效

```bash
# 1. 看进程级掩码
taskset -pc $$                        # 当前 shell：pid 1234's current affinity list: 0-13
grep Cpus_allowed_list /proc/self/status

# 2. 看每个线程最近跑在哪颗 CPU 上
ps -L -o pid,tid,psr,comm -p <pid>    # PSR 列是 last CPU

# 3. 用 perf 观察迁移与抢占
perf stat -e sched:sched_migrate_task,sched:sched_switch -p <pid> -- sleep 5

# 4. 绑核跑，和不绑对比
taskset -c 2 ./app
numactl --physcpubind=2 ./app
```

第 4 条的两个命令在"只绑 CPU"这件事上等价；`numactl` 的价值在于还能同时指定内存策略，那部分见[第 06 章](/06-numa/allocation)。

## 小结

- `sched_setaffinity(0, ...)` 绑的是调用线程；`pthread_setaffinity_np` 绑的是指定线程；创建时用 `pthread_attr_setaffinity_np` 才能消除窗口。
- 逻辑 CPU 编号不等价于物理核，先在 `lscpu -e` 或 `thread_siblings_list` 里确认谁和谁是兄弟。
- 容器里用 `sched_getaffinity`/`nproc` 判断并行度，不要用 `hardware_concurrency`。
- `taskset` 只是初始亲和性，不构成隔离；要隔离得用 cgroup cpuset 或 `isolcpus`。
- 绑定后用 `ps -L` 的 `PSR`、`sched_getcpu` 采样或 `perf` 的 sched 事件证明它真的没迁移。
