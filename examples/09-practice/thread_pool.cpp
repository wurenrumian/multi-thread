// thread_pool.cpp —— 固定线程池：有界任务队列 + 条件变量 + 优雅停止 + future
//
// 这个文件是 docs/09-practice/thread-pool.md 的可运行版本。文中贴出的关键片段
// 与本文件保持一致；改代码时请同步改文档。
//
// 运行：build/09-practice/thread_pool.exe（或 ctest -R thread_pool）
// 结果：打印吞吐量、绑核映射与测试结论；任何断言失败返回非 0。
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <exception>
#include <functional>
#include <future>
#include <iostream>
#include <latch>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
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

// ---------------------------------------------------------------------------
// 线程池本体
// ---------------------------------------------------------------------------
class ThreadPool {
 public:
  // threads  : 工作线程数；0 会被抬到 1
  // capacity : 队列里最多积压多少个未开始的任务（背压点）
  // cpus     : 可选绑核列表，第 i 个线程绑到 cpus[i % cpus.size()]
  explicit ThreadPool(std::size_t threads, std::size_t capacity,
                      std::vector<unsigned> cpus = {})
      : capacity_(capacity == 0 ? 1 : capacity), cpus_(std::move(cpus)) {
    if (threads == 0) {
      threads = 1;
    }
    workers_.reserve(threads);
    for (std::size_t i = 0; i < threads; ++i) {
      workers_.emplace_back([this, i] { worker_loop(i); });
    }
  }

  ~ThreadPool() {
    // 析构默认“跑完再走”。想让排队任务立刻作废，显式调用 shutdown_now()。
    shutdown();
  }

  ThreadPool(const ThreadPool&) = delete;
  ThreadPool& operator=(const ThreadPool&) = delete;

  // 提交任务，返回 future。队列满时阻塞调用者（背压）。
  template <class F, class... Args>
  auto submit(F&& f, Args&&... args)
      -> std::future<std::invoke_result_t<F, Args...>> {
    using R = std::invoke_result_t<F, Args...>;

    // packaged_task 负责把返回值/异常写进 future；shared_ptr 让它可被
    // std::function 拷贝，同时保证任务被丢弃时 future 收到 broken_promise。
    auto task = std::make_shared<std::packaged_task<R()>>(
        [f = std::forward<F>(f), ... args = std::forward<Args>(args)]() mutable -> R {
          return std::invoke(std::move(f), std::move(args)...);
        });
    std::future<R> result = task->get_future();

    {
      std::unique_lock lock(mutex_);
      not_full_.wait(lock, [this] { return stopping_ || queue_.size() < capacity_; });
      if (stopping_) {
        throw std::runtime_error("submit() on a stopped ThreadPool");
      }
      queue_.emplace_back([task] { (*task)(); });
      ++submitted_;
    }
    not_empty_.notify_one();
    return result;
  }

  // 停止并跑完队列中已有的任务，然后 join 所有线程。可重复调用。
  void shutdown() { stop(/*drain=*/true); }

  // 停止并丢弃队列中尚未开始的任务；正在跑的那个会跑完。
  void shutdown_now() { stop(/*drain=*/false); }

  std::size_t pending() const {
    std::lock_guard lock(mutex_);
    return queue_.size();
  }
  std::size_t size() const { return workers_.size(); }
  std::size_t executed() const { return executed_.load(std::memory_order_relaxed); }
  std::size_t submitted() const { return submitted_.load(std::memory_order_relaxed); }

 private:
  void stop(bool drain) {
    {
      std::lock_guard lock(mutex_);
      if (stopping_) {
        return;
      }
      stopping_ = true;
      if (!drain) {
        queue_.clear();
      }
    }
    // 两个方向都要叫醒：等待队列空的提交者、等待任务的工作线程。
    not_full_.notify_all();
    not_empty_.notify_all();
    for (std::thread& t : workers_) {
      if (t.joinable()) {
        t.join();
      }
    }
  }

  void worker_loop(std::size_t index) {
    // 绑核放在线程函数最前面：越早绑，越少机会在错误节点上碰内存。
    bool pinned = false;
    if (!cpus_.empty()) {
      pinned = guide::pin_to(cpus_[index % cpus_.size()]);
    }

    for (;;) {
      std::function<void()> job;
      {
        std::unique_lock lock(mutex_);
        not_empty_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
        if (queue_.empty()) {
          // 只有 stopping_ 且队列已空才会走到这里（spurious wakeup 由谓词挡掉）。
          return;
        }
        job = std::move(queue_.front());
        queue_.pop_front();
      }
      not_full_.notify_one();  // pop 之后一定有空位，务必在锁外通知
      executed_.fetch_add(1, std::memory_order_relaxed);

      try {
        job();
      } catch (...) {
        // 任务异常已经由 packaged_task 写进 future；这里再兜一层，
        // 防止某个非 packaged_task 任务把工作线程直接带死。
      }
      job = nullptr;  // 及时释放任务捕获的资源

      if (index == 0 && pinned) {
        // 仅用于观察：绑定后第一次迭代时的 CPU 号。
        static std::atomic<bool> reported{false};
        if (!reported.exchange(true)) {
          std::cout << "[info] worker 0 pinned to cpu " << cpus_[0]
                    << ", currently on cpu " << guide::current_cpu() << '\n';
        }
      }
    }
  }

  std::size_t capacity_;
  std::vector<unsigned> cpus_;

  mutable std::mutex mutex_;
  std::condition_variable not_empty_;
  std::condition_variable not_full_;
  std::deque<std::function<void()>> queue_;
  bool stopping_{false};

  std::atomic<std::size_t> submitted_{0};
  std::atomic<std::size_t> executed_{0};

  std::vector<std::thread> workers_;
};

unsigned pick_threads() {
  const unsigned hw = std::thread::hardware_concurrency();
  // 示例只用 4 个线程：够演示并发，又不会把机器占满。
  return hw < 2 ? 1u : std::min(hw, 4u);
}

// ---------------------------------------------------------------------------
// 测试
// ---------------------------------------------------------------------------
void test_results() {
  ThreadPool pool(pick_threads(), 64);
  constexpr int kTasks = 256;
  std::vector<std::future<long long>> futures;
  futures.reserve(kTasks);
  for (int i = 0; i < kTasks; ++i) {
    futures.push_back(pool.submit([i] { return static_cast<long long>(i) * i; }));
  }
  long long sum = 0;
  for (auto& f : futures) {
    sum += f.get();
  }
  // 0^2 + 1^2 + ... + (n-1)^2
  const long long n = kTasks;
  const long long expected = (n - 1) * n * (2 * n - 1) / 6;
  expect(sum == expected, "256 个任务的返回值求和正确 (" + std::to_string(sum) + ")");
  expect(pool.executed() == kTasks, "所有任务都被执行过");
}

void test_exception() {
  ThreadPool pool(2, 8);
  auto good = pool.submit([] { return 42; });
  auto bad = pool.submit([]() -> int { throw std::runtime_error("boom"); });
  expect(good.get() == 42, "正常任务的结果不受异常任务影响");
  bool caught = false;
  try {
    (void)bad.get();
  } catch (const std::runtime_error& e) {
    caught = std::string(e.what()) == "boom";
  }
  expect(caught, "任务抛出的异常通过 future 原样传回调用方");
  expect(pool.submit([] { return 7; }).get() == 7, "异常之后线程池仍可继续工作");
}

void test_backpressure() {
  // 容量 4、2 个线程、64 个任务：submit 一定会在某个点阻塞，
  // 但因为工作线程会消费，最终全部能提交完，不会死锁。
  ThreadPool pool(2, 4);
  std::atomic<int> done{0};
  std::vector<std::future<void>> futures;
  for (int i = 0; i < 64; ++i) {
    futures.push_back(pool.submit([&done] {
      std::this_thread::sleep_for(std::chrono::microseconds(200));
      done.fetch_add(1, std::memory_order_relaxed);
    }));
  }
  for (auto& f : futures) {
    f.get();
  }
  expect(done.load() == 64, "有界队列在背压下仍能完成全部 64 个任务");
  expect(pool.pending() == 0, "全部完成后队列为空");
}

void test_parallelism() {
  const unsigned threads = pick_threads();
  if (threads < 2) {
    std::cout << "[skip] 只有 1 个可用线程，跳过并发度检查\n";
    return;
  }
  ThreadPool pool(threads, 8);
  // 两个任务必须在“同时”处于运行态才能通过 latch：
  // 如果线程池实际只有一个执行线程，wait 会超时。
  std::latch both_started(2);
  std::atomic<bool> ok{true};
  auto rendezvous = [&both_started, &ok] {
    both_started.count_down();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!both_started.try_wait()) {
      if (std::chrono::steady_clock::now() >= deadline) {
        ok.store(false, std::memory_order_relaxed);
        return;
      }
      std::this_thread::yield();
    }
  };
  auto a = pool.submit(rendezvous);
  auto b = pool.submit(rendezvous);
  a.get();
  b.get();
  expect(ok.load(), "两个任务确实并发执行（latch 会合成功）");
}

void test_shutdown_drain() {
  std::atomic<int> ran{0};
  {
    ThreadPool pool(1, 256);
    for (int i = 0; i < 100; ++i) {
      pool.submit([&ran] { ran.fetch_add(1, std::memory_order_relaxed); });
    }
    pool.shutdown();  // drain：排队任务全部执行
    expect(pool.pending() == 0, "shutdown() 返回时队列已清空");
  }
  expect(ran.load() == 100, "shutdown() 会跑完已排队的 100 个任务");
}

void test_shutdown_now() {
  std::atomic<int> ran{0};
  ThreadPool pool(1, 256);
  std::vector<std::future<void>> futures;
  futures.push_back(pool.submit([] { std::this_thread::sleep_for(std::chrono::milliseconds(150)); }));
  for (int i = 0; i < 10; ++i) {
    futures.push_back(pool.submit([&ran] { ran.fetch_add(1, std::memory_order_relaxed); }));
  }
  pool.shutdown_now();
  expect(pool.pending() == 0, "shutdown_now() 丢弃排队任务");
  expect(ran.load() <= 1, "shutdown_now() 只允许正在跑的那个任务完成");

  std::size_t broken = 0;
  for (auto& f : futures) {
    try {
      f.get();
    } catch (const std::future_error&) {
      ++broken;  // 任务被销毁，promise 未兑现
    }
  }
  expect(broken >= 1, "被丢弃的任务让 future 抛 broken_promise 而不是永远阻塞");

  bool rejected = false;
  try {
    (void)pool.submit([] {});
  } catch (const std::runtime_error&) {
    rejected = true;
  }
  expect(rejected, "停止后 submit() 抛异常而不是静默吞掉任务");
}

void report_throughput() {
  ThreadPool pool(pick_threads(), 4096);
  constexpr int kTasks = 50000;
  guide::Stopwatch sw;
  std::vector<std::future<int>> futures;
  futures.reserve(kTasks);
  for (int i = 0; i < kTasks; ++i) {
    futures.push_back(pool.submit([i] { return i; }));
  }
  long long sum = 0;
  for (auto& f : futures) {
    sum += f.get();
  }
  const double seconds = static_cast<double>(sw.elapsed_ns()) / 1e9;
  std::cout << "\n[perf] " << kTasks << " 个空任务（含 future 开销）: "
            << static_cast<long long>(kTasks / seconds) << " tasks/s, 耗时 "
            << sw.elapsed_ms() << " ms, checksum " << sum << '\n';
  std::cout << "[perf] 读数包含 submit/future 分配成本，仅用于量级参考；"
            << "真实吞吐取决于任务体大小\n";
}

}  // namespace

int main() {
  std::cout << "=== thread pool demo ===\n";
  const auto cpus = guide::available_cpus();
  std::cout << "available cpus: " << cpus.size() << ", this thread runs on cpu "
            << guide::current_cpu() << '\n';

  std::vector<unsigned> pin_list;
  for (std::size_t i = 0; i < std::min<std::size_t>(cpus.size(), 4); ++i) {
    pin_list.push_back(cpus[i]);
  }
  {
    ThreadPool pool(pick_threads(), 16, pin_list);
    auto f = pool.submit([] { return guide::current_cpu(); });
    const unsigned cpu = f.get();
    std::cout << "[info] 一个任务实际执行在 cpu " << cpu << '\n';
    expect(pool.size() >= 1, "线程池创建了工作线程");
  }

  test_results();
  test_exception();
  test_backpressure();
  test_parallelism();
  test_shutdown_drain();
  test_shutdown_now();
  report_throughput();

  std::cout << '\n' << (g_failures == 0 ? "all thread_pool checks passed"
                                        : std::to_string(g_failures) + " check(s) failed")
            << '\n';
  return g_failures == 0 ? 0 : 1;
}
