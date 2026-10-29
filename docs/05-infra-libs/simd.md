---
title: SIMD 与向量化
description: 自动向量化的条件、-march=native 的风险、AoS 转 SoA、Highway 与 xsimd、std::simd 现状，以及 AVX-512 降频。
---

# SIMD 与向量化

<span class="chapter-meta">05 / INFRASTRUCTURE · 约 24 分钟</span>

结论先说：**大多数“需要 SIMD”的代码，缺的不是 intrinsics，而是数据布局**。把 `struct` 数组改成按字段分开的数组、给指针加上 `__restrict`、把累加器拆成四个，编译器在 `-O2` 下就能生成不错的向量代码。只有在确认编译器拒绝向量化、且原因是“它不知道怎么做”而不是“你没给它条件”时，才轮到 Highway、xsimd 或手写 intrinsics。

## 1. 编译器已经会做的事

自动向量化（auto-vectorization）要同时满足四个条件，缺一个就退回标量：

| 条件 | 不满足时编译器的说法 | 你能做什么 |
| --- | --- | --- |
| 循环次数可判定 | “loop trip count is not known” | 改用指针区间、`#pragma clang loop vectorize(enable)` |
| 无循环携带依赖 | “unsafe dependent memory operations” | 拆累加器、把读写成两段 |
| 指针不重叠 | “cannot prove pointers do not alias” | `__restrict`、`std::assume_aligned` |
| 有对应的向量指令 | “instruction cost is too high” | 换数据类型、降低精度要求 |

让 clang 把话说清楚：

```bash
# 哪些循环被向量化了
clang++ -std=c++23 -O2 -Rpass=loop-vectorize -c dot.cpp
# 哪些没有，以及为什么
clang++ -std=c++23 -O2 -Rpass-missed=loop-vectorize -c dot.cpp
# 分析细节：别名、依赖、代价模型
clang++ -std=c++23 -O2 -Rpass-analysis=loop-vectorize -c dot.cpp
```

输出形如 `dot.cpp:12:5: remark: vectorized loop (vectorization width: 8, interleaved count: 4) [-Rpass=loop-vectorize]`。`width: 8` 表示一次处理 8 个 `float`，`interleaved count: 4` 表示展开了 4 路——这两个数字合起来才是实际的并行度。GCC 的等价选项是 `-fopt-info-vec-optimized` / `-fopt-info-vec-missed`。

### 浮点语义：`-ffast-math` 是个陷阱

`-ffast-math` 不是“优化得更狠”，它是**放弃 IEEE 754 的一部分语义**：允许重排加法、假设没有 NaN/Inf、关闭 `errno` 设置、允许 FMA 合并。对点积这种求和，重排会改变结果的最后几位——如果你的测试里做 `assert(sum == expected)`，打开 `-ffast-math` 就会失败；如果你的服务需要对账，打开它就是事故。

更稳的做法是只打开需要的部分：

```bash
# 允许收缩为 FMA、不设置 errno，但仍然保持可重排性的限制
clang++ -std=c++23 -O2 -ffp-contract=fast -fno-math-errno -c dot.cpp
```

`-ffp-contract=fast` 允许 `a*b+c` 合并成一条 FMA，这在 x86 上是明确的性能收益，代价是结果与“先乘后加再舍入”差一个 ULP。要不要接受，取决于你的领域：图形、推理通常接受，金融对账不接受。

## 2. 数据布局：AoS → SoA

假设你在写粒子系统，最自然的写法是“一个粒子一个结构体”：

```cpp
#include <cstddef>

struct Particle {
  float x, y, z;
  float vx, vy, vz;
};

// AoS：连续内存里是 [x y z vx vy vz][x y z vx vy vz]...
void advance_aos(Particle* p, std::size_t n, float dt) {
  for (std::size_t i = 0; i < n; ++i) {
    p[i].x += p[i].vx * dt;
    p[i].y += p[i].vy * dt;
    p[i].z += p[i].vz * dt;
  }
}
```

这段代码很难向量化：要一次处理 4 个粒子的 `x`，得从 4 个相隔 24 字节的位置各取 4 字节，这是 gather，编译器要么拒绝，要么生成很慢的 `vgatherdps`。改成按字段存：

| 布局 | 内存形态 | 遍历单字段时 | 遍历整个实体时 | 向量化难度 |
| --- | --- | --- | --- | --- |
| AoS | `[x y z vx vy vz][x y z ...]` | 每读 1 个有用字段浪费 5/6 带宽 | 最优（一条缓存行拿全） | 需要 gather，通常失败 |
| SoA | `x[n] y[n] z[n] vx[n] ...` | 100% 有效带宽 | 6 次不同数组的流式读 | 直接可向量化 |
| AoSoA | 每 8 个粒子一组，组内 SoA | 接近 SoA | 接近 AoS | 可向量化，且保持局部性 |

```cpp
#include <cstddef>
#include <vector>

struct Particles {
  std::vector<float> x, y, z;     // 位置
  std::vector<float> vx, vy, vz;  // 速度

  void advance(float dt) {
    const std::size_t n = x.size();
    for (std::size_t i = 0; i < n; ++i) {
      x[i] += vx[i] * dt;
      y[i] += vy[i] * dt;
      z[i] += vz[i] * dt;
    }
  }
};
```

改写之后不需要任何 intrinsics，`-O2 -march=x86-64-v3` 通常就能生成 AVX2 的 `vfmadd` 序列。**这就是“布局比指令重要”的意思**：AoS 版本你写 intrinsics 也能快，但你会写得很痛苦，而且每加一个字段就要重写一遍。

代价也要说清楚：SoA 让“随机取一个实体的全部字段”变贵（6 次无关的访存），让插入/删除变贵（要同时改 6 个数组）。如果你的访问模式是“按 id 查一个实体”，AoS 才是对的。**先确认遍历模式，再选布局。**

## 3. `-march=native` 的风险

`-march=native` 的意思是“按我这台编译机的 CPU 生成代码”。它在三种场景下会咬人：

1. **产物跑到别的机器**。CI 机器是 AVX-512 的服务器，部署机器是五年前的笔记本 → 第一条 AVX-512 指令就 `SIGILL`。这不是“可能慢一点”，是直接崩。
2. **虚拟机/容器的 CPU 掩码不可信**。云主机的 vCPU 型号可能和宿主不同，热迁移之后特性集还可能变。`-march=native` 在构建容器里读到的特性，未必是运行时的特性。
3. **交叉编译**。给 ARM 编 x86 的时候 `native` 就是构建机自己，没有任何意义。

替代方案按“可控程度”排序：

| 选项 | 含义 | 适用 |
| --- | --- | --- |
| `-march=x86-64` | 只保证 SSE2 | 必须跑在一切 x86-64 上的发布包 |
| `-march=x86-64-v2` | SSE4.2、POPCNT | 2010 年后的机器，保守的安全线 |
| `-march=x86-64-v3` | AVX2、BMI、FMA | **推荐的默认基线**，2013 年后绝大多数机器 |
| `-march=x86-64-v4` | AVX-512 | 只在确认目标机群都有 AVX-512 时用 |
| `-march=native` | 编译机的一切 | 只在本机做实验，不要进交付产物 |
| 运行时分发 | 同一份源码编多个版本，启动时选 | 分发库、SDK；Highway 内建这个能力 |

`-mtune=native` 和 `-march=native` 不是一回事：前者只影响调度和指令选择偏好，不改变指令集，产物仍然可移植。**如果你只想“针对这台机器调优但保持兼容”，用 `-mtune`。**

## 4. 可移植向量库

手写 intrinsics 的问题是**不可移植且不可维护**：AVX2+FMA 的 `_mm256_fmadd_ps`、AVX-512 的 `_mm512_fmadd_ps`、NEON 的 `vfmaq_f32`，每个都要写一遍，还要写运行时分发。三个库能省掉这件事：

| 库 | 抽象层次 | 运行时分发 | 形态 | 许可证 |
| --- | --- | --- | --- | --- |
| Google Highway | 显式向量类型 + 长度可伸缩（`ScalableTag`） | **内建**（`HWY_DYNAMIC_DISPATCH`） | header-only | Apache-2.0 |
| xsimd | 显式向量类型（`batch<T>`），模板化架构 | 需要自己选架构或用 `xsimd::dispatch` | header-only | BSD-3-Clause |
| `std::simd`（C++26） | 标准库的 data-parallel 类型 | 无（编译期决定） | 标准库 | 随标准库 |
| Eigen `Array` | 表达式模板，几乎透明 | 编译期 | header-only | MPL2 |

- **Highway** 的核心是“向量长度不是常量”：`ScalableTag<float>` 在 SSE 上是 4 lane，AVX2 是 8，AVX-512 是 16，同一份源码全都能编。它的 `foreach_target.h` 会把你的函数编译成多份，`HWY_DYNAMIC_DISPATCH` 在运行时按 CPU 选一份。
- **xsimd** 更接近“可移植的 intrinsics”：你要显式写出 `batch<float>`、`load_unaligned`、`fma`，但不用管底层是 SSE 还是 NEON。它对 C++ 模板元编程友好，适合把向量宽度做成模板参数。
- **`std::simd`** 已随 P1922 进入 C++26，但**截至 2026 年实现并不完整**：libstdc++ 提供的是 `<experimental/simd>`（`std::experimental::simd`），命名空间与部分接口和最终标准不同；libc++ 与 MSVC STL 的 `<simd>` 支持情况以各自 release notes 为准。现在写生产代码，`std::simd` 还不是可以依赖的基线，但值得按它的模型设计接口。

## 5. 用 Highway 写点积（可选依赖）

下面这段是 Highway 的标准写法：`foreach_target.h` 把你的函数按每个可用指令集各编一遍。

```cpp
// 可选依赖：Google Highway（header-only），未随仓库构建，也未在本机验证编译。
// API 以 hwy/ 目录下的 quick_reference 与 hwy/examples/ 为准。
#undef HWY_TARGET_INCLUDE
#define HWY_TARGET_INCLUDE "dot_hwy.cpp"   // 这个文件自己的路径
#include <hwy/foreach_target.h>            // 必须放在 highway.h 之前
#include <hwy/highway.h>

#include <cstddef>

HWY_BEFORE_NAMESPACE();
namespace hwy {
namespace HWY_NAMESPACE {  // 这段代码会按每个可用指令集各展开一次

float DotImpl(const float* HWY_RESTRICT a, const float* HWY_RESTRICT b,
              std::size_t n) {
  const ScalableTag<float> d;
  const std::size_t lanes = Lanes(d);

  auto acc = Zero(d);
  std::size_t i = 0;
  for (; i + lanes <= n; i += lanes) {
    acc = MulAdd(LoadU(d, a + i), LoadU(d, b + i), acc);
  }

  float sum = ReduceSum(d, acc);   // 向量内求和
  for (; i < n; ++i) {             // 尾部标量，避免越界读
    sum += a[i] * b[i];
  }
  return sum;
}

}  // namespace HWY_NAMESPACE
}  // namespace hwy
HWY_AFTER_NAMESPACE();
```

三个容易写错的地方：

- `#include <hwy/foreach_target.h>` 必须在 `<hwy/highway.h>` **之前**，并且 `HWY_TARGET_INCLUDE` 要指向包含这段代码的文件本身，否则只会编一个目标。
- 循环边界必须是 `i + lanes <= n`。写成 `i < n` 会在最后一段读到缓冲区之外——这是这类代码最常见的内存错误，而且多半不崩，只是结果偶尔不对。
- `ReduceSum` 是较新版本的接口；老版本用 `GetLane(SumOfLanes(d, acc))`。升级 Highway 时这两个名字都值得 grep 一遍。

要把上面这个 `DotImpl` 变成“运行时自动选最快指令集”的函数，还需要一段分发样板：`HWY_EXPORT(DotImpl)` 为每个目标生成一个入口，`HWY_DYNAMIC_DISPATCH(DotImpl)(...)` 在首次调用时按 CPU 特性选一个。这段样板的宏展开方式在不同版本间调整过（命名空间、`HWY_ONCE` 的位置都会影响结果），照抄官方 `hwy/examples/` 里的写法比自己拼更省时间。

## 6. 纯标准库对照：四个累加器

同样的点积，不用任何库也能跑得不错——关键是把依赖链拆开：

```cpp
#include <cstddef>
#include <vector>

// 单累加器：每次加法都依赖上一次的结果。
// FMA 的延迟约 4 个周期、吞吐是每周期 2 条，单链只能用到 1/8 的算力。
float dot_one(const float* a, const float* b, std::size_t n) {
  float sum = 0.0f;
  for (std::size_t i = 0; i < n; ++i) {
    sum += a[i] * b[i];
  }
  return sum;
}

// 四累加器：四条独立的依赖链，编译器可以交错发射，也能向量化。
float dot_four(const float* __restrict a, const float* __restrict b,
               std::size_t n) {
  float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
  std::size_t i = 0;
  for (; i + 4 <= n; i += 4) {
    s0 += a[i] * b[i];
    s1 += a[i + 1] * b[i + 1];
    s2 += a[i + 2] * b[i + 2];
    s3 += a[i + 3] * b[i + 3];
  }
  float sum = (s0 + s1) + (s2 + s3);  // 成对相加，减少舍入误差累积
  for (; i < n; ++i) {
    sum += a[i] * b[i];
  }
  return sum;
}
```

两个版本的差别不在指令数，而在**依赖链长度**。`dot_one` 每次迭代都要等上一次加法完成，`dot_four` 有 4 条互不相关的链。在支持 FMA 的机器上，`dot_four` 编译出的通常是 `vfmadd231ps` 加一个 4 路展开的循环。

验证它真的被向量化了：

```powershell
clang++ -std=c++23 -O2 -march=x86-64-v3 -Rpass=loop-vectorize -c dot.cpp
# 输出形如：dot.cpp:20:3: remark: vectorized loop (vectorization width: 8, ...)
# 没有 remark 就是没向量化，改用 -Rpass-missed 看拒绝理由。
```

再看汇编，确认生成的是 `vfmadd` 而不是一串 `mulss`/`addss`：

```powershell
clang++ -std=c++23 -O2 -march=x86-64-v3 -S dot.cpp -o dot.s
Select-String -Path dot.s -Pattern "vfmadd|vmulps|vaddps"
```

## 7. AVX-512 降频与跨平台

AVX-512 的 512 位指令在部分 Intel 服务器 CPU 上会触发**基于许可等级的降频**：一段密集的 512 位浮点运算会让整颗 CPU 的核心频率降到较低档位，而且降下去之后要过一段时间才恢复（取决于具体微架构）。对持续计算的负载无所谓，对“算一小段、然后等网络”的负载就可能是净亏——降频的影响会波及同一颗 CPU 上的其他线程。

| 微架构 | 512 位实现 | 降频行为 | 建议 |
| --- | --- | --- | --- |
| Skylake-SP（Xeon 可扩展第一代） | 原生 512 位 | 明显，按指令“重量”分级 | 混合负载优先 256 位 |
| Ice Lake / Sapphire Rapids | 原生 512 位 | 比第一代温和 | 计算密集可用 512 位 |
| AMD Zen 4 / Zen 5 | Zen 4 用双发射 256 位拼成 512 位，Zen 5 起 512 位通路更宽（具体实现以 AMD 微架构文档为准） | 无 Intel 式许可降频，但功耗更高 | 收益主要来自指令数减少 |
| Alder Lake 及之后的混合架构 | P-core 有 512 位单元，E-core 没有 | Intel 在有 E-core 的产品上直接关闭了 AVX-512 | 不要指望 512 位 |

跨平台的现实约束：

- **虚拟机与容器可能屏蔽 AVX-512**。同一个二进制在开发机上能跑，在云主机上 `SIGILL`，这类问题在 `-march=native` 的产物上尤其常见。
- **Windows 需要保存 ZMM 状态**。较老的 Windows 版本或某些虚拟化配置不暴露 AVX-512，程序会直接非法指令。用运行时检测（CPUID）而不是编译期假设。
- **`-mprefer-vector-width=256`** 可以在保留 AVX-512 其他特性的同时，让编译器优先用 256 位向量，避免不必要的降频。

## 8. 测量

向量化到底有没有用，只能靠同一个程序的两个编译版本来回答：

```powershell
clang++ -std=c++23 -O2 -march=x86-64-v3 dot.cpp -o dot_v3.exe
clang++ -std=c++23 -O2 -march=native  dot.cpp -o dot_native.exe
# 各跑 5 次，元素规模 1e7，绑一颗 P-core，报告 ns/elem
```

| 你要看的东西 | 怎么看 | 结论 |
| --- | --- | --- |
| 是否向量化 | `-Rpass=loop-vectorize` | 没有 remark 就是没向量化 |
| 生成的指令 | `-S` 后搜 `vfmadd`/`vmulps` | 出现 `mulss`/`addss` 说明还在标量 |
| 实际吞吐 | ns/elem，对比 `-O2` 与 `-O3` | 通常 1.5–4 倍，受带宽限制时更小 |
| 是否已经带宽受限 | 增加线程数看是否线性 | 不再涨就是打满带宽，继续优化指令没用 |
| 数值差异 | 对同一输入比较两个版本的输出 | FMA/重排会改变末位，需要业务确认 |

::: warning 先确认不是内存瓶颈
点积是典型的**带宽受限**操作：每读 8 字节做 2 次浮点运算。单核内存带宽约 10–20 GB/s 量级时，算力早就不是瓶颈了——这时候你把 4 lane 换成 16 lane，收益接近零。判断方法很简单：把数组规模从 L2 大小（几百 KB）缩到 L1 大小（32 KB），如果 ns/elem 明显下降，说明之前一直在等内存。
:::

## 9. 小结

- 向量化的第一杠杆是数据布局（AoS→SoA），第二是别名信息（`__restrict`），第三才是 intrinsics。
- `-ffast-math` 会改变浮点结果，用 `-ffp-contract=fast -fno-math-errno` 代替它。
- `-march=native` 不要进交付产物；`-march=x86-64-v3` 是更合理的基线。
- Highway 解决“同一份源码跑在 SSE/AVX2/AVX-512/NEON 上”，`std::simd` 还没到能依赖的时候。
- 依赖链比指令宽度更容易被忽略：四个累加器往往比换指令集更有效。
- AVX-512 是不是赚，取决于负载是持续计算还是突发计算，也取决于跑在哪一代微架构上。

想继续往下走到“数据到底从哪来、带宽有没有打满”，看 [08 章](/08-systems/memory-bandwidth)。
