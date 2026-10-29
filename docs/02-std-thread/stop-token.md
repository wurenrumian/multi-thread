---
title: 停止令牌与合作式取消
description: stop_source、stop_token、stop_callback 的协作模型、回调中的死锁风险、取消延迟的测量，以及一个可运行的 jthread 关闭示例。
---

# 停止令牌与合作式取消

<span class="chapter-meta">02 / STD THREAD · 约 12 分钟</span>

C++ 没有"杀死一个线程"的合法手段，`std::stop_token` 是标准给出的唯一答案，而它的本质是**一个共享的布尔标志加上一套回调机制**：请求方说"请停"，工作线程在**自己的检查点**上看到并决定怎么退出。这带来两个必须接受的现实：取消是合作式的，所以线程不配合就永远停不下来；取消有延迟，延迟等于"从请求到下一个检查点"的时间。理解这两点，比记住 API 重要得多。

## 三个角色

```mermaid
flowchart LR
  J["std::jthread"] -->|"内部持有"| S["stop_source<br/>（唯一的请求方）"]
  M["主线程或其它线程"] -->|"request_stop()"| S
  S -->|"get_token()"| T1["stop_token<br/>（可拷贝，只读）"]
  S -->|"get_token()"| T2["stop_token"]
  T1 --> W["工作线程：<br/>在检查点查询 stop_requested()"]
  T2 --> C["stop_callback<br/>（请求发生时被调用）"]
```

- **`stop_source`** 是请求方。`request_stop()` 返回 `bool`：只有第一次调用返回 `true`，之后的调用是空操作。它持有共享状态的强引用。
- **`stop_token`** 是可拷贝、只读的观察者。`stop_requested()` 查询是否已请求停止；`stop_possible()` 表示"将来是否可能被请求"——默认构造的 token 返回 `false`，所以可以把它设计成可选参数：调用方不关心取消时，传一个默认 token 即可。
- **`stop_callback`** 把一个可调用对象注册到令牌上。请求发生时，回调**在调用 `request_stop()` 的那个线程上同步执行**；如果注册时已经请求过，回调**在构造线程上立即执行**。

`stop_callback` 的析构有一个重要保证：**如果回调正在另一个线程上执行，析构会等它结束**。这避免了回调访问已销毁的捕获对象，但也意味着"回调不返回，析构就不返回"。

## 基本用法

```cpp
#include <chrono>
#include <cstdio>
#include <stop_token>
#include <thread>

void worker(std::stop_token st) {
  int i = 0;
  while (!st.stop_requested()) {
    // ... 一小段工作 ...
    ++i;
  }
  std::printf("worker stopped after %d iterations\n", i);
}

int main() {
  std::stop_source src;
  std::stop_token st = src.get_token();
  std::printf("stop_possible=%d requested=%d\n", st.stop_possible(), st.stop_requested());

  std::thread t(worker, st);          // token 按值拷贝给线程
  std::this_thread::sleep_for(std::chrono::milliseconds(10));

  const bool first = src.request_stop();
  const bool second = src.request_stop();
  std::printf("first=%d second=%d\n", first, second);   // 1 0

  t.join();
}
```

注意 `stop_token` 是按值传的：它是一个轻量的共享状态句柄，拷贝不会复制标志。

## jthread 的自动停止

`std::jthread` 内部持有一个 `stop_source`，构造时如果可调用对象的第一个参数能接受 `std::stop_token`，就自动注入。析构顺序是 `request_stop()` → `join()`。

```cpp
#include <chrono>
#include <cstdio>
#include <stop_token>
#include <thread>

int main() {
  std::jthread worker([](std::stop_token st) {
    int tick = 0;
    while (!st.stop_requested()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      ++tick;
    }
    std::printf("exit after %d ticks\n", tick);
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(22));
  worker.request_stop();     // 也可以省略：析构会自动请求
}
```

`jthread` 的自动停止只解决"谁来发请求"，不解决"线程怎么响应"。如果线程函数不看令牌，析构照样会一直等——`jthread` 不是 `pthread_cancel`。

## stop_callback：把"请求"变成"唤醒"

后台线程往往睡在条件变量上，而 `stop_requested()` 不会自己唤醒它。`stop_callback` 就是桥：

```cpp
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <queue>
#include <stop_token>
#include <thread>

class Logger {
 public:
  ~Logger() { stop(); }

  void start() {
    worker_ = std::jthread([this](std::stop_token st) { run(st); });
  }

  void push(int v) {
    {
      std::lock_guard lock(mu_);
      q_.push(v);
    }
    cv_.notify_one();
  }

  void stop() {
    worker_.request_stop();                   // 触发 stop_callback → notify_all
    if (worker_.joinable()) worker_.join();
  }

 private:
  void run(std::stop_token st) {
    // 回调在 request_stop() 的线程上执行：只做最轻的唤醒
    std::stop_callback wake(st, [this] { cv_.notify_all(); });

    for (;;) {
      int v = 0;
      {
        std::unique_lock lock(mu_);
        cv_.wait(lock, [&] { return st.stop_requested() || !q_.empty(); });
        if (q_.empty()) break;               // 已请求停止且排空
        v = q_.front();
        q_.pop();
      }
      std::printf("log %d\n", v);
    }
  }

  std::mutex mu_;
  std::condition_variable cv_;
  std::queue<int> q_;
  std::jthread worker_;
};

int main() {
  Logger lg;
  lg.start();
  for (int i = 0; i < 5; ++i) lg.push(i);
  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  lg.stop();
}
```

这里 `stop()` 先 `request_stop()` 再 `join()`。顺序不能反：`jthread` 只在**析构**时自动请求，手动 `join()` 会一直等一个没人叫醒的等待者——这一类关闭顺序错误在真实项目里非常常见，表现是程序"退出时卡住"。

这个例子正好说明 `stop_callback` 的价值：它把"停止请求"翻译成"唤醒等待者"，而工作线程的退出条件仍然是一个普通谓词。

## 回调里的死锁

`stop_callback` 在 `request_stop()` 的调用线程上**同步**执行，这条规则制造了三种死锁：

```cpp
#include <chrono>
#include <mutex>
#include <stop_token>
#include <thread>

std::mutex g_mu;
std::jthread g_worker;

void init() {
  g_worker = std::jthread([](std::stop_token st) {
    std::stop_callback cb(st, [] {
      std::lock_guard lock(g_mu);   // 在 request_stop() 的线程上执行
    });
    while (!st.stop_requested()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  });
}

void shutdown() {
  std::lock_guard lock(g_mu);   // 持有 g_mu
  g_worker.request_stop();      // 回调在本线程执行 → 再次 lock(g_mu) → 自死锁
}
```

三条规则，记住就不会踩：

1. **回调里不取任何可能被请求方持有的锁。** 上面的 `shutdown()` 是先锁状态再置停止标志的常见写法，而回调里的 `lock(g_mu)` 直接把线程锁死。修法有两个：把 `request_stop()` 移到锁外，或者让回调只做 `notify_all()` 而不取锁。
2. **回调里只做"通知"级别的轻活**：`notify_all`、置一个原子标志、写一个 event。不要 `join`、不要 IO、不要日志、不要分配。
3. **不要在回调里 `join` 一个正要停止的线程。** 如果 `request_stop()` 由该线程自己调用（自停），回调就运行在它自己的栈上，此时 `join()` 是"自己等自己"：标准会抛 `std::system_error`（`resource_deadlock_would_occur`），某些实现上直接挂住。更一般地，回调里任何"等待别的事件"的操作都可能和请求方形成环。

还有一个反向的坑：**`stop_callback` 的析构会等待正在执行的回调结束**。如果你的回调卡在某个锁上，而持锁线程正在等这个 `stop_callback` 析构，就形成了环。

## 令牌的生命周期

`stop_token` 是对共享停止状态（stop-state）的**弱引用**，`stop_source` 持有强引用。这决定了两个容易忽略的行为：

- 只要还有一个 `stop_source` 活着，`stop_possible()` 就返回 `true`（即使尚未请求停止），可以放心把 token 交给工作线程。
- **所有 `stop_source` 销毁之后，停止状态随之销毁**，此后 `stop_possible()` 变成 `false`。默认构造的 `stop_token` 同样返回 `false`。

实践含义只有一句：**不要让 `stop_token` 活得比 `stop_source` 更久**。`jthread` 内部持有 source，所以把它的 token 交给别的线程是安全的，前提是 `jthread` 对象本身还活着。

## 轮询还是回调

| 方式 | 优点 | 缺点 | 适合 |
| --- | --- | --- | --- |
| 轮询 `stop_requested()` | 简单、无锁、无回调 | 有延迟，取决于检查间隔 | 循环体本来就有自然检查点 |
| `stop_callback` | 立即唤醒阻塞中的等待 | 在请求方线程上执行，必须极短 | 线程睡在条件变量或信号量上 |

大多数真实线程两者都要：**用回调唤醒，用轮询决定何时退出**。只做回调不做轮询，线程醒来后不知道该怎么办；只做轮询不做回调，睡着的线程永远等不到下一次检查。

## 停止路径上的清理

取消是"请求"，不是"保证"。如果把清理写成 `if (st.stop_requested()) { cleanup(); }`，那么线程因为异常或正常结束而退出时，清理就被跳过了。**清理一律交给析构函数或 scope guard**，让它在所有退出路径上执行；停止令牌只负责让循环早点结束。

## 取消延迟

取消的延迟 = "请求发生"到"线程执行完最后一个检查点并退出"的时间。本机测量（i7-13650HX，clang 22 `-O2`）：

| 工作线程的等待方式 | 停止请求 → 线程记录退出时刻 |
| --- | --- |
| `cv.wait(lock, token, pred)`（可停止等待） | 约 35 µs |
| `sleep_for` 轮询 `stop_requested()`（睡眠周期几十微秒） | 约 37 µs |
| `sleep_for` 轮询 `stop_requested()`（周期写成 1 ms） | 约 8 ms——`sleep_for(1ms)` 在 Windows 上实际睡 15.6 ms |
| 忙等轮询（烧满一个核） | 约 5.8 µs |

```cpp
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <stop_token>
#include <thread>

int main() {
  std::mutex mu;
  std::condition_variable_any cv;
  bool closed = false;
  std::chrono::steady_clock::time_point woke;

  std::jthread t([&](std::stop_token st) {
    std::unique_lock lock(mu);
    // 令牌被请求时，这个 wait 会自己醒来，不需要别人 notify
    cv.wait(lock, st, [&] { return closed; });
    woke = std::chrono::steady_clock::now();
  });

  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  const auto req = std::chrono::steady_clock::now();
  t.request_stop();
  t.join();
  std::printf("wake-to-exit: %.1f us\n",
              std::chrono::duration<double, std::micro>(woke - req).count());
}
```

三个数字读法不同：

- **35 µs 是"线程在睡觉"时的唤醒延迟**，由调度器决定，和原语无关。
- **轮询的平均延迟约半个睡眠周期，最坏接近一个周期**。周期取几十微秒时就是 37 µs 这个量级；如果周期写成 1 ms，别按"平均 0.5 ms"估算——`sleep_for(1ms)` 在 Windows 上实际要睡 15.6 ms（见[成本模型](/01-foundations/cost-model)），平均检出延迟也随之变成毫秒级。**平均值会骗人，取消延迟要看最坏值。**
- **忙等 5.8 µs 换来的是一整颗核**，只适合隔离核上的低延迟线程。

如果线程正在做一段 10 ms 的计算，那么无论用哪种等待方式，取消延迟都至少 10 ms。**检查点的密度决定了取消延迟的上界**，这是设计阶段就要算的账。

还有一个常被忽略的成本在请求方：`request_stop()` 要**同步执行所有已注册的回调**，回调越多、越慢，调用 `request_stop()` 的线程就被阻塞得越久。所以回调应当注册在真正需要它的地方，用完即走——`stop_callback` 是 RAII 对象，离开作用域就自动注销。

## 一个可靠的取消协议

- 每个可能长时间阻塞的点，都换成可停止版本：`condition_variable_any::wait(lock, token, pred)`、`semaphore::try_acquire_for` 循环、或显式检查 `stop_requested()`。
- 停止的发起顺序固定为：**置停止标志 → `request_stop()` → `join()`**。不要 `detach`。
- 回调只做唤醒；真正的清理在工作线程退出路径上做。
- 无法中断的第三方调用（阻塞 `read`、同步 RPC）必须配超时，否则取消延迟不可控。
- 记录并测试"最坏取消延迟"，而不是平均值。

## 小结

- 取消是合作式的：令牌只是请求，线程必须在检查点上主动退出。
- `stop_source` 是唯一的请求方，`stop_token` 可拷贝只读，`request_stop()` 只有第一次返回 `true`。
- `jthread` 在析构时自动 `request_stop()` + `join()`；手动 `join()` 前必须自己请求停止，否则会等一个没人叫醒的等待者。
- `stop_callback` 在调用 `request_stop()` 的线程上同步执行，析构会等回调结束，所以回调必须又短又不取锁。
- 取消延迟由检查点密度和调度器决定：睡眠中的线程约几十微秒；轮询约半个睡眠周期，但 Windows 上 `sleep_for(1ms)` 实际睡 15.6 ms，要按真实周期算；忙等最快，代价是烧掉一颗核。
