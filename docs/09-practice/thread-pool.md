---
title: 手写线程池
description: 从有界队列、条件变量、停止协议到 future 返回，逐段写一个可停止、可背压、可传播异常的固定线程池，并列出五个真实项目里反复出现的 bug。
---

# 手写线程池

<span class="chapter-meta">09 / PRACTICE · 约 14 分钟</span>

线程池的难点不在「开几个线程」，而在三件事：**队列满了怎么办、停止时在跑的任务怎么办、任务里的异常往哪去**。这三件事没有标准答案，只有明确的选择；写不清楚，就会在线上变成「队列无限增长」「进程退出卡住」「一个异常静默吃掉整批任务」。

本页的实现对应 `examples/09-practice/thread_pool.cpp`，可以边读边跑：

```powershell
.\build\09-practice\thread_pool.exe
```

## 一、先把需求写成表格

在写第一行代码之前，把「设计空间」摊开。线程池的每个决策都会在后面变成一行代码，说不清就会在实现时凭直觉选：

| 问题 | 本页的选择 | 代价 / 适用边界 |
| --- | --- | --- |
| 队列有没有上界 | 有界，满了让提交者阻塞 | 提交线程被拖慢；换来内存可控、故障可见 |
| 空闲线程怎么等 | 条件变量 | 唤醒有微秒级延迟；换来不占 CPU |
| 停止语义 | 两种：跑完队列 / 丢弃队列 | 需要调用方明确表态，不能默认 |
| 任务返回值 | `std::packaged_task` + `std::future` | 每次提交一次堆分配；换来异常与返回值统一通路 |
| 任务异常 | 写进 future，工作线程继续 | 调用方不 `get()` 就永远看不到 |
| 线程数 | 调用方传入 | 库不替业务猜 |

「有界」这一条最容易被跳过。无界队列在压测时看起来最漂亮——提交永远不阻塞，吞吐数字很高——直到内存被任务对象吃光，进程被 OOM killer 带走。队列深度是**背压的载体**，没有上界就没有背压。

## 二、结构

```mermaid
flowchart LR
  A["submit(f, args...)"] -->|"队列未满"| B["有界队列 queue_（容量 capacity）"]
  A -->|"队列已满"| W["在 not_full_ 上阻塞"]
  B --> C1["worker 0"]
  B --> C2["worker 1"]
  B --> C3["worker N-1"]
  C1 -->|"取到任务"| D["执行 job()"]
  D --> E["packaged_task 写入 future"]
  F["shutdown()"] -->|"stopping_ = true"| W
  F -->|"notify_all"| C1
```

三个共享状态：任务队列、`stopping_` 标志、两个条件变量。除此之外所有东西都是线程私有的——这是线程池能保持简单的根本原因。

## 三、提交：一次提交做了四件事

```cpp
// examples/09-practice/thread_pool.cpp（节选，与仓库代码一致）
template <class F, class... Args>
auto submit(F&& f, Args&&... args)
    -> std::future<std::invoke_result_t<F, Args...>> {
  using R = std::invoke_result_t<F, Args...>;

  // packaged_task 负责把返回值/异常写进 future；shared_ptr 让它可被
  // std::function 拷贝，同时保证任务被丢弃时 future 收到 broken_promise。
  auto task = std::make_shared<std::packaged_task<R()>>(
      [f = std::forward<F>(f), ... args = std::forward<Args>(args)]() mutable -> R {
        return std::invoke(std::move(f), std::move(args)...);
      });
  std::future<R> result = task->get_future();

  {
    std::unique_lock lock(mutex_);
    not_full_.wait(lock, [this] { return stopping_ || queue_.size() < capacity_; });
    if (stopping_) {
      throw std::runtime_error("submit() on a stopped ThreadPool");
    }
    queue_.emplace_back([task] { (*task)(); });
    ++submitted_;
  }
  not_empty_.notify_one();
  return result;
}
```

逐点解释：

- **`packaged_task` 为什么用 `shared_ptr` 包一层**：`std::function` 要求可拷贝，`packaged_task` 只能移动。包一层之后，队列里存的是可拷贝的 `function<void()>`，而 `packaged_task` 本身只有一份。任务被 `shutdown_now()` 丢弃时，`shared_ptr` 释放、`packaged_task` 析构、promise 未兑现，等待者拿到 `std::future_error(broken_promise)`——**而不是永远阻塞**。
- **`wait` 的谓词必须同时检查 `stopping_`**：否则停止时排队的提交者永远等不到空位。这是「关机时 submit 卡死」的标准成因。
- **`notify_one()` 在锁外**：唤醒者不必持有锁。唤醒后工作线程要重新加锁，如果通知时还握着锁，被唤醒的线程会立刻阻塞在锁上（所谓的“hurry up and wait”）。
- **停止后提交直接抛异常**：静默吞掉任务比抛异常危险得多，调用方会以为任务排队了。

::: warning 参数是按值捕获的
`[... args = std::forward<Args>(args)]` 做的是**衰减拷贝**（写法和 `std::async` 一致）。想传引用请显式用 `std::ref(x)`，否则任务看到的是提交那一刻的快照。这个差异在「任务里更新调用方的计数器」这一类代码上会安静地失效。
:::

## 四、执行：循环里只有五步

```cpp
// examples/09-practice/thread_pool.cpp（节选）
void worker_loop(std::size_t index) {
  bool pinned = false;
  if (!cpus_.empty()) {
    pinned = guide::pin_to(cpus_[index % cpus_.size()]);
  }

  for (;;) {
    std::function<void()> job;
    {
      std::unique_lock lock(mutex_);
      not_empty_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
      if (queue_.empty()) {
        return;  // 只有 stopping_ 且队列已空才会走到这里
      }
      job = std::move(queue_.front());
      queue_.pop_front();
    }
    not_full_.notify_one();  // pop 之后一定有空位，务必在锁外通知
    executed_.fetch_add(1, std::memory_order_relaxed);

    try {
      job();
    } catch (...) {
      // 任务异常已经由 packaged_task 写进 future；这里再兜一层。
    }
    job = nullptr;
  }
}
```

（仓库里的版本在这个循环末尾还有一段「首次迭代时打印绑核结果」的观测代码，与本页主题无关，已省略。）

两个细节值得停一下：

1. **`if (queue_.empty()) return;` 不需要再判断 `stopping_`**。谓词是 `stopping_ || !queue_.empty()`，能走到「await 之后队列仍为空」只有一种可能：`stopping_` 为真。多写一个条件不会错，但会让读者以为还有别的路径。
2. **`job = nullptr`**。`std::function` 析构会释放任务捕获的对象（包括那个 `shared_ptr<packaged_task>`）。如果不置空，释放发生在循环下一轮赋值时——对长生命周期的大捕获对象，这意味着多占一轮的内存。小优化，但零成本。

`try/catch(...)` 不是给 `packaged_task` 兜底的（`packaged_task::operator()` 自己会捕获并写入 future），而是给**直接塞进队列的裸 lambda** 兜底：任何未捕获异常都会走到 `std::terminate`，整个进程直接结束。

## 五、停止：两种语义，必须显式选

```cpp
// examples/09-practice/thread_pool.cpp（节选）
void stop(bool drain) {
  {
    std::lock_guard lock(mutex_);
    if (stopping_) {
      return;
    }
    stopping_ = true;
    if (!drain) {
      queue_.clear();
    }
  }
  not_full_.notify_all();   // 叫醒卡在背压里的提交者
  not_empty_.notify_all();  // 叫醒所有工作线程
  for (std::thread& t : workers_) {
    if (t.joinable()) {
      t.join();
    }
  }
}
```

| 调用 | 队列中的任务 | 正在执行的任务 | 提交者 | future |
| --- | --- | --- | --- | --- |
| `shutdown()` | 全部执行完 | 执行完 | 抛 `runtime_error` | 正常兑现 |
| `shutdown_now()` | 直接丢弃 | 执行完 | 抛 `runtime_error` | 抛 `broken_promise` |
| 析构函数 | 等价于 `shutdown()` | 执行完 | —— | 正常兑现 |

「析构等于 `shutdown()`」是一个安全默认：只要线程池对象还活着，提交过的任务就有机会跑完。如果业务需要的是「进程退出时不要卡在未完成的任务上」，就得显式调 `shutdown_now()`，并且**处理那些 broken future**——它们不是异常，是契约。

::: danger 析构里 join 会阻塞调用者
`~ThreadPool()` 要等所有排队任务跑完。如果某个任务的执行时间取决于另一个还没提交的任务，或者任务本身在等这个线程池，就会死锁。这类死锁在测试里很少出现，在服务优雅退出时很常见。
:::

## 六、线程数：`hardware_concurrency()` 只是起点

```cpp
unsigned pick_threads() {
  const unsigned hw = std::thread::hardware_concurrency();
  return hw < 2 ? 1u : std::min(hw, 4u);  // 示例只用 4 个，够演示又不占满机器
}
```

`hardware_concurrency()` 返回的是**逻辑 CPU 数**（含 SMT 兄弟），不是「能同时干活的核数」。用它直接当线程数，在 20 线程的机器上会开出 20 个工作线程，其中一半在和兄弟线程抢同一条执行流水线。

| 任务类型 | 经验起点 | 说明 |
| --- | --- | --- |
| 纯 CPU 密集 | 物理核数，或逻辑核数 − 1 | 留一颗给主线程和内核 |
| 混合（计算 + 等待锁） | 物理核数 × 1.2～1.5 | 等锁时别的线程能顶上 |
| 大量阻塞 IO | 单独一组线程，不与环境混用 | 阻塞线程不该占用计算线程的名额 |
| 队列很浅（容量小） | 线程数 ≈ 消费者数量 | 线程多了只会争同一把锁 |

判断标准不是公式，而是三条可测量的信号：CPU 利用率是否已经打满、队列深度是否长期非零、以及 `run queue` 长度（Linux `vmstat` 的 `r` 列）。CPU 打满且队列为空 = 线程够用；CPU 没满但队列堆积 = 消费者被别的东西卡住了。

## 七、绑核与 NUMA 的接入点

线程池是接这两件事最自然的地方：线程在创建时就知道自己是第几个，此时绑核代价最低：

```cpp
explicit ThreadPool(std::size_t threads, std::size_t capacity,
                    std::vector<unsigned> cpus = {}) {
  ...
  for (std::size_t i = 0; i < threads; ++i) {
    workers_.emplace_back([this, i] { worker_loop(i); });
  }
}
```

`worker_loop` 做的第一件事就是绑核：第 `index` 个 worker 调 `guide::pin_to(cpus_[index % cpus_.size()])`（Windows 走 `SetThreadAffinityMask`，Linux 走 `sched_setaffinity`，见 `examples/common/affinity.h`）。调用方没传 `cpus` 时这一步会被跳过，`pinned` 保持 `false`。

要在 NUMA 上再进一步，需要把「线程 → 节点」和「任务 → 节点」对齐：

1. 每个节点一组工作线程，每组只看自己节点的队列（`numa_pipeline.cpp` 就是这么做的）。
2. 任务提交时带一个「亲和节点」提示：处理某块数据的任务优先交给持有这块数据的线程。
3. 队列本身也要按节点分配，否则光是任务对象就在跨节点搬。

注意绑核只是约束，不是独占：调度器仍会在同一颗核上安排别的线程，除非你把核隔离出去（[隔离核与 cgroup](/07-affinity/isolation)）。

## 八、五个反复出现的 bug

| 症状 | 根因 | 修法 |
| --- | --- | --- |
| 提交后偶尔永远不返回 | 谓词没检查 `stopping_`；或 `notify` 在 `wait` 之前发生 | 谓词覆盖所有退出条件；状态变更与通知在同一把锁的保护范围内 |
| 停止后执行计数少于提交数，任务“消失”了 | `shutdown_now()` 丢弃了排队任务，调用方却按提交数对账 | 丢弃时计数并暴露；调用方必须处理 `broken_promise` |
| 一个任务抛异常，整个进程退出 | 工作线程没有 `try/catch`，且任务不是 `packaged_task` | 线程函数最外层兜底 |
| 队列无限增长，内存缓慢上涨 | 队列无上界，生产者比消费者快 | 有界 + 阻塞提交（背压），并记录阻塞次数 |
| 4 个线程跑出 1 个线程的吞吐 | 任务体太小，锁和 future 的开销占主导 | 批量提交、减少 future、加大任务粒度 |

最后一个在本机有直接读数（见下）：5 万个**空任务**只有约 51 万 tasks/s，每任务约 1.9 微秒——这段时间几乎全花在堆分配、锁和 future 上，而不是「并发」。任务体小于一两微秒时，线程池是纯开销。

## 九、本机实测

```text
=== thread pool demo ===
available cpus: 20, this thread runs on cpu 4
[info] worker 0 pinned to cpu 0, currently on cpu 0
[info] 一个任务实际执行在 cpu 3
[ ok ] 线程池创建了工作线程
[ ok ] 256 个任务的返回值求和正确 (5559680)
[ ok ] 所有任务都被执行过
[ ok ] 正常任务的结果不受异常任务影响
[ ok ] 任务抛出的异常通过 future 原样传回调用方
[ ok ] 异常之后线程池仍可继续工作
[ ok ] 有界队列在背压下仍能完成全部 64 个任务
[ ok ] 全部完成后队列为空
[ ok ] 两个任务确实并发执行（latch 会合成功）
[ ok ] shutdown() 返回时队列已清空
[ ok ] shutdown() 会跑完已排队的 100 个任务
[ ok ] shutdown_now() 丢弃排队任务
[ ok ] shutdown_now() 只允许正在跑的那个任务完成
[ ok ] 被丢弃的任务让 future 抛 broken_promise 而不是永远阻塞
[ ok ] 停止后 submit() 抛异常而不是静默吞掉任务

[perf] 50000 个空任务（含 future 开销）: 513952 tasks/s, 耗时 97.2955 ms, checksum 1249975000
[perf] 读数包含 submit/future 分配成本，仅用于量级参考；真实吞吐取决于任务体大小

all thread_pool checks passed
```

测量条件：i7-13650HX、20 逻辑核、clang 22（MSYS2 clang64，libc++）、`-O3`、未绑核、任务体为空（只返回一个 `int`）。后台有编译或浏览器时这个数会掉到 35 万 tasks/s 上下，所以它只用来给**上限直觉**：如果你的任务只要 200 纳秒，那么用这个线程池分发它，开销仍是任务本身的十倍。

## 小结

- 有界队列是背压的载体；没有上界，就没有拒绝，也没有可观测的拥塞信号。
- 停止必须显式二选一：跑完队列，还是丢弃队列。丢弃时要让 future 抛 `broken_promise`，不能让它永远挂着。
- `packaged_task` + `future` 是返回值与异常的统一通路，代价是每次提交一次堆分配。
- 线程数是起点不是答案，用「CPU 是否打满 + 队列是否堆积」两个信号去调。
- 任务体小于一两微秒时，线程池的开销大于收益——这时候该考虑批处理，而不是加线程。

下一页把队列拆成每线程一个，看任务如何在空闲线程之间流动：[work-stealing 调度器](./work-stealing)。
