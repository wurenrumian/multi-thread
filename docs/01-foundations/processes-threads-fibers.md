---
title: 进程、线程、纤程与协程
description: 地址空间如何划分共享与私有状态，内核线程、用户态纤程、C++20 协程的切换各保存什么，以及各自的适用边界。
---

# 进程、线程、纤程与协程

<span class="chapter-meta">01 / FOUNDATIONS · 约 16 分钟</span>

结论先说：**进程提供隔离，线程提供调度，纤程和协程把“切换”从内核手里拿回用户态**。这四种执行流的差别不在于“能不能并发”，而在于三件事——谁保存上下文、谁决定下一个执行谁、切换要不要进内核。搞清这三点，你就能判断一段代码该用线程池、事件循环还是协程，而不是看哪个词更时髦。

## 一、一个进程里有什么

同一进程里的所有线程共享一个地址空间，但各自拥有一块栈和一组寄存器：

```text
进程 = 一个地址空间 + 一组句柄/描述符 + 一份权限
┌──────────────────────────────────────────────────────────┐
│  .text   代码            只读，所有线程共享                │
│  .data  全局/静态变量     可写，所有线程共享（要同步）        │
│  heap   malloc/new      所有线程共享（分配器内部有锁/arena） │
│  共享库、mmap 的文件页    所有线程共享                      │
├──────────────────────────────────────────────────────────┤
│  线程 1          线程 2          线程 3                    │
│  ┌──────────┐   ┌──────────┐   ┌──────────┐               │
│  │ 栈 1 MiB │   │ 栈 1 MiB │   │ 栈 1 MiB │  ← 各自独立    │
│  │ TLS 块   │   │ TLS 块   │   │ TLS 块   │               │
│  │ 寄存器组 │   │ 寄存器组 │   │ 寄存器组 │               │
│  └──────────┘   └──────────┘   └──────────┘               │
└──────────────────────────────────────────────────────────┘
```

注意“1 MiB”是**保留**（reserve）的虚拟地址，不是立刻占用的物理内存；页在第一次碰到时才提交。这解释了为什么 2000 个线程在 64 位进程里不会立刻把内存吃光，却会让提交量、页表和工作集慢慢涨上去。

## 二、共享什么，私有什么

| 状态 | 归属 | 说明与代价 |
| --- | --- | --- |
| 代码段、只读常量 | 进程共享 | 随便读，不需要同步 |
| 全局变量、静态变量 | 进程共享 | 写就要同步，这是数据竞争的主要来源 |
| 堆（`malloc`/`new`） | 进程共享 | 分配器内部有锁或 per-thread arena，跨线程释放可能跨 arena |
| 栈、栈上的局部变量 | 线程私有 | 默认保留 1 MiB（Windows）/ 8 MiB（Linux pthread） |
| 寄存器、程序计数器、栈指针 | 线程私有 | 切换时由内核保存与恢复 |
| `thread_local` 变量 | 线程私有 | 每线程一份，按线程构造/析构，线程池里会残留 |
| `errno` | 线程私有 | 所以它被实现成宏或函数，而不是全局变量 |
| 文件描述符表、当前工作目录 | 进程共享 | 一个线程 `close`，所有线程都受影响 |
| 信号处理函数 | 进程共享 | 信号可能被投递到任意线程；信号掩码是线程私有的 |
| 地址空间、页表 | 进程私有 | 换进程要换页表，这是进程切换比线程切换贵的原因 |

::: warning 常见陷阱
把“线程共享堆”理解成“多线程分配很便宜”。堆是共享的，但分配器必须保证线程安全：glibc 早年的全局 arena 锁、Windows 堆的临界区，都会在分配频繁时变成热点。分配器的选择见[内存分配器](/05-infra-libs/allocators)。
:::

## 三、切换的时候到底保存了什么

一次内核线程切换的完整路径：

1. 触发：时间片用完（时钟中断）、主动阻塞（`mutex`、条件变量、同步 IO）、或被更高优先级的线程抢占。
2. 陷入内核：从用户栈切到该线程的内核栈，硬件保存最基本的返回现场。
3. 调度器选下一个线程：按优先级、就绪队列、亲和性、理想处理器决定。
4. 保存当前线程的上下文，恢复目标线程的上下文。
5. 返回用户态，从目标线程上次停下的 `RIP` 继续执行。

第 4 步“上下文”的具体内容是：

- 通用寄存器，包括栈指针 `RSP`、指令指针 `RIP`、标志寄存器 `RFLAGS`；
- 浮点/SIMD 状态（x87、SSE，AVX 的 `YMM`，AVX-512 的 `ZMM`）——通常按需或惰性保存，因为保存 2 KB 的 ZMM 状态很贵；
- 线程局部存储的基址（Windows 上在 TEB 里，Linux 上用 `FS` 段基址）；
- 内核栈指针、调度统计、优先级、亲和性掩码；
- 如果是**进程**切换，还要换页表基址（`CR3`），并处理 TLB。

**没有保存的**：L1/L2 缓存、TLB 条目、分支预测器状态。这些不跟着线程走，切换后新线程面对的是别人留下的缓存内容。**这才是切换真正贵的部分**——不是那几十条寄存器保存指令，而是切换之后的一串缓存未命中和 TLB 未命中。这也解释了为什么“绑核 + 减少线程迁移”能显著改善尾延迟。

## 四、三种执行流：内核线程、纤程、协程

| 维度 | 内核线程 | 用户态纤程 / 有栈协程 | C++20 协程（无栈） |
| --- | --- | --- | --- |
| 谁决定下一个执行谁 | 内核调度器 | 程序自己（`SwitchToFiber`、库的调度循环） | 程序自己（`resume`/awaiter） |
| 切换是否进内核 | 是 | 否 | 否 |
| 保存什么 | 全部寄存器 + 内核栈 + TLS 基址（跨进程还要页表） | 被调用者保存寄存器 + 栈指针，整个栈留在原处 | 协程帧（通常在堆上）+ 少量寄存器 |
| 切换成本量级 | 0.3–2 µs | 10–30 ns（本机实测 24 ns） | 几 ns 到几十 ns，取决于帧分配与恢复路径 |
| 能否利用多核 | 能 | 不能，全在同一个 OS 线程上 | 不能，全在同一个 OS 线程上 |
| 栈 | 固定保留 1–8 MiB | 创建时指定，固定大小 | 帧按需分配，可以很小 |
| 一个执行流阻塞会怎样 | 只阻塞自己 | 阻塞整个 OS 线程 | 阻塞整个线程，除非 awaiter 真的挂起 |
| 典型用途 | 并行计算、阻塞 IO、需要内核参与的等待 | 游戏引擎、老式网络库、协程库 | 异步 IO、生成器、状态机 |

一句话总结这张表：**线程贵在内核，纤程贵在不能并行，协程贵在生态和调试**。

## 五、最小示例：同一份数据，三种地址

下面这段程序在三个线程里各做 1000 次自增，分别作用在一个共享变量和一个 `thread_local` 变量上，并把三者的地址打出来。

```cpp
// shared_vs_tls.cpp — clang++ -std=c++23 -O2 shared_vs_tls.cpp -o svt.exe
#include <atomic>
#include <cstdio>
#include <functional>
#include <thread>
#include <vector>

namespace {

std::atomic<int> shared_total{0};  // 进程地址空间里只有一份
thread_local int tls_slot = 0;     // 每个线程各有一份

void worker(int index) {
    int stack_local = index;  // 线程自己的栈

    for (int i = 0; i < 1000; ++i) {
        ++tls_slot;
        shared_total.fetch_add(1, std::memory_order_relaxed);
    }

    // 一行输出一次写完，避免多线程 printf 交错
    std::printf(
        "thread %d  id=%zu  shared=%p  tls=%p  stack=%p  tls_slot=%d\n", index,
        std::hash<std::thread::id>{}(std::this_thread::get_id()),
        static_cast<const void*>(&shared_total), static_cast<const void*>(&tls_slot),
        static_cast<const void*>(&stack_local), tls_slot);
}

}  // namespace

int main() {
    std::vector<std::thread> pool;
    for (int i = 0; i < 3; ++i) {
        pool.emplace_back(worker, i);
    }
    for (auto& t : pool) {
        t.join();
    }
    std::printf("shared_total=%d  main tls_slot=%d\n", shared_total.load(), tls_slot);
    return 0;
}
```

本机输出（地址每次运行都不同，形态不变）：

```text
thread 2  id=28784  shared=00007FF6B0F17074  tls=00000264207EACD8  stack=000000832E5FFEA4  tls_slot=1000
thread 1  id=24324  shared=00007FF6B0F17074  tls=00000264207EAA08  stack=000000832E4FF774  tls_slot=1000
thread 0  id=29944  shared=00007FF6B0F17074  tls=00000264207EAE28  stack=000000832E3FF9E4  tls_slot=1000
shared_total=3000  main tls_slot=0
```

三行输出说明三件事：

- `shared` 三行完全相同——全局变量在进程地址空间里只有一份，三个线程写的是同一块内存，所以必须用 `std::atomic` 或锁。
- `tls` 三行各不相同，且每个线程都从 0 累加到 1000，最后 `main` 的 `tls_slot` 仍是 0——`thread_local` 是每线程独立初始化和累加的。
- `stack` 三行相差约 1 MiB（`...5FFEA4`、`...4FF774`、`...3FF9E4`），正好是默认栈保留大小，说明每个线程的栈是地址空间里切出来的一块独立区域。

## 六、纤程：把切换权拿回用户态

Windows 的 Fiber 是最直白的用户态执行流演示：`ConvertThreadToFiber` 把当前线程变成纤程，`CreateFiber` 造一个带自己栈的纤程，`SwitchToFiber` 在它们之间切换——全程不经过调度器。

```cpp
// fiber_switch.cpp — 仅 Windows；clang++ -std=c++23 -O2 fiber_switch.cpp -o fiber.exe
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <chrono>
#include <cstdint>
#include <cstdio>

namespace {

using clock_type = std::chrono::steady_clock;

LPVOID main_fiber = nullptr;
LPVOID worker_fiber = nullptr;
std::uint64_t handoffs = 0;

void CALLBACK worker_entry(void*) {
    for (;;) {
        ++handoffs;
        SwitchToFiber(main_fiber);  // 立刻切回 main 所在的纤程
    }
}

}  // namespace

int main() {
    main_fiber = ConvertThreadToFiber(nullptr);
    if (main_fiber == nullptr) {
        std::printf("ConvertThreadToFiber failed: %lu\n", GetLastError());
        return 1;
    }
    worker_fiber = CreateFiber(0, worker_entry, nullptr);
    if (worker_fiber == nullptr) {
        std::printf("CreateFiber failed: %lu\n", GetLastError());
        ConvertFiberToThread();
        return 1;
    }

    constexpr std::uint64_t kRounds = 1'000'000;
    const auto t0 = clock_type::now();
    for (std::uint64_t i = 0; i < kRounds; ++i) {
        SwitchToFiber(worker_fiber);  // 进 worker，worker 立刻切回来
    }
    const auto d = clock_type::now() - t0;
    const double ns = std::chrono::duration<double, std::nano>(d).count();
    std::printf("fiber switch %6.2f ns/switch (%llu handoffs, same OS thread)\n",
                ns / static_cast<double>(2 * kRounds),
                static_cast<unsigned long long>(handoffs));

    DeleteFiber(worker_fiber);
    ConvertFiberToThread();
    return 0;
}
```

```text
fiber switch  24.18 ns/switch (1000000 handoffs, same OS thread)
```

24 ns 一次，比内核线程切换便宜一到两个数量级，因为整个切换就是保存几个被调用者保存寄存器、换一下栈指针——没有特权级切换，没有调度器，没有 TLB 影响（两个纤程共享同一个地址空间）。

代价同样明确：

- **不能并行**。两个纤程在同一个 OS 线程上轮流跑，第二颗核完全没用上。
- **一个纤程阻塞就全停**。在纤程里调用同步 `read`/`fgets`，整个线程被内核挂起，所有纤程一起停摆。这是“用户态调度 + 阻塞 API”组合的经典事故。
- **栈要自己管**。每个纤程固定一块栈，栈溢出不会友好地报错，直接踩坏邻居。

Linux 上的对应物是 `ucontext`（已废弃）、Boost.Context 或自己写汇编的上下文切换；机制相同，都是“用户态保存寄存器 + 换栈”。

## 七、C++20 协程的边界

这一节只讲边界，不展开 API——`promise_type`、`awaiter`、`co_await` 的写法属于库作者的事，教程见[标准库并发设施](/02-std-thread/)。

- **协程是编译器生成的状态机**。函数体被切成若干段，每个 `co_await` 是一个可能交还控制权的点。局部变量被搬进一个“协程帧”，通常一次堆分配（编译器可以优化掉，但不是保证）。
- **标准只规定语言机制，不规定调度器**。谁在什么时候 `resume` 一个挂起的协程，完全由库决定：Asio 用 `io_context`，cppcoro 用线程池，你也可以手写一个单线程循环。所以“用协程”不等于“并行了”。
- **挂起的是协程，不是线程**。一个线程上可以挂起成千上万个协程，但任何时刻只有一个在跑。协程让“等待”变成一次函数调用级别的操作，而不是一次内核切换。
- **无栈协程不能在中途切到别的函数再切回来**（除了 `co_await` 点）。把一个用线程栈写的深度递归逻辑改写成协程，往往要重写控制流。
- **协程不解决数据竞争**。同一线程上的协程天然串行，但只要它们被跨线程 `resume`，共享状态照样要同步。
- **协程不是免费的**。一次帧分配通常几十纳秒，恢复路径上还有一层间接调用；它比线程便宜两三个数量级，但比一次普通函数调用贵。

::: tip 实践建议
选型时按“阻塞来源”决定，而不是按流行度：等待来自操作系统（IO、锁、sleep）→ 线程或事件循环；等待来自你自己的状态机（协议解析、重试、超时）→ 协程更合适；纯计算 → 线程池/任务库 + 可能的 SIMD。判据在[什么时候不该开线程](./when-not-to-thread)。
:::

## 八、进程间通信一句带过

进程之间没有共享地址空间，通信只能经过内核：管道、socket、共享内存（`CreateFileMapping` / `shm_open`）。共享内存是最快的形式，但仍然需要跨进程的同步原语，而 C++ 标准没有提供进程间互斥量。具体机制属于 IO 与网络部分，这里只需要记住：**进程隔离的代价是一次内存拷贝或一次系统调用**。

## 九、陷阱清单

1. `detach` 之后线程继续访问局部变量或 `this`，对象先析构——悬垂引用，未定义行为。
2. 在纤程里调用同步阻塞 API，整个线程停摆，比线程模型的故障面更大。
3. `thread_local` 在长生命周期的线程池里残留上一批任务的脏状态（展开见[标准库并发设施](/02-std-thread/)）。
4. 线程栈只有 1 MiB，深递归或 `int buf[1<<20]` 会直接爆栈；爆栈的表现是访问违例，不是“栈溢出”异常。
5. 协程帧泄漏：`co_await` 之后再也没人 `resume` 或销毁，帧就一直挂着；这类问题在 profiler 里表现为内存缓慢增长。
6. 把 `std::thread::hardware_concurrency()` 当物理核数用——它返回的是逻辑核数（本机 20）。

## 十、怎么验证

- 看线程栈：Windows 用 Process Explorer 或 WinDbg 的 `!threads`，Linux 用 `/proc/<pid>/task/*/stat` 与 `pstack`。
- 看默认栈大小：`dumpbin /headers your.exe` 里的 “stack reserve size”，Windows 默认 1 MiB。
- 自己测切换成本：把本页的纤程程序与[成本模型](./cost-model)里的线程交接程序放在同一台机器上跑，两个数字一般差 10–80 倍。这个比值就是“用户态 vs 内核态”的价差。

## 十一、小结

- 进程给隔离，线程给调度，纤程/协程给“用户态可控的切换”。
- 线程之间共享代码、全局变量和堆，私有栈、寄存器与 TLS；共享的东西就是需要同步的东西。
- 内核切换保存寄存器、内核栈、TLS 基址，**不保存缓存和 TLB**，所以切换的真实成本是之后的冷启动。
- 纤程切换本机 24 ns，但换不来并行；协程是语言层的状态机，标准不管调度。
- 下一步：把“贵多少”落到具体数字上——[并发的成本模型](./cost-model)。
