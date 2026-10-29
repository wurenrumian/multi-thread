---
title: 实时调度与优先级
description: SCHED_FIFO/RR/DEADLINE、chrt、RT throttling、优先级反转与 PTHREAD_PRIO_INHERIT，以及 Windows 实时优先级的风险。
---

# 实时调度与优先级

<span class="chapter-meta">07 / AFFINITY · 约 18 分钟</span>

实时调度换来的不是"更快"，而是"延迟更可预测"：高优先级线程一旦就绪，几乎立刻抢占当前线程。代价是系统失去了公平性——一个写错的 `SCHED_FIFO` 线程可以让整台机器失去响应，连 `kill` 都要靠运气。这一页讲清 Linux 的三种实时策略、`chrt` 的用法、优先级反转与优先级继承，以及 Windows 上对应的风险，最后给出"什么时候不该用"的清单。

## 调度类与优先级

Linux 的调度类按固定顺序竞争 CPU，跟线程的 nice 值无关：

| 调度类 | 策略 | 优先级范围 | 语义 |
| --- | --- | --- | --- |
| deadline | `SCHED_DEADLINE` | 无传统优先级 | 按"运行时间/截止期/周期"三元组准入，最严格 |
| realtime | `SCHED_FIFO`、`SCHED_RR` | 1–99 | 抢占所有普通线程；同优先级内部按 FIFO/RR 排队 |
| normal | `SCHED_OTHER`（CFS/EEVDF） | 0（nice 决定权重） | 公平调度，绝大多数线程在这里 |
| idle | `SCHED_IDLE` | 0 | 只在 CPU 空闲时运行 |

`chrt -m` 直接列出内核接受的范围（本机实测）：

```text
SCHED_OTHER min/max priority    : 0/0
SCHED_FIFO min/max priority     : 1/99
SCHED_RR min/max priority       : 1/99
SCHED_BATCH min/max priority    : 0/0
SCHED_IDLE min/max priority     : 0/0
SCHED_DEADLINE min/max priority : 0/0
```

`SCHED_FIFO` 和 `SCHED_RR` 的区别只在**同优先级**之间：FIFO 的线程会一直跑到阻塞、让出或被更高优先级抢占；RR 给每个线程一个时间片，同优先级轮转。不同优先级之间，两者都是"高的先跑"。

这带来一个反直觉的结论：**实时线程的"优先级"只在同类之间有意义**。一个 `SCHED_FIFO` 优先级 1 的线程，只要它不阻塞，所有 `SCHED_OTHER` 线程基本分不到 CPU——RT throttling 只会给它们留下 5% 的窗口，你的 shell、日志、监控都在这个窗口里。

## RT throttling：内核留的 5% 后路

如果允许实时线程无限占用 CPU，一个死循环就能锁死系统。内核用 RT throttling 兜底：默认每 1 秒的周期里，实时任务最多跑 950 ms，剩下的 50 ms 留给非实时任务。

```text
$ cat /proc/sys/kernel/sched_rt_runtime_us
950000
$ cat /proc/sys/kernel/sched_rt_period_us
1000000
```

这就是本机的默认值：95% 给实时任务，5% 保命。把 `sched_rt_runtime_us` 写成 `-1` 会关闭限流，实时线程可以 100% 占用 CPU——除非你非常确定自己在做什么，否则不要这么做。关闭之后一旦实时线程死循环，同核的看门狗、迁移线程、甚至你的 shell 都可能抢不到 CPU，机器表现为硬死机。

::: danger 不要把 throttling 当成"性能损耗"
95% 的限制只在实时任务真的想跑满 100% 时才触发。正常工作的实时线程大部分时间在等事件，根本碰不到这个上限。为了"多拿 5%"去关掉它，换来的是失去最后一道保护。
:::

## 优先级反转与优先级继承

实时系统里最经典的故障不是"优先级不够高"，而是**优先级反转**：高优先级线程被一个低优先级线程持有的锁挡住，而中优先级线程又在抢 CPU。

```mermaid
sequenceDiagram
  participant L as 低优先级 L 持锁
  participant M as 中优先级 M 纯计算
  participant H as 高优先级 H 等锁
  L->>L: 拿到 mutex
  H->>H: 就绪，抢占 L
  H->>L: 申请同一把 mutex，阻塞
  L->>L: 被唤醒，但立刻被 M 抢占
  M->>M: 持续占用 CPU，与锁无关
  Note over H: H 被 M 间接拖延，延迟取决于 M 跑多久
```

解决办法是**优先级继承**（priority inheritance）：当 H 阻塞在 L 持有的锁上时，内核临时把 L 的优先级提到 H 的水平，让 L 尽快跑完临界区、释放锁，然后恢复原优先级。

在 Linux 上用 `pthread_mutexattr_setprotocol(PTHREAD_PRIO_INHERIT)` 开启。关键是：**`std::mutex` 不提供这个能力**。标准库没有暴露设置协议属性的接口，主流实现里的 `std::mutex` 都不带优先级继承。要在实时路径上共享锁，只能直接用 `pthread_mutex_t`（下面的返回值检查为了篇幅被省略，生产代码要补上）：

```cpp
// 实时路径上的 PI 互斥量（Linux 专用）
#include <pthread.h>

#include <cstdio>

class PiMutex {
 public:
  PiMutex() {
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    // 关键：让阻塞在高优先级线程上的持锁者临时继承优先级
    pthread_mutexattr_setprotocol(&attr, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(&mutex_, &attr);
    pthread_mutexattr_destroy(&attr);
  }
  ~PiMutex() { pthread_mutex_destroy(&mutex_); }
  PiMutex(const PiMutex&) = delete;
  PiMutex& operator=(const PiMutex&) = delete;

  void lock() { pthread_mutex_lock(&mutex_); }
  void unlock() { pthread_mutex_unlock(&mutex_); }

 private:
  pthread_mutex_t mutex_{};
};

int main() {
  PiMutex m;
  m.lock();
  std::puts("locked with PTHREAD_PRIO_INHERIT");
  m.unlock();
  return 0;
}
```

即使开了 PI，也建议遵守两条规则：**临界区尽可能短**，**不要在实时线程里做动态分配、日志、文件 IO**——这些操作会引入不可控的阻塞点，PI 救不了它们。

## SCHED_DEADLINE：把"多久跑完"写成参数

`SCHED_DEADLINE` 用三个时间参数描述线程：每个周期 `period` 内最多运行 `runtime`，且必须在 `deadline` 之前跑完，要求 `runtime ≤ deadline ≤ period`。内核做准入控制（admission control）：如果剩余带宽不够，设置直接失败，而不是让系统过载。

```bash
# runtime 1ms，deadline 5ms，period 10ms
sudo chrt -d --sched-runtime 1000000 --sched-deadline 5000000 \
     --sched-period 10000000 0 ./realtime_worker
```

要点：

- 需要 `CAP_SYS_NICE`（root 或显式授权），普通用户直接失败。
- 它没有优先级继承，也不参与 nice；一旦超时，线程会被 throttle 到下一个周期。
- 适合周期性、可预测的工作（采样、控制环）；不适合处理不可预测的外部请求。

## chrt 与权限

| 命令 | 作用 |
| --- | --- |
| `chrt -p <pid>` | 查看进程/线程的调度策略与优先级 |
| `chrt -f 50 ./app` | 以 `SCHED_FIFO` 优先级 50 启动 |
| `chrt -r 10 ./app` | 以 `SCHED_RR` 优先级 10 启动 |
| `chrt -o 0 ./app` | 回到 `SCHED_OTHER` |
| `chrt -i 0 ./app` | 以 `SCHED_IDLE` 启动 |
| `chrt -d --sched-runtime ... 0 ./app` | 以 `SCHED_DEADLINE` 启动 |

普通用户能否设置实时优先级，取决于 `RLIMIT_RTPRIO` 和 `CAP_SYS_NICE`。下面这个小程序（Linux 专用）把"尝试设置、失败就如实报告、成功就回读"这条链路走完：

```cpp
// rt_linux.cpp —— Linux 专用：设置 SCHED_FIFO 并验证权限边界
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>

#include <cerrno>
#include <cstdio>
#include <cstring>

namespace {

const char* policy_name(int policy) {
  switch (policy) {
    case SCHED_OTHER: return "SCHED_OTHER";
    case SCHED_FIFO: return "SCHED_FIFO";
    case SCHED_RR: return "SCHED_RR";
    case SCHED_BATCH: return "SCHED_BATCH";
    case SCHED_IDLE: return "SCHED_IDLE";
    default: return "SCHED_DEADLINE/other";
  }
}

int set_fifo(int priority) {
  sched_param sp{};
  sp.sched_priority = priority;
  return pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
}

void report(const char* tag) {
  int policy = 0;
  sched_param sp{};
  pthread_getschedparam(pthread_self(), &policy, &sp);
  std::printf("%-22s policy=%-12s priority=%d\n", tag, policy_name(policy), sp.sched_priority);
}

}  // namespace

int main() {
  rlimit rl{};
  getrlimit(RLIMIT_RTPRIO, &rl);
  std::printf("RLIMIT_RTPRIO soft=%llu hard=%llu\n",
              static_cast<unsigned long long>(rl.rlim_cur),
              static_cast<unsigned long long>(rl.rlim_max));
  report("before");

  if (const int err = set_fifo(50); err != 0) {
    std::printf("SCHED_FIFO 50 failed: %s\n", std::strerror(err));
    return 0;
  }
  report("after SCHED_FIFO 50");

  // 短暂占用 CPU，确认实时线程能正常执行
  volatile unsigned long long spins = 0;
  for (int i = 0; i < 1000; ++i) spins += static_cast<unsigned long long>(i);
  std::printf("spins=%llu\n", static_cast<unsigned long long>(spins));
  return 0;
}
```

编译：`clang++ -std=c++23 -O2 rt_linux.cpp -o rt_linux -pthread`。

本机实测（以一个普通用户运行，尝试设置 `SCHED_FIFO 50`）：

```text
RLIMIT_RTPRIO soft=0 hard=0
before                 policy=SCHED_OTHER  priority=0
SCHED_FIFO 50 failed: Operation not permitted
```

用 root 运行同一个程序：

```text
RLIMIT_RTPRIO soft=0 hard=0
before                 policy=SCHED_OTHER  priority=0
after SCHED_FIFO 50    policy=SCHED_FIFO   priority=50
spins=499500
```

再用 `chrt` 预先把进程放进 FIFO，程序内部再调整：

```text
$ sudo chrt -f 10 ./rt_linux
RLIMIT_RTPRIO soft=0 hard=0
before                 policy=SCHED_FIFO   priority=10
after SCHED_FIFO 50    policy=SCHED_FIFO   priority=50
spins=499500
```

三组输出说明了三件事：`RLIMIT_RTPRIO` 为 0 时普通用户拿不到实时优先级；root（有 `CAP_SYS_NICE`）可以；`chrt` 设置的策略会被子进程继承，程序内部还能在允许范围内继续调整。

::: warning 不要在容器里假设实时优先级可用
容器默认丢弃 `CAP_SYS_NICE`，`RLIMIT_RTPRIO` 也是 0。想在容器里用实时策略，需要在运行时显式加能力（`--cap-add SYS_NICE`），并且宿主的 cgroup `cpu.rt_runtime_us` 还有配额限制。
:::

## Windows：没有 SCHED_FIFO，只有优先级类别

Windows 用"优先级类别 + 相对优先级"表达抢占顺序，风险比 Linux 更直接：

| 类别 | 基础优先级 | 风险 |
| --- | --- | --- |
| `IDLE_PRIORITY_CLASS` | 4 | 只在系统空闲时运行 |
| `BELOW_NORMAL_PRIORITY_CLASS` | 6 | 适合后台任务 |
| `NORMAL_PRIORITY_CLASS` | 8 | 默认 |
| `ABOVE_NORMAL_PRIORITY_CLASS` | 10 | 短时计算 |
| `HIGH_PRIORITY_CLASS` | 13 | 需要响应性，慎用 |
| `REALTIME_PRIORITY_CLASS` | 24（`TIME_CRITICAL` 可到 31） | **会饿死输入、磁盘刷新等系统线程** |

`REALTIME_PRIORITY_CLASS` 需要 `SeIncreaseBasePriorityPrivilege`（通常意味着管理员）。它的危险在于：Windows 的鼠标键盘输入、磁盘缓存刷新都跑在相对高的优先级上，一个实时类线程死循环会让界面卡死、`Ctrl+Alt+Del` 都未必有反应，而且没有 Linux 那样的 RT throttling 兜底。

Windows 也没有优先级继承互斥量。`WaitForSingleObject` 等的临界区没有继承机制，系统靠 balance set manager 周期性提升饥饿线程的优先级来缓解——这是"事后补救"，不是"事前预防"。

实践上更安全的做法：

- 用 `HIGH_PRIORITY_CLASS` + `THREAD_PRIORITY_TIME_CRITICAL`，配合绑核，而不是 `REALTIME_PRIORITY_CLASS`。
- 多媒体/音视频路径用 MMCSS（`AvSetMmThreadCharacteristics`），让系统按任务类型分配预留带宽，比手动提优先级更稳。
- 用 `SetThreadPriorityBoost(..., FALSE)` 关掉动态提升，减少不可预测的优先级波动。

## 什么时候不该用实时优先级

- **吞吐型服务。** Web 后端、批处理、数据管道的瓶颈通常是 IO 或锁，不是抢占延迟；提优先级只会让别的线程更难跑。
- **需要共享锁的路径。** 没有 PI 的锁在实时线程里就是定时炸弹；有 PI 也只保护"等锁"这一段。
- **会分配内存、写日志、访问文件的路径。** 这些操作的延迟不可控，实时优先级放大了它们的破坏力。
- **容器/云上共享核。** 你控制不了邻居，也控制不了宿主的中断；实时优先级只在 guest 内有效。
- **没有隔离核的机器。** 实时线程会被迁移到系统核上，和中断、`kworker` 抢 CPU，延迟比不开实时还差。

反过来，什么时候值得用：**延迟目标明确（如 p99 < 1 ms）、线程是周期性且工作量可预测、已经绑核并隔离、临界区里没有阻塞调用**。四个条件缺一个，收益就很可疑。

## 测量：怎么证明实时真的生效

```bash
# 1. 确认策略与优先级
chrt -p <tid>
ps -eLo pid,tid,class,rtprio,comm | grep myapp

# 2. 看实时线程实际拿到的 CPU 时间（第一列是运行时间 ns；持续接近墙钟说明它在霸占 CPU）
cat /proc/<pid>/schedstat

# 3. 测延迟分布，而不是平均值
cyclictest -t1 -p 80 -i 1000 -n -l 10000     # 需要 rt-tests
```

`cyclictest` 的 `Max` 列才是关键：实时系统的价值在于"最坏情况有多坏"，平均值几乎没有意义。没有 `rt-tests` 时，用 `std::chrono` 记录每次唤醒到处理完成的时间，输出 p50/p99/p999 和最大值。

## 小结

- 调度类的顺序是 deadline > FIFO/RR > OTHER > IDLE；实时优先级只影响抢占，不影响"跑在哪颗核"。
- RT throttling 默认 95%，是最后一道保险；关掉它等于放弃系统可恢复性。
- 优先级反转要靠优先级继承解决，而 `std::mutex` 没有 PI，实时路径要用 `pthread_mutex` + `PTHREAD_PRIO_INHERIT`。
- `SCHED_DEADLINE` 用 runtime/deadline/period 描述需求，有准入控制，适合周期性任务。
- Windows 的 `REALTIME_PRIORITY_CLASS` 没有 throttling 兜底，优先考虑 `HIGH_PRIORITY_CLASS` + 绑核 + MMCSS。
- 没有隔离核、没有明确延迟目标、临界区里有阻塞调用时，不要用实时优先级。
