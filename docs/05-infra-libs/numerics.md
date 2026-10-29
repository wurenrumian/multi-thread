---
title: 数值与深度学习库
description: Eigen 的表达式模板与对齐、oneDNN 的内存格式、BLAS 的列主序陷阱、线程数与嵌套并行的配置，以及 Windows clang64 下的可用性边界。
---

# 数值与深度学习库

<span class="chapter-meta">05 / INFRASTRUCTURE · 约 23 分钟</span>

有些算子已经被调了二十年：稠密矩阵乘、卷积、FFT、超越函数。你手写的三重循环不可能赢，因为它们赢的地方不是“循环写得好看”，而是分块（blocking）、打包（packing）、微内核（micro-kernel）、预取、多线程和按 CPU 生成代码这一整套。这一页讲清楚三件事：什么该交给库、库的坑在哪里（对齐、布局、线程数），以及“用对了库”比“选了哪个库”重要多少。

## 1. 手写循环的天花板在哪里

| 操作 | 手写循环的天花板 | 库真正做的事 | 差距来源 |
| --- | --- | --- | --- |
| 点积 / 归约 | 接近带宽上限时就到顶 | 几乎没优势 | 双方都受内存带宽限制 |
| 稠密矩阵乘 $C = AB$ | 单核 1–3 GFLOP/s 量级 | 单核 30–100 GFLOP/s 量级 | 分块 + 打包 + 寄存器分块 + FMA |
| 卷积 | 需要自己实现 im2col 与布局转换 | 直接按 NHWC 分块，JIT 生成微内核 | 内存格式与指令调度 |
| 超越函数（exp/log） | 精度和速度二选一 | 向量化多项式 + 特殊值处理 | 数值分析与 ULP 控制 |
| 稀疏矩阵乘 | 格式选错就差十倍 | 自动选 CSR/BSR，符号分析 | 数据结构与重排 |
| 前缀和 / 直方图 | 通常够用 | 有限 | 本来就是带宽/原子操作受限 |

**结论不是“都该用库”，而是“分界线在算术强度上”**。算术强度（每字节约多少次浮点运算）低的算子，手写和库的差距可以忽略——点积就是典型：每读 8 字节做 2 次运算，单核内存带宽 10–20 GB/s 时，算力早就过剩了。算术强度高的算子（矩阵乘、卷积），手写必输。

## 2. Eigen：表达式模板与它带来的两个坑

Eigen 是 header-only 的，一个 `#include <Eigen/Dense>` 就能开始，这也是它最常见的用法问题来源。

### 坑一：`auto` 拿到的是表达式，不是矩阵

```cpp
// 可选依赖：Eigen 3（header-only），未随仓库构建。
#include <Eigen/Dense>
#include <cstdio>

int main() {
  Eigen::MatrixXf a = Eigen::MatrixXf::Random(64, 64);
  Eigen::MatrixXf b = Eigen::MatrixXf::Random(64, 64);

  // 正确：这里发生一次求值，结果是一块真实的内存。
  Eigen::MatrixXf c = a + b;

  // 危险：d 是一个“表达式对象”，内部只持有对 a、b 的引用，没有计算。
  auto d = a + b;
  // 如果 a 或 b 在这个作用域结束后被销毁，d 就悬垂了；
  // 更隐蔽的是 d 每次被读都会重新计算一遍。
  float s = d.sum();

  std::printf("c(0,0)=%f  d.sum()=%f\n", c(0, 0), s);
}
```

Eigen 的表达式模板（expression templates）让 `c = a + b` 不产生临时矩阵，而是把整个表达式融合成一个循环——这是它快的核心。代价是 `auto` 推导出的是**表达式类型**而不是 `Eigen::MatrixXf`，于是“延迟求值”逃出了你的控制：悬垂引用、重复计算、隐式类型不匹配全从这个缝里进来。规矩很简单：**Eigen 表达式不要用 `auto` 存，要么写成 `Eigen::MatrixXf`，要么显式 `.eval()`。**

### 坑二：默认列主序

`Eigen::MatrixXf` 是**列主序（column-major）**，和 C 数组的行主序相反。于是“把一段 C 数组喂给 Eigen”这件事不能想当然：

```cpp
// 承接上一段（省略 Eigen 的 include）。
float raw[3 * 4];  // 按 C 习惯：3 行 4 列，raw[r * 4 + c]

// 错误：Eigen 会按列主序解释这块内存，行列就颠倒了。
// Eigen::Map<Eigen::MatrixXf> bad(raw, 3, 4);

// 正确：显式声明行主序。
Eigen::Map<Eigen::Matrix<float, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor>>
    good(raw, 3, 4);
```

`Eigen::Map` 本身是零拷贝的，这一点很好用：它让你在“已有的缓冲区”上做线性代数，不用搬家。但**布局必须显式说清楚**，而且混用两种布局的表达式会触发一次隐式拷贝——那正是你以为省掉的成本。

### 对齐与多线程

- **对齐**：固定大小且可向量化的类型（`Eigen::Vector4f`、`Matrix4f`）需要 16/32 字节对齐。C++17 起 `new` 会遵守 over-alignment，所以 `EIGEN_MAKE_ALIGNED_OPERATOR_NEW` 在现代编译器上通常不再是必需的；但把这类类型塞进 `std::vector` 时，如果工程还在用 C++14 或自定义分配器，仍然要 `Eigen::aligned_allocator`。跨库边界（比如你自己写的 `struct` 里嵌 `Vector4f` 并按值传出去）时，检查一下 `alignof` 比事后调试便宜。
- **多线程后端**：Eigen 自己不会开线程，除非你告诉它。启用 OpenMP（`-fopenmp`）后大矩阵运算会自动并行；没有 OpenMP 时它串行，或者你可以手动用 `Eigen::ThreadPoolDevice` 指定设备。`Eigen::setNbThreads(n)` 控制并行度，`Eigen::nbThreads()` 读回当前值——**在嵌套并行的外层把它设成 1**，否则线程数会被乘起来。

| Eigen 场景 | 推荐做法 | 原因 |
| --- | --- | --- |
| 小矩阵（≤ 4×4）、固定大小 | 用 `Matrix4f` 这类固定尺寸类型 | 栈上分配，无堆开销 |
| 大矩阵、单次运算 | 开 OpenMP，让 Eigen 自己并行 | 它的分块策略比你的 `parallel for` 好 |
| 大矩阵、外层已经并行 | `setNbThreads(1)` 或 `EIGEN_DONT_PARALLELIZE` | 避免嵌套超额订阅 |
| 复用同一块内存 | `Eigen::Map` | 零拷贝 |
| 与 C 接口交换数据 | 显式 `Eigen::RowMajor` | 默认列主序会静默错位 |

## 3. oneDNN：为形状生成代码

oneDNN（原 MKL-DNN）是 Intel 的深度学习原语库，抽象层次比 Eigen 低一档也高一档：你要自己管理内存对象和“内存格式”，换来的是针对具体形状 JIT 生成的微内核。

它的核心概念只有四个：`engine`（在哪个设备上算）、`stream`（执行队列）、`memory::desc`（形状 + 数据类型 + **布局标签**）、`primitive`（算子）。布局标签是关键——oneDNN 内部喜欢 `nChw16c` 这种分块布局，因为卷积在分块布局上才能用满向量单元（3.x 起标签改成了 `acdb` 这类新命名，旧标签的存废以官方文档为准）。你给它一个普通 `nchw` 的输入，它会先做一次 `reorder`（重排），这次重排本身要花时间。

| 特征 | 含义 | 对你的影响 |
| --- | --- | --- |
| JIT 编译 | 第一次遇到某个形状时生成代码 | 首次调用慢，必须 warmup；形状变化会重新生成 |
| 布局标签 | 数据在内存里的排列方式 | 上下游都用同一布局，才能省掉 reorder |
| 线程运行时 | 可绑定 OpenMP / TBB / 自带线程池 | 与你的线程池叠加会导致超额订阅 |
| ISA 分发 | 按 CPU 选 AVX2/AVX-512 内核 | 不同机器结果可能有末位差异 |

两个实际约束：

- **形状固定才划算**。推理服务里 batch size 变来变去，会不断触发 JIT 和重新选内核；把常用形状预热一遍，或者把 batch 固定下来。
- **不要指望 bit-exact**。不同 ISA 路径的归约顺序不同，浮点结果会在末位有差异。跨机器的结果比对要允许容差。

oneDNN 的许可证是 Apache-2.0。它在 Windows 上的官方支持是 MSVC 路线，clang64 下的可用性见本文第 6 节。

## 4. BLAS 与 oneMKL：列主序的诅咒

BLAS 是事实标准接口，OpenBLAS、oneMKL、BLIS、Apple Accelerate 都实现它。C 语言接口是 CBLAS，签名里的 `lda`/`ldb`/`ldc` 是“主维度”，不是“行数”或“列数”——这是所有 bug 的来源。

```cpp
// 可选依赖：需要 CBLAS 实现（OpenBLAS / oneMKL / MKL），未随仓库构建。
#include <cblas.h>

// 行主序的 C = A * B，A 是 M×K，B 是 K×N。
void gemm_row_major(int M, int N, int K,
                    const float* A, const float* B, float* C) {
  // 行主序下，A 的“主维度”是一行有多少个元素，也就是 K。
  cblas_sgemm(CblasRowMajor, CblasNoTrans, CblasNoTrans,
              M, N, K,
              1.0f, A, K,   // lda = K
              B, N,         // ldb = N
              0.0f, C, N);  // ldc = N
}

// 等价但更快：把行主序的 C = A*B 看成列主序的 C^T = B^T * A^T，
// 于是交换 A、B 的位置直接调列主序接口，不需要任何转置拷贝。
void gemm_pretend_column_major(int M, int N, int K,
                               const float* A, const float* B, float* C) {
  cblas_sgemm(CblasColMajor, CblasNoTrans, CblasNoTrans,
              N, M, K,
              1.0f, B, N,   // 现在是 B^T，主维度 N
              A, K,         // 现在是 A^T，主维度 K
              0.0f, C, N);
}
```

两段代码算的是同一件事，但性能可能差一截：不少 BLAS 实现虽然接受 `CblasRowMajor`，内部却先做一次转置打包。**如果你的数据本来就可以按列主序组织，就别用行主序接口去“将就”。**

其他必须知道的点：

- **线程数由环境变量控制**，而且不同实现用不同变量：`OPENBLAS_NUM_THREADS`、`MKL_NUM_THREADS`、`OMP_NUM_THREADS`。一个进程里同时存在 OpenMP 并行区和 BLAS 线程时，实际线程数是两者相乘。
- **结果不保证可复现**。BLAS 的分块和归约顺序随线程数、CPU 型号变化。做数值测试时用相对误差，不要用 `==`。
- **oneMKL** 提供的不只是 BLAS：还有 LAPACK、FFT、随机数、向量数学。Windows 上它是 oneAPI 发行版的一部分，运行时依赖若干 DLL，部署时要一起带上。许可证方面，接口层是 Apache-2.0，而二进制分发另有条款——**商用前必须确认**，不要只看 GitHub 仓库。
- **Eigen 可以接 BLAS**：定义 `EIGEN_USE_BLAS` 后，大矩阵乘会转发给 BLAS；这通常比 Eigen 自带的实现快，但会引入一个二进制依赖。

## 5. 线程数与嵌套并行

这是数值代码里最常见的“越并行越慢”：

| 场景 | 现象 | 处理 |
| --- | --- | --- |
| 外层 `parallel for` + 内层 BLAS 默认线程 | 线程数 = 外核数 × 内核数，上下文切换暴涨 | 内层设 1 线程（`MKL_NUM_THREADS=1` / `setNbThreads(1)`） |
| 多个进程共用一台机器 | 每个进程都以为自己有全部核 | 按进程数分摊，或用 cgroup 限制 CPU |
| 小矩阵 + 多线程 | 并行开销超过计算本身 | 低于阈值就走串行（库通常有自动判断，别关掉） |
| 超线程上跑满线程数 | 两个逻辑核抢一个物理核的向量单元 | 线程数 = 物理核数，或按实测决定 |

配置的优先级要理清：**外层并行度由你决定，内层并行度由库的环境变量决定**。两处都设成“全部核数”是最差的选择。一个可用的起点是：外层按物理核数开，内层一律设 1；只有在“整个进程就做一次大矩阵乘”时才让 BLAS 吃满所有核。

## 6. Windows clang64 下的可用性

这一节必须谨慎，因为 MSYS2 的包状态随版本变化，而 ABI 不兼容是硬约束：

| 库 | clang64 下的现实 | 建议 |
| --- | --- | --- |
| Eigen | header-only，直接用 | 加 `-I` 指向 `include/eigen3`，无需链接 |
| OpenBLAS | 仓库里有对应的 clang64 包（包名随版本可能变化，用 `pacman -Ss openblas` 确认） | 可用，注意它自带的 OpenMP 运行时 |
| oneDNN | 不保证有 clang64 预编译包 | 用 `pacman -Ss onednn` 确认；没有就去 WSL2/Linux 验证 |
| oneMKL | 官方是 MSVC + oneAPI 发行版路线 | **不要**把 MSVC 的 `.lib` 链进 clang64 程序 |
| cuBLAS / CUDA | 官方支持 MSVC 与部分 clang 配置 | 以 NVIDIA 文档为准，不要假设 |

硬约束再强调一次：clang64 用 MinGW-w64 运行库和 libc++，与 MSVC 的 C++ ABI 不兼容。**不能链接，不是“可能有问题”。** 如果某个库在 clang64 下没有包，正确的做法是去 Linux/WSL2 上验证算法与性能结论，而不是硬凑一个 MSVC 库进来。

## 7. 测量

数值库的测量有三个必须固定的量：**矩阵规模、线程数、数据布局**。少固定一个，数字就没有可比性。

```bash
# Linux：固定线程数，比较三种实现
OPENBLAS_NUM_THREADS=8 OMP_NUM_THREADS=1 ./bench_gemm 4096
# 换实现只需改链接，源码不变
clang++ -std=c++23 -O2 bench_gemm.cpp -lopenblas -o bench_gemm
```

| 你要判断的事 | 指标 | 判定 |
| --- | --- | --- |
| 是否已经算力受限 | GFLOP/s 随线程数是否线性 | 线性到某个点后变平，就是带宽或频率限制 |
| 库是否真的更快 | 同一规模下 GFLOP/s 对比手写 | 3–10 倍是常见区间，低于 2 倍先怀疑测量 |
| 布局转换有没有吃掉收益 | 包含 reorder 的端到端时间 | 只测算子本身会高估收益 |
| 线程配置是否合理 | 每线程 GFLOP/s 与上下文切换 | 线程数翻倍但吞吐不变，就是超额订阅 |
| 结果是否可信 | 与参考实现的相对误差 | 1e-5 量级（float，规模 4096）属正常 |

::: warning 不要用“峰值 FLOPS”当验收标准
厂商宣传的峰值是“所有核跑满 AVX-512 FMA”的理论值，实际稠密矩阵乘通常只能到峰值的 60%–85%，卷积更低。用峰值当目标，你会永远觉得自己的代码有问题。
:::

## 8. 小结

- 分界线在算术强度：点积、归约手写就够；矩阵乘、卷积一律用库。
- Eigen 的两个坑是 `auto` 存表达式和默认列主序；`Map` 零拷贝但布局必须显式。
- oneDNN 的收益来自固定的形状与一致的布局，代价是 JIT 预热和不可 bit-exact。
- BLAS 的主维度参数不是行列数；行主序接口可能偷偷转置，能按列主序组织就别将就。
- 嵌套并行是数值代码最大的性能杀手：外层并行时，把内层线程数设成 1。
- clang64 与 MSVC 的二进制不兼容是硬约束，缺包就去 Linux 验证，不要硬凑。
