---
title: 条件变量
description: wait 的原子语义、虚假唤醒与丢失唤醒、通知时机、析构顺序，以及一个可停止的有界阻塞队列。
---

# 条件变量

<span class="chapter-meta">02 / STD THREAD · 约 16 分钟</span>

条件变量不是"事件"，它只是**睡眠与唤醒的机制**；真正的状态永远在共享变量里。这句话推出三条硬规则：等待必须带谓词（`wait(lock, pred)`）、谓词必须在同一把锁的保护下修改、通知必须发生在谓词已经成立之后。写错的形态只有几种——`if` 代替 `while`、改状态不持锁、先通知后等待、析构时还有人在等——但每一种都能让程序永久卡死。

## wait 到底做了什么

```mermaid
sequenceDiagram
  participant C as 消费者
  participant M as mutex
  participant P as 生产者
  C->>M: lock()
  C->>C: 检查谓词 → false
  C->>M: wait()：原子地 unlock + 阻塞
  Note over C,M: 解锁与阻塞是原子的，中间没有窗口
  P->>M: lock()
  P->>P: 修改状态
  P->>M: unlock()
  P->>C: notify_one()
  C->>M: 被唤醒后重新 lock()
  C->>C: 重新检查谓词
```

三个事实值得记住：

1. **释放锁和进入阻塞是一个原子动作。** 所以你不需要"先解锁再睡"的技巧，也不存在"通知发在解锁和睡眠之间"的缝隙。
2. **唤醒返回时必须重新加锁。** 从 `wait` 返回到你真正继续执行之间，可能已经过了很久，谓词完全可能又变回 false。这就是必须用循环检查的原因。
3. **`wait(lock, pred)` 就是 `while (!pred()) wait(lock);` 的简写。** 没有魔法，也没有额外的保证。

```cpp
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>

std::mutex mu;
std::condition_variable cv;
bool ready = false;

int main() {
  std::thread consumer([] {
    std::unique_lock lock(mu);
    cv.wait(lock, [] { return ready; });   // 谓词版本
    std::puts("consumer sees ready");
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  {
    std::lock_guard lock(mu);              // 改谓词：必须持锁
    ready = true;
  }
  cv.notify_one();                         // 通知：可以放在锁外
  consumer.join();
}
```

## 三种失效模式

| 失效模式 | 症状 | 根因 | 修法 |
| --- | --- | --- | --- |
| 虚假唤醒（spurious wakeup） | 没收到通知也返回，继续执行时条件并不成立 | `wait` 允许无通知返回（实现为了效率） | 永远用 `while` 或 `wait(lock, pred)` |
| 丢失唤醒（lost wakeup） | 通知发了，等待者永远不醒 | 改状态不持锁；或先通知、后进入等待 | 谓词在同一把锁内修改；先改状态，后通知 |
| 惊群（thundering herd） | 一次通知唤醒 N 个线程，N-1 个白跑 | 用 `notify_all` 分发单个工作项 | 用 `notify_one`，一次只放一个进去 |

这三种错误的共同点是：**只在"某个线程恰好跑得更快"时暴露**。虚假唤醒要等别的信号来吵醒你，丢失唤醒要等通知恰好落进那个窗口，惊群要等负载足够高。可复现性差不是玄学，而是错误窗口的宽度问题——所以并发代码的正确性不能靠"跑通了"，只能靠协议本身没有窗口。

`if` 是最常见的错误：

```cpp
#include <condition_variable>
#include <mutex>

std::mutex mu;
std::condition_variable cv;
bool ready = false;
int payload = 0;

void wrong() {
  std::unique_lock lock(mu);
  if (!ready) cv.wait(lock);      // 虚假唤醒后直接往下走，读到未初始化的 payload
  (void)payload;
}

void right() {
  std::unique_lock lock(mu);
  cv.wait(lock, [] { return ready; });   // 醒来后重新检查
  (void)payload;
}

void lost() {
  ready = true;        // 错误：不持锁修改，和 wait 里的检查之间没有互斥
  cv.notify_one();     // 若这行发生在对方 wait 之前，通知就丢了
}
```

丢失唤醒还有一类更隐蔽的变体：**用 `atomic` 标志配条件变量**。看起来更"轻"，实际上谓词的检查和修改不在同一把锁里，`wait` 释放锁的瞬间对方可能刚好改完并通知，而你已经错过了。要么用锁保护标志，要么干脆不要条件变量（用原子的 `wait`/`notify_one`，C++20）。

## 通知时机：锁内还是锁外

```cpp
#include <condition_variable>
#include <mutex>
#include <queue>

std::mutex mu;
std::condition_variable cv;
std::queue<int> q;

void push_outside(int v) {
  {
    std::lock_guard lock(mu);
    q.push(v);
  }                      // 先解锁：被唤醒的线程能立刻拿到锁
  cv.notify_one();
}

void push_inside(int v) {
  std::lock_guard lock(mu);
  q.push(v);
  cv.notify_one();       // 被唤醒的线程先卡在 mutex 上，白白多一次上下文切换
}
```

两种都正确：`unlock` 是 release 操作，`wait` 的重新加锁是 acquire 操作，所以锁外通知不会丢失可见性。区别在效率——**锁内通知会让被唤醒的线程"刚醒就又睡"**（hurry up and wait）。高竞争场景下这个差别可以观测到。

`notify_all` 的代价更高：它唤醒每一个等待者，适合"状态变化影响所有人"的场景（关闭、阶段切换）。如果只有一个工作项，用 `notify_all` 就是让 N-1 个线程白跑一趟——抢到锁、发现队列空了、再睡回去，代价是 N-1 次上下文切换。队列里每次只放一个元素时，`notify_one` 才是对的。

但锁外通知有一个陷阱：`unlock()` 之后、`notify_one()` 之前，队列对象可能已经被另一个线程销毁。解决方式是让对象生命周期由 `shared_ptr` 管理，或者保证"通知方"持有对象的所有权直到通知完成。**不要为了省一次上下文切换，去赌对象还活着。**

## 完整示例：有界阻塞队列

```cpp
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

template <class T>
class BoundedQueue {
 public:
  explicit BoundedQueue(std::size_t capacity) : cap_(capacity) {}

  // 队列已关闭时返回 false，表示"不要再投递了"
  bool push(T v) {
    std::unique_lock lock(mu_);
    not_full_.wait(lock, [&] { return closed_ || q_.size() < cap_; });
    if (closed_) return false;
    q_.push_back(std::move(v));
    lock.unlock();                 // 先解锁再通知
    not_empty_.notify_one();
    return true;
  }

  // 一次取最多 max_n 个，返回实际取到的数量
  std::size_t pop_batch(std::vector<T>& out, std::size_t max_n) {
    std::unique_lock lock(mu_);
    not_empty_.wait(lock, [&] { return closed_ || !q_.empty(); });
    out.clear();
    while (!q_.empty() && out.size() < max_n) {
      out.push_back(std::move(q_.front()));
      q_.pop_front();
    }
    const std::size_t got = out.size();
    lock.unlock();
    if (got != 0) not_full_.notify_all();   // 一次腾出多个位置
    return got;
  }

  std::optional<T> pop() {
    std::vector<T> one;
    if (pop_batch(one, 1) == 0) return std::nullopt;   // 已关闭且排空
    return std::move(one.front());
  }

  void close() {
    {
      std::lock_guard lock(mu_);
      closed_ = true;
    }
    not_empty_.notify_all();   // 让所有等待者醒来并看到 closed_
    not_full_.notify_all();
  }

  std::size_t size() const {
    std::lock_guard lock(mu_);
    return q_.size();
  }

 private:
  mutable std::mutex mu_;
  std::condition_variable not_empty_, not_full_;
  std::deque<T> q_;
  std::size_t cap_;
  bool closed_ = false;   // 受 mu_ 保护
};

int main() {
  BoundedQueue<int> q(8);

  std::thread producer([&] {
    for (int i = 0; i < 100; ++i) {
      if (!q.push(i)) break;
    }
    q.close();
  });

  std::thread consumer([&] {
    std::vector<int> buf;
    while (q.pop_batch(buf, 4) != 0) {
      for (int v : buf) std::printf("%d ", v);
    }
  });

  producer.join();
  consumer.join();
  std::printf("\n");
}
```

四个设计决定都不是装饰：

- **两个条件变量**。空和非满是两个不同的谓词；共用一个，会让消费者被"队列不满"的通知叫醒、生产者被"队列非空"叫醒，每次都要白跑一趟。
- **`close()` 是唯一的停止信号**，并且两个条件变量都用 `notify_all`：可能有多个消费者在等，生产者也可能卡在 `not_full_` 上，`notify_one` 只能叫醒其中一个。
- **`pop` 在关闭且排空后返回 `nullopt`**，消费者据此退出循环，不需要额外查询标志。
- **谓词里先判断 `closed_`**，保证关闭时即使队列满/空也能立刻返回。

## 超时等待

```cpp
#include <chrono>
#include <condition_variable>
#include <mutex>

std::mutex mu;
std::condition_variable cv;
bool ready = false;

bool wait_with_timeout() {
  std::unique_lock lock(mu);
  // 返回 false 表示超时且谓词仍不成立；返回 true 时谓词一定成立
  return cv.wait_for(lock, std::chrono::milliseconds(100), [] { return ready; });
}

void wait_with_status() {
  std::unique_lock lock(mu);
  const auto status = cv.wait_for(lock, std::chrono::milliseconds(100));
  if (status == std::cv_status::timeout && !ready) {
    // 必须自己再判断一次谓词：超时返回不代表条件不成立
  }
}
```

优先用带谓词的 `wait_for`：它把"超时"和"谓词成立"合成一个 `bool`，调用方不用再判断。用 `cv_status` 的版本时，超时返回后必须重新检查谓词，因为通知可能刚好在超时的那一刻到达。

时间点优先用 `steady_clock`（`wait_until(lock, std::chrono::steady_clock::now() + d)`）。`system_clock` 会被系统时间调整影响：NTP 往回跳一秒，你的等待就变成两倍长。

## 能不能不用条件变量

C++20 给原子类型加了 `wait` / `notify_one` / `notify_all`，可以在单个原子值上等待变化，不需要锁：

```cpp
#include <atomic>
#include <thread>

std::atomic<int> g_state{0};

void waiter() {
  int expected = 0;
  g_state.wait(expected, std::memory_order_acquire);   // 值仍为 0 就睡
  // 醒来时 g_state != 0
}

void setter() {
  g_state.store(1, std::memory_order_release);
  g_state.notify_all();
}
```

它适合"等一个值变化"的极简场景：一次性事件、轻量标志、无锁队列的序号推进。但替代条件变量之前要看清三个限制：

- `wait` 只有"值不等于 `expected`"这一个谓词，复合条件必须自己写循环。
- 它只能保护一个原子变量。多个字段需要一起变时，没有锁就没有一致性快照。
- 实现通常是"短暂自旋 + 系统等待"，短等待比条件变量少一次加锁，长等待下差别不大。

判断标准很清晰：**状态就是一个原子值、等待者只需要知道"它变了" → 用原子等待；状态是受锁保护的一组数据 → 用条件变量。**

## 析构顺序

```text
时间 ───────────────────────────────────────────────────────►
主线程    构造队列 ── 启动消费者 ── … ── close() ── join() ── 队列析构
消费者               └── wait 阻塞 ── 醒来看到 closed_ ── 退出 ──┘
                                            ▲
                                     队列必须仍然有效
```

三条规则：

1. **条件变量析构时不能有线程正在 `wait` 它。** 标准没有定义这种行为；在多数实现上表现为崩溃、挂起，或者让等待者永远醒不来。析构前必须让所有等待者退出。
2. **通知必须发生在对象存活期间。** `close()` 里的 `notify_all()` 是对象自己的成员函数，天然满足；如果停止标志在别处，就要保证通知完成前对象没被释放。
3. **成员析构是声明的逆序。** 如果消费者线程持有队列的引用，队列对象的生命周期必须覆盖 `join()`，所以"关闭 + join"要写在析构函数体里，而不是指望成员按顺序析构。

```cpp
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

class WorkerPool {
 public:
  explicit WorkerPool(int n) {
    for (int i = 0; i < n; ++i) {
      threads_.emplace_back([this] {
        std::unique_lock lock(mu_);
        cv_.wait(lock, [this] { return stop_; });
      });
    }
  }

  ~WorkerPool() {
    {
      std::lock_guard lock(mu_);
      stop_ = true;
    }
    cv_.notify_all();
    for (auto& t : threads_) t.join();   // 必须在成员析构前完成
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  bool stop_ = false;
  std::vector<std::thread> threads_;   // 声明在最后 → 最先析构
};
```

注意 `threads_` 声明在最后：成员按声明的**逆序**析构，所以它会最先被销毁。如果析构函数体里忘了 `join`，紧接着的 `std::thread` 析构就会 `std::terminate`——这算是标准库给的第二次机会。

## 测量：批量把唤醒次数摊薄

用上面的队列传 100 万个 `int`，只改每次取走的批量：

```text
batch=  1     59.9 ms    59.9 ns/item
batch= 16     31.3 ms    31.3 ns/item
batch= 64     31.3 ms    31.3 ns/item
```

这组数字值得推敲：60 ns/item 远低于一次真正的"睡下去再被叫醒"的往返（那要几微秒到几十微秒），说明在 1024 容量的缓冲下，消费者绝大多数时候并没有真的睡——它要么还在处理上一批，要么在检查谓词时发现队列非空就直接返回了。批量取 16 个，把"每次一个元素就加一次锁"变成"一次拿一把"，锁的获取次数降到 1/16，总时间几乎减半。

但 16 和 64 已经没区别：瓶颈从"加锁与唤醒"转移到了 `deque` 的搬运本身（每项约 30 ns，和一次无竞争加解锁同量级）。这条曲线的意义是：**先分清瓶颈是唤醒次数还是数据搬运**。队列里传大对象时批量收益更大；消费者每次都要做重活时，批量几乎没有用。

## 小结

- `wait(lock, pred)` 等价于 `while (!pred()) wait(lock)`，没有谓词的 `wait` 只能出现在教科书里。
- 谓词必须在同一把锁内修改；用 `atomic` 标志配条件变量会丢通知。
- 先改状态、解锁、再通知；锁内通知正确但会让被唤醒者"刚醒又睡"。
- 析构前必须让所有等待者退出，`close()` + `notify_all()` + `join()` 是最小完整协议。
- 批量传递可以显著减少唤醒次数，但收益会停在锁与容器操作的成本上。
