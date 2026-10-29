# 可运行示例

这些示例配合站点正文使用，默认构建环境：

- Windows + MSYS2 **clang64**（clang 22，libc++）
- CMake 3.20+，Ninja
- `-std=c++23`

## 构建

在仓库根目录：

```powershell
.\scripts\build-examples.ps1
.\scripts\build-examples.ps1 -Run      # 构建并跑 ctest
```

或者手动：

```powershell
cmake -S examples -B build -G Ninja -DCMAKE_BUILD_TYPE=Release `
      -DCMAKE_CXX_COMPILER=clang++
cmake --build build
ctest --test-dir build --output-on-failure
```

## 约定

- 每个示例都是一个独立可执行文件，并以 `ctest` 注册。
- 只依赖标准库和平台 API 的示例默认参与构建。
- 需要 oneTBB、Taskflow、Highway 等第三方库的示例用 `GUIDE_WITH_THIRD_PARTY` 开关控制，缺库时跳过。
- Linux 专有 API（`numactl`、`sched_setaffinity`、`mbind`）放在 `#ifdef __linux__` 中；Windows 对应实现放在 `#ifdef _WIN32` 中。
- 示例输出的是**可观察事实**（线程号、节点号、耗时区间），不是"正确答案"。

## 目录

| 目录 | 内容 |
| --- | --- |
| `common/` | 计时、绑核、NUMA 辅助头文件 |
| `09-practice/` | 线程池、work-stealing、NUMA 流水线、低延迟、基准框架 |

其余章节的示例是正文中的自包含代码块，不随本工程构建；需要时直接复制到单独文件编译。

