---
title: thread_local 与线程局部状态
description: thread_local 的初始化与析构时机、线程池复用导致的脏状态、每线程缓存的收益与内存代价、Windows TLS 的差异，以及显式上下文替代方案。
---

# thread_local 与线程局部状态

<span class="chapter-meta">02 / STD THREAD · 约 12 分钟</span>

`thread_local` 常被当成"线程安全的全局变量"，这是误解。它只是"每个线程各有一份"的存储：不需要锁，是因为根本没有共享，而不是因为它更安全。真正决定它好用还是危险的，是**生命周期绑定在线程上，而不是绑定在任务上**——线程池复用线程时，上一个请求留下的状态会原封不动地留给下一个请求。

## 初始化与析构的时机

| 时机 | 发生什么 |
| --- | --- |
| 线程首次 odr-use 该变量 | 在该线程上初始化；若能被常量初始化，可能提前到线程启动前 |
| 初始化抛异常 | 块作用域：视为未初始化，下次使用时重新尝试；命名空间作用域：动态初始化抛异常直接 `std::terminate` |
| 线程退出 | 逆序析构该线程的所有 `thread_local` 对象 |
| 主线程 | `main` 返回后析构，与静态对象析构**交错进行**，相对顺序未指定 |
| 被 detach 的线程 | 线程自己结束时析构，可能晚于 `main` 返回 |

两个由此产生的坑：

1. **跨翻译单元的顺序不确定。** A 文件里的 `thread_local Logger` 和 B 文件里的 `thread_local Config` 谁先析构，标准没说。如果 `Logger` 的析构函数里用了 `Config`，就可能读到已经析构的对象。
2. **`thread_local` 的析构函数里不要碰全局对象。** 主线程退出时，静态对象和 `thread_local` 对象一起在拆，此时任何"我以为它还在"的全局资源都可能是悬垂的。

```cpp
#include <cstdio>
#include <string>
#include <utility>

struct Tracer {
  std::string name;
  explicit Tracer(std::string n) : name(std::move(n)) { std::printf("+ %s\n", name.c_str()); }
  ~Tracer() { std::printf("- %s\n", name.c_str()); }
};

thread_local Tracer t_outer{"outer"};

void touch() {
  thread_local Tracer t_inner{"inner"};   // 首次执行到这一行才构造
  (void)t_inner;
}

int main() {
  std::puts("main begin");
  std::puts(t_outer.name.c_str());   // 第一次 odr-use，t_outer 此刻才构造
  touch();
  std::puts("main end");
}
```

本机输出：

```text
main begin
+ outer
outer
+ inner
main end
- inner
- outer
```

两个细节值得注意。第一，`+ outer` 出现在 `main begin` **之后**：命名空间作用域的 `thread_local` 也是**首次 odr-use 时才构造**，不是进程启动时就构造。如果整个程序从不访问它，它可能连构造函数都不会执行——"声明了就一定初始化"是错的。第二，析构严格逆序：内层先、外层后。

## 线程池复用：脏状态的来源

```text
线程池线程的生命周期 ─────────────────────────────────────────►
任务 A              [========]
任务 B                        [========]
任务 C                                  [========]
thread_local 对象  ─────────────────────────────────────────► 线程退出才析构
                    ▲ 任务边界没有任何"清洗"动作
```

一个真实形态的错误：

```cpp
#include <stdexcept>

thread_local bool in_handler = false;

void process(int n) {
  if (in_handler) return;      // 防重入
  in_handler = true;
  if (n < 0) throw std::invalid_argument("negative");   // 直接抛出
  // ... 正常处理 ...
  in_handler = false;          // 只有正常路径会复位
}
```

`process(-1)` 抛出异常后，`in_handler` 永久停在 `true`。如果这个线程属于线程池，**后续所有投递到该线程的请求都会被静默丢弃**，而且只在特定线程上复现——排查成本极高。修法是让状态跟着作用域走：

```cpp
#include <stdexcept>

thread_local bool in_handler = false;

class ReentryGuard {
 public:
  ReentryGuard() : prev_(in_handler) { in_handler = true; }
  ~ReentryGuard() { in_handler = prev_; }
  ReentryGuard(const ReentryGuard&) = delete;
  ReentryGuard& operator=(const ReentryGuard&) = delete;
  explicit operator bool() const { return !prev_; }   // prev_ 为 true 说明是重入

 private:
  bool prev_;
};

void process(int n) {
  ReentryGuard guard;
  if (!guard) return;                       // 重入，直接退出
  if (n < 0) throw std::invalid_argument("negative");   // 异常也能复位
  // ... 正常处理 ...
}
```

规则只有一条：**`thread_local` 里的状态必须能在任务边界上被无条件下复位**。做不到这一点，就不要放进 `thread_local`。

## 每线程缓存：收益与代价

`thread_local` 最正当的用途是"每线程的临时缓冲"：避免每次分配、避免锁、避免伪共享。

| 维度 | `thread_local` 缓存 | 全局缓存 + `mutex` |
| --- | --- | --- |
| 访问成本（本机） | 约 0.5 ns/次 | 约 11.5 ns/次（无竞争加解锁） |
| 多线程扩展性 | 线性，无共享点 | 受锁串行化限制 |
| 内存 | 线程数 × 每份大小 | 共享一份 |
| 结果汇总 | 需要额外的合并步骤 | 直接就是最终值 |
| 生命周期 | 跟线程走 | 跟程序走 |

本机测量（单线程 1000 万次自增，`-O2`，函数不可内联）：

```text
global       :  1.48 ns/op
thread_local :  0.51 ns/op
mutex+global : 11.48 ns/op
```

`thread_local` 比普通全局还快一点，差异来自寻址方式与代码布局，不构成选型依据。真正的对比是第三行：**用锁保护全局变量，成本高一个数量级以上**。

代价在内存和合并。每个线程一份 `std::vector<char>` 缓冲，100 个线程 × 64 KB 就是 6.4 MB，而且这些内存在线程退出前不会归还。如果用 `thread_local` 做计数器，最后还要把所有线程的值加起来——这一步的同步成本不能忽略。

还有一个容易忽略的点：`thread_local` 变量的地址在**本线程内**是稳定的，但不同线程的同一个变量地址不同。把 `&t_var` 传出去缓存起来，等于传了一个只对某个线程有效的指针：别的线程解引用它，访问的是自己的 TLS 块（内容完全不同），如果那个线程已经退出，则是已经回收的存储。

## Windows：静态 TLS 与动态 TLS

`thread_local` 在 Windows 上落到两套不同的机制：

| 机制 | 代表 | 访问方式 | 成本 |
| --- | --- | --- | --- |
| 静态 TLS | `thread_local`、`__declspec(thread)` | 链接器分配槽位，代码直接读 TEB 中的 TLS 数组 | 一条寻址指令，接近普通全局变量 |
| 动态 TLS | `TlsAlloc` / `TlsGetValue` / `TlsSetValue` | 运行时按索引查表，函数调用 | 每次访问一次调用 + 索引检查 |

x86-64 上，TEB 的指针在 `%gs:[0x30]`，TLS 数组指针在 `%gs:[0x58]`，所以 `thread_local` 的访问就是"读一次 TEB、按固定偏移取地址"，这也是它和普通全局变量同一量级的原因。

两点边界，点到为止：

- 动态 TLS 的槽位总数有上限（现代 Windows 上是 1088 个），由 `TlsAlloc` 分配、`TlsFree` 归还，槽位泄漏是真实存在的故障模式；`thread_local` 不占这些槽位。
- 历史上 `__declspec(thread)` 不能在运行时 `LoadLibrary` 加载的 DLL 里使用；Vista 之后系统支持了，但跨 DLL 传递 `thread_local` 对象的引用仍然脆弱。这是"不要在接口边界暴露 `thread_local`"的另一个理由。

## 协程与初始化开销

**协程不是线程。** C++20 协程在哪个线程上恢复由调度器决定，但它共享该线程的 `thread_local`。同一个线程上跑一千个协程，它们看到的是同一份 `thread_local`；如果某个协程在 `co_await` 前后跨越了线程，前半段写下的状态在后半段就丢了。**协程的"每任务状态"必须放在协程帧里（也就是普通局部变量），不能放 `thread_local`。** 这条规则在把 `thread_local` 当"协程局部变量"用的时候，会以最难查的方式失败。

**初始化不是免费的。** 需要动态初始化的 `thread_local`（`std::string`、`std::vector`）在每个线程第一次访问时都要执行一次 guard 检查和构造函数，线程数上千时启动成本相当可观；能被常量初始化（`int`、指针）的则没有 guard，访问就是一次寻址。

**不要用它传参。** `thread_local` 是最隐蔽的隐式参数：读代码的人看不到赋值点，测试时必须起线程才能注入，出错时只能靠猜。函数需要什么，就显式传什么。

## 显式上下文：更啰嗦，但可控

当一个线程会执行很多不同任务时，把状态放进一个显式的上下文对象，通常比 `thread_local` 更好：

```cpp
#include <cstdint>
#include <vector>

struct WorkerContext {
  std::vector<char> scratch;                    // 复用缓冲，避免每次分配
  std::uint64_t rng = 0x9e3779b97f4a7c15ULL;    // 每线程随机数状态
  std::uint64_t handled = 0;                    // 统计

  void reset() {                                // 任务边界上调用
    scratch.clear();
    rng = 0x9e3779b97f4a7c15ULL;
  }
};

// 任务显式接收上下文：可测试、可复用、生命周期一目了然
std::uint64_t handle(WorkerContext& ctx, const std::vector<int>& input) {
  ctx.scratch.assign(input.size(), 0);
  for (std::size_t i = 0; i < input.size(); ++i) {
    ctx.rng = ctx.rng * 6364136223846793005ULL + 1442695040888963407ULL;
    ctx.scratch[i] = static_cast<char>(ctx.rng >> 56);
  }
  return ++ctx.handled;
}
```

| 维度 | `thread_local` | 显式 `Context` 参数 |
| --- | --- | --- |
| 调用方需要改签名 | 否 | 是 |
| 脏状态风险 | 高（容易忘记复位） | 低（对象随作用域生灭） |
| 可测试性 | 差（要起线程才能测） | 好（直接构造一个） |
| 生命周期控制 | 跟线程 | 跟作用域 |
| 适合 | 日志 sink、arena、线程固有属性 | 任务级缓存、可重入状态 |

判断标准很简单：**这个状态属于"线程"还是属于"任务"？** 属于线程的（比如线程名、绑核信息、每线程 arena）用 `thread_local`；属于任务的（临时缓冲、解析状态、事务标志）用显式上下文。

## 小结

- `thread_local` 是"每线程一份"，不共享所以不加锁；它不是线程安全的同义词，也不是"更快"的同义词。
- 首次使用时初始化，线程退出时逆序析构；主线程的析构与静态对象交错，跨翻译单元顺序不确定。
- 线程池复用线程时，`thread_local` 会跨任务残留；状态必须能在任务边界无条件复位，异常路径也不例外。
- 每线程缓存的访问成本约 0.5 ns，比"锁 + 全局"低一个数量级以上，代价是内存按线程数放大和额外的合并步骤。
- Windows 上 `thread_local` 走静态 TLS（一条寻址指令），`TlsAlloc`/`TlsGetValue` 走动态 TLS（函数调用），不要把两者混为一谈。
- 状态属于任务时，用显式上下文对象；状态确实属于线程时，才用 `thread_local`。
