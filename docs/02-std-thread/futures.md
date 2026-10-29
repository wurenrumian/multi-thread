---
title: future、promise 与 async
description: 四种一次性结果通道的分工、std::async 启动策略的实现差异、异常传播、shared_future，以及 future 析构阻塞与缺少 continuation 的限制。
---

# future、promise 与 async

<span class="chapter-meta">02 / STD THREAD · 约 14 分钟</span>

`future` 是一条**一次性、单向**的结果通道：生产端放进一个值或一个异常，消费端取走一次。它不是异步框架——没有 continuation，没有批量等待，取结果只能阻塞。理解这一点，就能解释标准库最容易被误解的两个行为：`std::async` 的默认策略可能根本不启动线程，而它返回的 `future` 在析构时可能一直等到任务结束。

## 四种设施的分工

| 设施 | 谁生产结果 | 谁消费 | 能否多次取 | 异常如何传播 | 典型场景 |
| --- | --- | --- | --- | --- | --- |
| `std::promise<T>` + `future` | 任意线程，手动 `set_value`/`set_exception` | 一个线程 | 否 | `set_exception` 后 `get()` 重抛 | 线程间"交回一个值" |
| `std::packaged_task<R()>` | 任务自身执行完毕时自动生产 | 一个线程 | 否 | 自动捕获并重抛 | 交给线程池的任务 |
| `std::async` | 标准库替你起线程或延迟执行 | 一个线程 | 否 | 同 `packaged_task` | 一次性并行调用 |
| `std::shared_future<T>` | 同一个共享状态 | 任意多个线程 | 是（`const T&`） | 每个 `get()` 都会重抛 | 广播一个结果给多个消费者 |

四种设施共享同一个"共享状态"（shared state）：一个引用计数的箱子，里面是"未就绪 / 已就绪（值或异常） / 已被取走"。`future::valid()` 为真表示还连着一个共享状态；`get()` 之后 `valid()` 变成 `false`（`shared_future` 除外，它的 `get()` 不消耗状态）。

```mermaid
stateDiagram-v2
  state "未就绪" as Pending
  state "就绪：有值或异常" as Ready
  state "已取走 / 已失效" as Consumed
  state "broken_promise" as Broken
  [*] --> Pending: get_future()
  Pending --> Ready: set_value / set_exception / 任务返回
  Pending --> Broken: promise 析构但未设值
  Ready --> Consumed: future.get()
  Broken --> [*]: get() 抛 future_error
  Consumed --> [*]
```

## promise：手动交付值或异常

```cpp
#include <exception>
#include <future>
#include <stdexcept>
#include <thread>

int may_throw(bool fail) {
  if (fail) throw std::runtime_error("worker failed");
  return 42;
}

void run(bool fail) {
  std::promise<int> p;
  std::future<int> f = p.get_future();

  std::thread t([&p, fail] {
    try {
      p.set_value(may_throw(fail));
    } catch (...) {
      p.set_exception(std::current_exception());   // 异常被装进共享状态
    }
  });
  t.join();

  try {
    const int v = f.get();        // fail=true 时在这里重新抛出
    (void)v;
  } catch (const std::runtime_error&) {
    // 在当前线程处理工作线程的异常，调用栈是干净的
  }
}
```

`promise` 的三个边界：

- **`set_value` 只能成功一次**，第二次抛 `std::future_error`（`promise_already_satisfied`）。
- **`promise` 析构时若仍未设值**，共享状态变成 `broken_promise`，`get()` 抛 `std::future_error`，错误码是 `future_errc::broken_promise`。这是"线程悄悄没干活"的唯一信号，别忽略它。
- **`get_future()` 只能调一次**，第二次同样抛 `future_error`。

`promise` 只能移动不能拷贝，所以常见写法是把它 `std::move` 进线程；搬走之后原对象就不能再用。`set_value_at_thread_exit` 会让结果等到线程退出（包括 `thread_local` 析构）之后才就绪，适合结果依赖线程局部清理的极端场景，日常几乎用不到。

## packaged_task：把可调用对象变成"可提交的任务"

`packaged_task` 的价值在于它把"函数 + 结果通道"打包成一个只能移动的对象，可以放进队列交给线程池，异常自动捕获。

```cpp
#include <cstdio>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

class TaskQueue {
 public:
  explicit TaskQueue(int n) {
    for (int i = 0; i < n; ++i) {
      workers_.emplace_back([this] {
        for (;;) {
          std::function<void()> job;
          {
            std::unique_lock lock(mu_);
            cv_.wait(lock, [this] { return stop_ || !jobs_.empty(); });
            if (jobs_.empty()) return;        // 只有 stop_ 且队列为空才退出
            job = std::move(jobs_.front());
            jobs_.pop_front();
          }
          job();
        }
      });
    }
  }

  ~TaskQueue() {
    {
      std::lock_guard lock(mu_);
      stop_ = true;
    }
    cv_.notify_all();
    for (auto& t : workers_) t.join();
  }

  template <class F>
  auto submit(F&& f) -> std::future<decltype(f())> {
    using R = decltype(f());
    auto task = std::make_shared<std::packaged_task<R()>>(std::forward<F>(f));
    std::future<R> fut = task->get_future();
    {
      std::lock_guard lock(mu_);
      jobs_.emplace_back([task] { (*task)(); });   // 捕获 shared_ptr：任务可拷贝
    }
    cv_.notify_one();
    return fut;
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::function<void()>> jobs_;
  std::vector<std::thread> workers_;
  bool stop_ = false;
};

int main() {
  TaskQueue pool(4);
  auto a = pool.submit([] { return 1 + 1; });
  auto b = pool.submit([]() -> int { throw std::runtime_error("boom"); });
  std::printf("a=%d\n", a.get());
  try {
    (void)b.get();
  } catch (const std::runtime_error& e) {
    std::printf("b threw: %s\n", e.what());
  }
}
```

注意 `packaged_task` 自身不可拷贝，所以包进 `shared_ptr` 再放进 `std::function`。这是"任务队列 + future"最省事的标准库写法，它的完整版（含停止、异常策略、批量取任务）在[手写线程池](/09-practice/thread-pool)。

## std::async：策略才是重点

```cpp
#include <chrono>
#include <cstdio>
#include <future>

int compute(int x) { return x * x; }

int main() {
  auto fa = std::async(std::launch::async, compute, 7);       // 一定立即执行（可能来自实现的线程池）
  auto fd = std::async(std::launch::deferred, compute, 9);    // 一定延迟到 get/wait

  std::printf("async  ready=%d  deferred=%d\n",
              fa.wait_for(std::chrono::seconds(0)) == std::future_status::ready,
              fd.wait_for(std::chrono::seconds(0)) == std::future_status::deferred);

  std::printf("%d %d\n", fa.get(), fd.get());
}
```

| 策略 | 何时执行 | 在哪个线程 | `wait_for` 立即返回的状态 | 不调用 `get`/`wait` 会怎样 |
| --- | --- | --- | --- | --- |
| `launch::async` | 立即 | 新线程（实现可用线程池） | `ready` 或 `timeout` | 线程照常跑完，future 析构时等待 |
| `launch::deferred` | 首次 `get`/`wait` | **调用 `get` 的线程** | `deferred` | **永远不执行** |
| 默认（`async \| deferred`） | 由实现决定 | 由实现决定 | 不确定 | 取决于实现选了哪个 |

默认策略是标准库最坑的一处：标准把选择权交给了实现，同一份代码在 libc++、libstdc++、MSVC STL 上可能表现不同，甚至随系统负载变化。**如果你在意"到底有没有并行"，就必须显式写 `std::launch::async`。**

还有一个副作用容易被忽略：`launch::async` 返回的 future 如果既没 `get` 也没 `wait`，任务照跑，但异常会被静默丢弃——你会看到一个"什么都没发生"的失败。

`deferred` 的两个后果要特别注意：

- 任务体内的 `thread_local` 是调用者的，不是新线程的。
- 任务体内的异常只有在 `get()` 时才抛出——如果没人 `get`，异常被彻底丢弃。

## 异常传播

`packaged_task` 和 `async` 自动把异常存进共享状态，在 `get()` 时重抛。`promise` 需要你手动 `set_exception`。两条实践建议：

1. **`get()` 永远包在 `try` 里**，除非你能证明任务不会抛。
2. **不要在线程函数里让异常逃逸**，那会直接 `std::terminate`，共享状态里的信息全丢。

## shared_future：一次生产，多次消费

```cpp
#include <cstdio>
#include <future>
#include <thread>
#include <vector>

int main() {
  std::promise<int> p;
  std::shared_future<int> sf = p.get_future().share();

  std::vector<std::thread> ts;
  for (int i = 0; i < 4; ++i) {
    ts.emplace_back([sf, i] {          // 按值捕获：每个线程持有自己的一份
      std::printf("consumer %d got %d\n", i, sf.get());
    });
  }
  p.set_value(7);
  for (auto& t : ts) t.join();
}
```

`shared_future::get()` 返回 `const T&`，可以重复调用，也可以被多个线程并发调用。反过来，**多个线程同时对同一个 `std::future` 调用 `get()` 是数据竞争**，因为 `get()` 会改动共享状态（取走结果）——这种错误编译器不会拦，只有在 TSan 下才会现形。从 `async` 或 `promise` 拿到 future 之后，`f.share()` 就能转成 `shared_future`，代价是原 future 立即失效。

## future 析构会阻塞

这是 `std::async` 最反直觉的行为：**如果 future 来自 `launch::async` 且任务尚未完成，它的析构函数会等待任务结束**（标准要求"如同 `join` 一样"）。

```cpp
#include <chrono>
#include <future>
#include <thread>

void fire_and_forget() {
  auto f = std::async(std::launch::async, [] {
    std::this_thread::sleep_for(std::chrono::seconds(1));
  });
  // 离开作用域：f 析构，这里会阻塞整整 1 秒
}
```

所以 `std::async` 不能用来做"发射后不管"；要 fire-and-forget，就自己起 `jthread` 或提交给线程池。反过来，来自 `promise`/`packaged_task` 的 future 析构不会等待任务，只是放弃共享状态（如果任务之后才设值，值被丢弃，不会报错）。

## 没有 continuation

标准库的 future 到此为止：没有 `then`、没有 `when_all`、没有取消。想串联两个异步操作，只能用下面两种笨办法：

```cpp
#include <future>

int step1() { return 1; }
int step2(int) { return 2; }

int chain_with_thread() {
  // 办法一：先提交 step1，再起一个线程阻塞等它，拿到结果后跑 step2
  auto f1 = std::async(std::launch::async, step1);
  return std::async(std::launch::async, [&f1] { return step2(f1.get()); }).get();
}

int chain_blocking() {
  // 办法二：在调用线程上等（失去异步的意义）
  return step2(step1());
}
```

真正的组合能力在 C++26 的 `std::execution`（P2300 sender/receiver）里：任务变成可以 `then`、`when_all`、`split` 的值，取消也进了类型系统。[第 04 章的《std::execution 与 Sender/Receiver》](/04-runtimes/stdexec)讲模型，本章只需要记住：**标准库的 `future` 是"取一次结果"的最小工具，不要用它搭框架。**

## 四条常见误用

**把 `future` 当任务句柄存进容器。** `std::future` 不可拷贝、只能移动，而且 `get()` 之后失效。要"稍后取结果"就把 future 移进容器；要多次读取就用 `shared_future`。

**用 `future` 做长期通信。** 它只交付一次结果。工作线程要持续上报进度，应该用队列 + 条件变量，或回调 + 原子计数器。

**在持锁时 `get()`。** `get()` 可能阻塞很久，持锁等待会拖住整条调用链，还可能和其它等待同一把锁的线程形成环。提交任务时加锁，取结果时一定在锁外。

**把 `wait_for(...) == timeout` 当成"没完成"。** `future_status` 有三个值：`ready`、`timeout`、`deferred`。来自 `launch::deferred` 的 future 会立刻返回 `deferred`，既不是完成也不是超时。判断"是否完成"只写 `== ready`，其余一律当作"还没好"。

## 什么时候该用 promise 而不是 async

`async` 的问题是它把"线程从哪来、什么时候执行"藏起来了：可能是新线程，可能是实现内部的线程池，也可能是当前线程（`deferred`）。需要控制执行位置、复用线程、做背压时，应当用 `promise` 或 `packaged_task` 提交到自己的线程池，把调度权拿回来。

判断标准：**一次性、少量、不在乎在哪个线程跑 → `async`；高频、需要限流或绑定线程 → 线程池 + `packaged_task`。** 前者省代码，后者省线程创建成本，两者的差别在本机是 55 µs 对几微秒的量级。

## 测量：async 的成本就是一个线程

```text
per call, one-shot work  (us)
std::async(async)   :    55.4
std::async(deferred):     0.1
thread + join       :    54.1
```

本机（i7-13650HX，clang 22 `-O2`，300 次取平均）：

- `launch::async` 每次调用约 **55 µs**，和手工 `thread` + `join` 的 54 µs 几乎一样——因为 libc++ 在这里就是每次新建一个线程。
- `launch::deferred` 约 **0.1 µs**，它只是把任务存起来，`get()` 时在当前线程直接调用。

结论很直接：**`std::async` 适合"一次性的、数量有限的并行调用"**（比如同时查三个后端），不适合每请求一次、每秒上万次的场景。高频短任务应该用线程池，把 55 µs 的创建成本摊掉。

## 小结

- `future` 是一次性单向通道；`std::future` 只能 `get()` 一次，多消费者用 `shared_future`。
- `promise` 析构未设值 → `broken_promise`；`packaged_task` 把异常自动装进共享状态。
- `std::async` 的默认策略由实现决定，要并行就显式写 `launch::async`；`deferred` 不 `get` 就永远不跑。
- `launch::async` 返回的 future 析构会等待任务完成，不能当 fire-and-forget 用。
- 标准库没有 continuation；组合异步要靠运行时（第 04 章）或 C++26 的 sender/receiver。
- 一次 `async` 调用等于一次线程创建，本机约 55 µs，热路径上必须换成线程池。
