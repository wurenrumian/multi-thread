---
title: 互斥量与锁
description: mutex 家族的语义差别、三种锁卫的所有权模型、死锁的四个必要条件与工程对策，以及 shared_mutex 在短临界区上为什么反而更慢。
---

# 互斥量与锁

<span class="chapter-meta">02 / STD THREAD · 约 14 分钟</span>

互斥量保护的不是"代码段"，而是**一个不变量**：哪些字段必须一起变化、哪些读取必须看到一致的快照。锁本身只提供"同一时刻只有一个线程在里面"，正确性来自另一条纪律——**所有访问路径都用同一把锁**。这一页先讲清楚五类互斥量的语义差别和三种锁卫的所有权模型，再讲死锁的四个条件与对策，最后用一个实测反例说明：`shared_mutex` 不是"读多写少"的默认答案。

## 一次丢失更新

```cpp
#include <cstdio>
#include <thread>

long counter = 0;   // 非原子，两个线程无同步地读写：数据竞争

int main() {
  constexpr int kIters = 1'000'000;
  std::thread a([] { for (int i = 0; i < kIters; ++i) ++counter; });
  std::thread b([] { for (int i = 0; i < kIters; ++i) ++counter; });
  a.join();
  b.join();
  std::printf("expected %d, got %ld\n", 2 * kIters, counter);
}
```

在 `-O0` 下跑五次：

```text
expected 2000000, got 1040843
expected 2000000, got 1031457
expected 2000000, got 1004907
expected 2000000, got 1017528
expected 2000000, got 1031266
```

几乎一半的自增消失了。机制是：`++counter` 在 `-O0` 下就是 `load / add / store` 三条指令，两个线程可能都读到 100，各自加一，各自写回 101。标准把这种未同步的并发读写定义为**数据竞争（data race）**，属于未定义行为。

再换 `-O1` 或 `-O2`：

```text
expected 2000000, got 2000000
```

结果"正确"了，但这恰恰是 UB 的第二个证据：编译器看不到 `counter` 有跨线程可见的副作用，把一百万次自增折叠成一次 `counter += 1000000`。程序的行为已经被改变了，只是恰好变得看起来对。**"优化后反而对了"不是安全，是编译器替你换了一个程序。**

::: danger 未定义行为
"跑了一万次都没出问题"不能证明代码正确。数据竞争是 UB，不是"概率性出错"。在 `-O2` 下它可能表现为计数偏少，也可能表现为整个循环被优化掉、读到寄存器里的陈旧值、或者程序崩溃。
:::

## 四类互斥量

| 类型 | 语义 | 可重入 | 支持超时 | 支持共享 | 典型用途 | 相对代价 |
| --- | --- | --- | --- | --- | --- | --- |
| `std::mutex` | 独占 | 否 | 否 | 否 | 绝大多数临界区 | 基准 |
| `std::recursive_mutex` | 独占，同一线程可重复加锁 | 是 | 否 | 否 | 递归算法、互相调用的加锁接口 | 需要记录持有者与计数，略高 |
| `std::timed_mutex` | 独占 | 否 | 是（`try_lock_for/until`） | 否 | 需要"等不到就降级"的路径 | 略高 |
| `std::shared_mutex` | 读写分离（C++17） | 否 | 否 | 是 | 读临界区足够长的读多写少 | 读者计数是共享原子变量，竞争时更高 |
| `std::recursive_timed_mutex` | 独占 + 可重入 + 超时 | 是 | 是 | 否 | 少见，通常是设计问题的信号 | 最高 |

`recursive_mutex` 值得单独说一句：它让"同一线程重复加锁"不卡死，但**不能跨线程解锁**，而且它常常掩盖了真正的问题——你没法说清这个函数到底在哪一层持有锁。看到需要递归锁，先想想能不能拆成"公开接口加锁、内部实现不加锁"。

## 三种锁卫

| 锁卫 | 加锁时机 | 能提前解锁 | 可移动 | 配合条件变量 | 典型场景 |
| --- | --- | --- | --- | --- | --- |
| `std::lock_guard` | 构造即加锁 | 否 | 否 | 否 | 作用域内一把锁，最轻 |
| `std::unique_lock` | 可延迟（`defer_lock`） | 是 | 是 | 是 | 需要等待、需要中途解锁 |
| `std::scoped_lock` | 构造即加锁（可多把，C++17） | 否 | 否 | 否 | 同时锁多个互斥量 |

```cpp
#include <mutex>
#include <vector>

std::mutex m1, m2;
std::vector<int> buffer;

void push_one(int v) {
  std::lock_guard lock(m1);        // 最简单：作用域结束自动解锁
  buffer.push_back(v);
}

void push_two(int v) {
  std::scoped_lock lock(m1, m2);   // 一次锁两把，内部用避免死锁的算法
  buffer.push_back(v);
}

void drain(std::vector<int>& out) {
  std::unique_lock lock(m1);       // 需要中途放锁，只能用 unique_lock
  out = std::move(buffer);
  buffer.clear();
  lock.unlock();                   // 提前释放，后面的拷贝不占锁
  out.shrink_to_fit();
}
```

`lock_guard` 没有 `unlock()`，因为它连"我是否持有锁"都不记录；`unique_lock` 多存一个指针和一个 `owns_lock` 标志，编译器优化后通常不带来额外运行时开销，但它不能拷贝、只能移动，这一点在把锁传出去时要留意。

## 死锁：四个条件与工程对策

```mermaid
flowchart LR
  A["线程 A"] -->|"持有 m1"| M1["m1"]
  M1 -->|"等待 m2"| M2["m2"]
  B["线程 B"] -->|"持有 m2"| M2
  M2 -->|"等待 m1"| M1
```

死锁不是运气问题，而是四个条件同时成立：

| 必要条件 | 含义 | 工程对策 |
| --- | --- | --- |
| 互斥 | 资源同一时刻只能被一个线程持有 | 减少共享；改用原子或消息传递 |
| 持有并等待 | 拿着 A 去等 B | `std::scoped_lock` / `std::lock` 一次性获取；或先释放再重试 |
| 不可抢占 | 锁不能被强行夺走 | 用 `try_lock` + 退避，失败就放弃已持有的锁 |
| 循环等待 | 形成等待环 | **全局锁顺序**：给每把锁编号，永远按编号从小到大获取 |

工程上最有效、成本最低的是最后一条：把"锁的获取顺序"写进注释和代码评审清单，让所有路径都遵守同一个偏序。`std::scoped_lock` 解决的是"同一处要拿多把锁"的问题，它内部用类似 `std::lock` 的 try-and-backoff 算法，但**它不能修复跨越多个函数的隐式锁顺序**。

```cpp
#include <mutex>

struct Account {
  std::mutex mu;
  long balance = 0;
};

void transfer(Account& from, Account& to, long amount) {
  // 错误写法：两个方向相反的调用会互相等待
  // std::lock_guard a(from.mu);
  // std::lock_guard b(to.mu);

  std::scoped_lock lock(from.mu, to.mu);   // 正确：一次性、无环
  from.balance -= amount;
  to.balance += amount;
}
```

还有一类隐形死锁：**持锁调用外部代码**。回调、虚函数、日志 sink、内存分配器钩子都可能去拿别的锁，于是锁的层次关系从"看得见的代码"变成了"看不见的调用图"。规则很简单：临界区里不放日志、不做 IO、不调用未知回调、不分配内存。

## 锁粒度

粒度不是"越细越好"，而是"让互斥的范围刚好覆盖不变量":

- **粗粒度**（一把大锁）：实现简单、不变量显然成立，代价是所有线程串行化。适合低频路径和冷数据。
- **细粒度**（每个对象/每个桶一把锁）：并发度高，但锁本身是共享数据，锁越多、缓存行弹跳越多，还可能出现"为了一个字节加一把锁"的浪费。
- **分段（striped）**：固定 N 把锁，按哈希取模分配，兼顾并发与开销。N 通常取 2 的幂，且要避免 N 与访问模式共振。

一个反直觉的事实：**锁竞争会自我放大**。线程 A 持锁被调度器换出，其余线程全部堆积在锁上；等 A 回来，它面对的是一个更长的队列。这就是 convoy 效应，也是"平均等待"没有意义的原因——见下面的测量。

## 反例：`shared_mutex` 反而更慢

直觉上，95% 读、5% 写的场景应该用读写锁。实测正好相反：

```cpp
#include <chrono>
#include <cstdio>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <vector>

std::mutex g_mu;
std::shared_mutex g_rw;
long g_plain = 0;
constexpr int kThreads = 4;
constexpr int kIters = 1'000'000;

double run_mutex() {
  std::vector<std::thread> ts;
  auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < kThreads; ++i) {
    ts.emplace_back([] {
      for (int j = 0; j < kIters; ++j) {
        std::lock_guard lock(g_mu);
        if ((j & 31) == 0) ++g_plain; else (void)g_plain;
      }
    });
  }
  for (auto& t : ts) t.join();
  auto t1 = std::chrono::steady_clock::now();
  return std::chrono::duration<double, std::nano>(t1 - t0).count() / (kThreads * kIters);
}

double run_rw() {
  std::vector<std::thread> ts;
  auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < kThreads; ++i) {
    ts.emplace_back([] {
      for (int j = 0; j < kIters; ++j) {
        if ((j & 31) == 0) {
          std::unique_lock lock(g_rw);
          ++g_plain;
        } else {
          std::shared_lock lock(g_rw);
          (void)g_plain;
        }
      }
    });
  }
  for (auto& t : ts) t.join();
  auto t1 = std::chrono::steady_clock::now();
  return std::chrono::duration<double, std::nano>(t1 - t0).count() / (kThreads * kIters);
}

int main() {
  std::printf("mutex      : %6.1f ns/op\n", run_mutex());
  std::printf("shared_mutex: %6.1f ns/op\n", run_rw());
}
```

本机结果（4 线程，每线程 100 万次，95% 读，临界区只有一次读写）：

```text
mutex      :   21.6 ns/op
shared_mutex:   62.3 ns/op
```

三个原因，缺一不可：

1. **读者计数本身是共享状态。** 每次 `shared_lock` 都要对一个计数做原子加、解锁时做原子减。所有核都在改同一行缓存，缓存行在核间来回弹跳；而独占 `mutex` 只做一次 CAS，临界区里没有额外的共享写。
2. **读锁不是免费的"只读"。** 它必须先修改计数才能进入，所以"只读"路径也在写内存。
3. **写者要等待所有读者退出，新读者又可能持续进入。** 偏向读者的实现会让写者饿，偏向写者的实现会让读的延迟变高。

正确用法是：**只有当临界区本身足够长（大致几百纳秒以上，例如拷贝一个几 KB 的结构、做一次哈希查找）时，读写锁省下的串行时间才盖得过计数开销**。临界区越短，`shared_mutex` 越亏。数据是短小的标量时，正确做法往往是"去掉锁"：用 `atomic`、用不可变快照、用每线程副本最后合并。

| 场景 | 选择 |
| --- | --- |
| 临界区 < 100 ns，读多写少 | 单变量用 `atomic`，否则用 `mutex`；**不要** `shared_mutex` |
| 临界区几百 ns 到几 µs，读:写 > 10:1 | `shared_mutex` 值得实测比较 |
| 写比例超过 20% | 直接用 `mutex`，读写锁的复杂度没有回报 |
| 需要"读者看到一致快照" | `shared_ptr` + 不可变数据（写时复制），比读写锁更彻底 |

## 测量：平均等待会骗你

```cpp
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

std::mutex g_mu;
long long g_total_wait_ns = 0;
long long g_max_wait_ns = 0;
long g_value = 0;
constexpr int kThreads = 4;
constexpr int kIters = 200'000;

void work() {
  for (int i = 0; i < kIters; ++i) {
    const auto t0 = std::chrono::steady_clock::now();
    std::unique_lock lock(g_mu);
    const auto t1 = std::chrono::steady_clock::now();
    ++g_value;
    const auto waited = std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
    g_total_wait_ns += waited;              // 已在锁内，无需再同步
    g_max_wait_ns = std::max(g_max_wait_ns, waited);
  }
}

int main() {
  std::vector<std::thread> ts;
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < kThreads; ++i) ts.emplace_back(work);
  for (auto& t : ts) t.join();
  const auto end = std::chrono::steady_clock::now();

  const double ms = std::chrono::duration<double, std::milli>(end - start).count();
  const long long ops = 1LL * kThreads * kIters;
  std::printf("wall=%.1f ms  throughput=%.1f Mops/s\n", ms, ops / ms / 1000.0);
  std::printf("mean wait=%.1f ns  max wait=%.1f us\n",
              double(g_total_wait_ns) / ops, double(g_max_wait_ns) / 1000.0);
}
```

本机两次运行：

```text
wall=60.7 ms  throughput=13.2 Mops/s
mean wait=238.8 ns  max wait=3238.9 us

wall=60.8 ms  throughput=13.2 Mops/s
mean wait=237.2 ns  max wait=1658.0 us
```

平均等待两百多纳秒，看起来"锁不是瓶颈"；但最大等待到了**毫秒级**，通常是持锁线程被操作系统换出、或者等待者刚被唤醒又被抢占造成的。对延迟敏感的服务，这个毫秒级尖峰才是真正的伤害，而它完全藏在平均值里。要抓它，必须记录分位数或最大值，而不是只算平均。

::: tip 实践建议
两条经验规则：热路径上，**临界区内不做任何可能阻塞或耗时的事**（分配、日志、IO、RPC、`shrink_to_fit`）；跨对象的操作，**用 `scoped_lock` 一次性获取，并让锁的获取顺序全局一致**。剩下的优化都应当以测量为前提。
:::

## 小结

- 互斥量保护的是不变量，不是代码行；漏掉任何一条访问路径，锁就等于不存在。
- `lock_guard` 最轻、`unique_lock` 最灵活、`scoped_lock` 用于多锁；选择依据是所有权需求，不是性能。
- 死锁的四个条件里，"循环等待"最容易用**全局锁顺序**消除；持锁调用外部代码是最隐蔽的死锁来源。
- `shared_mutex` 只在临界区足够长的读多写少场景才划算；短临界区上用它是净亏损，本机实测慢约 3 倍。
- 锁竞争要看最大值和分位数，平均值会把毫秒级尖峰抹平。
