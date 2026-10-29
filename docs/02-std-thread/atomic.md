---
title: 原子类型
description: atomic<T> 的能力边界、is_lock_free 的真实含义、CAS 循环与伪失败、atomic_flag 自旋锁、atomic_ref，以及原子操作什么时候比锁慢。
---

# 原子类型

<span class="chapter-meta">02 / STD THREAD · 约 15 分钟</span>

原子类型保证两件事：**这个操作不可分割**，以及（配合内存序）**它的结果对其它线程可见**。它不保证多个变量之间的一致，不保证一定无锁，也不保证更快。把这三句话记牢，能避开本章一半的坑：`atomic` 不是"更快的 `mutex`"，而是"变量的访问方式"；`is_lock_free()` 返回 `false` 时，你的原子变量内部藏着一把锁；CAS 循环在竞争激烈时，可能比直接加锁慢近一倍。

## atomic&lt;T&gt; 能做什么

| 操作 | 语义 | 常见用途 |
| --- | --- | --- |
| `load` / `store` | 原子读 / 原子写 | 标志位、发布指针 |
| `exchange` | 写入新值并返回旧值 | 交换缓冲、取走任务 |
| `fetch_add` / `fetch_sub` | 读-改-写，返回旧值 | 计数器、引用计数、序列号 |
| `fetch_and` / `fetch_or` / `fetch_xor` | 位运算版读-改-写 | 位图、状态位 |
| `compare_exchange_weak/strong` | 相等才写，返回是否成功 | 无锁结构的入口 |
| `wait` / `notify_one` / `notify_all`（C++20） | 在原子值上等待变化 | 轻量事件、替代部分条件变量 |

所有操作默认使用 `std::memory_order_seq_cst`，这是最强的顺序，也是最容易写对的起点。什么时候可以放松、放松后允许哪些重排，属于第 03 章《内存模型与无锁》的内容；本章只提醒一句：**在没有测量和推理之前，不要为了"性能"随手写 `relaxed`**。

`atomic<T>` 对 `T` 有要求：必须是可平凡复制（trivially copyable）的类型。`std::string`、`std::vector` 不行；`struct { int a; double b; }` 可以。从 `T` 构造原子对象从 C++11 起就支持（`std::atomic<Point> p{Point{1, 2}};`）；C++20（P0883）改的是**默认构造**——`std::atomic<Point> p{};` 现在保证值初始化成 `Point{}`，而 C++17 及以前默认构造之后内容不确定。

## 原子操作不保证的三件事

**不保证操作序列的原子性。** 两个原子操作之间可以插入任意多个其它线程的操作。"先 `load` 再 `store`"不等于"原子地读-改-写"，后者只有 `fetch_*` 和 `compare_exchange` 才有。

**不保证多个变量的整体一致。** 每个 `atomic` 各自是原子的，但它们之间没有"事务"。如果 `{size, capacity}` 必须一起变，两个 `atomic` 字段就是错的模型。

**不保证普通内存访问的顺序。** 例：`a.store(1); b.store(1);` 两次原子写之后，另一个线程看到 `b == 1` 时，`a` 是不是一定为 1？在默认的 `seq_cst` 下是；把两处都改成 `relaxed` 就不是。原子性只覆盖单次访问，跨变量的顺序要靠内存序建立——这是[第 03 章《内存模型与无锁》](/03-memory-model/memory-order)的主题，本章的规则是：**除非能写出理由，否则保持默认的 `seq_cst`**。

## 它到底是不是无锁

```cpp
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <new>

struct Twelve  { long long a; int b; };          // 12 字节字段，sizeof 为 16（尾部填充）
struct Sixteen { long long a; long long b; };
struct ThirtyTwo { long long a, b, c, d; };

int main() {
  std::atomic<int> i{0};
  std::atomic<long long> ll{0};
  std::atomic<Twelve> s12{{0, 0}};
  std::atomic<Sixteen> s16{{0, 0}};
  std::atomic<ThirtyTwo> s32{{0, 0, 0, 0}};

  std::printf("type              size align lock_free always\n");
  std::printf("atomic<int>       %4zu %5zu %9d %6d\n", sizeof i, alignof(decltype(i)),
              int(i.is_lock_free()), int(std::atomic<int>::is_always_lock_free));
  std::printf("atomic<long long> %4zu %5zu %9d %6d\n", sizeof ll, alignof(decltype(ll)),
              int(ll.is_lock_free()), int(std::atomic<long long>::is_always_lock_free));
  std::printf("atomic<12 bytes>  %4zu %5zu %9d %6d\n", sizeof s12, alignof(decltype(s12)),
              int(s12.is_lock_free()), int(std::atomic<Twelve>::is_always_lock_free));
  std::printf("atomic<16 bytes>  %4zu %5zu %9d %6d\n", sizeof s16, alignof(decltype(s16)),
              int(s16.is_lock_free()), int(std::atomic<Sixteen>::is_always_lock_free));
  std::printf("atomic<32 bytes>  %4zu %5zu %9d %6d\n", sizeof s32, alignof(decltype(s32)),
              int(s32.is_lock_free()), int(std::atomic<ThirtyTwo>::is_always_lock_free));
  std::printf("hardware_destructive_interference_size = %zu\n",
              std::hardware_destructive_interference_size);
}
```

本机（clang 22，libc++，x86-64）输出：

```text
type              size align lock_free always
atomic<int>          4     4         1      1
atomic<long long>    8     8         1      1
atomic<12 bytes>    16    16         1      0
atomic<16 bytes>    16    16         1      0
atomic<32 bytes>    32     8         0      0
hardware_destructive_interference_size = 64
```

三个结论：

- **`is_always_lock_free` 是编译期常量，`is_lock_free()` 是运行期查询。** 前者为 `false` 不代表一定用了锁（12/16 字节那两行运行期是 `true`），只代表"这个平台不保证"。要求严格无锁的代码，用 `static_assert(std::atomic<T>::is_always_lock_free)`。
- **16 字节的原子操作靠 `cmpxchg16b`，不是普通指令。** 它比 8 字节的 `lock cmpxchg` 贵得多，而且在老 CPU 上可能不可用。
- **32 字节的 `atomic` 已经退化成"内部加锁"。** `lock_free = 0`，clang/libc++ 会改走库内部的加锁实现（libatomic 通常用一张全局锁表），`load`/`store` 都要先拿锁——此时它既不比手写 `mutex` 快，也不保证无饥饿。

顺带一个实用细节：`hardware_destructive_interference_size` 声明在 `<new>` 里，不是 `<atomic>`。漏了头文件会得到一个"没有这个成员"的编译错误。

## CAS：比较并交换

`compare_exchange_weak(expected, desired)` 的语义是：如果当前值等于 `expected`，就写入 `desired` 并返回 `true`；否则把当前值写回 `expected` 并返回 `false`。**失败时修改 `expected` 是它最重要的副作用**，循环就建立在这上面。

```mermaid
flowchart TD
  A["old = v.load()"] --> B["next = f(old)"]
  B --> C{"v.compare_exchange_weak(old, next)"}
  C -->|成功| D["返回"]
  C -->|失败| E["old 已被更新为当前值"]
  E --> B
```

```cpp
#include <atomic>
#include <cstdio>

// 用 CAS 实现"最多自增到 limit"的饱和计数器
bool try_bump(std::atomic<int>& v, int limit) {
  int old = v.load(std::memory_order_relaxed);
  while (old < limit) {
    // weak 允许伪失败（返回 false 但值其实没变），所以在循环里用它；
    // 只尝试一次的场景必须用 strong。
    if (v.compare_exchange_weak(old, old + 1, std::memory_order_relaxed,
                                std::memory_order_relaxed)) {
      return true;
    }
    // 失败时 old 已被写回最新值，直接重试即可，不需要重新 load
  }
  return false;
}

int main() {
  std::atomic<int> n{0};
  for (int i = 0; i < 100; ++i) try_bump(n, 10);
  std::printf("n=%d\n", n.load());
}
```

三条使用规则：

1. **循环里用 `weak`，一次性判断用 `strong`。** `weak` 在 ARM/POWER 这类 LL/SC 架构上可能伪失败，但要配合循环才有意义；单独调用一次却用 `weak`，你会把伪失败当成"值不相等"。
2. **失败后不要重新 `load`。** `expected` 已经被写成当前值，重新 `load` 只是多一次缓存访问。
3. **CAS 只保护它比较的那一个值。** 如果 `next` 依赖其它字段，那些字段必须也在同一个原子对象里，否则你只是把竞争换了个地方。

## atomic_flag 自旋锁

`std::atomic_flag` 是标准保证**一定无锁**的唯一原子类型，适合做最底层的自旋锁：

```cpp
#include <atomic>
#include <mutex>
#include <thread>

class SpinLock {
 public:
  void lock() noexcept {
    while (flag_.test_and_set(std::memory_order_acquire)) {
      // 空转。真实代码应插入 pause/yield，见下文
    }
  }
  void unlock() noexcept { flag_.clear(std::memory_order_release); }

 private:
  std::atomic_flag flag_{};   // C++20 起默认就是 clear 状态
};

SpinLock g_lock;
int g_value = 0;

void use() {
  std::lock_guard<SpinLock> guard(g_lock);   // 满足 BasicLockable 即可
  ++g_value;
}
```

自旋锁只在**临界区极短、且线程数不超过核数**时成立。一旦持锁线程被换出，其它线程就会把 CPU 时间全烧在 `test_and_set` 上，形成"越等越慢"的正反馈。生产代码至少要加退让：

- x86 上用 `pause` 指令降低总线压力与功耗（`__builtin_ia32_pause()`，clang/GCC 扩展）。
- 自旋若干次仍失败就 `std::this_thread::yield()`，再失败就应该睡到条件变量上。
- 临界区内不能有阻塞调用，否则自旋锁会把整个系统拖垮。

## atomic_ref：给已有对象加原子访问

C++20 的 `std::atomic_ref<T>` 不改变对象的存储，只在你通过它访问时提供原子语义。它适合"数据布局已经被别人定死，不能把字段改成 `atomic`"的场景，例如外部传入的数组、共享内存、C 结构体。

```cpp
#include <atomic>
#include <cstdint>
#include <vector>

// 对每个元素做原子自增：调用方保证没有别的线程用普通方式访问同一批元素
void bump_all(std::vector<std::uint64_t>& data) {
  for (auto& v : data) {
    static_assert(std::atomic_ref<std::uint64_t>::required_alignment <= alignof(std::uint64_t));
    std::atomic_ref<std::uint64_t> ref(v);
    ref.fetch_add(1, std::memory_order_relaxed);
  }
}
```

两条边界：

- **对齐要求。** `atomic_ref<T>` 要求对象地址满足 `required_alignment`，通常是 `alignof(T)`；对于 16 字节的类型可能是 16。打包结构体（`#pragma pack`）里的字段往往不满足，直接构造就是 UB。
- **不能混用。** `atomic_ref` 只让"通过它"的访问变成原子；同一个对象上只要有一处普通读写，数据竞争就回来了。它不会追溯性地把已有代码变安全。

## 原子不等于快：CAS 循环的代价

先看两个真实测量。第一个是 4 线程对同一个计数器自增：

```text
4 threads x 500000 increments, ns per increment
atomic fetch_add seq_cst:     9.3
atomic fetch_add relaxed:     8.1
mutex + lock_guard      :    29.4
```

这里原子完胜。换成 8 线程、每线程 20 万次，把"两个字段必须一起变"用 16 字节 CAS 表达：

```text
8 threads x 200000 ops
mutex + 2 fields      :    33.4 ns/op
CAS loop on 16-byte   :    58.6 ns/op  (1.8x mutex)
fetch_add on 8-byte   :    12.1 ns/op
```

同样的不变量，CAS 比锁慢 80%。原因有四条，都能量化：

1. **每次失败都要重新竞争缓存行。** 8 个线程同时 CAS 同一行，成功者只有一个，其余 7 个失败后立刻重试，总线上是持续的独占请求。竞争者越多，失败重试的次数越多。
2. **16 字节 CAS 本身更贵。** `cmpxchg16b` 的微码路径比 8 字节的 `lock cmpxchg` 长，失败时还要写回 16 字节的 `expected`。
3. **失败重试是纯浪费。** 锁在竞争时会排队甚至让出 CPU，等待者不消耗执行资源；CAS 循环里的等待者一直在跑，抢的正是持锁者需要的核。
4. **成功路径也不便宜。** 每一轮都要做 `load` + 计算 `next` + CAS，而锁只需要一次 `lock`。

所以选型不是"原子 vs 锁"，而是"这个不变量是不是真的只有一个字长":

| 情况 | 选择 |
| --- | --- |
| 单个计数器 / 标志 / 指针 | `atomic`，`fetch_add` 或 `store` |
| 多个字段必须一起变 | `mutex`（除非能把它们塞进一个机器字） |
| 需要 CAS 循环且竞争者很多 | 先测；本机 8 线程时 `mutex` 已经反超 |
| 临界区里有 IO、分配、日志 | 必须用锁，原子做不了 |
| 读多写极少的配置快照 | `shared_ptr` + 不可变对象，原子只用在指针交换上 |

## 小结

- `atomic<T>` 保证单次访问不可分割；它不保证多个变量一致，也不保证无锁。
- `is_lock_free()` 是运行期查询，`is_always_lock_free` 是编译期常量；超过平台原子宽度的类型会退化成内部锁（本机 32 字节即如此）。
- 循环用 `compare_exchange_weak`，一次性判断用 `strong`；失败后 `expected` 已更新，不要重新 `load`。
- `atomic_flag` 是唯一保证无锁的类型，自旋锁必须配退让策略，且临界区不能阻塞。
- `atomic_ref` 只让通过它的访问变原子，且要求对齐；混用普通访问等于没加。
- 高竞争下的 CAS 循环可能比 `mutex` 慢近一倍，原因是重试流量与缓存行争抢，不是"原子指令慢"。
