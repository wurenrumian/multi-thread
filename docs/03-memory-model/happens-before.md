---
title: happens-before 与顺序一致
description: 用 sequenced-before、synchronizes-with 和它们的传递闭包推导可见性，并用双检锁反例说明缺少 acquire 时会看到什么。
---

# happens-before 与顺序一致

<span class="chapter-meta">03 / MEMORY MODEL · 约 14 分钟</span>

结论先行：判断一段跨线程读写是否安全，唯一可操作的方法是找出从写到读的 happens-before 链。这条链由两种边拼成——同线程内的 sequenced-before，和跨线程的 synchronizes-with——再取传递闭包。链不存在的地方，编译器与 CPU 都没有义务让你看到“先写后读”的顺序；链存在的地方，你连普通变量都不需要加原子。

## 三个关系，各管一段

C++ 标准用三个关系描述“先后”，它们不是同义词，混用是绝大多数内存序 bug 的源头。

| 关系 | 作用范围 | 由什么建立 | 能否跨线程 | 能否传递 |
| --- | --- | --- | --- | --- |
| sequenced-before | 单个线程内 | 语言规则的求值顺序（完整表达式、语句、`,`、`&&` 等） | 否 | 是（同线程内） |
| synchronizes-with | 两个线程之间 | 带序的原子操作配对：release 写 ↔ 读到该值的 acquire 读 | 是 | 否（它只是边） |
| happens-before | 全局 | 前两者的传递闭包 | 是 | 是 |

### sequenced-before：语言层面的顺序

同一线程里，语句 `a(); b();` 中 `a()` sequenced-before `b()`，这是语言规则，与硬件无关。但要注意它的边界：

- 函数实参的求值顺序**未指定**：`f(g(), h())` 里谁先谁后不确定。
- `i++ + i++` 是未定义行为，C++17 也没有修好它——`+` 的两个操作数仍然是无序的。C++17 只给赋值、移位、下标、成员访问等少数运算符规定了求值顺序。
- 编译器可以把 `a()` 的机器指令重排到 `b()` 的指令之后，只要单线程可观察行为不变。所以 sequenced-before 是**语义**上的顺序，不是指令顺序。

### synchronizes-with：唯一能跨线程的那条边

它的定义很窄，只有一种典型形态：线程 A 做 `store(v, release)`，线程 B 做 `load(acquire)` 且**读到了 A 写的那个值**（或读到 A 所在 release 序列里的值），则 A 的 store synchronizes-with B 的 load。

三个容易漏掉的限定：

1. **必须读到值**。B 读到的是别人写的旧值，就没有这条边。
2. **必须成对**。release 配 relaxed 读、relaxed 写配 acquire 读，都不建立同步。acquire 只约束它之后的读写，release 只约束它之前的读写。
3. **RMW 的读部分取更弱的序**。`fetch_add(1, release)` 作为写是 release，作为读不是 acquire；要两者兼得必须写 `acq_rel`。

### happens-before：把边连成路

定义成传递闭包后，它就有了“隔山打牛”的能力：A release、B acquire 读到；B 随后又 release、C acquire 读到——那么 A 在 store 之前的所有写，对 C 也可见。这条链是后面所有例子的推理骨架。

```mermaid
sequenceDiagram
    participant A as 线程 A 发布者
    participant B as 线程 B 订阅者
    A->>A: payload = 42
    Note over A: sequenced-before
    A->>B: ready.store(true, release)
    Note over B: acquire 读到 true<br/>synchronizes-with
    B->>B: 读 payload，必然看到 42
```

图形化地看，happens-before 是一张有向图：节点是求值动作，边是 sequenced-before（细线）与 synchronizes-with（粗线），可达性就是答案。

```text
线程 A                    线程 B                线程 C
  payload = 42
      | sb
  ready.store(release) ---sw---> ready.load(acquire)
                                     | sb
                                 stage.store(release) ---sw---> stage.load(acquire)
                                                                     | sb
                                                                 读 payload  ✓
```

## 发布-订阅：最小正确形态

这是本章最该背下来的模式。发布者先在私有区域把数据写完，再用 `release` 把“就绪”标志置位；订阅者用 `acquire` 读标志，读到之后才碰数据。

```cpp
#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

struct Snapshot {
    std::vector<int> values;   // 非原子，靠 hb 保护
    std::string name;
};

std::atomic<const Snapshot*> g_current{nullptr};

void publish(const Snapshot* s) {
    // release：保证 s 指向的内容（构造函数里对 values/name 的写）
    // 不会排到这次 store 之后，别的线程读到指针就能读到完整对象。
    g_current.store(s, std::memory_order_release);
}

const Snapshot* subscribe() {
    // acquire：保证读到非空指针之后，后续对 values/name 的读
    // 不会被提到这次 load 之前。
    return g_current.load(std::memory_order_acquire);
}

int main() {
    Snapshot s{{1, 2, 3}, "v1"};
    std::thread reader([&] {
        const Snapshot* p = nullptr;
        while ((p = subscribe()) == nullptr) {}
        std::printf("%s: %zu\n", p->name.c_str(), p->values.size());
    });
    publish(&s);
    reader.join();
}
```

这段代码里 `values` 和 `name` 都不是原子类型，却没有数据竞争：写发生在发布之前，读发生在 acquire 之后，两者被 hb 连起来。这正是内存模型的价值——它允许你在**确定有序**的地方使用普通类型，只在“交接点”付一次原子操作的代价。

::: warning 常见错误：把标志当锁
有人会写“读到 `ready` 为 true 后就不再检查”，然后在循环里反复读写共享结构。这里只有第一次读和发布之间建立了同步；后续的并发写仍然是数据竞争。发布-订阅适合**一次性交接**，不适合持续共享。
:::

## 双检锁：一个看起来天衣无缝的反例

双检锁（double-checked locking pattern，DCLP）想省掉每次访问的锁：先无锁看一眼指针，非空就直接用。它的经典错误版本长这样（**不要这样写**）：

```cpp
#include <atomic>
#include <mutex>
#include <optional>

struct Config {
    int workers;
    int timeout_ms;
};

namespace {
std::optional<Config> g_slot;                    // 只在锁内构造
std::atomic<Config*> g_pub{nullptr};
std::mutex g_mu;
}

Config& get_config_broken() {
    Config* p = g_pub.load(std::memory_order_relaxed);   // ✗ 读侧没有 acquire
    if (p == nullptr) {
        std::lock_guard lk{g_mu};
        p = g_pub.load(std::memory_order_relaxed);
        if (p == nullptr) {
            g_slot.emplace(Config{4, 100});
            p = &*g_slot;
            g_pub.store(p, std::memory_order_relaxed);   // ✗ 写侧没有 release
        }
    }
    return *p;
}
```

错在哪，要分两层说。

**第一层：写侧的 relaxed 允许“先看到指针，再看到对象”。** `g_slot.emplace(...)` 会写 `workers` 和 `timeout_ms` 两块内存。`relaxed` 的 store 只保证“指针本身的存储是原子的”，不保证这两块字段的写先完成。编译器和 CPU 都可能让字段的写落在指针发布之后（x86 的 store buffer 会保持 store-store 顺序，但编译器重排是允许的；ARM 上两者都允许）。于是另一个线程可能读到非空指针，然后读到 `workers == 0` 这种从未存在过的状态。

**第二层：读侧的 relaxed 允许“先读字段，再读指针”。** 编译器可以沿着控制依赖把 `p->workers` 的加载提前，甚至把字段读进寄存器，等到 `if` 之后再用。这不需要写侧配合就能出错，因为写侧本来就没要求任何顺序。

修复只有两个字：**配对**。

```cpp
#include <atomic>
#include <mutex>
#include <optional>

struct Config {
    int workers;
    int timeout_ms;
};

namespace {
std::optional<Config> g_slot;                    // 只在锁内构造
std::atomic<Config*> g_pub{nullptr};
std::mutex g_mu;
}

Config& get_config() {
    // 第一次检查用 acquire：一旦读到非空，指针指向的内容对本线程可见。
    if (Config* p = g_pub.load(std::memory_order_acquire); p != nullptr) {
        return *p;
    }
    std::lock_guard lk{g_mu};
    // 锁已经提供了与上一个解锁者的同步，这里用 relaxed 也正确；
    // 但保留 acquire 的写法让"每一次读都有序"，更不容易在重构时出错。
    Config* p = g_pub.load(std::memory_order_acquire);
    if (p == nullptr) {
        g_slot.emplace(Config{4, 100});
        p = &*g_slot;
        g_pub.store(p, std::memory_order_release);   // release：发布完整对象
    }
    return *p;
}
```

::: tip 更省事的两个替代
1. 函数内静态变量自 C++11 起保证线程安全初始化，并发调用会被阻塞直到初始化完成：`static Config cfg{4, 100};`。注意别用 `-fno-threadsafe-statics` 关掉它。
2. 需要初始化一次的回调用 `std::call_once`，它的完成与后续调用之间有 happens-before 关系。

只有当“初始化后仍可能被替换”或者初始化成本必须延迟到首次使用时，才值得手写 DCLP。
:::

## 传递性：链条断一环就全断

三线程接力是最容易被忽略的场景。假设 A 发布数据，B 转手，C 消费：

```cpp
#include <atomic>
#include <cstdio>
#include <thread>

int g_data = 0;
std::atomic<bool> g_stage1{false};
std::atomic<bool> g_stage2{false};

int main() {
    std::thread a([] {
        g_data = 7;
        g_stage1.store(true, std::memory_order_release);
    });
    std::thread b([] {
        while (!g_stage1.load(std::memory_order_acquire)) {}
        // 这里 g_data 可见。B 不做任何修改，直接转发。
        g_stage2.store(true, std::memory_order_release);
    });
    std::thread c([] {
        while (!g_stage2.load(std::memory_order_acquire)) {}
        std::printf("%d\n", g_data);   // 依据传递性，必然是 7
    });
    a.join(); b.join(); c.join();
}
```

如果 B 在转发时把 `release` 写成 `relaxed`，链就断了：C 与 B 之间没有同步，A 的写与 C 的读之间也就没有路径。这类 bug 的阴险之处在于，在 x86 上它经常“看起来正常”，因为硬件保持了大部分顺序，只有编译器优化或换到 ARM 才暴露。

## 标准库已经替你建立好的边

这些设施之所以“用起来不用想内存序”，是因为标准用 happens-before 描述了它们的语义：

| 设施 | 规定的同步关系 |
| --- | --- |
| `std::mutex` 的解锁 → 下一次加锁 | 前一次临界区内的所有操作 happens-before 后一次临界区 |
| `std::thread` 构造 | 构造函数完成 happens-before 新线程开始执行 |
| `std::thread::join` 返回 | 该线程的全部操作 happens-before `join` 之后的代码 |
| `std::future::get` / `wait` | 结果的就绪 happens-before `get` 返回 |
| `std::latch::count_down` / `arrive_and_wait` | 计数归零 happens-before 所有 `wait` 返回 |
| `std::condition_variable` 的 notify | 解锁 + 通知 → 被唤醒的 `wait` 返回时持有锁，且看到通知前的写 |
| `std::atomic` 的 release/acquire | 显式建立，需要你自己配对 |

用这张表可以自查：如果你在某处加了 `std::mutex` 却仍然手写 `memory_order`，多半是多余的；反过来，如果你绕过这些设施自己用原子变量拼同步，就必须自己回答“哪一条 release 配哪一条 acquire”。

## 边界：happens-before 不保证什么

- **不保证“此刻不变”**。hb 只说“C 看到了 A 在发布前写的内容”，之后别的线程可以继续改这块内存，除非你另有约束。
- **不保证实时先后**。两次访问没有 hb 关系，不等于它们同时发生，也不等于其中一次一定“更晚”。
- **不提供原子性**。对同一个 `int` 的两个并发非原子写，即使某个瞬间有 hb 之外的顺序，仍然是数据竞争；`memcpy` 到一半被别人读也是一样。
- **不阻止撕裂以外的硬件怪癖**。对齐、缓存行、DMA 一致性这些属于硬件层，见 [08 章](/08-systems/cache)。

## 验证方法

静态推理之外，能自动检查 hb 的工具是 ThreadSanitizer。它按 happens-before 算法（向量时钟）跟踪每次内存访问，报告“没有 hb 边保护的一对访问”。注意它**不会**报内存序选错——`relaxed` 也是原子操作，不构成数据竞争，TSan 只会在确实观察到“用错序导致的可见性异常”时（通常无法观察到）保持沉默。所以 TSan 通过只是必要条件。

```bash
# 只在 Linux / WSL2 下可用；Windows 原生 clang 不支持 -fsanitize=thread
clang++ -std=c++23 -g -O1 -fsanitize=thread publish.cpp -o publish_tsan
./publish_tsan
```

对于“读侧确实看到了完整数据”这类语义检查，可以写一个多轮次的压力测试，把发布-订阅跑上百万次并要求每次校验都通过：

```text
运行 1e6 轮，每轮：发布 Snapshot{a,b,c}，订阅者校验 a+b+c == expected
输出：mismatch=0   rounds=1000000
```

`mismatch=0` 不能证明正确（竞态可能只在高负载、特定核上出现），但 `mismatch>0` 能立刻证伪。把它和 TSan 一起用：一个查“有没有竞争”，一个查“看到的值是否合理”。

## 小结

1. happens-before 是 sequenced-before 与 synchronizes-with 的传递闭包；只有它连起来的访问才有顺序保证。
2. synchronizes-with 需要 release 写与 acquire 读**读到同一个值**，单边加序等于没加。
3. 发布-订阅模式里，被保护的数据可以是普通类型；代价只在交接点付一次。
4. 双检锁必须写侧 release、读侧 acquire；更好的选择是函数内静态变量或 `std::call_once`。
5. TSan 查数据竞争，查不出内存序选错；内存序要靠推理，推理的下一步是 [六种 memory_order](./memory-order) 的确切语义。
