---
title: 原子操作实战
description: CAS 循环的正确写法、compare_exchange_weak 的伪失败、ABA 与 tagged pointer、无锁栈的完整实现与回收难题、atomic_ref 与对齐。
---

# 原子操作实战

<span class="chapter-meta">03 / MEMORY MODEL · 约 17 分钟</span>

结论先行：无锁结构的正确性来自“读—算—CAS”这个循环的不变量，而不是来自原子类型本身。`compare_exchange_weak` 允许伪失败，所以只能放在循环里用；CAS 只能保证“这 8 个字节没被换过”，保证不了“这块内存还活着”，于是 ABA 与回收成为无锁结构真正的难点。写不回收的无锁栈是入门，写能安全回收的无锁栈才是工程。原子类型的基础 API（`load`/`store`/`fetch_*`/`is_lock_free`）见 [02 章的 atomic 页](/02-std-thread/atomic)，这里只讲它们组合起来为什么正确。

## CAS 的两种形态

`compare_exchange(expected, desired)` 的语义是：若当前值等于 `expected`，写入 `desired` 并返回 `true`；否则把当前值写回 `expected` 并返回 `false`。这个“失败时更新 `expected`”的副作用是循环能写短的关键。

| 操作 | 失败可能 | 适用位置 | 说明 |
| --- | --- | --- | --- |
| `compare_exchange_weak` | 会伪失败（值其实相等也返回 `false`） | 循环内 | 在 ARM 的 LL/SC 上可能因独占监视器失效而失败；循环重试代价低 |
| `compare_exchange_strong` | 只在值不等时失败 | 单次尝试 | 内部会为 weak 的伪失败加重试，循环里用它是浪费 |
| `exchange` | 不会失败 | 无条件替换 | 拿旧值 + 写入新值，天生是 RMW |
| `fetch_add` / `fetch_sub` | 不会失败 | 计数、序号 | 比 CAS 循环便宜，优先用 |

两个 `memory_order` 参数分别是成功与失败的序。失败序不能是 `release` 或 `acq_rel`（失败的 CAS 没有写，谈不上“释放”），写成 `acquire` 或 `relaxed`。成功序通常用 `acq_rel`，因为 CAS 既读又写。

## CAS 循环的三个模板

**模板一：取最大值。** 只有条件成立才写，失败后不必重新 `load`，因为失败已经把最新值写回 `expected`：

```cpp
#include <atomic>

void raise_to(std::atomic<int>& target, int candidate) {
    int seen = target.load(std::memory_order_relaxed);
    // 失败时 seen 被更新为当前值，循环条件与 CAS 都能直接复用。
    while (seen < candidate &&
           !target.compare_exchange_weak(seen, candidate,
                                         std::memory_order_acq_rel,
                                         std::memory_order_relaxed)) {
    }
}
```

**模板二：读—改—写回。** 用于 `fetch_multiply` 这类没有专用指令的操作：

```cpp
#include <atomic>

void multiply(std::atomic<int>& v, int factor) {
    int old = v.load(std::memory_order_relaxed);
    while (!v.compare_exchange_weak(old, old * factor,
                                    std::memory_order_acq_rel,
                                    std::memory_order_relaxed)) {
        // old 已是最新值，直接用它算下一次。
    }
}
```

**模板三：链表插入。** 结构改动时，`expected` 要指向“我刚读到的那个指针”，失败后重读：

```cpp
#include <atomic>

struct Node {
    int value;
    Node* next;
};

void push_front(std::atomic<Node*>& head, Node* node) {
    node->next = head.load(std::memory_order_relaxed);
    while (!head.compare_exchange_weak(node->next, node,
                                       std::memory_order_release,
                                       std::memory_order_relaxed)) {
        // 失败时 node->next 已被更新为新的 head，直接再试。
    }
}
```

三个模板共享同一个不变量：**循环体里所有基于旧值的计算，都必须在 CAS 成功的那一刻仍然成立**。任何“读到旧值后做了不可撤销的副作用”（比如已经 `delete` 了旧节点、已经发了一条消息）都会破坏它。

## ABA：地址没变，东西换了

CAS 只比较值。如果一块内存在“读”和“CAS”之间被释放并重新分配到同一地址，CAS 会认为“什么都没变”而成功，但它守护的链表结构已经变了。

```text
初始栈：head -> A -> B -> C

T1: p = head(A);  q = p->next(B);            （准备 CAS: head 从 A 改成 B）
T2: pop() 两次（A、B 出栈），再 push 一个新节点；
    分配器把刚释放的 A 地址又给了这个新节点，于是 head -> A' -> C
T1: CAS(head, 期望 A, 新值 B) 成功
    → head 变成 B，而 B 已经不在栈里，链表断裂
```

两种应对思路，方向完全不同：

- **让比较值变宽**：把“指针 + 计数器”打包成一个 16 字节的值一起 CAS。计数器每次修改自增，地址复用也无法让整个 16 字节相等。这就是 tagged pointer。
- **让节点不被复用**：延迟回收（hazard pointer、epoch），或者在回收前确认没有线程持有该节点。ABA 的根因是“内存被复用”，堵住复用就没有这个问题。

tagged pointer 的写法：

```cpp
#include <atomic>
#include <cstdint>

struct Node {
    int value;
    Node* next;
};

struct TaggedPtr {
    Node* ptr;
    std::uint64_t tag;
};

static_assert(sizeof(TaggedPtr) == 16, "需要 16 字节才能整体 CAS");
static_assert(alignof(TaggedPtr) == 8);

std::atomic<TaggedPtr> g_head{TaggedPtr{nullptr, 0}};

bool push_tagged(Node* node) {
    TaggedPtr old = g_head.load(std::memory_order_relaxed);
    TaggedPtr next{};
    do {
        node->next = old.ptr;
        next = TaggedPtr{node, old.tag + 1};   // 每次修改都推进 tag
    } while (!g_head.compare_exchange_weak(old, next,
                                           std::memory_order_release,
                                           std::memory_order_relaxed));
    return true;
}
```

代价是 16 字节原子性：x86-64 需要 `cmpxchg16b`（编译时可能需要 `-mcx16`，某些配置下会退化成 libatomic 的锁实现），ARM64 需要 LSE 或 128 位独占访问。所以 `std::atomic<TaggedPtr>::is_always_lock_free` 通常是 `false`——它回答的是“所有目标平台是否都保证”，而不是“你这台机器行不行”。运行时的 `is_lock_free()` 才是本机答案：

```text
$ clang++ -std=c++23 -O2 probe.cpp -o probe && ./probe
destructive=64 constructive=64
u64=1  ptr=1  pair16=0
runtime u64=1  pair16=1
req align atomic_ref u64=8  pair=16
```

第二行的 `pair16=1` 说明本机（i7-13650HX，x86-64，clang 22 / libc++）在运行时可以把 16 字节结构做成无锁；而 `is_always_lock_free` 仍是 `false`，因为 16 字节 CAS 不是 x86-64 的基线能力。**判断“能不能无锁”必须在运行时查，不能只看编译期常量；反过来，需要可移植性时只能看编译期常量。**

## 一个完整的无锁栈（简化：不回收）

```cpp
#include <atomic>
#include <memory>
#include <optional>
#include <utility>

template <class T>
class LockFreeStack {
    struct Node {
        T value;
        Node* next;
    };

    std::atomic<Node*> head_{nullptr};

public:
    void push(T v) {
        auto node = std::make_unique<Node>(Node{std::move(v), nullptr});
        node->next = head_.load(std::memory_order_relaxed);
        // release：node 内部（value、next）必须先于 head_ 的更新可见。
        while (!head_.compare_exchange_weak(node->next, node.get(),
                                            std::memory_order_release,
                                            std::memory_order_relaxed)) {
        }
        node.release();   // 入栈成功，所有权移交链表
    }

    std::optional<T> pop() {
        // acquire：读到 head_ 之后才能安全读 old->value 与 old->next。
        Node* old = head_.load(std::memory_order_acquire);
        while (old != nullptr &&
               !head_.compare_exchange_weak(old, old->next,
                                            std::memory_order_acquire,
                                            std::memory_order_relaxed)) {
        }
        if (old == nullptr) return std::nullopt;

        std::unique_ptr<Node> guard{old};   // ← 这一行就是本示例的缺陷
        return std::optional<T>{std::move(old->value)};
    }

    bool empty() const {
        return head_.load(std::memory_order_acquire) == nullptr;
    }
};
```

这段代码在**单线程或“并发度极低且无回收竞争”**的测试里能跑通，但它有两个必须说清的问题：

1. `pop` 里 `old->next` 的读，本身可能读到已经被别的线程释放的节点。`acquire` 只保证“看到最新 head”，不保证“这个节点的内存还有效”。
2. `guard` 析构时 `delete old`，而另一个线程可能刚刚读到同一个 `old` 并准备读它的 `next`——use-after-free。ABA 也会在“节点被复用”时让 CAS 误判。

所以真实的工程做法是：**先把节点从链表摘下来，再延迟释放**。延迟释放有三种主流方案：

| 方案 | 思路 | 代价 | 适用 |
| --- | --- | --- | --- |
| hazard pointer | 每个线程公布“我正在访问的指针”；回收前扫描所有线程的公布区，没人引用才释放 | 每次访问两次原子写 + 回收时 O(线程数) 扫描 | 读多、结构不大 |
| epoch / QSBR | 用全局 epoch 计数，线程进入临界区时标记“我在这个 epoch 内”；过了宽限期（所有线程都离开旧 epoch）再批量释放 | 进入/退出临界区各一次原子操作，回收批量 | 单次操作短、吞吐优先 |
| 引用计数 | 每次取指针时增计数，释放时减到零才回收 | 每次操作多次 RMW，争用大 | 读少、写少 |

这三者都只在这里点到概念，具体实现涉及内存序与回收队列，属于另一个话题；工程上更常见的做法是直接用现成库（见 [05 章无锁队列](/05-infra-libs/lockfree-queues)），或者干脆用 `std::mutex` 保护链表——**在高争用下，带回收的无锁栈未必比一把互斥量快**。

::: warning 不要用 `std::shared_ptr` 当万能解
`std::atomic<std::shared_ptr<T>>`（C++20）在多数实现里不是 lock-free（内部用自旋锁保护控制块），而且本机 libc++ 22 甚至没有提供该特化——实例化只会命中 “`std::atomic<T>` requires that `T` be trivially copyable” 的静态断言。要跨工具链用，先写一行探针代码确认它存在且 `is_lock_free()` 为真。
:::

## 重试次数是重要指标

CAS 循环的失败次数本身就是诊断数据：单线程下应该接近零，多线程高争用下会随线程数上升。把它记进一个 `relaxed` 计数器，比事后猜测有用得多。

```cpp
#include <atomic>

std::atomic<long> g_retries{0};

void try_update(std::atomic<long>& target, long next) {
    long seen = target.load(std::memory_order_relaxed);
    while (!target.compare_exchange_weak(seen, next,
                                         std::memory_order_acq_rel,
                                         std::memory_order_relaxed)) {
        // 只用于观测，不参与同步，所以 relaxed 足够。
        g_retries.fetch_add(1, std::memory_order_relaxed);
    }
}
```

两个附带的语义点：

- 原子整型的 `fetch_add` 按二进制补码回绕，**不是**未定义行为（普通有符号 `++` 溢出才是）。所以用它做无符号式的序号推进是安全的，但别把它当成“不会回绕的计数器”。
- 循环里的重试计数会加剧同一缓存行的争用，观测本身有成本。定位阶段打开，进入生产要么去掉，要么改成每线程计数。

## atomic_ref：对别人的存储做原子访问

C++20 的 `std::atomic_ref<T>` 让你在不改变数据布局的前提下，对普通对象做原子操作。它适合这种场景：数据结构由外部 API 定义（不能加 `std::atomic` 成员），或者同一块缓冲区在串行阶段按普通数组用、在并发阶段按原子数组用。

```cpp
#include <atomic>
#include <cstdint>
#include <vector>

void bump_each(std::vector<std::uint64_t>& counters) {
    for (auto& c : counters) {
        // 元素地址天然满足 required_alignment（uint64_t 为 8），可以直接引用。
        std::atomic_ref<std::uint64_t> r{c};
        r.fetch_add(1, std::memory_order_relaxed);   // 只是计数，不需要跨变量顺序
    }
}

std::uint64_t load_one(std::uint64_t& c) {
    // 只读访问也走 atomic_ref；注意它是非 const 引用（libc++ 22 不接受 atomic_ref<const T>）。
    return std::atomic_ref<std::uint64_t>{c}.load(std::memory_order_acquire);
}
```

三条硬性要求，违反任何一条都是未定义行为：

1. **对齐**：对象地址必须满足 `std::atomic_ref<T>::required_alignment`（上例实测 `uint64_t` 为 8，16 字节结构为 16）。用 `alignas` 或保证容器本身对齐。
2. **不混用**：`atomic_ref` 存在期间（以及有并发访问期间），对该对象的访问必须**全部**通过 `atomic_ref` 或其他原子方式。一次普通读就能引入数据竞争。
3. **生命周期**：`atomic_ref` 不延长对象生命周期；对象销毁后再用它就是悬垂引用。

## 何时不该用原子

| 场景 | 更合适的做法 | 原因 |
| --- | --- | --- |
| 临界区里要做多次相关修改 | `std::mutex` | 无锁需要把整个不变量塞进一个字，通常做不到 |
| 争用很高的计数器 | 每线程计数器 + 汇总 | 单个原子变量是串行点，`lock` 前缀在核间来回搬缓存行 |
| 复杂结构（树、哈希表） | 读写锁或分片 + 锁 | 无锁版本的回收与内存序论证成本远高于收益 |
| 只在启动/关闭时同步 | 任何方式都行 | 不在热路径，优先可读性 |

## 测量：无锁不等于更快

判断要不要上无锁，至少测三件事，并且都设超时，避免 CAS 循环在异常负载下卡死：

- **单线程开销**：无争用时 CAS 与互斥量各自的每次操作耗时。互斥量有一次系统调用级的快速路径，未必慢。
- **扩展性**：线程数 1→2→4→8 时吞吐的变化。无锁结构在争用下会互相踩缓存行，吞吐可能先升后降。
- **尾延迟**：CAS 重试次数的最坏值。平均值好看、p999 很差，是重试型算法的典型形态。

```bash
# 用 timeout 包住，防止逻辑错误导致死循环占满机器
timeout 30s ./stack_bench --threads 4 --ops 1000000
```

如果测出来“无锁版本和互斥量差不多”，这不是失败，而是最有价值的结论：那就用互斥量，把复杂度留给真正需要的地方。

## 小结

1. `compare_exchange_weak` 只在循环里用；失败会更新 `expected`，不要再多写一次 `load`。
2. CAS 循环的不变量是“基于旧值的计算在 CAS 成功时仍成立”，任何不可撤销的副作用都不能夹在中间。
3. ABA 的根因是内存复用；tagged pointer 加宽比较值，hazard pointer / epoch 阻止复用。
4. 16 字节无锁依赖 `cmpxchg16b` / LSE：`is_always_lock_free` 看可移植性，`is_lock_free()` 看本机。
5. `atomic_ref` 让你对既有存储做原子访问，代价是对齐、不混用、生命周期三条约束；无锁结构的难点在回收，不在 CAS。
