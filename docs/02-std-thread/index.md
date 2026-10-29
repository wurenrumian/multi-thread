---
title: C++ 标准并发设施
description: 一张"场景 → 原语"选型矩阵、一条 C++11 到 C++23 的演进时间线，以及九个页面各自要回答的问题。
---

# C++ 标准并发设施

<span class="chapter-meta">02 / STD THREAD · 约 8 分钟</span>

标准库的并发设施看起来很多，其实只回答三个问题：**谁能同时进入这段代码**（互斥）、**一个线程写的值另一个线程能不能看见**（原子与内存序）、**一个线程怎么知道另一件事已经发生**（等待与通知）。选错原语的代价远大于写错 API：用 `atomic` 去拼接一个多字段不变量，代码能编译、能跑、偶尔出错；用 `shared_mutex` 去保护一个 `int`，永远正确，但更慢。本章的目标：在看清场景的三十秒内选对原语，并知道它的前提条件。

## 场景 → 原语选型矩阵

读表顺序：先问"要不要保护不变量"，再问"要不要等别人"，最后问"这件事会发生几次"。

| 场景 | 首选 | 可以退一步 | 不要用 | 必须满足的前提 |
| --- | --- | --- | --- | --- |
| 多个字段必须一起变化（如 `{size, capacity, data}`） | `std::mutex` + `std::scoped_lock` | `shared_mutex`（读远多于写且临界区长） | 每个字段各用一个 `atomic` | 所有读写路径都持同一把锁 |
| 单个计数器、标志位、指针 | `std::atomic<T>` | `mutex`（需要和别的字段一起改时） | `volatile`、普通 `bool` | 不变量只有一个变量；跨变量顺序交给内存序 |
| 等待"队列非空""状态变成 ready" | `condition_variable` + `mutex` | `counting_semaphore`（条件就是纯计数） | 忙等、`sleep` 轮询 | 谓词在锁内修改；等待用 `while`/`wait(lock, pred)` |
| 等 N 个任务全部完成（只等一次） | `std::latch` | 条件变量 + 手工计数 | 逐个 `join`（浪费并行度） | 计数只减不增，用完即弃 |
| 多阶段计算，每阶段全体对齐 | `std::barrier` | 一串 `latch`、条件变量 | 手写"到达计数 + 代际" | 参与线程数固定 |
| 限制并发访问数（连接池、限流） | `std::counting_semaphore` | 条件变量 + 计数 | 用 `mutex` 轮询可用量 | 许可数有明确上限 |
| 取一次异步结果 / 把异常带回调用方 | `future` + `promise` | `packaged_task`（要交给线程池时） | 全局变量 + 轮询 | 结果只取一次；多次消费用 `shared_future` |
| 可取消的后台任务 | `std::jthread` + `stop_token` | `atomic<bool>` 标志 | `detach` + 全局标志 | 每个阻塞点都检查，且检查点足够密 |
| 每线程一份的状态（缓存、随机数、arena） | `thread_local` | 显式传入的 context 对象 | 全局 `map<thread::id, T>` + 锁 | 线程不复用，或任务结束时主动重置 |

这张表里没有 `volatile`：它不提供原子性，也不建立线程间可见性，不能用来做同步。

## 一条演进时间线

这些设施分四批长出来，每一批都在补上一批"用起来容易错"的地方。

| 标准 | 新增的并发设施 | 它解决了什么 | 今天怎么用 |
| --- | --- | --- | --- |
| C++11 | `thread`、`mutex`、`condition_variable`、`atomic`、`future`/`promise`/`packaged_task`/`async`、`thread_local`、`call_once` | 第一次把线程写进语言标准，跨平台不再依赖 pthread/Win32 | 仍然是一切的基础，但 `thread` 应尽量换成 `jthread` |
| C++14 | `shared_lock`、`shared_timed_mutex` | 读写锁进入标准 | 只在读临界区足够长时才值得 |
| C++17 | `scoped_lock`、`shared_mutex`、`is_always_lock_free`、并行算法 | 多锁加锁不再手写 `std::lock`；读写锁有了非超时版本 | `scoped_lock` 应当成为默认写法 |
| C++20 | `jthread`、`stop_token`、`latch`、`barrier`、`semaphore`、`atomic_ref`、原子等待/通知、协程 | 补上"自动 join""协作取消""一次性/阶段性同步"三块空白 | 新代码的默认选择 |
| C++23 | 没有新增同步原语；`move_only_function`、`generator` 与若干缺陷修复 | 让任务类型和协程更好用，修 C++20 设施的坑 | 不要期待 C++23 带来新锁 |
| C++26（在途） | `std::execution`（P2300 sender/receiver） | 把异步变成可组合、可取消的值 | [第 04 章](/04-runtimes/stdexec)展开 |

一条实用推论：**工具链到了 C++20，就没理由再手写 `jthread` 的等价物，也没理由用条件变量实现一次性等待。**

## 选型决策树

```mermaid
flowchart TD
  A["要协调的是什么?"] --> B{"共享可变数据?"}
  B -->|是| C{"只有一个变量?"}
  C -->|是| D["atomic<T><br/>注意内存序"]
  C -->|否| E["mutex + scoped_lock"]
  B -->|否| F{"要等某个条件成立?"}
  F -->|否| G["只是传递数据?<br/>用队列 + 条件变量"]
  F -->|是| H{"条件本质是计数?"}
  H -->|是| I{"一次性?"}
  I -->|是| J["latch"]
  I -->|否| K["barrier / semaphore"]
  H -->|否| L["condition_variable<br/>+ 谓词"]
  E --> M{"读远多于写<br/>且临界区长?"}
  M -->|是| N["考虑 shared_mutex<br/>先测量"]
  M -->|否| O["保持 mutex"]
```

## 本章地图

| 页面 | 核心问题 | 你会带走 |
| --- | --- | --- |
| [std::thread 与 jthread](./thread) | 线程对象什么时候必须 `join`？`detach` 到底危险在哪？ | 线程生命周期模型、参数传递规则、RAII 收尾 |
| [互斥量与锁](./mutex) | 锁保护的是什么？为什么会死锁？ | 五类互斥量、三种锁卫、死锁四条件、锁粒度判断 |
| [条件变量](./condition-variable) | 为什么"通知了却没醒"？ | 谓词等待、丢失唤醒、通知时机、可停止队列 |
| [原子类型](./atomic) | 原子就等于无锁吗？CAS 一定更快吗？ | `atomic<T>` 边界、CAS 循环、自旋锁、`atomic_ref` |
| [future、promise 与 async](./futures) | 为什么 `async` 的 future 析构会卡住？ | 四种设施的分工、异常传播、启动策略陷阱 |
| [latch、barrier、semaphore](./coordination) | 什么时候不该用条件变量？ | 三种计数型同步原语、分阶段并行、限流 |
| [停止令牌与合作式取消](./stop-token) | 怎么让线程"体面地停下来"？ | `stop_source`/`stop_token`/`stop_callback`、取消延迟 |
| [thread_local 与线程局部状态](./thread-local) | 每线程缓存为什么会串味？ | 初始化/析构顺序、池化复用、显式上下文 |

## 三个反复出现的组合

**`mutex` + `condition_variable`。** 一个保护状态，一个负责睡眠唤醒，两者必须绑定同一把锁，否则谓词检查和睡眠之间会出现窗口。几乎所有阻塞队列都是这个组合。

**`jthread` + `stop_token` + 可停止等待。** 前者在析构时请求停止并 `join`，后者把"该走了"传到每个阻塞点，`condition_variable_any::wait(lock, token, pred)` 把两者接在一起。

**`atomic` + `memory_order`。** 原子操作只保证"这一个操作不撕裂"，跨线程顺序靠 `release`/`acquire` 建立；形式化内容见[第 03 章](/03-memory-model/memory-order)，本章只讲怎么用对 API。

## 读完能做到什么

- 拿到一个需求，能在一分钟内说出该用哪个原语，以及它要求你遵守什么纪律。
- 能看出"这段代码用 `atomic` 保护了三个字段"这类错误，并改成一把锁。
- 能写出带谓词、可停止、析构安全的阻塞队列，而不是 `while(!flag) sleep(1ms)`。
- 能解释 `shared_mutex` 为什么在短临界区上更慢，也能判断一个 `atomic<T>` 是否真的无锁。
- 能给后台线程设计一套有明确取消点、有取消延迟预期的停止协议。

## 前置知识

- 会写 C++17 及以上的代码：`auto`、lambda、移动语义、RAII、`std::optional`。
- 知道进程、线程、栈与堆的区别；不清楚的话先读[课程地图](/guide/)。
- 能在命令行编译单个 `.cpp` 文件；环境配置见[环境与工具链](/guide/setup)。

本章示例都在 Windows + MSYS2 clang64（clang 22.1.3，libc++，`-std=c++23`）下用 `clang++ -std=c++23 -fsyntax-only` 验证过；文中数字来自同一台机器（i7-13650HX，20 线程）的一次测量，只用于建立量级直觉，不是基准结论。
