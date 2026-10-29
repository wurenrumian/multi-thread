---
title: std::thread 与 jthread
description: 线程对象的三种状态、join 与 detach 的真实风险、异常安全收尾、参数传递规则，以及 jthread 的自动 join 与停止请求。
---

# std::thread 与 jthread

<span class="chapter-meta">02 / STD THREAD · 约 14 分钟</span>

`std::thread` 是一个裸句柄：它只负责把函数放到新线程上跑起来，不负责收尾、不负责传播异常、也不负责告诉你它什么时候结束。**一个仍然 joinable 的 `std::thread` 在析构时会调用 `std::terminate`**，这是标准库给你的唯一"保护"。因此现代 C++ 的默认选择是 `std::jthread`：析构时先请求停止，再 `join`。这一页讲清楚线程对象的生命周期、参数怎么传、异常路径怎么收尾，以及 `detach` 到底危险在哪。

## 一个线程对象只有三种状态

```mermaid
stateDiagram-v2
  state "已收尾（不可 join）" as Dead
  state "joinable" as Joinable
  state "已分离" as Detached
  [*] --> Dead: 默认构造 / 移动后
  [*] --> Joinable: thread(f, args...)
  Joinable --> Dead: join()
  Joinable --> Detached: detach()
  Joinable --> [*]: 析构且仍 joinable 会 terminate
  Detached --> [*]: 线程结束时自动回收
  Dead --> [*]
```

三条规则覆盖了全部状态迁移：

1. `joinable()` 为真的对象，析构就是 `std::terminate`，没有商量余地。
2. `join()` 只能调用一次，第二次抛 `std::system_error`（`invalid_argument`）；线程 `join` 自己抛 `resource_deadlock_would_occur`。
3. `detach()` 之后对象不再 joinable，你也就永久失去了"等它结束"和"知道它出错"的能力。

`join()` 不只是等：它与线程函数的返回之间建立同步关系，线程里写过的所有内存，`join` 返回后都可见。这是"线程结束时把结果交回去"的标准做法。

## 最小示例

```cpp
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

void worker(int id, std::string name) {   // 按值：线程存储持有这份拷贝
  std::printf("[%d] %s\n", id, name.c_str());
}

int main() {
  std::vector<std::thread> pool;
  for (int i = 0; i < 4; ++i) {
    pool.emplace_back(worker, i, "w" + std::to_string(i));
  }
  for (auto& t : pool) t.join();   // 每个线程都必须有归宿
}
```

这里 `id` 和 `name` 都被拷贝进各自线程的存储，`main` 里的循环变量怎么变都不影响它们。反过来说，**如果你希望线程修改调用方的变量，就必须显式地说出来**——这就是下一节的内容。

## 参数传递：三条规则

线程构造函数的机制是：**把所有参数按值拷贝（decay-copy）到线程自己的存储里，再以右值的形式交给可调用对象**。理解了这一句，后面全是推论。

| 你想做的事 | 直接写 `t(f, x)` 的结果 | 正确写法 |
| --- | --- | --- |
| 让线程修改外面的变量 | 拷贝一份，改的是副本 | `t(f, std::ref(x))`，并保证 `x` 活过线程 |
| 只读访问大对象 | 拷贝一份，浪费且语义错 | `t(f, std::cref(x))` |
| 转移所有权（`vector`、`unique_ptr`） | 编译错误：不可拷贝 | `t(f, std::move(buf))` |
| 传字符串字面量或 `.c_str()` | 只存了 `const char*`，源对象一销毁就悬垂 | 传 `std::string`，让线程存储持有 |
| 调用成员函数 | `t(&C::run, &obj, args...)` 存的是对象指针 | 确保 `obj` 活过线程，或传值/传 `shared_ptr` |

::: warning 常见陷阱
`std::thread t(f, obj)` 中若 `f` 的形参是 `T&`，标准要求这里必须写 `std::ref(obj)`，否则编译不过——这是好事，它逼你显式表达"我要共享"。真正危险的是形参是 `const T&` 而实参是临时对象：编译通过，运行时悬垂，因为线程只保存了一个引用包装器，临时对象在语句结束时就销毁了。
:::

```cpp
#include <functional>
#include <string>
#include <thread>

void add_one(int& v) { ++v; }
void show(const std::string& s) { (void)s.size(); }

void demo() {
  int x = 0;
  std::thread t(add_one, std::ref(x));   // 不写 std::ref：编译失败
  t.join();
  // x == 1

  // 下面这行能编译，但线程里拿到的 s 已经悬垂
  // std::thread bad(show, std::cref(std::string{"temporary"}));
}
```

## detach 的真实风险

`detach` 让线程在后台自生自灭，看起来很方便，代价是三条：

**对象生命周期失控。** 被 detach 的线程如果捕获了 `this` 或局部变量的引用，宿主对象销毁后它仍在跑，访问的就是已释放内存。这类 bug 在压力测试里常常"复现不了"，因为它取决于调度顺序。

**进程退出时行为不确定。** `main` 返回后，运行时会在某个时刻终止所有线程。被 detach 的线程可能正在写日志、正在析构 `thread_local` 对象、正在持有锁，它会在任意一条指令处被打断；它的 `thread_local` 析构函数甚至可能根本不执行。

**错误无处可去。** 线程函数抛出未捕获异常会直接 `std::terminate`；detach 之后你连"它是不是还活着"都不知道，更无法做限流和背压。大量 detach 的线程还会让线程数随负载无界增长。

| 维度 | `join` | `detach` | `jthread` |
| --- | --- | --- | --- |
| 析构时是否阻塞 | 否（必须先手动 join） | 否 | 是，先请求停止再 join |
| 生命周期 | 明确 | 不可知 | 明确 |
| 能否取消 | 需要自己设计 | 需要自己设计 | `request_stop()` + 检查点 |
| 线程内异常 | 未捕获即 `terminate` | 同左 | 同左 |
| 适用场景 | 有明确汇合点的短任务 | 极少数进程级守护任务 | 默认选择 |

## 异常安全：为什么需要一个守卫

只要在"启动线程"和"join 线程"之间有任何可能抛异常的代码，你就需要 RAII：

```cpp
#include <cstdio>
#include <stdexcept>
#include <thread>
#include <utility>

void risky() { throw std::runtime_error("boom"); }

int main() {
  std::thread t([] { std::puts("worker running"); });
  try {
    risky();          // 抛异常，t 还没 join
  } catch (const std::exception&) {
    t.join();         // 手写 catch 只是把问题挪了个位置
    throw;
  }
  t.join();
}
```

如果 `risky()` 抛出而你没有 catch，栈展开时 `t` 的析构会发现它仍 joinable，直接 `std::terminate`——异常被"吞掉"，程序以最难看的方式退出。标准做法是把线程装进一个析构时 join 的对象：

```cpp
#include <stdexcept>
#include <thread>
#include <utility>

class joining_thread {
 public:
  explicit joining_thread(std::thread t) : t_(std::move(t)) {}
  ~joining_thread() {
    if (t_.joinable()) t_.join();
  }
  joining_thread(joining_thread&&) noexcept = default;
  joining_thread& operator=(joining_thread&&) noexcept = default;
  joining_thread(const joining_thread&) = delete;
  joining_thread& operator=(const joining_thread&) = delete;

 private:
  std::thread t_;
};

void use() {
  joining_thread t{std::thread([] { /* ... */ })};
  throw std::runtime_error("unwind");
  // t 析构时 join，不会 terminate
}
```

`std::jthread` 就是标准库版的 `joining_thread`，还额外带了停止令牌。

## jthread：自动 join 与停止请求

```cpp
#include <chrono>
#include <cstdio>
#include <stop_token>
#include <thread>

int main() {
  std::jthread worker([](std::stop_token st) {
    int tick = 0;
    while (!st.stop_requested()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      ++tick;
    }
    std::printf("worker exit after %d ticks\n", tick);
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  worker.request_stop();   // 协作式：线程自己决定何时退出
  // 离开作用域时 jthread 会再 request_stop 一次，然后 join
}
```

`jthread` 的构造逻辑是：如果可调用对象的第一个参数可以接受 `std::stop_token`，就把内部 `stop_source` 的令牌传进去。析构顺序固定为 `request_stop()` → `join()`。

由此得到两条必须记住的边界：

- **`jthread` 不会让不检查令牌的线程提前结束。** 如果线程函数忽略 `stop_token`、卡在 `read()` 或一个不可中断的等待里，析构仍然会一直等下去。
- **令牌只是"请求"，不是"命令"。** 线程在检查点之间做什么、多久检查一次，决定取消延迟。这部分机制见[停止令牌与合作式取消](./stop-token)。

## 所有权：thread 只能移动

```cpp
#include <thread>
#include <vector>

std::thread make_worker() {
  return std::thread([] { /* ... */ });     // 移动返回，合法
}

void collect() {
  std::vector<std::thread> pool;
  pool.push_back(make_worker());            // 拷贝构造被删除，这里发生移动
  std::thread t = std::move(pool.front());  // 源对象变为不可 join
  t.join();
}
```

`std::thread` 删除了拷贝构造，只保留移动。移动之后源对象不再 joinable，析构安全；**收尾责任随所有权一起转移**。这条规则的实际含义是：把线程放进全局容器、成员变量或回调之前，先回答"退出时谁遍历它并 `join`"。答不上来，就不要转移所有权。还有一个细节：移动赋值的目标如果仍 joinable，会直接 `std::terminate`，所以复用变量前必须先 `join` 或 `detach`。

## `hardware_concurrency()` 的误导性

`std::thread::hardware_concurrency()` 返回的是逻辑处理器数量，**允许返回 0**（无法确定时）。它还有三个它看不见的东西：

- 容器与虚拟机里的 CPU 配额：cgroup 限制 2 核时，它照样返回宿主机的 64。
- 亲和性掩码：进程被绑在 4 个核上，它不知道。
- 大小核异构：20 个逻辑核里有 8 个是 E-core，算力不是线性的。

所以它的正确用法只有一个：**作为"线程数默认值"的上界参考**，并且必须自己兜底 0 的情况。真正决定线程数的是任务类型（CPU 密集还是 IO 密集）和实测吞吐，见[第 01 章的成本模型](/01-foundations/cost-model)与[第 07 章的调度](/07-affinity/)。

## 测量：线程创建到底多贵

```cpp
#include <chrono>
#include <cstdio>
#include <thread>

int main() {
  using clk = std::chrono::steady_clock;
  constexpr int kRounds = 200;

  auto t0 = clk::now();
  for (int i = 0; i < kRounds; ++i) {
    std::thread t([] {});
    t.join();
  }
  auto t1 = clk::now();

  auto t2 = clk::now();
  for (int i = 0; i < kRounds; ++i) {
    std::thread t([] {
      auto until = clk::now() + std::chrono::microseconds(10);
      while (clk::now() < until) {
      }
    });
    t.join();
  }
  auto t3 = clk::now();

  std::printf("empty body  : %6.1f us/op\n",
              std::chrono::duration<double, std::micro>(t1 - t0).count() / kRounds);
  std::printf("10us body   : %6.1f us/op\n",
              std::chrono::duration<double, std::micro>(t3 - t2).count() / kRounds);
}
```

本机一次运行（i7-13650HX，clang 22 `-O2`，Windows）：

```text
empty body  :   90.5 us/op
10us body   :   55.4 us/op
```

两个数字说明两件事。第一，创建加回收一个空线程要**几十微秒**，比一次无竞争 `mutex` 加解锁（纳秒级）贵三到四个数量级。第二，"空线程比干活的线程还慢"不是一条性能规律：第一轮里含着进程冷启动的一次性成本（堆增长、延迟加载、频率爬升），把两轮顺序对调，结论就会反过来。这正是测量要先预热、取多次运行中位数的原因。**量级结论是 50–100 µs，不是精确值**，线程数多、栈更大或开启调试堆时会显著变差。

结论：线程创建绝不能出现在请求处理路径上。这就是线程池存在的理由，见[手写线程池](/09-practice/thread-pool)。

## 小结

- 仍 joinable 的 `std::thread` 析构 = `std::terminate`；`jthread` 析构 = `request_stop` + `join`。
- 线程参数按值拷贝进线程存储，引用必须 `std::ref`，不可拷贝的类型必须 `std::move`；`ref` 不解决生命周期。
- `detach` 放弃了同步、错误传播、取消和线程数控制，除非写进程级守护任务，否则不要用。
- 线程函数里的未捕获异常一律 `terminate`，要传播就用 `promise::set_exception`，见 [future、promise 与 async](./futures)。
- `hardware_concurrency()` 只是逻辑核数，可能为 0，看不见 cgroup、亲和性和大小核。
- 一次线程创建加回收在本机是 50–100 µs 量级，热路径上不可接受。
