---
title: 环境与工具链
description: Windows clang（MSYS2 clang64）+ CMake + Ninja 的完整配置，以及 Linux/WSL2 上的 NUMA 观测工具。
---

# 环境与工具链

<span class="chapter-meta">GUIDE / 开始 · 约 12 分钟 · 含可复制命令</span>

本教程的所有 C++ 示例都在下面这套环境里验证过：

| 组件 | 版本 | 说明 |
| --- | --- | --- |
| clang++ | 22.1.3 | MSYS2 **clang64** 环境，target `x86_64-w64-windows-gnu`，使用 libc++ |
| CMake | 4.3.x | 使用 Ninja 生成器 |
| Ninja | 1.13.x | 增量构建 |
| 标准 | `-std=c++23` | `jthread`、`latch`、`barrier`、`semaphore`、`stop_token` 均可用 |
| OpenMP | libomp（`mingw-w64-clang-x86_64-llvm-openmp`，随 clang64 工具链安装） | `-fopenmp` 已验证 |

本机参考配置：**i7-13650HX，14 核 20 线程（6 P-core + 8 E-core），24 MB L3，单 NUMA 节点**。注意“单 NUMA 节点”意味着本机无法直接复现跨节点访存实验——WSL2 不会替你模拟出多个节点，能用的只有“宿主真的透传了 vNUMA”的机器或一台真正的双路服务器。但**绑核、大小核调度、伪共享、缓存层次**这些内容在本机都能完整验证。

::: warning 不要混用 ABI
MSYS2 的 clang64 使用 MinGW-w64 运行库和 libc++，与 MSVC 构建的 `.lib`/`.dll` **二进制不兼容**。要么全用 clang64 生态的包，要么全用 MSVC。不要把一个 MSVC 编译的 TBB 链接进 clang64 程序。
:::

## 1. 确认现有环境

打开 PowerShell：

```powershell
clang++ --version
# clang version 22.1.3
# Target: x86_64-w64-windows-gnu

clang++ -dumpmachine
# x86_64-w64-windows-gnu

cmake --version
ninja --version
```

如果 `clang++` 不在 PATH 中，先找到 MSYS2 的 clang64 目录（默认 `C:\msys64\clang64\bin`），把它加到用户 PATH，或者每次在 MSYS2 clang64 shell 里操作。

## 2. 从零安装（已安装可跳过）

```powershell
winget install MSYS2.MSYS2
```

然后安装 clang64 工具链（在 MSYS2 的 **clang64** shell 中执行，不是在 PowerShell）：

```bash
pacman -Syu
pacman -S mingw-w64-clang-x86_64-clang \
          mingw-w64-clang-x86_64-cmake \
          mingw-w64-clang-x86_64-ninja
```

按需安装本教程会用到的库：

```bash
pacman -S mingw-w64-clang-x86_64-tbb      # oneTBB 2023.0
pacman -S mingw-w64-clang-x86_64-boost    # Boost 1.91（含 Asio、Lockfree）
pacman -S mingw-w64-clang-x86_64-hwloc    # 拓扑探测
```

Taskflow、moodycamel::ConcurrentQueue、rigtorp/SPSCQueue、Highway 都是 header-only，示例仓库通过 CMake `FetchContent` 或直接下载头文件使用，不强制安装。

## 3. 编译第一个并发程序

新建 `hello_thread.cpp`：

```cpp
#include <chrono>
#include <cstdio>
#include <latch>
#include <thread>
#include <vector>

int main() {
  const unsigned n = std::thread::hardware_concurrency();
  std::printf("hardware_concurrency = %u\n", n);

  std::latch done(static_cast<std::ptrdiff_t>(n));
  std::vector<std::jthread> workers;
  for (unsigned i = 0; i < n; ++i) {
    workers.emplace_back([i, &done] {
      std::printf("worker %u on thread %u\n", i,
                  std::hash<std::thread::id>{}(std::this_thread::get_id()) % 1000);
      done.count_down();
    });
  }
  done.wait();
}
```

```powershell
clang++ -std=c++23 -O2 hello_thread.cpp -o hello_thread.exe
.\hello_thread.exe
```

::: tip 让构建可复现
手动 `clang++` 适合验证语法；真正跟练请用仓库里的 CMake 工程，它固定了警告级别、C++ 标准和测试注册方式：

```powershell
.\scripts\build-examples.ps1          # 配置 + 构建
.\scripts\build-examples.ps1 -Run     # 构建并运行 ctest
```
:::

## 4. 本仓库的示例工程

`examples/` 是一个独立的 CMake 项目，只把第 09 章的综合实战做成完整、可构建的工程；其余章节的示例以自包含代码块的形式放在正文里，方便单独复制验证。核心示例只依赖标准库和 Windows API，保证在干净机器上也能编译。

```text
examples/
├── CMakeLists.txt
├── common/              # 计时、绑核、NUMA 辅助头文件
└── 09-practice/         # 线程池、work-stealing、NUMA 流水线等完整项目
```

手动构建：

```powershell
cmake -S examples -B build -G Ninja -DCMAKE_BUILD_TYPE=Release `
      -DCMAKE_CXX_COMPILER=clang++
cmake --build build
ctest --test-dir build --output-on-failure
```

生成 `compile_commands.json` 后，clangd / VS Code 才能正确跳转：

```powershell
cmake -S examples -B build -G Ninja -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
```

## 5. Windows 上的性能工具

| 工具 | 用途 | 获取方式 |
| --- | --- | --- |
| Windows Performance Recorder / Analyzer | ETW 采样、调度与上下文切换、CPU 占用 | Windows ADK |
| Intel VTune | 热点、内存访问、微架构事件 | Intel 官网（个人免费） |
| Superluminal | 极低开销采样，适合看线程时间线 | 商业软件，有试用 |
| Tracy | 代码插桩的帧级/任务级时间线 | 开源，`vcpkg` 或源码集成 |
| Process Explorer | 看线程、CPU 亲和性、句柄 | Sysinternals |
| `GetNumaHighestNodeNumber` 小程序 | 确认 NUMA 节点数（注意返回值是最大编号） | 第 06 章正文代码，复制后编译 |

Windows 没有 `perf`。采样靠 ETW，硬件计数器需要 VTune 或 `PresentMon` 这类工具。**不要拿任务管理器的 CPU 占用率当性能结论**，它既看不到线程迁移，也看不到缓存命中。

## 6. Linux / WSL2 上的 NUMA 与绑核

跨 NUMA 节点、`isolcpus`、cgroup cpuset 这些实验需要 Linux。推荐 WSL2 用于学习：本书第 07 章的 Linux 输出是在 WSL2 的 **Fedora 44** 上取的，下面以 Ubuntu 24.04 为例给命令（两者包名不同，Fedora 用 `dnf install @development-tools clang cmake ninja-build numactl numactl-devel hwloc perf`）。真实结论请上双路服务器。

```bash
sudo apt update
sudo apt install -y build-essential clang cmake ninja-build \
                    numactl libnuma-dev hwloc \
                    linux-tools-generic linux-tools-common

# 拓扑
lscpu | grep -i numa
numactl --hardware
hwloc-ls --of console

# 绑核运行
numactl --cpunodebind=0 --membind=0 ./app
taskset -c 0-3 ./app
```

`perf` 在 WSL2 中通常只能拿到软件事件，硬件 PMU 支持取决于内核与虚拟化配置。需要精确的 cache-miss、remote-hit 数据时，用裸金属 Linux。

::: tip 观测前先固定环境
测性能前至少做三件事：关闭睿频/节能策略（`cpupower frequency-set -g performance`）、把线程绑到固定核、记录 CPU 型号与内核版本。否则你测到的是调度器和频率的抖动，不是代码。
:::

## 7. 编辑器与静态检查

- **clangd**：读 `compile_commands.json`，比大多数 IDE 自带的 C++ 索引准确。
- **clang-tidy**：建议至少启用 `bugprone-*`、`concurrency-*`、`performance-*`。
- **ThreadSanitizer**：clang 自带，`-fsanitize=thread`。Windows 原生不支持 TSan，请在 WSL2/Linux 下跑，或用 Relacy 这类模型检查器。
- **AddressSanitizer**：`-fsanitize=address`，抓 use-after-free 和越界，和 TSan 不能同时开。

```bash
clang++ -std=c++23 -g -O1 -fsanitize=thread test.cpp -o test_tsan
./test_tsan
```

## 8. 一次完整的自检

```powershell
clang++ --version
cmake --version
ninja --version
.\scripts\build-examples.ps1 -Run
```

四条命令都成功，环境就齐了。接下来进入[第 01 章](/01-foundations/)，先算清楚并发的成本。
