# C++ 并发与系统性能

一本可编译、可测量、可落地的中文并发性能教程。从 `std::thread` 一路讲到 NUMA、绑核、缓存与 IO。

- 站点：VitePress（`docs/`）
- 示例：Windows clang 22（MSYS2 clang64）+ C++23 + CMake/Ninja（`examples/`）
- 章节：10 章，60+ 篇

## 本地开发

```powershell
npm install
npm run dev          # http://localhost:5173
npm run build        # 产出 docs/.vitepress/dist
npm run preview
```

构建示例：

```powershell
.\scripts\build-examples.ps1 -Run
```

## 目录

```text
docs/                 教程正文
  guide/              课程地图与环境搭建
  01-foundations/     并发基础与成本模型
  02-std-thread/      标准库并发设施
  03-memory-model/    内存模型与无锁
  04-runtimes/        并发运行时与任务库
  05-infra-libs/      高性能基础设施库
  06-numa/            NUMA
  07-affinity/        绑核与调度
  08-systems/         系统与硬件
  09-practice/        动手实战
  10-reference/       速查与延伸
examples/             可编译示例
scripts/              构建与链接检查脚本
AUTHORING.md          写作规范（贡献内容前必读）
```

## 内容约定

- 性能数字用于建立量级直觉，不是 benchmark 结论；结论以目标机器上的测量为准。
- Windows 专有 API 与 Linux 专有 API 在代码中明确隔离。
- 单 NUMA 节点机器无法复现跨节点实验，相关章节会标注 WSL2/双路服务器前提。

## 许可

代码示例可自由用于学习与商业项目；文字内容以教学为目的编写。
