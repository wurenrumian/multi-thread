---
title: 网络与事件循环
description: Reactor 与 Proactor 的差别，Asio 的 io_context/strand/协程，libuv 的事件循环，io_uring 的完成模型，以及事件循环如何与线程池和绑核配合。
---

# 网络与事件循环

<span class="chapter-meta">05 / INFRASTRUCTURE · 约 23 分钟</span>

Reactor 和 Proactor 的区别不在“哪个快”，而在**谁在等**：Reactor 让内核告诉你“可以读了”，读的动作你自己做；Proactor 让内核把读做完，只告诉你“读完了”。这个差别决定了缓冲区归谁管、完成通知怎么回来、以及你能不能在一条线程上同时处理一万个连接。这一页讲清两种模型，然后过一遍 Asio、libuv、io_uring 三套实现，最后解释为什么“用了网络库”不等于“解决了并发”。

## 1. 两种模型

```mermaid
sequenceDiagram
  participant App as 应用线程
  participant K as 内核
  Note over App,K: Reactor（epoll / kqueue / select）
  App->>K: epoll_wait() 等可读事件
  K-->>App: fd 3 可读
  App->>K: read(fd 3) —— 可能阻塞或返回 EAGAIN
  K-->>App: 数据
  Note over App,K: Proactor（IOCP / io_uring）
  App->>K: 提交"读 fd 3 到 buf"
  K-->>App: 完成事件：读了 1024 字节
```

| 维度 | Reactor（就绪通知） | Proactor（完成通知） |
| --- | --- | --- |
| 代表实现 | epoll、kqueue、select/poll | IOCP、io_uring、POSIX AIO |
| 内核告诉你 | “现在可以读了” | “读完了，结果在这里” |
| 谁执行 IO | 应用线程 | 内核（或内核线程） |
| 缓冲区归谁 | 应用，生命周期简单 | 必须活到完成事件到达，生命周期是主要 bug 来源 |
| 系统调用次数 | 每个事件至少一次 `read`/`write` | 提交一次，完成一次（可批量） |
| 边缘触发 | 必须一次读到 `EAGAIN` | 不存在这个问题 |
| 平台 | Linux/Unix | Windows 原生；Linux 5.1+ |

**对你写代码的影响**：Reactor 下你的状态机是“可读 → 读 → 处理 → 注册下一次可读”；Proactor 下是“提交读 → 完成 → 处理 → 再提交读”。前者更像手动挡，后者更像回调。性能上两者都能做到几十万连接，真正的差异在系统调用次数与批量能力——io_uring 可以把成百上千个提交/完成放进共享环形队列，一次系统调用处理一批，这是 epoll 做不到的。

## 2. Asio：`io_context`、`strand`、协程

Boost.Asio 是 C++ 生态里最完整的网络库，它的抽象只有三层：

| 概念 | 是什么 | 什么时候用 |
| --- | --- | --- |
| `io_context` | 事件循环 + 任务队列。谁调 `run()`，谁就执行处理函数 | 每个线程一个，或所有线程共享一个 |
| `strand` | 保证处理函数不并发执行的执行器 | 共享状态需要串行化，但不想加锁 |
| `awaitable` / `co_await` | 把回调写成顺序代码 | 业务逻辑复杂时，几乎总是值得 |

一个完整的回声服务器（可选依赖，Boost 1.91 的 Asio）：

```cpp
// 可选依赖：Boost.Asio（Boost 1.91），未随仓库构建，也未在本机验证编译。
// 需要 C++20 协程：-std=c++23。Boost.System 自 1.69 起是 header-only，
// 通常不用再显式链接 -lboost_system；Linux 上仍然需要 -pthread。
#include <boost/asio.hpp>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/system/system_error.hpp>
#include <cstdio>
#include <utility>

namespace asio = boost::asio;
using asio::ip::tcp;

asio::awaitable<void> echo_session(tcp::socket socket) {
  char data[4096];
  try {
    for (;;) {
      // 挂起当前协程，把控制权还给 io_context；数据到了再恢复。
      const std::size_t n = co_await socket.async_read_some(
          asio::buffer(data), asio::use_awaitable);
      co_await asio::async_write(socket, asio::buffer(data, n),
                                 asio::use_awaitable);
    }
  } catch (const boost::system::system_error& e) {
    // 对端关闭是正常路径：eof 也会以异常形式到达。
    std::printf("session closed: %s\n", e.what());
  }
}

asio::awaitable<void> accept_loop(tcp::acceptor& acceptor) {
  for (;;) {
    tcp::socket socket =
        co_await acceptor.async_accept(asio::use_awaitable);
    // 每个连接一个协程；它们在同一个 io_context 上协作，不是新线程。
    asio::co_spawn(acceptor.get_executor(), echo_session(std::move(socket)),
                   asio::detached);
  }
}

int main() {
  // 并发提示 1：告诉 Asio 只会有一个线程跑 run()，内部可以省掉锁。
  asio::io_context ctx{1};
  tcp::acceptor acceptor(ctx, tcp::endpoint(tcp::v4(), 8080));
  asio::co_spawn(ctx, accept_loop(acceptor), asio::detached);
  ctx.run();  // 单线程事件循环
}
```

几个必须理解的细节：

- **`co_await` 不是“新线程”**。挂起时控制权回到 `run()`，同一个线程去处理别的连接。一个线程可以同时“持有”几万个挂起的协程，因为每个协程只是一个栈帧。
- **协程里的局部变量在挂起期间是安全的**。`data` 这个数组在 `co_await` 期间保持不变，这正是协程相对回调的胜利——回调版本里你必须把缓冲区放到堆上并手工管理生命周期。
- **异常用来表达错误**。`use_awaitable` 会在错误时抛出 `system_error`，对端关闭抛 `eof`。在 `awaitable` 里漏掉 `try/catch`，异常会被 `detached` 吞掉，只留下“连接莫名其妙断了”。
- **`io_context{1}` 是性能选项**。提示“只有一个线程”，Asio 内部会去掉不必要的原子操作与唤醒。多线程跑 `run()` 时别传这个提示。

### `strand`：不加锁的串行化

共享状态（比如一个连接的读写缓冲、一个会话表）需要串行访问。加锁当然可以，但更便宜的做法是 `strand`：

```cpp
// 承接上例（省略 include）。每个连接一个 strand，
// 保证这个连接的处理函数不会被两个线程同时执行。
asio::strand<asio::io_context::executor_type> make_session_strand(
    asio::io_context& ctx) {
  return asio::make_strand(ctx);
}

void dispatch_to(asio::io_context& ctx,
                 asio::strand<asio::io_context::executor_type>& s) {
  asio::post(s, [] { /* 这段不会和同一 strand 上的其他处理并发执行 */ });
  asio::post(ctx, [] { /* 这段可能在任意线程上跑，需要自己同步 */ });
}
```

`strand` 只保证“不并发执行”，不要把它当成严格的消息队列：跨线程投递时的可见顺序取决于投递点，不要依赖“我先 post 的就一定先跑”。要顺序，就在**同一个 strand** 上投递。

### 什么时候该多线程跑 `io_context`

单线程 loop 的吞吐上限是一颗核。要更多吞吐，有两条路：

1. **多个 `io_context`，每个线程一个**（thread-per-core）。连接在创建时被分配到某个 loop，之后永远由那个 loop 处理。这是 Seastar 模型的基础，也是 [07 章](/07-affinity/) 绑核能生效的前提。
2. **一个 `io_context`，多个线程 `run()`**。实现简单，但所有线程抢同一个队列，连接的状态必须靠 `strand` 保护，缓存局部性也差。

经验值：连接状态复杂（每个连接有自己的解析器、缓冲、定时器）时选第一种；只是转发、状态很少时第二种够用。

## 3. libuv：单线程循环 + 一个线程池

libuv 是 Node.js 的底座，纯 C 接口，模型非常明确：**一个 loop 属于一个线程**，所有回调都在这个线程上执行；文件 IO、DNS 解析这类没有异步接口的操作，交给内部线程池（默认 4 个线程，`UV_THREADPOOL_SIZE` 可调）。

```c
// 可选依赖：libuv（C API），未随仓库构建。Windows/Linux 均可。
#include <stdio.h>
#include <uv.h>

static uv_timer_t g_timer;

static void on_tick(uv_timer_t* timer) {
  printf("tick\n");
  // 这是重复定时器（间隔 1000 ms）；演示里第一次触发后就停掉。
  // 句柄必须显式关闭，否则 uv_run 会一直等它，uv_loop_close 也会返回 UV_EBUSY。
  uv_timer_stop(timer);
  uv_close((uv_handle_t*)timer, nullptr);
}

static void on_work(uv_work_t* req) {
  // 这里在线程池里执行，禁止碰 loop 上的任何句柄。
}

static void on_after_work(uv_work_t* req, int status) {
  // 回到 loop 线程，可以安全地更新状态。
  printf("work done, status=%d\n", status);
}

int main() {
  uv_loop_t* loop = uv_default_loop();

  uv_timer_init(loop, &g_timer);
  uv_timer_start(&g_timer, on_tick, 0, 1000);

  uv_work_t req;
  uv_queue_work(loop, &req, on_work, on_after_work);

  uv_run(loop, UV_RUN_DEFAULT);  // 直到没有活跃句柄才返回
  uv_loop_close(loop);
  return 0;
}
```

libuv 的规矩只有一条，但违反它就会随机崩：**回调里不要阻塞**。你在 loop 线程里 `sleep` 一秒，这一秒内所有连接都停摆；你在 loop 线程里做同步文件读，效果一样。重活要么扔进 `uv_queue_work` 的线程池，要么另开一个 loop。

## 4. io_uring：提交与完成分离

io_uring 把“提交队列（SQ）”和“完成队列（CQ）”做成两块共享内存环形缓冲区，用户态写 SQ、内核读 SQ，内核写 CQ、用户态读 CQ。**一次 `io_uring_enter` 可以提交一批、收割一批**，这是它相对 epoll 最大的结构性优势。

```cpp
// Linux only（内核 5.1+），需要 liburing（-luring）。未随仓库构建。
#include <liburing.h>
#include <fcntl.h>
#include <unistd.h>
#include <cstdio>

int main() {
  struct io_uring ring;
  if (io_uring_queue_init(8, &ring, 0) < 0) {
    return 1;
  }

  const int fd = open("data.bin", O_RDONLY);
  if (fd < 0) {
    io_uring_queue_exit(&ring);
    return 1;
  }

  char buf[4096];
  struct io_uring_sqe* sqe = io_uring_get_sqe(&ring);
  io_uring_prep_read(sqe, fd, buf, sizeof buf, 0);  // 提交“读”，不是“等可读”
  io_uring_submit(&ring);

  struct io_uring_cqe* cqe = nullptr;
  io_uring_wait_cqe(&ring, &cqe);      // 等完成事件
  const int res = cqe->res;            // 负数表示 -errno
  io_uring_cqe_seen(&ring, cqe);
  std::printf("read %d bytes\n", res);

  close(fd);
  io_uring_queue_exit(&ring);
  return 0;
}
```

值得知道的几个能力：

- **注册缓冲区/文件**（`io_uring_register`）：把缓冲区和 fd 预先注册，之后每个操作不用再传地址、内核也不用每次做映射，per-op 开销明显下降。
- **`IORING_SETUP_SQPOLL`**：让内核线程替你轮询 SQ，用户态连 `io_uring_enter` 都省了。需要相应权限，而且会占一个核。
- **multishot accept / provided buffers**：一次提交，多次完成，特别适合 accept 风暴。
- **不是所有环境都允许**。容器里可能被 seccomp 拦掉；Linux 6.6 起有 `kernel.io_uring_disabled` 开关，发行版可以整体关掉。

| 对比项 | epoll | io_uring | IOCP |
| --- | --- | --- | --- |
| 模型 | 就绪通知 | 完成通知 | 完成通知 |
| 批量提交 | 否 | 是（SQ 环） | 否（提交是逐个 `WSARecv`/`WSASend`；`GetQueuedCompletionStatusEx` 只批量收割完成） |
| 缓冲生命周期 | 应用自己管，简单 | 必须活到 CQE 到达 | 必须活到完成包到达 |
| 文件 IO | 不支持（只能靠线程池） | 支持 | 支持 |
| 平台 | Linux | Linux 5.1+ | Windows |

## 5. 与线程池、绑核的配合

事件循环不是并发模型，它只是“在一个线程上复用等待”。真正的并行度还是你自己给的：

| 做法 | 适合 | 代价 |
| --- | --- | --- |
| 1 loop / 1 线程 + 业务线程池 | 请求处理有重活（解析、压缩、加密） | 跨线程投递与状态同步 |
| N loop / N 线程（thread-per-core） | 连接状态重、要求低尾延迟 | 连接分配不均时需要 work stealing 或 `SO_REUSEPORT` |
| 1 loop / N 线程 | 逻辑简单、状态少 | 队列争用；状态需要 `strand` |
| loop + 阻塞调用 | **错误** | 一个慢调用拖住整条 loop |

绑核的配合点在 `run()` 的那个线程上：把每个 loop 线程绑到固定核，它的 L1/L2 缓存、它的内存（first-touch 决定的 NUMA 节点）才稳定下来。不绑核时，线程每次迁移都要重新暖缓存，尾延迟会明显变差——具体做法见 [07 章](/07-affinity/)。

`SO_REUSEPORT` 值得单独提一句：多个进程或多条 loop 各自监听同一端口，内核按四元组哈希分流。这是“多 loop 分摊 accept”最省事的做法，比在应用层做连接分发简单得多。

## 6. 网络库不是并发库

这一节是本章最想让你记住的部分：

- **它不会替你决定并行度**。`io_context` 跑在几个线程上，是**你**决定的；跑一个线程就是单核吞吐，跑八个就是八条线程抢一个队列。
- **它不会替你保护共享状态**。两个连接的回调可能真的在两个线程上同时执行（多线程 `run()`），你的全局 map 一样要加锁或走 strand。
- **它不会给你背压**。`async_write` 的发送队列可以无限长——对端不读，你的内存就一路涨到 OOM。必须在应用层限长，超过就断开或丢弃。
- **它不会给你超时**。Asio 的超时要自己配 `steady_timer` + `cancel`；libuv 要自己算 deadline。默认行为是“永远等”。
- **它不会替你取消**。连接断了，挂起的协程要能退出；`cancel()` 之后完成处理函数仍会以 `operation_aborted` 被调用一次，这个路径不写就会漏资源。

## 7. 陷阱

- **在回调里做阻塞操作**。DNS 解析、文件读、甚至 `std::mutex` 等太久，都会拖住整条 loop。用异步版本或扔线程池。
- **缓冲区悬垂**。Proactor 模型下，提交读之后缓冲区必须活到完成事件；栈上的数组在函数返回后就没了，这是 IOCP/io_uring 代码的第一大 bug。
- **边缘触发只读一次**。epoll 的 `EPOLLET` 要求循环读到 `EAGAIN`，读一次就回去等，剩下的数据不会再通知你。
- **`strand` 用错层级**。把 strand 建在 socket 上、却把定时器投到 `io_context`，两段代码仍然可能并发。
- **以为关闭连接是同步的**。`close` 之后可能还有未完成的写回调；`shared_ptr` 的生命周期要靠 `enable_shared_from_this` 或协程的所有权来保证。

## 8. 小结

- Reactor 等“可读”，Proactor 等“读完”；前者管状态机，后者管缓冲区生命周期。
- Asio 的三件套：`io_context` 决定并行度，`strand` 决定串行化，协程决定可读性。
- libuv 是“一个 loop 一个线程 + 一个线程池”，规矩是回调里绝不阻塞。
- io_uring 的价值在批量提交与完成，以及文件 IO 也能异步；它不改变“谁来决定并行度”这件事。
- 网络库给你事件循环，不给你背压、超时、取消和线程模型——这四样要自己设计。
