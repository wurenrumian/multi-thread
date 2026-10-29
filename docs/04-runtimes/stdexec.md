---
title: std::execution 与 Sender/Receiver
description: P2300 的 Sender/Receiver 模型、scheduler、sync_wait 与组合子，取消与错误如何传播，以及 std::execution 进入 C++26 后的实现现状。
---

# std::execution 与 Sender/Receiver

<span class="chapter-meta">04 / RUNTIMES · 约 15 分钟</span>

前面几个运行时都在回答“任务在哪跑”。`std::execution`（P2300）问的是另一个问题：**怎样把“要做什么”和“在哪里、何时做”彻底分开**。它的答案是 sender/receiver：sender 只描述一段异步计算，不启动；执行位置由 scheduler 决定；启动时把 sender 和一个 receiver 连接起来，结果通过三个回调之一送回。

结论：**这是异步编程的接口层，不是性能库。** 它现在的价值在“设计库的异步接口”和“统一取消/错误语义”，不在“让循环跑得更快”。标准化的主体已经进入 C++26 草案，但标准库实现尚未普及；今天要落地，实际用的是 NVIDIA 的 `stdexec` 参考实现。

## 1. 三个角色与一条状态机

**sender** 是一个描述：它携带“会产生什么类型的值、可能报什么错、在哪个 scheduler 上完成”这些编译期信息，但**不持有执行状态、不启动任何东西**。同一个 sender 可以被连接多次（如果它支持多播），也可以被组合成更大的 sender。

**receiver** 是完成信号的接收者，有三个回调：`set_value(...)` 表示成功，`set_error(...)` 表示失败（通常带 `std::exception_ptr`），`set_stopped()` 表示被取消。三者恰好调用一个，且只调用一次。

**operation_state** 是“这一次执行”的状态容器。`connect(sender, receiver)` 把两者绑定，返回一个 op state；`start(op)` 才真正开始。op state 必须活得比完成信号久，这是整个模型里最容易踩的生命周期规则。

```mermaid
flowchart LR
    S["sender<br/>只描述，不执行"] -->|"connect(sender, receiver)"| O["operation_state<br/>这一次运行的状态"]
    O -->|"start(op)"| E["执行（可能在别的线程）"]
    E --> V["set_value(v)"]
    E --> X["set_error(e)"]
    E --> P["set_stopped()"]
    V --> N["下一个 sender / 调用方"]
    X --> N
    P --> N
```

这个设计带来两个直接后果。

**惰性（lazy）。** 构造 sender 的代码一行都不会执行。所有副作用都发生在 `start` 之后，这让“先构图、后决定在哪跑”成为可能，也让“构造了但忘了启动”成为一个安静的 bug。

**完成信息是类型的一部分。** `set_value` 的签名决定了后续 `then` 能接什么函数，编译期就能查出类型不匹配；`set_error` 的签名固定为错误通道，不需要靠异常规范去猜。

## 2. 与 std::async 的本质差异

| 维度 | `std::async` / `std::future` | sender/receiver |
| --- | --- | --- |
| 启动时机 | 调用即启动（`async`；`std::launch::deferred` 除外） | 构造不启动，`start` 才启动 |
| 执行位置 | 由实现决定（可能新开线程） | 由 scheduler 显式指定，可切换 |
| 组合 | 无，只能 `get()` 阻塞后手工串联 | `then`/`when_all`/`let_value` 等组合子 |
| 取消 | 无（`stop_token` 需自己接） | `set_stopped` + stop token 查询，贯穿全链 |
| 错误 | 异常经 `future` 重抛 | `set_error` 显式通道，可被 `upon_error` 处理 |
| 线程模型 | 一次 `async` 可能一个线程 | 与线程池解耦，任务可以成千上万 |
| 适用位置 | 程序里零散的并行调用 | 库接口、异步框架、异构设备 |

`std::async` 的 future 还有一个容易忽略的行为：由 `std::async` 产生的 future，在析构时会等待任务完成。这意味着“把 future 丢掉”不等于“取消”，而是“在这里阻塞直到它跑完”。sender 没有这个问题——没人 `start` 就什么都不发生。

## 3. 示例：用 stdexec 写一条流水线

::: warning 可选依赖，未随仓库构建
下面的代码使用 NVIDIA 的 `stdexec` 参考实现（`https://github.com/NVIDIA/stdexec`），通过 CMake `FetchContent` 或源码安装后使用，未在本机验证。它需要 C++20 及以上；本仓库默认 `-std=c++23` 满足要求。
:::

```cpp
#include <exec/static_thread_pool.hpp>
#include <stdexec/execution.hpp>

#include <cstdio>
#include <exception>
#include <tuple>
#include <utility>

namespace ex = stdexec;

int main() {
  exec::static_thread_pool pool{4};
  auto sched = pool.get_scheduler();

  auto pipeline =
      ex::schedule(sched)                              // 在 pool 的线程上开始
      | ex::then([] { return 6; })                     // 值变换
      | ex::then([](int v) { return v * 7; })          // 继续变换
      | ex::upon_error([](std::exception_ptr e) {      // 错误通道
          try {
            std::rethrow_exception(e);
          } catch (const std::exception& err) {
            std::printf("error: %s\n", err.what());
          }
          return -1;
        });

  auto result = ex::sync_wait(std::move(pipeline));
  if (result) {
    std::printf("result = %d\n", std::get<0>(*result));
  }
  return 0;
}
```

`sync_wait` 是**边界**：它把一条异步流水线接回同步世界，内部创建 op state、`start`、阻塞当前线程直到完成，返回 `std::optional<std::tuple<...>>`（被取消时返回空）。它只应该出现在 `main`、测试或线程的最外层。

同样的逻辑，用纯标准库写出来是这样的：

```cpp
#include <cstdio>
#include <future>

int main() {
  std::future<int> first = std::async(std::launch::async, [] { return 6; });
  std::future<int> second =
      std::async(std::launch::async, [&first] { return first.get() * 7; });

  std::printf("result = %d\n", second.get());
  return 0;
}
```

两段代码做同一件事，差别在于：第二段**每个阶段都要占一个线程**，`second` 在自己的线程里阻塞等 `first`；没有错误通道（异常藏在 future 里）；没有取消；也无法把执行位置从“新线程”换成“某个指定的池”。当阶段数变成 20、并发请求变成 10 万时，这些差别就是架构级的。

## 4. 组合子：把控制流写成表达式

| 组合子 | 作用 | 标准库里没有对应物时的替代 |
| --- | --- | --- |
| `then(f)` | 收到值后变换，产出新值 | 手工串联 future |
| `let_value(f)` | 用收到的值**构造下一个 sender**（下一步依赖上一步的结果） | 回调里再 `async` |
| `when_all(s1, s2, ...)` | 等全部完成，值聚合成 tuple | `std::latch` + 手写汇合 |
| `upon_error(f)` / `upon_stopped(f)` | 处理错误/取消通道 | `try/catch` + 状态标志 |
| `transfer(sched)` | 把后续工作切到另一个 scheduler | 无，只能换线程重投递 |
| `schedule_from(sched, s)` | 完成后在指定 scheduler 上恢复 | 无 |
| `bulk(n, f)` | 对 `0..n-1` 的每个索引调用 `f`（是否真并行由 scheduler 决定） | 手写 `parallel_for` |
| `split(s)` / `into_variant(s)` | 多播 / 归一化值类型 | `shared_future` / 变体 |

`let_value` 和 `then` 的区别值得单独记：`then` 的函数返回**值**，`let_value` 的函数返回**sender**。前者用于“算下一步”，后者用于“下一步要在别的地方、用别的并发度执行”。这也是 sender 能表达动态依赖图的原因——下一步的形状可以依赖上一步的结果。

`transfer` 解决的是执行上下文切换：IO 完成在 IO 线程上，计算要在 CPU 池上，写回要在另一个池上。没有它，你就得在每个回调里手动 `post`，并且很容易忘掉某一次切换。

**scheduler 是这套模型里的“执行位置值”。** 它满足三个操作：`schedule(sched)` 产出一个“在该 scheduler 上完成”的 sender，`now()` 给出该 scheduler 的时间点，以及可比较相等。线程池、IO 上下文、GPU 流、单线程事件循环都可以暴露成 scheduler，于是算法代码不需要知道背后是什么——这是把“算法”与“执行策略”解耦的关键。`static_thread_pool::get_scheduler()` 返回的就是一个绑定到该池的 scheduler。

## 5. 取消与错误传播

sender/receiver 把“取消”做成了协议的一部分，而不是外挂：

| 信号 | 触发者 | 接收者看到什么 | 常用处理 |
| --- | --- | --- | --- |
| stop token 被请求 | 上游（超时、用户取消、`when_all` 的兄弟失败） | receiver 的环境里 `get_stop_token` 返回已请求的 token | 算法检查后提前结束，转 `set_stopped` |
| `set_stopped()` | 算法自身 | 下游 `upon_stopped` | 清理资源，不当作错误 |
| `set_error(e)` | 抛出异常或显式失败 | 下游 `upon_error` / `let_error` | 重试、降级、记录 |
| 都不处理 | — | 完成信号被丢弃 | 资源泄漏、调用方永远等不到结果 |

关键点是**取消是协作式的**：`set_stopped` 不会杀死正在运行的函数，它只是把“已请求停止”这个事实放进 receiver 的环境，具体任务要自己定期查询 token 并决定何时退出。这一点和 `std::stop_token` 完全一致——第 02 章的协作取消规则在这里同样成立。

`sender` 的惰性让取消更自然：还没 `start` 的 sender 直接丢掉即可，没有任何线程需要被通知。

## 6. 标准化进度与实现现状

P2300（`std::execution`）的主体设计已经被投票进入 **C++26** 工作草案（2024 年）。但“进草案”不等于“现在能用”：

- **标准库实现**：libc++ 与 MSVC STL 对 `std::execution` 的完整支持仍在推进中，部分设施以实验开关或独立分支存在。写代码前先确认你所用工具链的 `<execution>` 是否提供 `std::execution` 命名空间，以及实现了哪些组合子；**以编译器文档为准**，不要按某篇博客的写法假定可用。
- **标准本身仍在演进**：P2300 之后还有关于协程 `task` 类型、`async_scope`、`bulk` 语义细化等后续提案。也就是说，今天写下的代码在标准定稿时可能需要小幅调整。
- **参考实现**：NVIDIA 的 `stdexec` 是目前最完整、跟进最快的实现，也是本页示例所用的库；它有自己的命名空间 `stdexec` 和扩展（如 `exec::static_thread_pool`），不保证与最终标准逐字一致。

::: warning 不要把 stdexec 当成“马上就能替换线程池”的方案
它的抽象层很薄，但编译期开销不薄：模板实例化多、错误信息长、编译时间明显高于手写线程池。项目规模小、异步链路短的时候，`std::async` 或一个 200 行的线程池更划算。引入 sender/receiver 的合理理由是“接口要暴露给第三方库”或“取消/错误语义已经复杂到手工维护会出错”。
:::

## 7. 陷阱

**sender 是惰性的，悬空引用不会立刻报错。** `ex::then(std::move(prev), [&x] { ... })` 里的 `x` 如果先于 `start` 销毁，问题在执行时才出现，往往表现为莫名其妙的值。sender 的寿命超过捕获对象时，一律用值捕获或 `shared_ptr`。

**op state 的生命周期。** `sync_wait` 会替你管理；`start_detached` 要求 sender 的 op state 能被安全地放进堆上（实现会做分配）；手写 `connect` + `start` 时，op state 必须是稳定存储，不能是临时对象。

**不要在 worker 线程里 `sync_wait`。** 如果那个池只有 1 个线程，`sync_wait` 会阻塞唯一的执行者，而它等待的任务永远排不上——死锁。`sync_wait` 只在一段异步逻辑的最外层使用。

**`when_all` 的错误聚合。** 任一子 sender 报错，整体以错误完成；多个同时失败时保留哪一个由实现决定，不要依赖顺序。需要“全部结果都要”时，用 `when_all` 包一层 `upon_error` 把每个子任务转成 `expected` 风格的值。

**`bulk` 不是免费的并行。** 它只是把 `0..n-1` 的调用分发给 scheduler；并行度、分块、是否向量化仍取决于 scheduler 和你的函数。别指望它替代 `parallel_for` 的调优。

**调度器切换会丢上下文。** `transfer` 之后的代码在另一个线程上执行，`thread_local` 缓存、绑核假设、TLS 里的连接对象都要重新考虑。

## 8. 怎么判断该用它

| 你的情况 | 建议 |
| --- | --- |
| 只有几个 `std::async` 调用 | 保持现状，不要引入 |
| 异步链路长、需要组合与取消 | 用 `stdexec` 试写一条链路，量编译时间与运行开销 |
| 写一个要被别人使用的异步库接口 | 优先考虑 sender/receiver，它是标准方向 |
| 面向 GPU/异构设备 | 关注 `stdexec` 的 scheduler 适配，这是它的强项 |
| 需要今天上线、团队不熟模板元编程 | 用成熟的 IO 框架（Asio 等），把 sender 留到下一版 |

## 小结

- sender 描述、receiver 接收三个完成信号、op state 保存一次执行的状态；`connect` + `start` 才真正运行。
- 与 `std::async` 的根本差别是惰性、可组合、执行位置由 scheduler 决定、取消与错误走显式通道。
- `sync_wait` 是同步边界，只能在最外层用；在单线程池里调用会死锁。
- 取消是协作式的，靠 stop token 查询 + `set_stopped`，不会强杀任务。
- P2300 已进入 C++26 草案，但标准库实现仍在推进；落地要么用 `stdexec`，要么等工具链，**以编译器文档为准**。
