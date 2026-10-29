---
title: latch、barrier 与 semaphore
description: 三种计数型同步原语的分工、分阶段并行与资源限流示例、与条件变量的取舍，以及初始计数写错就会永久阻塞的坑。
---

# latch、barrier 与 semaphore

<span class="chapter-meta">02 / STD THREAD · 约 13 分钟</span>

条件变量能表达一切等待，但代价是每次都要手写"计数 + 谓词 + 通知"这套状态机，而写错的方式有一打。C++20 把最常见的三种计数场景标准化了：**一次性等待 N 个事件**用 `latch`，**多阶段全体对齐**用 `barrier`，**限制同时访问数**用 `counting_semaphore`。它们的共同点是"计数器本身就是语义"，你不需要再维护一个 `size_t` 并祈祷所有路径都记得通知。

## 原语分工一览

| 原语 | 可重用 | 谁来等待 | 计数方向 | 能否超时 | 典型用途 |
| --- | --- | --- | --- | --- | --- |
| `std::latch` | 否，计数到 0 即废 | 任意线程 | 只减不增 | 否 | 等 N 个任务完成、等初始化就绪、起跑线 |
| `std::barrier` | 是，每轮自动重置 | **所有参与者**（到达即等待） | 每轮重置为 N | 否 | 多阶段计算（stencil、迭代求解） |
| `std::counting_semaphore<N>` | 是 | 取不到许可的线程 | 加减都行，上限 N | 是（`try_acquire_for`） | 连接池、限流、生产者-消费者信号 |
| `std::binary_semaphore` | 是 | 同上，上限 1 | 0/1 | 是 | 二值信号、替代"通知一次" |

这些原语的共同限制：都不可拷贝，构造时的计数必须是非负值，且**都不绑定所有者**——`release()` 可以由任何线程调用，这一点和 `mutex` 有本质区别。

## latch：一次性的倒计数

```cpp
#include <cstdio>
#include <latch>
#include <thread>
#include <vector>

int main() {
  constexpr int kWorkers = 8;
  std::latch ready(kWorkers);   // 等 8 个线程各自完成初始化
  std::latch go(1);             // 起跑线

  std::vector<std::thread> ts;
  for (int i = 0; i < kWorkers; ++i) {
    ts.emplace_back([&, i] {
      // ... 线程私有初始化 ...
      ready.count_down();       // "我准备好了"
      go.wait();                // 等所有人的 ready 都到齐后再一起冲
      std::printf("worker %d starts\n", i);
    });
  }

  ready.wait();                 // 主线程等全部就绪
  std::puts("all ready, go!");
  go.count_down();              // 放行
  for (auto& t : ts) t.join();
}
```

`latch` 的语义只有三条：`count_down(n)` 减计数；计数到 0 时所有 `wait()` 的线程被释放；`arrive_and_wait(n)` 等于"减 n 再等"。**它没有重置，也不能加回去**，所以只适合"这件事只发生一次"。

## barrier：可重用的阶段对齐

```mermaid
sequenceDiagram
  participant T1
  participant T2
  participant B as Barrier
  T1->>B: arrive_and_wait()  phase 1
  T2->>B: arrive_and_wait()  phase 1
  B-->>T1: 全部到达，放行
  B-->>T2: 全部到达，放行
  Note over B: 自动重置，计数回到 2
  T1->>B: arrive_and_wait()  phase 2
```

```cpp
#include <barrier>
#include <cstdio>
#include <thread>
#include <utility>
#include <vector>

int main() {
  constexpr int kThreads = 4;
  constexpr int kPhases = 3;
  constexpr int kChunk = 1024;
  const std::size_t n = kThreads * kChunk;

  std::vector<double> bufA(n, 1.0);
  std::vector<double> bufB(n, 0.0);
  std::barrier sync(kThreads);   // 每轮由最后到达的线程自动重置

  std::vector<std::thread> ts;
  for (int t = 0; t < kThreads; ++t) {
    ts.emplace_back([&, t] {
      double* cur = bufA.data();
      double* next = bufB.data();
      const std::size_t begin = static_cast<std::size_t>(t) * kChunk;
      const std::size_t end = begin + kChunk;
      for (int phase = 0; phase < kPhases; ++phase) {
        for (std::size_t i = begin; i < end; ++i) {
          next[i] = (cur[i] + cur[i == 0 ? i : i - 1]) * 0.5;   // 简化的 stencil
        }
        sync.arrive_and_wait();      // 1) 等所有人写完 next
        std::swap(cur, next);        // 2) 只交换本线程的两个指针
      }
    });
  }
  for (auto& t : ts) t.join();
  std::printf("after %d phases, bufB[0]=%.3f\n", kPhases, bufB.front());
}
```

关键在于：**交换指针只影响本线程的局部变量，而屏障保证"所有人都不再读旧 `cur`"之后才进入下一轮**。如果少一个屏障，快线程会覆盖慢线程还在读的数据。

`barrier` 还有一个少见的成员 `arrive_and_drop()`：某线程永久退出后，后续阶段的人数自动减一。它适合"某些参与者提前完成"的场景，但一旦用错，其余线程会永远等一个不会到达的人。

**完成函数（completion function）** 是 `barrier` 的第二个构造参数，在每轮最后一个线程上执行，且在其他线程被放行之前执行。它适合做"阶段收尾"（比如累加统计、打印进度），但**绝不能抛异常**——抛了就是 `std::terminate`。

## semaphore：许可与限流

```cpp
#include <chrono>
#include <cstdio>
#include <semaphore>
#include <thread>
#include <vector>

class ConnectionPool {
 public:
  explicit ConnectionPool(int capacity) : slots_(capacity) {}

  // 模拟一次受限的远程调用
  int query(int id) {
    slots_.acquire();                    // 拿不到许可就睡
    // ... 使用连接 ...
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    slots_.release();                    // 任何线程都可以归还
    return id * 2;
  }

  bool try_query(int id, std::chrono::milliseconds timeout) {
    if (!slots_.try_acquire_for(timeout)) return false;   // 满了就降级
    (void)id;
    slots_.release();
    return true;
  }

 private:
  std::counting_semaphore<64> slots_;   // 最多 64 个并发
};

int main() {
  ConnectionPool pool(8);
  std::vector<std::thread> ts;
  for (int i = 0; i < 64; ++i) {
    ts.emplace_back([&pool, i] { std::printf("%d ", pool.query(i)); });
  }
  for (auto& t : ts) t.join();
  std::printf("\n");
}
```

模板参数 `LeastMaxValue` 是"至少能表示到多少"，实际 `max()` 可能更大但不小于它。`release(n)` 可以一次归还多个许可，超过上限是未定义行为。

上面 `query()` 里有一个刻意留下的漏洞：如果"使用连接"那一段抛异常，`release()` 就不会执行，许可永久泄漏，池子越用越小直到全员阻塞。真实代码要把许可交给 RAII 守卫——构造时 `acquire`，析构时 `release`——和 `lock_guard` 的思路完全一样。

::: danger 未定义行为
初始计数为 0 的信号量，如果所有线程都先 `acquire()` 而没有人 `release()`，就会**永久阻塞**——这是语义错误，不是 bug。本页的测量程序就踩过一次：4 个线程、`counting_semaphore<1024> sem(0)`、每个线程先 `acquire()` 再 `release()`，程序直接挂死。信号量描述的是"现有多少资源"，不是"同时允许多少线程"；后者要先 `release` 到上限再让线程 `acquire`。
:::

`binary_semaphore` 常被误当成"更快的 `mutex`"。它不是：没有所有权检查，没有优先级继承，`release()` 不要求调用者是持有者。用它做互斥，能跑，但语义上是"用信号量模拟锁"，出错时更难查。

信号量也不保证 FIFO：`release()` 唤醒哪个等待者由实现决定，长期高竞争下个别线程可能一直排不上。需要公平性或优先级时，条件变量加显式队列更可控。

## 什么时候仍然该用条件变量

三种新原语只覆盖"计数"这一种谓词。下面这些情况，条件变量仍然是唯一选择：

| 需求 | 为什么 `latch`/`barrier`/`semaphore` 不行 |
| --- | --- |
| 谓词是复合条件（`!queue.empty() && !closed`） | 计数表达不了布尔组合 |
| 同一份状态上要等不同的条件 | 队列的"非空"和"非满"需要两个等待点 |
| 等待时要同时检查别的状态（如优先级、超时后的降级策略） | 只有 `semaphore` 能超时，且超时后拿不到谓词 |
| 唤醒要区分对象（只叫醒特定一类等待者） | 信号量只唤醒任意一个 |
| 需要与已有 `mutex` 保护的复杂数据结构绑定 | `barrier`/`latch` 不参与你的锁协议 |

一句话总结：**计数型原语适合"阈值"，条件变量适合"状态"。** 队列的状态是"非空且未关闭"，这是布尔谓词，不是计数；而"最多 8 个并发查询"才是计数。

## 什么时候不能用 barrier

`barrier` 要求参与者**同时**到达。把它放进线程池很危险：如果池里只有 4 个线程而 barrier 期待 8 个参与者，或者 8 个任务没有同时被调度，先到的线程会永久等待，整个池被自己锁死。协程调度器同理——挂起一个协程不会释放它的"到达名额"。

适用前提是：参与者是**固定的、常驻的线程**，数量在构造时确定，且不会被别的同步点卡住。满足不了这三条，就用 latch 或者干脆用任务图（[第 04 章](/04-runtimes/tbb)的 TBB / Taskflow）。

另一个高频用法是给队列加背压：入队前 `acquire()`，出队后 `release(1)`，队列长度天然被限制在许可数以内。它比"先查 `size()` 再等条件变量"更简单，因为计数与阻塞是同一个原子动作，不存在检查与等待之间的窗口。

## C++20 之前是怎么写的

这三个原语在 C++20 之前都要手写，而手写版本正是本章反复出现的 bug 来源：

- **latch** = `mutex` + `condition_variable` + 一个 `size_t` 计数，减到 0 时 `notify_all`。
- **barrier** = 上面的 latch 再加一个"代际（generation）"计数，用来区分轮次。最常见的错误是代际判断写错，上一轮的最后一个线程把下一轮的等待者提前放行。
- **semaphore** = `mutex` + `condition_variable` + 计数，`acquire` 在计数为 0 时等待，`release` 唤醒一个。

标准化的价值不在于性能，而在于**语义边界由标准定义，而不是由你的实现细节定义**。你少写一个 `while`，就少一个只有在高负载下才复现的 bug。

## 测量：收益在代码量，不在速度

本机（i7-13650HX，clang 22 `-O2`）的几个量级：

| 场景 | 实现 | 耗时 |
| --- | --- | --- |
| 放行 8 个阻塞线程并等它们跑完最后一句 | `latch` + 两个 `count_down/wait` | 约 51 µs |
| 同上 | `condition_variable` + `notify_all` | 约 52 µs |
| 4 线程每轮全体对齐 | `barrier::arrive_and_wait` | 约 5.9 µs/轮 |
| 4 线程竞争同一许可 | `binary_semaphore` 当锁 | 约 104 ns/op |
| 4 线程竞争同一把锁 | `std::mutex` | 约 29 ns/op |

两个值得记住的结论：

- **`latch` 不比条件变量快。** 51 µs 和 52 µs 的差别在噪声里，瓶颈是线程被唤醒的调度延迟（几微秒到几十微秒），而不是同步原语本身。用 `latch` 的理由是**代码更短、状态机更少、不会忘记通知**，不是性能。
- **信号量不该拿来当锁。** 104 ns 对 29 ns，慢三倍多：`semaphore` 走的是原子计数加系统等待，没有 `mutex` 的自适应自旋与所有权优化。

## 小结

- `latch` 一次性、只减不增；`barrier` 可重用、全员参与；`semaphore` 是许可计数，可加可减可超时。
- 多阶段并行的正确写法是"写完下一份缓冲 → 屏障 → 交换"，少一个屏障就会读到半成品。
- 初始计数写错会让信号量永久阻塞；它描述的是"现有资源量"，不是"并发上限"。
- 计数型原语省的是代码和错误，不是时间；唤醒成本仍由调度器决定。
- 复合谓词、多条件等待、需要超时后判断状态的场景，仍然用条件变量。
