// work_stealing.cpp —— 简化 work-stealing 调度器：每线程双端队列 + 随机 victim
//
// 结构：
//   * 每个工作线程一个 deque，只有 owner 会从尾部 push/pop（局部性最好）；
//   * 空闲线程随机挑一个 victim，从头部偷走“最老”的任务（大概率是粗粒度子树）；
//   * 一个 atomic pending 计数决定何时全部结束：任务 spawn 时 +1，跑完 -1。
//
// 与 TBB / Taskflow 的差别：真实实现对 deque 用 Chase-Lev 无锁环形缓冲，
// 只有 push/pop 的 owner 端是单生产者，窃取端用 CAS 抢占；本示例保留了
// 每队列一把互斥量，是为了让“窃取怎么选、任务怎么分”先看清楚。
// 见 docs/09-practice/work-stealing.md 的对比与代价分析。
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "affinity.h"
#include "stopwatch.h"

namespace {

int g_failures = 0;

void expect(bool ok, const std::string& what) {
  std::cout << (ok ? "[ ok ] " : "[FAIL] ") << what << '\n';
  if (!ok) {
    ++g_failures;
  }
}

class WorkStealingScheduler {
 public:
  using Task = std::function<void()>;

  explicit WorkStealingScheduler(unsigned nthreads) : nthreads_(nthreads == 0 ? 1 : nthreads) {
    queues_ = std::make_unique<Queue[]>(nthreads_);
    executed_.reset(new std::atomic<std::uint64_t>[nthreads_]);
    stolen_.reset(new std::atomic<std::uint64_t>[nthreads_]);
    for (unsigned i = 0; i < nthreads_; ++i) {
      executed_[i].store(0, std::memory_order_relaxed);
      stolen_[i].store(0, std::memory_order_relaxed);
    }
    // 初始为 1 是“所有者还欠一个 token”：wait_all() 还回去之后才可能归零，
    // 否则工作线程会在构造函数返回前就判定“没活了”而退出。
    pending_.store(1, std::memory_order_relaxed);
    for (unsigned i = 0; i < nthreads_; ++i) {
      workers_.emplace_back([this, i] { worker_loop(i); });
    }
  }

  ~WorkStealingScheduler() {
    wait_all();
    for (std::thread& t : workers_) {
      if (t.joinable()) {
        t.join();
      }
    }
  }

  WorkStealingScheduler(const WorkStealingScheduler&) = delete;
  WorkStealingScheduler& operator=(const WorkStealingScheduler&) = delete;

  // 任务内部派生新任务：进自己（当前 worker）的队列尾部。
  // 从主线程调用时落在 0 号队列，等价于 submit。
  void spawn(Task task) {
    const unsigned owner = t_owner;
    pending_.fetch_add(1, std::memory_order_acq_rel);
    {
      std::lock_guard lock(queues_[owner].mutex);
      queues_[owner].tasks.push_back(std::move(task));
    }
  }

  // 等待所有已 spawn 的任务结束。只能在所有外部 submit 之后调用。
  void wait_all() {
    if (!released_) {
      released_ = true;
      pending_.fetch_sub(1, std::memory_order_acq_rel);
    }
    while (pending_.load(std::memory_order_acquire) != 0) {
      std::this_thread::yield();
    }
  }

  std::uint64_t total_stolen() const {
    std::uint64_t sum = 0;
    for (unsigned i = 0; i < nthreads_; ++i) {
      sum += stolen_[i].load(std::memory_order_relaxed);
    }
    return sum;
  }

  std::vector<std::uint64_t> executed_per_worker() const {
    std::vector<std::uint64_t> out(nthreads_);
    for (unsigned i = 0; i < nthreads_; ++i) {
      out[i] = executed_[i].load(std::memory_order_relaxed);
    }
    return out;
  }

  std::vector<std::uint64_t> stolen_per_worker() const {
    std::vector<std::uint64_t> out(nthreads_);
    for (unsigned i = 0; i < nthreads_; ++i) {
      out[i] = stolen_[i].load(std::memory_order_relaxed);
    }
    return out;
  }

  unsigned size() const { return nthreads_; }

 private:
  struct Queue {
    std::mutex mutex;
    std::deque<Task> tasks;
  };

  static inline thread_local unsigned t_owner = 0;

  bool pop_local(unsigned i, Task& out) {
    std::lock_guard lock(queues_[i].mutex);
    if (queues_[i].tasks.empty()) {
      return false;
    }
    out = std::move(queues_[i].tasks.back());  // 尾部：最近入队，缓存最热
    queues_[i].tasks.pop_back();
    return true;
  }

  bool try_steal(unsigned i, std::mt19937& rng, Task& out) {
    if (nthreads_ < 2) {
      return false;
    }
    std::uniform_int_distribution<unsigned> pick(0, nthreads_ - 2);
    // 多试几个 victim：队尾正好被 owner 占着锁时不要死等。
    for (unsigned attempt = 0; attempt < nthreads_; ++attempt) {
      unsigned victim = pick(rng);
      if (victim >= i) {
        ++victim;  // 跳过自己
      }
      std::unique_lock lock(queues_[victim].mutex, std::try_to_lock);
      if (!lock.owns_lock() || queues_[victim].tasks.empty()) {
        continue;
      }
      out = std::move(queues_[victim].tasks.front());  // 头部：最老，粒度最粗
      queues_[victim].tasks.pop_front();
      stolen_[i].fetch_add(1, std::memory_order_relaxed);
      return true;
    }
    return false;
  }

  void worker_loop(unsigned i) {
    t_owner = i;
    std::mt19937 rng(0x9E3779B9u + i * 2654435761u);
    unsigned idle_rounds = 0;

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
        return;  // 全部完成，且不会再有人 spawn
      }
      // 空转退避：先让出时间片，连续多轮没活再睡一小会儿，
      // 避免 4 个工作线程把 4 颗核一直烧着。
      if (++idle_rounds < 256) {
        std::this_thread::yield();
      } else {
        std::this_thread::sleep_for(std::chrono::microseconds(50));
      }
    }
  }

  unsigned nthreads_;
  std::unique_ptr<Queue[]> queues_;
  std::unique_ptr<std::atomic<std::uint64_t>[]> executed_;
  std::unique_ptr<std::atomic<std::uint64_t>[]> stolen_;
  std::atomic<long long> pending_{0};
  bool released_{false};
  std::vector<std::thread> workers_;
};

// 防止编译器把求和循环折叠成闭式解：空的 asm 屏障让累加器每轮都“可见”。
#if defined(_MSC_VER)
#define GUIDE_NOINLINE __declspec(noinline)
inline void keep_alive(std::uint64_t& v) { (void)v; }
#else
#define GUIDE_NOINLINE __attribute__((noinline))
inline void keep_alive(std::uint64_t& v) { asm volatile("" : "+r"(v)); }
#endif

GUIDE_NOINLINE std::uint64_t sum_range(long long lo, long long hi) {
  std::uint64_t s = 0;
  for (long long i = lo; i < hi; ++i) {
    s += static_cast<std::uint64_t>(i * i);
    keep_alive(s);
  }
  return s;
}

// 递归求和：一半留在本地递归，一半 spawn 出去（可能被别的线程偷走）。
//
// 注意 sum_range()：LLVM 的 IndVarSimplify 能把“只用于返回值”的求和循环
// 换成闭式解，然后整段循环被删掉 —— 于是你测到的是 0 ns。加一条空的 asm
// 屏障让它没法这么干，代价是放弃向量化。这是有意为之：并行与串行两侧
// 用同一份叶子代码，比较才成立。
void sum_squares(WorkStealingScheduler& sched, long long lo, long long hi, long long grain,
                 std::atomic<std::uint64_t>& acc) {
  if (hi - lo <= grain) {
    acc.fetch_add(sum_range(lo, hi), std::memory_order_relaxed);
    return;
  }
  const long long mid = lo + (hi - lo) / 2;
  sched.spawn([&sched, lo, mid, grain, &acc] { sum_squares(sched, lo, mid, grain, acc); });
  sum_squares(sched, mid, hi, grain, acc);
}

std::uint64_t serial_sum_squares(long long lo, long long hi) { return sum_range(lo, hi); }

unsigned pick_workers() {
  const unsigned hw = std::thread::hardware_concurrency();
  return hw < 2 ? 1u : std::min(hw, 4u);
}

void test_exactly_once() {
  WorkStealingScheduler sched(pick_workers());
  std::atomic<int> counter{0};
  constexpr int kTasks = 1000;
  for (int i = 0; i < kTasks; ++i) {
    sched.spawn([&counter] { counter.fetch_add(1, std::memory_order_relaxed); });
  }
  sched.wait_all();
  expect(counter.load() == kTasks, "1000 个任务每个恰好执行一次");
  const auto executed = sched.executed_per_worker();
  std::uint64_t total = 0;
  for (const auto v : executed) {
    total += v;
  }
  expect(total == kTasks, "各 worker 执行计数之和等于任务数");
}

void test_recursive_sum() {
  constexpr long long kN = 2LL << 20;  // 2,097,152 个数，平方和约 3.1e18（uint64 内）
  constexpr long long kGrain = 8192;

  // 先除后乘，避免中间结果溢出 64 位：(n-1)*n*(2n-1) 会超过 1.8e19。
  const std::uint64_t expected = (kN * (kN - 1) / 2) * ((2 * kN - 1) / 3);

  {

    WorkStealingScheduler sched(pick_workers());
    std::atomic<std::uint64_t> acc{0};
    guide::Stopwatch sw;
    sched.spawn([&sched, &acc] { sum_squares(sched, 0, kN, kGrain, acc); });
    sched.wait_all();
    const double ms = sw.elapsed_ms();
    expect(acc.load() == expected, "递归求和结果与闭式解一致");

    const auto executed = sched.executed_per_worker();
    const auto stolen = sched.stolen_per_worker();
    std::cout << "\n  worker | executed | stolen\n";
    std::cout << "  -------+----------+-------\n";
    for (unsigned i = 0; i < sched.size(); ++i) {
      std::cout << "  " << i << "      | " << executed[i] << "      | " << stolen[i] << '\n';
    }
    std::cout << "  total stolen: " << sched.total_stolen() << '\n';

    guide::Stopwatch serial_sw;
    const std::uint64_t serial = serial_sum_squares(0, kN);
    const double serial_ms = serial_sw.elapsed_ms();
    std::cout << "  parallel: " << ms << " ms, serial: " << serial_ms << " ms, speedup "
              << (serial_ms / std::max(ms, 1e-9)) << "x (checksum " << serial << ")\n";
  }
}

void test_uneven_tasks() {
  // 8 个大小差 8 倍的任务：先做完自己那份的线程必须能偷别的活，
  // 否则总耗时会被最大的那个任务拖住。
  constexpr int kTasks = 8;
  std::atomic<std::uint64_t> acc{0};
  std::uint64_t expected = 0;
  for (int i = 0; i < kTasks; ++i) {
    expected += static_cast<std::uint64_t>(i + 1) * 1000003u;
  }

  WorkStealingScheduler sched(pick_workers());
  guide::Stopwatch sw;
  for (int i = 0; i < kTasks; ++i) {
    sched.spawn([&acc, i] {
      // 任务 i 做 (i+1) 份固定工作，最后把可预测的值加进去。
      volatile std::uint64_t sink = 0;
      const long long rounds = static_cast<long long>(i + 1) * 2000000;
      for (long long r = 0; r < rounds; ++r) {
        sink = sink + static_cast<std::uint64_t>(r & 7);
      }
      (void)sink;
      acc.fetch_add(static_cast<std::uint64_t>(i + 1) * 1000003u, std::memory_order_relaxed);
    });
  }
  sched.wait_all();
  const double ms = sw.elapsed_ms();
  expect(acc.load() == expected, "大小不均的 8 个任务结果正确（无重跑、无丢失）");
  std::cout << "  uneven tasks done in " << ms << " ms; total stolen "
            << sched.total_stolen() << '\n';
}

}  // namespace

int main() {
  std::cout << "=== work-stealing demo ===\n";
  std::cout << "available cpus: " << guide::available_cpus().size()
            << ", workers: " << pick_workers() << '\n';

  test_exactly_once();
  test_recursive_sum();
  test_uneven_tasks();

  std::cout << '\n' << (g_failures == 0 ? "all work_stealing checks passed"
                                        : std::to_string(g_failures) + " check(s) failed")
            << '\n';
  return g_failures == 0 ? 0 : 1;
}

