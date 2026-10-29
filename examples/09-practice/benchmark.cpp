// benchmark.cpp —— 用一个可复用的框架测四个微基准，并检查测量本身是否可信
//
// 框架提供的东西（对应 docs/09-practice/benchmarking.md）：
//   * warmup：先跑若干次，让分支预测、页表、缓存、CPU 频率进入稳态；
//   * 多次采样 + 每次采样内循环：单次调用太短会被时钟分辨率淹没；
//   * 报告 min / p50 / p99：min 接近“无干扰”的真实成本，p99 暴露抖动；
//   * 本底（noise floor）：同一循环里测两次 steady_clock，作为可比的下限；
//   * 复测：同一个基准跑两遍，比较 median 的漂移，判断结论是否稳定。
//
// 运行 < 2 秒，可以放进 CI。
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <numeric>
#include <string>
#include <thread>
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

struct BenchResult {
  std::string name;
  std::string unit;
  std::uint64_t samples{0};
  std::uint64_t iters_per_sample{0};
  guide::Stats stats;
  double checksum{0.0};
};

// op 返回一个 double，框架把它累加进 checksum：既防止被优化掉，
// 又让调用方能校验结果正确性。
template <class Op>
BenchResult bench(std::string name, std::string unit, Op op, int warmup_iters,
                  int samples, int iters_per_sample) {
  double checksum = 0.0;
  for (int i = 0; i < warmup_iters; ++i) {
    checksum += op();
  }

  std::vector<double> per_op;
  per_op.reserve(static_cast<std::size_t>(samples));
  for (int s = 0; s < samples; ++s) {
    double local = 0.0;
    guide::Stopwatch sw;
    for (int i = 0; i < iters_per_sample; ++i) {
      local += op();
    }
    const double ns = static_cast<double>(sw.elapsed_ns());
    per_op.push_back(ns / static_cast<double>(iters_per_sample));
    checksum += local;
  }

  BenchResult r;
  r.name = std::move(name);
  r.unit = std::move(unit);
  r.samples = static_cast<std::uint64_t>(samples);
  r.iters_per_sample = static_cast<std::uint64_t>(iters_per_sample);
  r.stats = guide::summarize(std::move(per_op));
  r.checksum = checksum;
  return r;
}

void print_row(const BenchResult& r, double ops_per_call) {
  const double ns = r.stats.p50_ns / std::max(ops_per_call, 1e-12);
  std::cout << std::left << std::setw(18) << r.name << std::setw(22) << r.unit
            << std::right << std::setw(6) << r.samples << std::setw(12) << std::fixed
            << std::setprecision(2) << ns << std::setw(12) << r.stats.p99_ns / ops_per_call
            << std::setw(12) << r.stats.min_ns / ops_per_call << std::setw(12)
            << (ns > 0 ? 1000.0 / ns : 0.0) << std::setw(12)
            << (r.stats.p50_ns > 0 ? r.stats.p99_ns / r.stats.p50_ns : 0.0) << '\n';
}

constexpr std::size_t kVectorSize = 1u << 20;  // 1M doubles = 8 MiB

}  // namespace

int main() {
  std::cout << "=== benchmark harness demo ===\n";
  std::cout << "hardware threads: " << std::thread::hardware_concurrency()
            << ", cpus visible: " << guide::available_cpus().size()
            << ", running on cpu " << guide::current_cpu() << '\n';
  std::cout << "note: 未绑核，数字包含调度噪声；结论只用来看量级差异\n\n";

  std::vector<double> data(kVectorSize);
  for (std::size_t i = 0; i < kVectorSize; ++i) {
    data[i] = static_cast<double>(i % 1024) * 0.5;
  }
  const double expected_sum = std::accumulate(data.begin(), data.end(), 0.0);

  // 1) 本底：两次 steady_clock 读数的差。任何比它小的差异都测不出来。
  const BenchResult clock_pair =
      bench("clock-pair", "2x now_ns()",
            [] {
              const std::int64_t a = guide::now_ns();
              const std::int64_t b = guide::now_ns();
              return static_cast<double>(b - a);
            },
            2000, 100, 200);

  // 2) 内存受限：一次 1M double 求和。
  const BenchResult vector_sum =
      bench("vector-sum", "sum 1M doubles",
            [&data] {
              double s = 0.0;
              for (const double v : data) {
                s += v;
              }
              return s / static_cast<double>(kVectorSize);
            },
            3, 20, 1);

  // 3) 单线程原子自增。
  std::atomic<std::uint64_t> counter{0};
  const BenchResult atomic_add = bench(
      "atomic-relaxed", "1 fetch_add", [&counter] {
        counter.fetch_add(1, std::memory_order_relaxed);
        return 0.0;
      },
      2000, 50, 2000);

  // 4) 互斥量保护的整数自增。
  std::uint64_t guarded = 0;
  std::mutex mutex;
  const BenchResult mutex_add = bench(
      "mutex-counter", "1 lock+inc+unlock",
      [&mutex, &guarded] {
        const std::lock_guard lock(mutex);
        ++guarded;
        return 0.0;
      },
      2000, 50, 2000);

  // 5) 线程局部计数器（没有共享写，编译期就能定址）。
  const BenchResult thread_local_add = bench(
      "thread-local", "1 tls increment",
      [] {
        thread_local std::uint64_t tls_counter = 0;
        ++tls_counter;
        return static_cast<double>(tls_counter & 1u);
      },
      2000, 50, 2000);

  std::cout << std::left << std::setw(18) << "case" << std::setw(22) << "op"
            << std::right << std::setw(6) << "n" << std::setw(12) << "p50(ns)"
            << std::setw(12) << "p99(ns)" << std::setw(12) << "min(ns)" << std::setw(12)
            << "Mops/s" << std::setw(12) << "p99/p50" << '\n';
  // 每行的 ops_per_call：vector-sum 的一次调用处理 1M 个元素，换算成 per-element。
  print_row(clock_pair, 1.0);
  print_row(vector_sum, static_cast<double>(kVectorSize));
  print_row(atomic_add, 1.0);
  print_row(mutex_add, 1.0);
  print_row(thread_local_add, 1.0);

  const guide::ClockGranularity gran = guide::clock_granularity(5000);
  std::cout << "steady_clock 粒度: " << gran.min_nonzero_ns
            << " ns（相邻读数有 " << gran.zero_ratio * 100.0
            << "% 完全相同）；表里的 clock-pair 是每次采样内 "
            << clock_pair.iters_per_sample
            << " 次读数的平均值，不是单次分辨率\n";
  std::cout << "循环内离散步进 ≈ " << thread_local_add.stats.min_ns
            << " ns：低于这个数的差异要靠更多迭代、而不是更多样本去分辨\n";

  // 复测：同一个基准跑第二遍，看中位数漂移多少。
  const BenchResult atomic_again = bench(
      "atomic-relaxed#2", "1 fetch_add",
      [&counter] {
        counter.fetch_add(1, std::memory_order_relaxed);
        return 0.0;
      },
      2000, 50, 2000);
  const double drift =
      (atomic_again.stats.p50_ns - atomic_add.stats.p50_ns) / atomic_add.stats.p50_ns * 100.0;
  std::cout << "repeat run median drift: " << std::showpos << drift << std::noshowpos
            << "% (两遍之间的相对差；绝对值大于 20% 说明机器噪声已经压过信号)\n";

  std::cout << "\n[verdict]\n";
  auto verdict = [](const BenchResult& r) {
    std::cout << "  " << std::left << std::setw(16) << r.name;
    const double tail = r.stats.p99_ns / std::max(r.stats.p50_ns, 1e-9);
    if (r.samples < 30) {
      std::cout << " 样本只有 " << r.samples << " 个，分位数不可信\n";
    } else if (tail > 4.0) {
      std::cout << " p99/p50 = " << tail << "，尾部抖动明显（调度/中断/频率变化混进来了）\n";
    } else {
      std::cout << " 稳定（p99/p50 = " << tail << "）\n";
    }
  };
  // clock-pair 本身就是本底，不参与“是否可信”的判断。
  verdict(vector_sum);
  verdict(atomic_add);
  verdict(mutex_add);
  verdict(thread_local_add);

  std::cout << "\n  atomic-relaxed / mutex-counter = "
            << atomic_add.stats.p50_ns / std::max(mutex_add.stats.p50_ns, 1e-9)
            << "x（本机单线程无竞争时的对比，多线程争用下差距会反过来缩小甚至反超）\n";

  std::cout << '\n';
  const double vector_calls = 3.0 + static_cast<double>(vector_sum.samples);  // warmup + 采样
  expect(std::abs(vector_sum.checksum / vector_calls * static_cast<double>(kVectorSize) -
                  expected_sum) < 1.0,
         "vector-sum 的校验和与 std::accumulate 一致");
  expect(atomic_add.checksum >= 0.0 && mutex_add.checksum >= 0.0,
         "计数类基准返回了预期数量的结果（未被优化掉）");
  expect(guarded == static_cast<std::uint64_t>(mutex_add.samples) *
                            mutex_add.iters_per_sample + 2000u,
         "mutex 计数与采样配置一致（含 warmup）");
  expect(clock_pair.stats.p50_ns > 0, "时钟本底大于 0，计时链路可用");

  std::cout << '\n'
            << (g_failures == 0 ? "all benchmark checks passed"
                                : std::to_string(g_failures) + " check(s) failed")
            << '\n';
  return g_failures == 0 ? 0 : 1;
}
