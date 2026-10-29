// low_latency.cpp —— 忙等 vs 阻塞：一次往返（round-trip）的延迟分布对比
//
// 两个变体做同一件事：主线程发出第 r 轮请求，应答线程收到后回一个 ack。
//   busy    : 两个 cache line 对齐的原子变量 + _mm_pause()，应答线程常驻自旋；
//   blocking: mutex + condition_variable，每轮两次 futex 唤醒。
//
// 规模刻意压小（默认 2 万 / 3 千轮，共几百毫秒），既能看到数量级差异，
// 又不会长期占满两颗核。真实的低延迟服务还需要隔离核、关闭 C-state、
// 固定频率等前提，见 docs/09-practice/low-latency.md 的边界说明。
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
#include <immintrin.h>
#endif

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

inline void cpu_relax() {
#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
  _mm_pause();
#elif defined(__aarch64__) || defined(__arm__)
  asm volatile("yield" ::: "memory");
#else
  std::this_thread::yield();
#endif
}

// 两个计数器各占一条 cache line，避免自旋读和写回互相打伪共享。
struct alignas(64) Signal {
  std::atomic<std::uint64_t> seq{0};
  std::atomic<std::uint64_t> ack{0};
  char padding[64 - 2 * sizeof(std::atomic<std::uint64_t>)];
};

// 测量本底：steady_clock 的读数量化粒度。低于两个 tick 的差异读不出来。
guide::ClockGranularity clock_probe() { return guide::clock_granularity(); }

std::vector<double> busy_round_trips(int rounds, unsigned main_cpu, unsigned peer_cpu) {
  auto signal = std::make_unique<Signal>();
  std::atomic<std::uint64_t> served{0};
  constexpr std::uint64_t kStop = ~std::uint64_t{0};

  std::thread responder([&] {
    if (peer_cpu != main_cpu) {
      guide::pin_to(peer_cpu);
    }
    std::uint64_t seen = 0;
    for (;;) {
      const std::uint64_t v = signal->seq.load(std::memory_order_acquire);
      if (v == kStop) {
        break;
      }
      if (v != seen) {
        seen = v;
        signal->ack.store(v, std::memory_order_release);
        served.fetch_add(1, std::memory_order_relaxed);
      } else {
        cpu_relax();
      }
    }
  });

  std::vector<double> samples;
  samples.reserve(static_cast<std::size_t>(rounds));
  for (int r = 1; r <= rounds; ++r) {
    const std::int64_t t0 = guide::now_ns();
    signal->seq.store(static_cast<std::uint64_t>(r), std::memory_order_release);
    while (signal->ack.load(std::memory_order_acquire) != static_cast<std::uint64_t>(r)) {
      cpu_relax();
    }
    samples.push_back(static_cast<double>(guide::now_ns() - t0));
  }
  signal->seq.store(kStop, std::memory_order_release);
  responder.join();

  expect(served.load() == static_cast<std::uint64_t>(rounds),
         "busy: 每一轮都收到应答（没有丢失唤醒）");
  return samples;
}

std::vector<double> blocking_round_trips(int rounds, unsigned main_cpu, unsigned peer_cpu,
                                         std::chrono::microseconds idle_gap,
                                         const char* label) {
  std::mutex mutex;
  std::condition_variable cv_request;
  std::condition_variable cv_reply;
  std::uint64_t seq = 0;
  std::uint64_t ack = 0;
  bool stop = false;
  std::uint64_t served = 0;

  std::thread responder([&] {
    if (peer_cpu != main_cpu) {
      guide::pin_to(peer_cpu);
    }
    std::uint64_t acked = 0;
    std::unique_lock lock(mutex);
    for (;;) {
      cv_request.wait(lock, [&] { return stop || seq > acked; });
      if (seq > acked) {
        acked = seq;
        ack = seq;
        ++served;
        cv_reply.notify_one();
      } else {
        break;  // stop 且没有新请求
      }
    }
  });

  std::vector<double> samples;
  samples.reserve(static_cast<std::size_t>(rounds));
  for (int r = 1; r <= rounds; ++r) {
    if (idle_gap.count() > 0) {
      // 空转一小段再发请求，让应答线程真正进入内核等待。
      // 用自旋而不是 sleep_for：Windows 默认的 sleep 粒度是毫秒级，
      // 1000 轮 sleep(200us) 会把测试拖到 15 秒。
      const std::int64_t until = guide::now_ns() + idle_gap.count() * 1000;
      while (guide::now_ns() < until) {
        cpu_relax();
      }
    }
    const std::int64_t t0 = guide::now_ns();
    {
      std::lock_guard lock(mutex);
      seq = static_cast<std::uint64_t>(r);
    }
    cv_request.notify_one();
    {
      std::unique_lock lock(mutex);
      cv_reply.wait(lock, [&] { return ack >= static_cast<std::uint64_t>(r); });
    }
    samples.push_back(static_cast<double>(guide::now_ns() - t0));
  }
  {
    std::lock_guard lock(mutex);
    stop = true;
  }
  cv_request.notify_one();
  responder.join();

  expect(served == static_cast<std::uint64_t>(rounds),
         std::string(label) + ": 每一轮都收到应答（没有被吞掉的唤醒）");
  return samples;
}

}  // namespace

int main() {
  std::cout << "=== low latency handoff demo ===\n";
  const auto cpus = guide::available_cpus();
  const unsigned peer_cpu = cpus.size() >= 2 ? cpus[1] : cpus[0];

  bool main_pinned = false;
  if (cpus.size() >= 2) {
    // 主线程也钉住：否则它自己在测量期间迁移，抖动会记到“等待方式”头上。
    main_pinned = guide::pin_to(cpus[0]);
  }
  // 绑完再读一次：下面两个函数用 main_cpu 判断“对端是不是和自己同核”，
  // 拿绑核前的旧值会让这个判断失准。
  const unsigned main_cpu = guide::current_cpu();

  std::cout << "available cpus: " << cpus.size() << ", main on cpu "
            << guide::current_cpu() << (main_pinned ? " (pinned)" : " (unpinned)")
            << ", responder pinned to cpu " << peer_cpu << '\n';
  if (cpus.size() < 2) {
    std::cout << "[warn] 只有一个可用 CPU，延迟数字会混入同核时间片切换\n";
  }

  const guide::ClockGranularity gran = clock_probe();
  std::cout << "steady_clock 粒度: 最小非零增量 " << gran.min_nonzero_ns
            << " ns, 相邻两次读数相同的比例 " << gran.zero_ratio * 100.0
            << "%（小于两个 tick 的差异读不出来）\n\n";

  constexpr int kBusyRounds = 20000;
  constexpr int kBlockingRounds = 3000;
  constexpr int kIdleRounds = 1000;

  auto busy = busy_round_trips(kBusyRounds, main_cpu, peer_cpu);
  auto blocking_tight =
      blocking_round_trips(kBlockingRounds, main_cpu, peer_cpu, std::chrono::microseconds(0),
                           "blocking(tight)");
  auto blocking_idle = blocking_round_trips(kIdleRounds, main_cpu, peer_cpu,
                                            std::chrono::microseconds(20), "blocking(idle)");

  const guide::Stats busy_stats = guide::summarize(busy);
  const guide::Stats blocking_stats = guide::summarize(blocking_tight);
  const guide::Stats idle_stats = guide::summarize(blocking_idle);

  guide::print_stats_header();
  guide::print_stats_row("busy-wait", busy_stats);
  guide::print_stats_row("block+cv tight", blocking_stats);
  guide::print_stats_row("block+cv idle20us", idle_stats);

  std::cout << "\n  p50 比值: tight/tight " << (blocking_stats.p50_ns / busy_stats.p50_ns)
            << "x, idle/tight " << (idle_stats.p50_ns / busy_stats.p50_ns)
            << "x（同一台机器，同一组核）\n";
  std::cout << "  注：以上是本机 " << kBusyRounds << '/' << kBlockingRounds << '/' << kIdleRounds
            << " 轮实测值，受睿频、后台负载与调度影响，只能作为量级参考\n";

  // 尾部才是低延迟服务真正关心的部分：p99 与 max 的差距反映抖动。
  const double busy_spread = busy_stats.max_ns / std::max(busy_stats.p50_ns, 1.0);
  const double blocking_spread = idle_stats.max_ns / std::max(idle_stats.p50_ns, 1.0);
  std::cout << "  抖动倍数 max/p50: busy " << busy_spread << "x, blocking(idle) "
            << blocking_spread << "x\n";

  expect(busy.size() == static_cast<std::size_t>(kBusyRounds), "busy 采样数正确");
  expect(blocking_tight.size() == static_cast<std::size_t>(kBlockingRounds),
         "blocking(tight) 采样数正确");
  expect(blocking_idle.size() == static_cast<std::size_t>(kIdleRounds),
         "blocking(idle) 采样数正确");
  expect(busy_stats.p50_ns > 0 && idle_stats.p50_ns > 0, "两种等待方式都有有效读数");

  std::cout << '\n'
            << (g_failures == 0 ? "all low_latency checks passed"
                                : std::to_string(g_failures) + " check(s) failed")
            << '\n';
  return g_failures == 0 ? 0 : 1;
}
