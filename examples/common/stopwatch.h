// stopwatch.h —— 计时与分位数统计（header-only，无第三方依赖）
//
// 用法：
//   guide::Stopwatch sw;
//   ...被测代码...
//   double ns = static_cast<double>(sw.elapsed_ns());
//
//   std::vector<double> samples;            // 每次迭代一个样本，单位纳秒
//   guide::Stats s = guide::summarize(samples);   // 注意：summarize 会原地排序
//   guide::print_stats_row("handoff", s);
//
// 设计取舍：
//   * 只用 steady_clock。system_clock 会被 NTP / 手动改时间影响，测延迟时不可用。
//   * 分位数用线性插值（位置 q*(n-1)）。样本量小于 100 时 p99 基本等于最大值，
//     这类样本只适合看量级，不适合下结论；报告里要写清楚 n。
//   * 不做多线程聚合，避免引入锁；每个线程自己收集，最后在主线程合并。
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <ostream>
#include <string_view>
#include <vector>

namespace guide {

using clock_type = std::chrono::steady_clock;

// 单调时钟的纳秒读数。作为时间戳做差使用，绝对值没有意义。
inline std::int64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             clock_type::now().time_since_epoch())
      .count();
}

class Stopwatch {
 public:
  Stopwatch() : start_(clock_type::now()) {}

  void reset() { start_ = clock_type::now(); }

  std::int64_t elapsed_ns() const {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(clock_type::now() -
                                                                start_)
        .count();
  }

  double elapsed_ms() const { return static_cast<double>(elapsed_ns()) / 1e6; }

 private:
  clock_type::time_point start_;
};

struct Stats {
  std::size_t count{0};
  double min_ns{0.0};
  double p50_ns{0.0};
  double p95_ns{0.0};
  double p99_ns{0.0};
  double p999_ns{0.0};
  double max_ns{0.0};
  double mean_ns{0.0};
  double stddev_ns{0.0};
};

// sorted 必须已按升序排列；q 取 [0,1]。
inline double percentile(const std::vector<double>& sorted, double q) {
  if (sorted.empty()) {
    return 0.0;
  }
  const double pos = q * static_cast<double>(sorted.size() - 1);
  const auto lo = static_cast<std::size_t>(pos);
  const auto hi = std::min(lo + 1, sorted.size() - 1);
  const double frac = pos - static_cast<double>(lo);
  return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

// 传入的 vector 按值接收并排序，调用方的样本顺序会被打乱。
inline Stats summarize(std::vector<double> samples) {
  Stats s;
  s.count = samples.size();
  if (samples.empty()) {
    return s;
  }
  std::sort(samples.begin(), samples.end());
  s.min_ns = samples.front();
  s.max_ns = samples.back();
  s.p50_ns = percentile(samples, 0.50);
  s.p95_ns = percentile(samples, 0.95);
  s.p99_ns = percentile(samples, 0.99);
  s.p999_ns = percentile(samples, 0.999);

  double sum = 0.0;
  for (const double v : samples) {
    sum += v;
  }
  s.mean_ns = sum / static_cast<double>(samples.size());

  double acc = 0.0;
  for (const double v : samples) {
    const double d = v - s.mean_ns;
    acc += d * d;
  }
  s.stddev_ns = std::sqrt(acc / static_cast<double>(samples.size()));
  return s;
}

inline void print_stats_header(std::ostream& os = std::cout) {
  os << std::left << std::setw(20) << "case" << std::right << std::setw(9) << "n"
     << std::setw(11) << "p50(ns)" << std::setw(11) << "p95(ns)" << std::setw(11)
     << "p99(ns)" << std::setw(11) << "p999(ns)" << std::setw(11) << "max(ns)"
     << std::setw(11) << "stddev" << '\n';
}

inline void print_stats_row(std::string_view label, const Stats& s,
                            std::ostream& os = std::cout) {
  os << std::left << std::setw(20) << label << std::right << std::setw(9) << s.count
     << std::fixed << std::setprecision(1) << std::setw(11) << s.p50_ns
     << std::setw(11) << s.p95_ns << std::setw(11) << s.p99_ns << std::setw(11)
     << s.p999_ns << std::setw(11) << s.max_ns << std::setw(11) << s.stddev_ns
     << '\n';
}

// 时钟粒度探针：连续读两次 steady_clock，看最小非零增量和“读数为 0”的比例。
// Windows 上 steady_clock 走 QPC，常见粒度是 100 ns；单次测量的差异小于两个
// tick 时，读数会直接为 0 —— 这时候分位数没有意义，只能靠循环内累加摊销。
struct ClockGranularity {
  double min_nonzero_ns{0.0};
  double zero_ratio{0.0};
};

inline ClockGranularity clock_granularity(int samples = 20000) {
  std::vector<double> deltas;
  deltas.reserve(static_cast<std::size_t>(samples));
  for (int i = 0; i < samples; ++i) {
    const std::int64_t a = now_ns();
    const std::int64_t b = now_ns();
    deltas.push_back(static_cast<double>(b - a));
  }
  std::sort(deltas.begin(), deltas.end());
  ClockGranularity g;
  const auto it = std::upper_bound(deltas.begin(), deltas.end(), 0.0);
  g.min_nonzero_ns = it == deltas.end() ? 0.0 : *it;
  const auto zeros = static_cast<double>(it - deltas.begin());
  g.zero_ratio = zeros / static_cast<double>(deltas.size());
  return g;
}

}  // namespace guide
