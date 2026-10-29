// numa_pipeline.cpp —— 生产者/消费者流水线：每节点本地队列 + 批量 + 背压
//
// 本机（单 NUMA 节点）跑起来时，"跨节点投递"会降级成本地投递；程序会显式
// 打印这个降级，而不是假装做了远端实验。多节点机器上，生产者会把物品投到
// 相邻节点的队列，消费者只从自己节点的队列取，从而把"跨节点"变成一次显式
// 的队列投递，而不是隐式的远端访存。
//
// 输出：
//   * 每个生产者/消费者线程的绑核结果、开始/结束时的 CPU 与 NUMA 节点；
//   * 每节点队列的入队/出队量与峰值深度（背压是否真的生效）；
//   * batch = 1 与 batch = 32 两次运行的吞吐、排队停留时间分位数对比。
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "affinity.h"
#include "numa.h"
#include "stopwatch.h"

namespace {

int g_failures = 0;

void expect(bool ok, const std::string& what) {
  std::cout << (ok ? "[ ok ] " : "[FAIL] ") << what << '\n';
  if (!ok) {
    ++g_failures;
  }
}

struct Item {
  std::uint64_t value;
  std::int64_t enqueue_ns;
};

// 多生产者/多消费者的有界队列，支持批量弹出。批量是流水线的关键：
// 每取一个就抢一次锁，锁的开销会直接进入每条消息的延迟。
template <class T>
class BoundedQueue {
 public:
  explicit BoundedQueue(std::size_t capacity) : capacity_(capacity) {}

  void push(T value) {
    std::unique_lock lock(mutex_);
    not_full_.wait(lock, [this] { return closed_ || items_.size() < capacity_; });
    if (closed_) {
      return;  // 关闭后生产者不再投递；示例里关闭发生在生产者 join 之后
    }
    items_.push_back(std::move(value));
    ++enqueued_;
    peak_ = std::max(peak_, items_.size());
    not_empty_.notify_one();
  }

  // 阻塞直到有数据或队列关闭。返回取的条数；返回 0 表示已关闭且排空。
  std::size_t pop_batch(std::vector<T>& out, std::size_t max_batch) {
    std::unique_lock lock(mutex_);
    not_empty_.wait(lock, [this] { return closed_ || !items_.empty(); });
    out.clear();
    const std::size_t want = std::min(max_batch, items_.size());
    out.reserve(want);
    for (std::size_t i = 0; i < want; ++i) {
      out.push_back(std::move(items_.front()));
      items_.pop_front();
    }
    dequeued_ += want;
    if (want != 0) {
      not_full_.notify_all();
    }
    return want;
  }

  void close() {
    {
      std::lock_guard lock(mutex_);
      closed_ = true;
    }
    not_empty_.notify_all();
    not_full_.notify_all();
  }

  std::size_t enqueued() const {
    std::lock_guard lock(mutex_);
    return enqueued_;
  }
  std::size_t dequeued() const {
    std::lock_guard lock(mutex_);
    return dequeued_;
  }
  std::size_t peak() const {
    std::lock_guard lock(mutex_);
    return peak_;
  }

 private:
  std::size_t capacity_;
  mutable std::mutex mutex_;
  std::condition_variable not_empty_;
  std::condition_variable not_full_;
  std::deque<T> items_;
  bool closed_{false};
  std::size_t enqueued_{0};
  std::size_t dequeued_{0};
  std::size_t peak_{0};
};

struct ThreadReport {
  std::string role;
  bool pin_requested{false};
  bool pin_ok{false};
  unsigned pinned_cpu{0};
  unsigned cpu_start{0};
  unsigned cpu_end{0};
  int node_start{-1};
  int node_end{-1};
};

struct RunResult {
  double ms{0.0};
  std::uint64_t items{0};
  std::uint64_t checksum{0};
  std::size_t peak_depth{0};
  guide::Stats residence;
  std::vector<ThreadReport> threads;
  std::vector<std::size_t> per_node_enqueued;
  std::vector<std::size_t> per_node_dequeued;
};

std::string node_text(int node) {
  return node < 0 ? std::string("-") : std::to_string(node);
}

constexpr std::size_t kItems = 100000;
constexpr std::size_t kProducers = 2;
constexpr std::size_t kConsumers = 2;
constexpr std::size_t kQueueCapacity = 512;

RunResult run_once(std::size_t batch) {
  const unsigned node_count = std::max(1u, guide::numa_node_count());
  const unsigned active_nodes = std::min<unsigned>(node_count, kConsumers);
  const auto cpus = guide::available_cpus();

  std::vector<std::unique_ptr<BoundedQueue<Item>>> queues;
  queues.reserve(active_nodes);
  for (unsigned n = 0; n < active_nodes; ++n) {
    queues.push_back(std::make_unique<BoundedQueue<Item>>(kQueueCapacity));
  }

  RunResult result;
  result.threads.resize(kProducers + kConsumers);
  std::vector<std::vector<std::int64_t>> residence(kConsumers);
  std::vector<std::uint64_t> partial_sum(kConsumers, 0);
  std::vector<std::uint64_t> partial_count(kConsumers, 0);
  std::vector<std::thread> consumers;
  std::vector<std::thread> producers;
  consumers.reserve(kConsumers);
  producers.reserve(kProducers);

  const bool want_pin = cpus.size() >= kProducers + kConsumers;

  // 先把生产者/消费者的“角色”写好，线程内部只填自己的那一格，无需加锁。
  for (std::size_t p = 0; p < kProducers; ++p) {
    result.threads[p].role = "producer " + std::to_string(p);
    result.threads[p].pin_requested = want_pin;
  }
  for (std::size_t c = 0; c < kConsumers; ++c) {
    result.threads[kProducers + c].role = "consumer " + std::to_string(c);
    result.threads[kProducers + c].pin_requested = want_pin;
  }

  const std::uint64_t per_producer = static_cast<std::uint64_t>(kItems / kProducers);
  guide::Stopwatch sw;

  // 消费者先起：避免生产者一开始就把有界队列填满而阻塞在背压上。
  for (std::size_t c = 0; c < kConsumers; ++c) {
    consumers.emplace_back([&, c] {
      ThreadReport& rep = result.threads[kProducers + c];
      // 消费者固定消费自己节点的队列；多节点时这决定了内存的落点。
      const unsigned home = static_cast<unsigned>(c) % active_nodes;
      if (want_pin) {
        // 按 CPU 编号顺序绑核；真要多节点本地性，得按 guide::node_cpu_mask()
        // 从自己节点的 CPU 里挑，而不是顺着编号取。
        const unsigned cpu = cpus[(kProducers + c) % cpus.size()];
        rep.pinned_cpu = cpu;
        rep.pin_ok = guide::pin_to(cpu);
      }
      rep.cpu_start = guide::current_cpu();
      rep.node_start = guide::current_numa_node();

      std::vector<Item> local;
      local.reserve(batch);
      for (;;) {
        const std::size_t got = queues[home]->pop_batch(local, batch);
        if (got == 0) {
          break;
        }
        const std::int64_t now = guide::now_ns();
        for (const Item& item : local) {
          partial_sum[c] += item.value;
          ++partial_count[c];
          residence[c].push_back(now - item.enqueue_ns);
        }
      }
      rep.cpu_end = guide::current_cpu();
      rep.node_end = guide::current_numa_node();
    });
  }

  for (std::size_t p = 0; p < kProducers; ++p) {
    producers.emplace_back([&, p] {
      ThreadReport& rep = result.threads[p];
      if (want_pin) {
        const unsigned cpu = cpus[p % cpus.size()];
        rep.pinned_cpu = cpu;
        rep.pin_ok = guide::pin_to(cpu);
      }
      rep.cpu_start = guide::current_cpu();
      rep.node_start = guide::current_numa_node();

      // 多节点时按“生产者编号 → 队列编号”投递：生产者按 cpus[0..1] 绑核，
      // 所以 p=1 这一路通常就是跨节点投递，把远端访存变成一次显式的队列操作。
      const unsigned target = static_cast<unsigned>(p) % active_nodes;
      for (std::size_t i = 0; i < per_producer; ++i) {
        const std::uint64_t value = p + i * kProducers;
        queues[target]->push(Item{value, guide::now_ns()});
      }
      rep.cpu_end = guide::current_cpu();
      rep.node_end = guide::current_numa_node();
    });
  }

  for (std::thread& t : producers) {
    t.join();
  }
  for (auto& q : queues) {
    q->close();  // 生产者全部结束，通知消费者排空后退出
  }
  for (std::thread& t : consumers) {
    t.join();
  }
  result.ms = sw.elapsed_ms();

  std::vector<double> all_residence;
  for (std::size_t c = 0; c < kConsumers; ++c) {
    result.items += partial_count[c];
    result.checksum += partial_sum[c];
    all_residence.insert(all_residence.end(), residence[c].begin(), residence[c].end());
  }
  result.residence = guide::summarize(std::move(all_residence));

  for (auto& q : queues) {
    result.peak_depth = std::max(result.peak_depth, q->peak());
    result.per_node_enqueued.push_back(q->enqueued());
    result.per_node_dequeued.push_back(q->dequeued());
  }
  return result;
}

void print_run(const char* label, const RunResult& r) {
  const double seconds = std::max(r.ms, 1e-9) / 1000.0;
  std::cout << "\n[" << label << "] " << r.items << " items, " << r.ms << " ms, "
            << static_cast<long long>(static_cast<double>(r.items) / seconds)
            << " items/s, peak queue depth " << r.peak_depth << '/' << kQueueCapacity << '\n';
  std::cout << "  checksum " << r.checksum << " (expected "
            << static_cast<std::uint64_t>(kItems) * (kItems - 1) / 2 << ")\n";
  guide::print_stats_header();
  guide::print_stats_row("queue residence", r.residence);

  std::cout << "  role        pinned  pin_ok  cpu(start->end)  node(start->end)\n";
  for (const ThreadReport& t : r.threads) {
    std::cout << "  " << std::left << std::setw(12) << t.role << std::setw(8)
              << (t.pin_requested ? std::to_string(t.pinned_cpu) : std::string("-"))
              << std::setw(8) << (t.pin_ok ? "yes" : "no") << std::setw(17)
              << (std::to_string(t.cpu_start) + "->" + std::to_string(t.cpu_end))
              << node_text(t.node_start) + "->" + node_text(t.node_end) << '\n';
  }
  for (std::size_t n = 0; n < r.per_node_enqueued.size(); ++n) {
    std::cout << "  node " << n << " queue: enqueued " << r.per_node_enqueued[n]
              << ", dequeued " << r.per_node_dequeued[n] << '\n';
  }
}

}  // namespace

int main() {
  std::cout << "=== numa pipeline demo ===\n";
  const unsigned nodes = guide::numa_node_count();
  const auto cpus = guide::available_cpus();
  std::cout << "numa nodes: " << nodes << ", available cpus: " << cpus.size() << '\n';
  if (nodes <= 1) {
    std::cout << "[info] 单节点机器：跨节点投递降级为本地投递（示例仍走完整队列路径）\n";
  } else {
    std::cout << "[info] 多节点机器：生产者按节点投递，消费者只取本地队列\n";
  }
  for (unsigned n = 0; n < nodes; ++n) {
    std::cout << "  node " << n << " cpu mask: 0x" << std::hex
              << guide::node_cpu_mask(n) << std::dec << '\n';
  }
  std::cout << "this thread: cpu " << guide::current_cpu() << ", node "
            << node_text(guide::current_numa_node()) << '\n';

  const RunResult small_batch = run_once(1);
  print_run("batch=1", small_batch);

  const RunResult big_batch = run_once(32);
  print_run("batch=32", big_batch);

  std::cout << '\n';
  expect(small_batch.items == kItems, "batch=1: 所有物品都被消费");
  expect(small_batch.checksum == static_cast<std::uint64_t>(kItems) * (kItems - 1) / 2,
         "batch=1: 校验和正确");
  expect(big_batch.items == kItems, "batch=32: 所有物品都被消费");
  expect(big_batch.checksum == static_cast<std::uint64_t>(kItems) * (kItems - 1) / 2,
         "batch=32: 校验和正确");
  expect(small_batch.per_node_enqueued.size() == big_batch.per_node_enqueued.size() &&
             small_batch.per_node_enqueued.size() >= 1 &&
             small_batch.per_node_enqueued.size() <= kConsumers,
         "队列按活跃 NUMA 节点数创建");
  std::cout << "  (queue capacity " << kQueueCapacity
            << "；peak 顶到容量说明背压已经生效，生产者被队列拦住而不是无限堆积)\n";

  std::cout << '\n'
            << (g_failures == 0 ? "all numa_pipeline checks passed"
                                : std::to_string(g_failures) + " check(s) failed")
            << '\n';
  return g_failures == 0 ? 0 : 1;
}
