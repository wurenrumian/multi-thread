---
title: 数据竞争、死锁与排查
description: 数据竞争的定义与 TSan 报告解读、死锁与活锁的识别、锁顺序反转、异常安全、静态初始化顺序、信号处理中的并发限制。
---

# 数据竞争、死锁与排查

<span class="chapter-meta">03 / MEMORY MODEL · 约 16 分钟</span>

结论先行：并发缺陷分两类，一类让程序**变慢**（伪共享、争用），一类让程序**不可信**（数据竞争、死锁、初始化顺序）。后一类的共同点是“测试通过”毫无意义：数据竞争是未定义行为，编译器的任何优化都在许可范围内；死锁依赖调度时序，压力测试只能提高撞上的概率。所以排查要靠两样东西——能自动证伪的工具（TSan、锁序检测）和一份按现象走的检查清单。

## 数据竞争：一个精确的定义

C++ 标准里的数据竞争需要同时满足四条：

1. 两个线程访问**同一内存位置**；
2. 至少一个是**写**；
3. 至少一个访问是**非原子**的；
4. 两次访问之间**没有 happens-before 关系**。

四条全中就是数据竞争，程序行为未定义（UB）。注意第 3 条：两个线程都用原子操作，即使序写错了，也不是数据竞争——它是“内存序错误”，是另一种 bug，工具更难抓。

```cpp
#include <cstdio>
#include <thread>

long g_counter = 0;   // 非原子

int main() {
    std::thread t1([]{ for (int i = 0; i < 100000; ++i) ++g_counter; });
    std::thread t2([]{ for (int i = 0; i < 100000; ++i) ++g_counter; });
    t1.join();
    t2.join();
    std::printf("%ld\n", g_counter);   // 常见结果 200000，但不保证，且本身就是 UB
}
```

`++g_counter` 是“读—加—写”三步。两个线程可能都读到 100，都写回 101，于是丢了一次更新。更糟的是，就算结果碰巧是 200000，程序依然是 UB：编译器可以假设没有数据竞争，从而做出让这段代码整体失效的优化。**“跑出来是对的”和“代码是对的”在这里没有任何关系。**

::: tip 数据竞争不等于竞态条件
竞态条件（race condition）是更宽的概念：结果依赖执行时序的逻辑缺陷。两个线程都用 `mutex` 保护自己的访问，`if (balance >= amount)` 与 `balance -= amount` 却分别在两次加锁里完成——没有数据竞争，但依然是竞态条件，因为“检查”与“扣款”之间别人可能已经把钱取走。反过来，数据竞争必定是 bug。本章的工具只能抓前者；后者要靠不变量与接口设计来防。
:::

## 读 TSan 报告

ThreadSanitizer 用向量时钟跟踪每次内存访问的 happens-before 关系，发现“同一位置、至少一个写、无 hb 边”的一对访问就报告。它是目前最有效的证伪工具。

```bash
# 注意：Windows 原生 clang 不支持 -fsanitize=thread，以下命令在 Linux 或 WSL2 下执行
clang++ -std=c++23 -g -O1 -fsanitize=thread -fno-omit-frame-pointer race.cpp -o race_tsan
./race_tsan
```

典型输出（路径、地址已省略）：

```text
==================
WARNING: ThreadSanitizer: data race (pid=24117)
  Write of size 8 at 0x0000005f2c10 by thread T1:
    #0 main::$_0::operator()() const race.cpp:30:53 (race_tsan+0x2a1c)
    #1 void std::__invoke_impl<void, main::$_0&>(...) thread:123
    #2 decltype(auto) std::__invoke<main::$_0&>(...) thread:99
    #3 std::thread::_State_impl<...>::_M_run() thread:244

  Previous read of size 8 at 0x0000005f2c10 by main thread:
    #0 main race.cpp:34:24 (race_tsan+0x2b04)

  Location is global 'g_counter' of size 8 at 0x0000005f2c10 (race_tsan+0x4a10)

  Thread T1 (tid=24118, running) created by main thread at:
    #0 pthread_create tsan_interceptors_posix.cpp:1022
    #1 main race.cpp:30:19

SUMMARY: ThreadSanitizer: data race race.cpp:30:53 in main::$_0::operator()() const
==================
```

读这份报告的四个要点：

| 区块 | 含义 | 你该怎么用 |
| --- | --- | --- |
| `Write of size 8 at 0x... by thread T1` | 冲突的一侧：谁在写、写多大、地址在哪 | 栈帧直接指到源码行列，这是要改的地方 |
| `Previous read of size 8 ... by main thread` | 冲突的另一侧 | 两侧合起来才是完整的一对；只改一侧往往不够 |
| `Location is global 'g_counter'` | 冲突对象是全局变量，还给出了符号名 | 有符号名说明符号信息可用，`-g` 没白加 |
| `Thread T1 ... created by main thread at:` | 线程的创建点 | 常用于确认“这个线程是不是我以为的那个” |

它同时能报锁顺序反转：

```text
WARNING: ThreadSanitizer: lock-order-inversion (potential deadlock) (pid=24119)
  Cycle in lock order graph: M0 (0x7f...) => M1 (0x7f...) => M0

  Mutex M1 acquired here while holding mutex M0 in thread T1:
    #0 pthread_mutex_lock ...
    #1 worker_b() deadlock.cpp:18:5
  ...
```

把 `TSAN_OPTIONS=second_deadlock_stack=1` 打开，能看到环的两侧调用栈，定位比运行时卡死可靠得多。

::: warning TSan 的边界
- **只报实际发生的访问**。没执行到的分支、没被调度到的交错，它看不到。用多种负载、多线程数跑几遍。
- **不检查内存序**。`relaxed` 存 + `relaxed` 读不是数据竞争，TSan 不报，但程序可能读到未初始化的数据。它检查的只是“原子性”这一层。
- **不能和 ASan 同用**。`-fsanitize=thread` 与 `-fsanitize=address` 互斥，需要分开跑两次。
- **必须带 `-g`**，否则报告里只有地址。`-O1` 是推荐的折中，`-O2` 会内联掉太多帧。
:::

## 死锁：四个条件与一条纪律

死锁需要同时满足：互斥、持有并等待、不可抢占、循环等待。前三条通常由“用锁”这件事本身带来，所以工程上唯一可操作的是**打破循环等待**：规定全局的获取顺序。

```cpp
#include <mutex>

std::mutex g_mu_a;
std::mutex g_mu_b;

void transfer_ab() {
    std::lock_guard lk1{g_mu_a};
    std::lock_guard lk2{g_mu_b};   // ✗ 与 transfer_ba 的顺序相反
}

void transfer_ba() {
    std::lock_guard lk1{g_mu_b};
    std::lock_guard lk2{g_mu_a};   // ✗ 死锁就在这里
}
```

```mermaid
flowchart LR
    T1["线程 1"] -->|"已持有 A，等待 B"| B["锁 B"]
    T2["线程 2"] -->|"已持有 B，等待 A"| A["锁 A"]
    B -->|"被线程 2 持有"| T2
    A -->|"被线程 1 持有"| T1
```

最省事的修法是 `std::scoped_lock`（C++17），它内部用 `std::lock` 的算法一次性获取全部锁，天然避免循环等待；锁的数量多于两把时更该这么做：

```cpp
#include <mutex>

std::mutex g_mu_a;
std::mutex g_mu_b;

void transfer() {
    // 一次性获取，内部会按实现定义的顺序加锁并在失败时释放，杜绝循环等待。
    std::scoped_lock lk{g_mu_a, g_mu_b};
    // 在这里操作受两把锁保护的资源
}
```

当锁不能在同一个函数里一起获取时，用**锁层级**：给每把锁编号，规定只能从低编号向高编号获取，并在注释和类型名里写死这个约定。层级违反通常来自“后来加的代码”，所以它需要评审时能看见，而不只是记在脑子里。

## 活锁与饥饿

- **活锁（livelock）**：线程都在运行，但没人前进。CAS 循环是典型：两个线程不断互相让对方失败，重试次数飙升，吞吐掉到接近零。
- **饥饿（starvation）**：某个线程永远抢不到。自旋锁在无退避时很容易出现，尤其是持有者被抢占、或 NUMA 远端线程总是慢一步。

缓解手段按代价排序：

| 手段 | 做法 | 适合 |
| --- | --- | --- |
| 退避 | 失败后 `std::this_thread::yield()` 或短暂自旋再重试 | 临界区极短的 CAS 循环 |
| 票据锁 | `fetch_add` 取号，等到叫号 | 需要 FIFO 公平性的自旋锁 |
| 阻塞等待 | 回到 `std::mutex` / 条件变量 | 临界区长于几十纳秒 |
| 分片 | 按 key 分成 N 份独立锁或独立原子变量 | 计数器、哈希表 |

一个实用判断：**如果 CAS 循环的平均重试次数随线程数线性上升，它就是个活锁温床**，应该换方案而不是加退避。

## 锁顺序反转：回调是最常见的入口

比“两个函数反序加锁”更隐蔽的是**持锁调用外部代码**：

```cpp
#include <functional>
#include <mutex>
#include <vector>

class Registry {
public:
    void subscribe(std::function<void(int)> cb) {
        std::lock_guard lk{mu_};
        callbacks_.push_back(std::move(cb));   // 这里只是压栈，安全
    }

    void notify(int v) {
        std::lock_guard lk{mu_};
        for (auto& cb : callbacks_) {
            cb(v);        // ✗ 持锁调用未知代码：回调里可能再取别的锁，甚至回调本对象
        }
    }

private:
    std::mutex mu_;
    std::vector<std::function<void(int)>> callbacks_;
};
```

回调里做任何事都可能：取另一把锁（顺序反转）、调用 `subscribe`（同一把非递归锁重入，直接死锁）、阻塞 IO（把整个通知路径拖住）。修法是**把数据拷出锁**：

```cpp
#include <functional>
#include <mutex>
#include <vector>

class Notifier {
public:
    void notify(int v) {
        std::vector<std::function<void(int)>> local;
        {
            std::lock_guard lk{mu_};
            local = callbacks_;      // 在锁内只做拷贝
        }
        for (auto& cb : local) cb(v);   // 锁外调用，回调里做什么都不会造成顺序反转
    }

private:
    std::mutex mu_;
    std::vector<std::function<void(int)>> callbacks_;
};
```

这条纪律可以推广成一句话：**临界区里只碰本对象的数据，不调用任何可能回到外部世界的函数**。

## 异常安全

并发代码的异常安全有两个额外要求：锁必须释放（RAII 自动满足），以及**不变量在异常后仍然成立**。

```cpp
#include <mutex>
#include <stdexcept>
#include <vector>

class Buffer {
public:
    void append_many(const std::vector<int>& items) {
        std::lock_guard lk{mu_};       // 抛出也会解锁
        for (int v : items) {
            if (v < 0) throw std::invalid_argument{"negative item"};
            data_.push_back(v);        // push_back 可能抛 bad_alloc
        }
        // 若上面抛出，data_ 是被改了一半的状态：不变量已经破了
    }

private:
    std::mutex mu_;
    std::vector<int> data_;
};
```

`lock_guard` 保证了锁一定释放，但保证不了“要么全做、要么不做”。需要强保证时，先在锁外构造好结果，再在锁内做一次不会失败的交换：

```cpp
#include <mutex>
#include <stdexcept>
#include <vector>

class SafeBuffer {
public:
    void append_many(const std::vector<int>& items) {
        std::vector<int> staged;
        {
            std::lock_guard lk{mu_};
            staged = data_;              // 锁内只拷贝当前值
        }
        for (int v : items) {
            if (v < 0) throw std::invalid_argument{"negative item"};
            staged.push_back(v);         // 可能抛 bad_alloc，但此刻没有持锁
        }
        std::lock_guard lk{mu_};
        data_.swap(staged);              // swap 是 noexcept：临界区内不会失败
    }

private:
    std::mutex mu_;
    std::vector<int> data_;
};
```

这个写法买到的是**异常安全**，不是**并发正确**：`staged` 是从锁内拷出的快照，如果别的线程在锁外这段时间里改过 `data_`，`swap` 会把这些修改整个覆盖掉——丢更新，而且不会有任何报错。它只适合"写者唯一、读者多个"的场景；多写者要么在锁内完成修改（接受更长的临界区），要么把数据做成写时复制的不可变快照。

另外两条：析构函数不要抛（否则 `noexcept` 直接 `std::terminate`）；无锁代码里唯一会抛的地方通常是分配节点，把它放到 CAS 循环之外。

## 静态初始化顺序

不同翻译单元里的全局对象，其动态初始化顺序**未指定**。如果 A 的构造函数用了 B 的全局对象，而 B 还没构造，你拿到的是全零内存——这类 bug 偶发、与链接顺序相关、换编译器就变。

```cpp
#include <string>
#include <vector>

// 常量初始化：编译期求值，不参与动态初始化，顺序问题与它无关。
constinit int g_max_workers = 8;

// 需要运行时构造的全局状态：放进函数内静态变量，首次调用才初始化。
// C++11 起这种初始化是线程安全的，并发调用会阻塞到初始化完成。
const std::vector<std::string>& service_names() {
    static const std::vector<std::string> names{"auth", "billing", "search"};
    return names;
}
```

`constinit`（C++20）的价值是**编译期报错**：如果你以为某个全局是常量初始化的，实际上它需要动态初始化，编译器会直接告诉你，而不是留到运行时偶发。

::: danger 不要靠“初始化顺序碰巧对”上线
`-fno-threadsafe-statics` 会关掉函数内静态变量的线程安全初始化，某些嵌入式或性能敏感构建会开它。如果你的代码依赖 magic static 的同步，把这个开关写进构建配置的检查项。
:::

## 信号处理：只有极少数事能做

信号处理函数运行在**被中断线程的栈上**，它可能在任意指令之间插入，包括某个线程正持有锁、正在 `malloc` 的时刻。因此 POSIX 只允许调用 async-signal-safe 的函数（`write`、`_exit`、`signal` 等），`printf`、`malloc`、`std::mutex::lock`、`std::string` 都不在其中。

```cpp
// POSIX（Linux / WSL2）；Windows 的控制台事件模型不同，不用这套写法
#include <atomic>
#include <csignal>
#include <unistd.h>

namespace {
std::atomic<bool> g_stop{false};
int g_wake[2]{-1, -1};
}

extern "C" void on_signal(int) {
    // 只做两件 async-signal-safe 的事：写一个字节唤醒事件循环，置一个无锁标志。
    const char byte = 1;
    [[maybe_unused]] auto written = ::write(g_wake[1], &byte, 1);
    g_stop.store(true, std::memory_order_relaxed);   // lock-free 原子操作是信号安全的
}

int main() {
    if (::pipe(g_wake) != 0) return 1;
    std::signal(SIGINT, on_signal);
    // 主循环用 poll/read 等待 g_wake[0]，被唤醒后检查 g_stop
}
```

两个容易忽略的点：

- `std::atomic_signal_fence` 只约束编译器，不生成硬件屏障；它的用途是让“信号处理函数与同线程主流程之间”的可见性有定义，而不是跨线程同步。
- 标志用 `volatile sig_atomic_t` 是 C 时代的写法；C++ 里用 lock-free 的 `std::atomic` 更清楚，但要确认 `is_lock_free()` 为真——带锁的原子操作在信号处理函数里会死锁。

## 排查清单

| 现象 | 先查什么 | 工具 |
| --- | --- | --- |
| 结果偶发不对、无法复现 | 是否存在无 hb 保护的共享写 | TSan（Linux/WSL2）、代码审查 |
| 偶发挂死、栈停在 `pthread_mutex_lock` | 锁获取顺序、持锁回调 | TSan 的 lock-order-inversion、`gdb` 的 `thread apply all bt` |
| CPU 100% 但吞吐为 0 | CAS 重试次数、退避策略 | 计数器插桩、`perf top` |
| 只有多线程才崩、单线程正常 | 静态初始化、线程启动时的可见性 | 链接顺序检查、`constinit` |
| CTRL+C 后进程卡住 | 信号处理函数里做了非 async-signal-safe 的事 | `strace`、代码审查 |
| 吞吐不随核数增长 | 伪共享、单一热点原子变量 | `perf c2c`（Linux）、VTune（Windows） |

按这个顺序做，比“先加 `volatile` 试试”有效得多：前两行是正确性问题，后四行才是性能与平台问题。

## 小结

1. 数据竞争是四条同时成立，其中“没有 happens-before”是你能改的那条；它不是“偶尔读到旧值”，而是 UB。
2. TSan 报告要读两侧的栈、冲突对象与线程创建点；它不检查内存序，也不保证覆盖所有交错。
3. 死锁用 `scoped_lock` 或锁层级打破循环等待；持锁调用回调是最常见的顺序反转入口。
4. 异常安全靠“锁外准备、锁内 `noexcept` 交换”（后者只在单写者时成立）；静态初始化靠 `constinit` 与函数内静态变量。
5. 信号处理函数里只用 async-signal-safe 调用与 lock-free 原子；其余一律转交给事件循环。
