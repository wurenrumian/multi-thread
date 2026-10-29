---
title: Seastar 与 thread-per-core
description: share-nothing、每核一个 reactor、future/continuation 的执行模型，smp::configure 与绑核、巨页、DPDK 的配合，以及它为什么让 NUMA 与亲和性成为前提。
---

# Seastar 与 thread-per-core

<span class="chapter-meta">04 / RUNTIMES · 约 15 分钟</span>

Seastar 不是一个可以“顺手引入”的库，而是一套完整的世界观：**每个 CPU 核跑一个线程，每个线程一个 reactor，线程之间不共享任何可变数据，任何阻塞调用都是事故。** 它换来的东西很直接——没有锁、没有跨核缓存行抖动、没有上下文切换、尾延迟可预测。代价同样直接：你的代码必须从头到尾异步，数据必须按核分区，部署必须绑核。

结论：**只有当“每核吞吐与 p99 延迟”是核心指标，并且团队愿意接受全异步编程时，才选 Seastar。** 它适合数据库、代理、消息队列这类网络密集型服务；不适合阻塞式业务代码、CPU 密集批处理和 Windows 交付。

## 1. share-nothing：没有锁的世界

传统多线程程序靠锁保护共享数据；Seastar 的做法是**不允许共享**。每个 shard（分片）拥有自己的数据结构，跨 shard 只能通过消息传递：把数据拷贝或移动过去，在目标 shard 上处理，再把结果送回来。

这带来两个硬性要求：

- **数据要能按 key 分区。** 一个用户的会话、一个连接的状态、一行缓存，都必须有明确的归属 shard，否则每次访问都要跨核。
- **跨 shard 的调用是异步的。** `smp::submit_to(shard, fn)` 返回一个 future，调用方在等待期间可以继续做别的事；不能“发过去然后阻塞等结果”。

因为没有锁，也就没有锁竞争、死锁、优先级反转这些问题。但“没有共享”不是免费的：原本一次指针解引用能拿到的数据，现在可能要序列化、跨核传输、再反序列化。**分区的质量直接决定性能**，这是 Seastar 应用最主要的设计工作。

## 2. thread-per-core 与每核一个 reactor

```mermaid
flowchart TB
    subgraph S0["shard 0 · core 0"]
        R0["reactor 事件循环"]
        Q0["本地任务队列"]
        M0["本地内存池"]
        R0 --- Q0
        R0 --- M0
    end
    subgraph S1["shard 1 · core 1"]
        R1["reactor 事件循环"]
        Q1["本地任务队列"]
        M1["本地内存池"]
    end
    subgraph S2["shard 2 · core 2"]
        R2["reactor 事件循环"]
        Q2["本地任务队列"]
        M2["本地内存池"]
    end
    Q0 -. "消息（拷贝/移动）" .-> Q1
    Q1 -. "消息" .-> Q2
```

每个 shard 是一个单线程的 reactor：轮询就绪的 fd、执行回调、推进 future 链、处理跨核消息。**一个 shard 上同时只有一个任务在跑**，所以 shard 内部不需要任何同步原语；也正因为如此，任何一次阻塞（同步 `read`、`sleep`、等锁、等另一个 shard 的结果）都会让整个核停摆。

节点上的 shard 数由 `--smp N` 指定，默认等于可用核数。`seastar::this_shard_id()` 返回当前 shard 编号，`seastar::smp::count` 是总数。程序里到处都能看到这两个值——分区逻辑、日志、指标都按 shard 组织。

## 3. future 与 continuation

Seastar 的异步原语是 future：`seastar::future<T>` 表示“将来会有一个 T，或者一个异常”。用 `.then()` 挂续接，或用 C++20 的 `co_await` 写成看起来同步的代码。下面是片段，省略了 `lookup` 的定义与 include：

```cpp
seastar::future<int> fetch(int key) {
  return lookup(key).then([](std::optional<int> v) {
    if (!v) throw std::runtime_error("not found");
    return *v;
  });
}
```

几个必须记住的规则：

- **future 只能被消费一次。** 想多处使用，先 `share()` 或复制值。
- **`.then()` 返回新的 future。** 忘记接住它，异常就被静默丢弃；Seastar 会在 future 被销毁且带异常时终止程序，这是故意的。
- **`co_await` 仍然是协作式的。** 挂起时把控制权还给 reactor，不是切换到另一个线程。
- **`seastar::thread` 不是逃生通道。** 它提供阻塞风格的写法，但底层仍是协作调度，真正的阻塞系统调用照样会卡住整个 shard。

背压靠 `seastar::semaphore`：`wait(n)` 拿许可，`signal(n)` 归还，超过上限的请求排队而不是无限堆积。关闭时用 `seastar::gate` 跟踪在途操作，`close()` 之后不再接受新工作。

## 4. 启动配置：smp::configure 与命令行

Seastar 程序的入口是 `app_template`，它解析命令行、初始化 reactor、然后调用你的函数：

```cpp
#include <seastar/core/app-template.hh>
#include <seastar/core/future.hh>
#include <seastar/core/smp.hh>
#include <seastar/util/log.hh>

#include <cstdint>

namespace {

seastar::logger logger("demo");

seastar::future<std::uint64_t> work(unsigned shard) {
  // 演示用：真实代码里，长时间计算要分段并 co_await 让出 reactor。
  std::uint64_t acc = 0;
  for (std::uint64_t i = 0; i < 10'000'000; ++i) acc += (i ^ shard);
  return seastar::make_ready_future<std::uint64_t>(acc);
}

}  // namespace

int main(int argc, char** argv) {
  seastar::app_template app;
  return app.run(argc, argv, [] {
    return seastar::smp::invoke_on_all([] {
      const unsigned shard = seastar::this_shard_id();
      return work(shard).then([shard](std::uint64_t sum) {
        logger.info("shard {} on cpu {} sum {}", shard, seastar::this_shard_id(),
                    sum);
      });
    });
  });
}
```

::: warning 概念示例，未在本机验证
Seastar 官方只支持 Linux（含容器），Windows 不在支持范围内。上面的代码按 Seastar 3.x/4.x 的 `app_template` 形态编写，**没有在 Windows clang64 上编译过**。在 Linux 上编译需要安装 Seastar 及其依赖（Boost、fmt、lksctp、hwloc、numactl 等），编译参数以你所用版本的文档为准；常见形式是 `g++ -std=c++23 -O2 app.cc -o demo $(pkg-config --libs --cflags seastar)`。
:::

启动参数决定了整个运行时形态：

| 参数 | 作用 | 实践要点 |
| --- | --- | --- |
| `--smp N` | shard 数 | 通常等于物理核数；开超线程会争抢执行单元，需实测 |
| `--cpuset 0-7` | 允许使用的 CPU 列表 | 必须与 `taskset`/cgroup 的可见集合一致，否则启动失败或跑飞 |
| `--memory 4G` | 整个进程的内存配额，由各 shard 的内存池瓜分 | 要给内核和其他进程留余量，别把容器限额吃满 |
| `--hugepages` | 使用预分配的巨页 | 需要提前设置 `vm.nr_hugepages`，否则回退到普通页 |
| `--overprovisioned` | 允许与其他进程共享 CPU | 开发机上用，生产上关掉 |
| `--reactor-backend` | 事件后端（epoll / io_uring 等） | 不同内核版本支持不同，压测时固定一种 |
| `--network-stack=native` | 使用 Seastar 自带的用户态网络栈（通常配合 DPDK） | 需要独占网卡、VFIO/UIO、巨页，且失去内核网络功能 |

这些参数最终由 `smp::configure(...)` 落地：它负责按 cpuset 创建 shard、为每个 shard 分配内存池、决定是否使用巨页。**不同版本的签名不一样**，日常不需要直接调用——`app_template` 已经替你调了；只有在写测试或嵌入别人的进程时才需要碰它，那时先读你所用版本的 `smp.hh`。

## 5. NUMA、绑核、巨页与 DPDK

Seastar 的性能假设全部建立在“线程在固定的核上、内存在本地的节点上”之上，所以这四件事不是优化项，是运行前提。

**NUMA。** 每个 shard 的内存池在启动时按 cpuset 对应的节点分配，之后由该 shard 独占使用，跨 shard 不共享。如果 `--cpuset` 跨了两个 NUMA 节点而 shard 数又没对齐，就会出现“一半 shard 的本地内存其实在远端”的情况——远端访存的延迟通常是本地的 1.3–2 倍（量级，随平台变化），而且从代码里看不出来。

**绑核。** Seastar 启动时会把 shard 线程钉在 cpuset 里的核上，并默认拒绝迁移。这不是为了“更快”，而是为了让 `thread_local` 缓存、每 shard 内存池、无锁队列的假设成立。**没有绑核，share-nothing 模型就只剩下“不方便”而没有收益。**

**巨页。** 大内存池 + 随机访问会让 TLB 成为瓶颈。`--hugepages` 让 Seastar 用 2 MB 页（需要系统预分配），把页表项数量降下来；代价是启动时要预留、内存不能轻易换出，容器里还要把 hugetlbfs 挂进去。

**DPDK。** 走 `--network-stack=native` 时，网卡可以交给 poll-mode driver：没有中断、没有系统调用、没有内核协议栈，收包就是读环形队列。这消除了中断抖动和拷贝，但要求独占网口、预留巨页、配置 VFIO/UIO，并且内核网络工具（`ss`、`tcpdump`、iptables）全部失效。只有确定网络栈是瓶颈时才值得。

## 6. 它为什么让第 06、07 章变成默认前提

普通程序里，NUMA 与绑核是“性能优化”：不做得 80 分，做对了 95 分。在 Seastar 里它们变成了**正确性前提**——不做，模型直接不成立（拓扑与距离矩阵见 [节点、拓扑与访问距离](/06-numa/topology)）。

| Seastar 的假设 | 依赖的系统事实 | 破坏后的症状 |
| --- | --- | --- |
| 每个 shard 独占一个核 | 绑核 + 隔离（第 07 章） | 线程迁移导致缓存冷启动、每 shard 状态与核不对应 |
| 每个 shard 的内存是本地节点 | [first-touch](/06-numa/first-touch) + [NUMA 策略](/06-numa/allocation) | 远端访存，延迟翻倍，带宽下降，p99 抖动 |
| shard 内无锁 | share-nothing 的数据分区 | 一旦加锁，单线程 reactor 的优势消失，还会阻塞整核 |
| shard 内不阻塞 | 每核一个线程 | 一次同步 IO 让整核停摆，其他连接全部超时 |
| 大页覆盖热数据 | [巨页与 TLB](/08-systems/tlb-hugepages) | TLB miss 增多，随机访存变慢 |
| 网卡中断不打到工作核 | [中断亲和与隔离](/08-systems/interrupts) | 中断抢占 reactor，尾延迟出现尖刺 |

这就是“把 06/07 章的内容变成默认前提”的含义：**在 Seastar 里，你不是在调优 NUMA 与亲和性，而是在用它们定义程序的结构。** 分区方案决定内存落在哪，绑核方案决定 shard 跑在哪，两者必须在写第一行业务代码之前就想清楚。

## 7. 适用与不适用

| 场景 | 适合度 | 原因 |
| --- | --- | --- |
| 高并发网络服务（数据库、代理、消息队列） | 高 | 每连接开销小、无锁、尾延迟可预测 |
| 需要极致 p99 的在线系统 | 高 | 没有上下文切换与锁竞争，抖动源少 |
| 单机多核批处理 / 数值计算 | 低 | 计算本身不缺并发，改造成本换不来收益 |
| 已有阻塞式业务代码 | 低 | 所有 IO 都要重写，第三方阻塞库不能用 |
| Windows 交付 | 不可行 | 官方不支持 |
| 需要弹性伸缩的云原生服务 | 中–低 | 绑核与独占网卡与共享集群的调度模型冲突 |

一个常被忽略的成本：**Seastar 把“线程数”变成了“部署参数”**。扩容不再是加副本，而是要让 shard 数与 cpuset 对齐；在 Kubernetes 里，这意味着 guaranteed QoS、CPU manager 的 static 策略、以及可能被其他 Pod 干扰的物理核。

## 8. 测量：它到底快在哪，什么时候不快

| 观测项 | 方法 | 判读 |
| --- | --- | --- |
| 是否真的绑核 | `taskset -pc <pid>`、`ps -L -o pid,tid,psr` | shard 线程的 `psr` 列应固定不变 |
| 上下文切换 | `perf stat -e context-switches,cpu-migrations -p <pid>` | 正常应极低；随负载线性增长说明有阻塞 |
| shard 间负载是否均衡 | 每 shard 打印请求计数 | 差距长期超过 20% 说明分区键选得不好 |
| 扩展性 | `--smp 1/2/4/8` 下测同一负载的吞吐 | 吞吐应接近线性；不线性说明有共享点或内存带宽瓶颈 |
| 内存是否本地 | `numastat -p <pid>` | `Numa_Hit` 占比应接近 100% |
| 巨页是否生效 | `/proc/meminfo` 的 `HugePages_Total/Free`、启动日志 | 日志显示回退到普通页时，TLB 收益不存在 |

日志形状如下（Seastar 的日志格式随版本略有差异，数值取决于机器）：

```text
INFO  ... [shard 0] demo - shard 0 on cpu 0 sum <value>
INFO  ... [shard 1] demo - shard 1 on cpu 1 sum <value>
...
```

重点看两件事：**cpu 编号是否与 shard 一一对应且稳定**，以及**每个 shard 的 sum 是否都算完了**（有 shard 没打印，通常是异常被丢弃）。做扩展性实验时固定 `--cpuset` 与负载，只改 `--smp`，否则测到的是拓扑差异而不是扩展性。

## 小结

- share-nothing：不共享可变数据，跨 shard 只能发消息；分区方案是设计的起点。
- thread-per-core：每核一个 reactor，shard 内无锁也无并发，因此任何阻塞都会让整核停摆。
- future/continuation 是唯一的异步表达方式，背压用 `semaphore`，关闭用 `gate`。
- `--smp`/`--cpuset`/`--memory`/`--hugepages` 决定运行时形态，最终由 `smp::configure` 落地；参数与签名以版本为准。
- 它把 NUMA 与绑核从“优化”变成“前提”：假设被破坏时，性能退化而不是功能报错。
- 适合网络密集、延迟敏感的服务；不适合批处理、阻塞式代码和 Windows。
