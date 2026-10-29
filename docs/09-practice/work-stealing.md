---
title: work-stealing 调度器
description: 每线程双端队列、Chase-Lev 的思路、victim 选择与窃取粒度，一个 200 行的可验证实现，以及它为什么既救不了太细的任务，也救不了太粗的划分。
---

# work-stealing 调度器

<span class="chapter-meta">09 / PRACTICE · 约 15 分钟</span>

静态划分（线程 i 处理第 i 段）在负载均匀时最省事，也最快：没有锁、没有迁移、缓存全是热的。但只要任务大小有 2 倍差异，最后一个线程就会独自跑很久，其余核闲着。work-stealing 用一句话解决这个问题：**空闲线程去别人队列的头部拿活**（自己的任务从尾部取，见下文“一头一尾”）。

本页的实现对应 `examples/09-practice/work_stealing.cpp`：

```powershell
.\build\09-practice\work_stealing.exe
```

## 一、先看它救不了什么

在进入代码之前，先看本机上「大小不均」那一组任务的读数：

```text
uneven tasks done in 14.3354 ms; total stolen 7
```

8 个任务，工作量相差 8 倍（从 2M 到 16M 次累加），4 个工作线程。理想总时长约等于总工作量除以 4；实测 14.3 ms，而总工作量按单线程算约 52 ms——也就是**接近理想的 3.6 倍加速**。7 次窃取就完成了再平衡。

但同一份代码，在「递归求和」那一组上只有 1.6～2.4 倍加速（4 个线程）：

```text
  worker | executed | stolen
  -------+----------+-------
  0      | 12       | 3
  1      | 89       | 6
  2      | 68       | 4
  3      | 87       | 6
  total stolen: 19
  parallel: 0.2978 ms, serial: 0.4795 ms, speedup 1.61014x
```

同样是 4 线程、同样窃取成功，为什么差这么多？因为这一组总工作量只有 0.48 ms，而创建 256 个任务（每个都要一次 `std::function` 分配 + 入队 + 出队）本身就花掉了相当一部分时间。**work-stealing 不能创造并行，它只能重新分配已有的并行。**

## 二、结构

```mermaid
flowchart TB
  subgraph W0["worker 0"]
    Q0["deque: t3 t4 t5 t6 t7 右端最新"]
    P0["pop_back 取 t7"]
  end
  subgraph W1["worker 1"]
    Q1["deque: a c 右端最新"]
    P1["pop_back 取 c"]
  end
  subgraph W2["worker 2 空闲"]
    S["try_steal 随机选 victim"]
  end
  Q0 -.->|"偷左端 t3"| S
  Q1 -.->|"偷左端 a"| S
```

规则只有三条：

- **owner 从尾部进出**（`push_back` / `pop_back`）。尾部是最近入队的任务，它引用的数据大概率还在 L1/L2 里。
- **窃取者从头部拿**（`pop_front`）。头部是最老的任务，也是递归树上粒度最粗的那个节点——偷一次能拿到一大块工作，摊薄窃取本身的成本。
- **只在本地队列为空时才偷**。偷是冷路径，本地执行是热路径。

这个「一头一尾」的约定不是随便定的：如果两边都从同一端拿，owner 和窃取者会争同一个元素，锁和缓存行冲突都会集中在一处。分端之后，**owner 和 thief 在数据结构的两端操作，冲突面积最小**。

## 三、三个关键函数

### 派生任务：先加计数，再入队

```cpp
// examples/09-practice/work_stealing.cpp（节选）
void spawn(Task task) {
  const unsigned owner = t_owner;      // thread_local：当前 worker 编号
  pending_.fetch_add(1, std::memory_order_acq_rel);
  {
    std::lock_guard lock(queues_[owner].mutex);
    queues_[owner].tasks.push_back(std::move(task));
  }
}
```

顺序不能反。如果先入队再加计数，另一个线程可能在计数更新前就把任务跑完并把计数减到 0，工作线程据此判断「全部结束」而退出，剩下的任务就再也没人执行。

### 本地取任务：从尾部

```cpp
bool pop_local(unsigned i, Task& out) {
  std::lock_guard lock(queues_[i].mutex);
  if (queues_[i].tasks.empty()) {
    return false;
  }
  out = std::move(queues_[i].tasks.back());  // 最近入队，缓存最热
  queues_[i].tasks.pop_back();
  return true;
}
```

### 窃取：随机 victim + 非阻塞加锁

```cpp
bool try_steal(unsigned i, std::mt19937& rng, Task& out) {
  if (nthreads_ < 2) {
    return false;
  }
  std::uniform_int_distribution<unsigned> pick(0, nthreads_ - 2);
  for (unsigned attempt = 0; attempt < nthreads_; ++attempt) {
    unsigned victim = pick(rng);
    if (victim >= i) {
      ++victim;  // 跳过自己
    }
    std::unique_lock lock(queues_[victim].mutex, std::try_to_lock);
    if (!lock.owns_lock() || queues_[victim].tasks.empty()) {
      continue;
    }
    out = std::move(queues_[victim].tasks.front());  // 最老，粒度最粗
    queues_[victim].tasks.pop_front();
    stolen_[i].fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  return false;
}
```

三个设计点：

- **随机 victim**，不是「固定偷下一个」。固定顺序会让所有空闲线程涌向同一个队列，形成新的热点；随机化把压力摊开。
- **`try_to_lock`**，不是阻塞加锁。偷不到就换一个 victim，绝不能在别人的队列上排队等——那会让窃取路径变成串行链。
- **跳过一个 victim 尝试多轮**。victim 正在 pop 时锁被占着，一次失败不代表没活可偷。

## 四、终止条件：一个原子计数

```cpp
void wait_all() {
  if (!released_) {
    released_ = true;
    pending_.fetch_sub(1, std::memory_order_acq_rel);  // 还掉构造函数里的那个 token
  }
  while (pending_.load(std::memory_order_acquire) != 0) {
    std::this_thread::yield();
  }
}

void worker_loop(unsigned i) {
  ...
  for (;;) {
    Task task;
    if (pop_local(i, task) || try_steal(i, rng, task)) {
      task();
      executed_[i].fetch_add(1, std::memory_order_relaxed);
      pending_.fetch_sub(1, std::memory_order_acq_rel);
      idle_rounds = 0;
      continue;
    }
    if (pending_.load(std::memory_order_acquire) == 0) {
      return;   // 全部完成，且不会再有人 spawn
    }
    ...
  }
}
```

`pending_` 的初值是 1 而不是 0，这一行是很多手写调度器的第一个坑：**如果初值是 0，工作线程会在构造函数返回之前就判定「没活了」并退出**，之后所有 `spawn` 都进了没人消费的队列，`wait_all()` 永远不返回。构造函数持有最后一个 token，`wait_all()` 把它还回去，计数才可能归零。

这个设计也决定了它的边界：**一次性批处理调度器，不是常驻线程池**。`wait_all()` 之后不能再提交任务，因为工作线程已经退出。要做常驻版本，得把「退出」从「计数归零」改成「显式停止标志 + 空闲超时」。

## 五、粒度决定一切

同一个递归求和，换一个切分粒度，加速比会完全不同（本机 4 线程，2M 个元素，同一个二进制只改 `kGrain`）：

| 粒度（叶子大小） | 叶子任务数 | 本机读数 | 判断 |
| --- | --- | --- | --- |
| 256 个元素 | 8192 | 1.33 ms，**比串行还慢**（0.61x） | 任务开销完全压过计算 |
| 2048 个元素 | 1024 | 0.29 ms，1.6x | 能看到窃取，但还没到甜点 |
| 8192 个元素 | 256 | 0.21～0.30 ms，2.0～2.4x | 本机较优 |
| 65536 个元素 | 32 | 0.29 ms，1.6x | 窃取机会太少，负载不均 |

经验规则：**叶子任务应当至少跨过前后两次窃取的代价（通常几微秒）**。低于这个量级，你测的是调度器而不是计算。

另一个方向同样危险：叶子太大，递归树就浅，窃取机会随之变少。极端情况下每个线程只有一两个任务，work-stealing 退化成静态划分，负载不均的问题原样回来。所以粒度不是「越大越好」或「越小越好」，而是要在「任务开销」与「可窃取机会」之间找一个区间——本机上这个区间大致在每次 1 万到 10 万次基本运算之间。

还有一条容易被忽略的约束：`spawn` 里用 `thread_local` 记录当前 worker 编号（`t_owner`），这意味着任务必须在**工作线程内部**派生。如果某个任务从第三方回调、或者从 IO 线程里发起派生，`t_owner` 会是 0，任务就全进了 0 号队列，窃取立刻失衡。真实实现要么显式传入 owner，要么把调度器句柄绑定到线程上下文。

::: tip 怎么判断粒度合适
看两个数：所有 worker 的 `executed` 是否接近，以及总时长是否接近「串行时间 ÷ 线程数 + 固定开销」。前者说明负载均衡了，后者说明没有花钱买空气。本机的 `12 / 89 / 68 / 87` 就是均衡失败的例子：工作线程数够，但任务太小、总数太少。
:::

## 六、为什么生产实现不用 `std::deque` + mutex

| 方面 | 本页实现（mutex + deque） | Chase-Lev（TBB 等） |
| --- | --- | --- |
| owner 的 push/pop | 加锁 | 无锁，单生产者，`atomic` 索引 |
| 窃取 | `try_lock` + `pop_front` | 对索引做 CAS，失败重读 |
| 竞争时的行为 | 锁竞争，可能被内核挂起 | 自旋重试，纳秒级 |
| 内存回收 | `std::deque` 自动管理 | 环形缓冲固定容量，满时扩容或拒绝 |
| 实现难度 | 低，容易验证正确 | 高，内存序与 ABA 都要小心 |

Chase-Lev 的核心是一个固定容量环形缓冲，owner 维护 `bottom`（push/pop 都在这一端），窃取者通过一次 CAS 推进 `top` 来“抢”最老的那个槽位。它成立的前提是**只有 owner 会推进 `bottom`**，所以 owner 端完全不需要原子操作。这也是为什么它不允许任务被偷走之后再由 owner 拿回来——本页的算法同样有这个限制。

## 七、与 TBB / Taskflow 的关系

- **TBB 的 `task_arena` / `parallel_for`**：同一套模型，但任务由运行时分配（`task_group_context`），窃取用 Chase-Lev，还带 NUMA 感知（`task_arena::constraints` 可以把 arena 绑到节点）。你需要写的只是 `parallel_for` 的函数体，细节见 [oneTBB](/04-runtimes/tbb)。
- **Taskflow**：把「任务图 + 依赖」变成 executor 的调度单位，work-stealing 只是它的执行层；适合 DAG 而不是纯数据并行，见 [Taskflow](/04-runtimes/taskflow)。
- **自己写**的价值在于：当你的任务需要携带特殊状态（连接、事务、NUMA 归属），或者需要接入已有的内存分配器时，跑时往往不给你插手的缝隙。

## 八、陷阱清单

| 现象 | 原因 | 修法 |
| --- | --- | --- |
| 任务被执行两次 | 取出后没有从 deque 删除，或 CAS 后重试逻辑写错 | 取出与移除必须是同一个临界区 / 同一次 CAS |
| `wait_all()` 偶发不返回 | 先入队后计数，或忘记还构造函数里的 token | 先 `fetch_add`，再入队；token 机制 |
| 大量时间在 `try_to_lock` | victim 太少，或本地队列几乎是空的 | 增加任务总数、调整粒度、换个 victim 策略 |
| 4 线程只有 1.5 倍 | 任务体小于窃取代价 | 加大叶子粒度，或改用批处理 |
| 计数器伪共享 | 每线程计数器放在相邻地址 | `alignas(64)` 或 `hardware_destructive_interference_size` |
| 退出后仍有任务在跑 | `wait_all()` 之后又 `spawn` | 用状态机禁止提交，或改成常驻调度器 |

## 小结

- work-stealing 解决的是**负载不均**，不是**并行度不足**；任务总量太小，它无能为力。
- 一头一尾的约定让 owner 与 thief 的冲突面积最小；owner 拿尾部（热），thief 拿头部（粗）。
- 随机 victim + `try_to_lock`：宁可换一个 victim，也不要在别人的锁上排队。
- 终止条件是「未完成任务计数归零」，初值必须包含主线程持有的那个 token。
- 生产实现用 Chase-Lev 换掉 mutex，收益主要在窃取路径的延迟上，而不是吞吐。

下一页把线程、队列和内存落点放进同一个程序：[NUMA 感知流水线](./numa-pipeline)。
