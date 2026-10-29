---
title: IO 模型：epoll 与 io_uring
description: 阻塞 IO、epoll 的两种触发模式、io_uring 的 SQ/CQ 与注册缓冲、Windows IOCP、mmap 与零拷贝、page cache，以及 IO 与线程模型的组合方式。
---

# IO 模型：epoll 与 io_uring

<span class="chapter-meta">08 / SYSTEMS · 约 18 分钟</span>

IO 慢是常识，但“慢在哪”经常被搞错。一次 `read` 的成本由四段组成：系统调用（几百纳秒）、数据拷贝（每字节都要过 CPU）、排队（设备或内核队列）、以及等待（数据没到）。前三段是**每次 IO 的固定税**，第四段是**延迟**。

结论：IO 模型的演进，本质上是在砍前三段——减少系统调用次数、减少拷贝次数、减少唤醒次数。`epoll` 砍掉了“每次都要问一遍所有连接”，`io_uring` 再砍掉“每次都要进内核”，`mmap` 砍掉一次拷贝，而 `O_DIRECT`/零拷贝砍掉的是 page cache 这一层。

## 1. 一次 `read` 到底经过什么

```text
 用户态                      内核态
+--------+   系统调用   +--------+   +---------+   +--------+   +--------+
| app buf|<------------ |  VFS   |-> |  文件系统 |-> | 块层   |-> | 驱动   |
+--------+              +--------+   +---------+   +--------+   +--------+
     ^                       |            |             |            |
     |  拷贝(copy_to_user)    v            v             v            v
     |                  +---------+   +---------+   +--------+   +--------+
     +----------------- | page    |   | extent  |   | 请求队列 |   |  DMA   |
                        | cache   |   | 映射     |   |         |   | 引擎    |
                        +---------+   +---------+   +--------+   +--------+
```

三件事值得记住：

1. **默认情况下（buffered IO），数据先落到 page cache**，再从 page cache 拷到你的缓冲区。这是两次内存写，一次 CPU 拷贝。
2. **`O_DIRECT` 跳过 page cache**，DMA 直接写进你的缓冲区；但要求缓冲区按块对齐，且失去“命中缓存”的好处。
3. **系统调用本身有一个固定成本**（含 Spectre 缓解后约几百纳秒到 1 µs）。每请求做 10 次 `read`，光这一项就是几微秒。

## 2. 就绪 vs 完成：两种根本不同的语义

所有 IO 模型都能归到这两类：

| 模型 | 语义 | 谁来搬数据 | 代表 | 心智模型 |
| --- | --- | --- | --- | --- |
| 就绪（readiness） | “fd 现在可读了，你自己去读” | 应用发起 `read`，内核搬 | `select`/`poll`/`epoll`/`kqueue` | 事件循环 + 非阻塞 fd |
| 完成（completion） | “这次读已经完成，数据在这个缓冲区里” | 内核/DMA 直接搬 | IOCP、`io_uring`、POSIX AIO | 提交队列 + 完成队列 |

这个区别决定了线程模型：

- 就绪模型里，应用必须自己发起真正的 `read`，所以**至少有一次系统调用 + 一次拷贝**，并且要处理“读到一半”。
- 完成模型里，应用只是**提交请求、等待完成**，内核可以做批量提交、批量回收，甚至用内核线程替你发系统调用（`io_uring` 的 SQPOLL）。

## 3. epoll：边缘触发与水平触发

`epoll` 是 Linux 的就绪模型。两个触发模式的差别只有一个问题：**“缓冲区里还有数据”这件事，要不要反复通知你？**

| | 水平触发（LT，默认） | 边缘触发（ET，`EPOLLET`） |
| --- | --- | --- |
| 通知时机 | 只要可读就一直通知 | 只在“状态从不可读变为可读”时通知一次 |
| fd 要求 | 可以阻塞 | 必须非阻塞 |
| 读法 | 读一次也行，下次还会通知 | 必须循环读到 `EAGAIN` |
| 漏数据的风险 | 低 | 高（读不干净就永远不再通知） |
| 系统调用次数 | 多（可能反复唤醒） | 少（一次读干净） |
| 适用 | 逻辑简单、连接数不多 | 高并发、追求最少唤醒 |

ET 的三条铁律：非阻塞 fd、循环读到 `EAGAIN`、写端要处理 `EPOLLOUT` 只在“可写”时通知一次。少一条就会挂住连接。

```cpp
// Linux 专用（epoll 在 Windows 上不存在），未在 Windows 编译。
#include <sys/epoll.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>

int drain(int epfd, int fd) {
    char buf[64 * 1024];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n > 0) continue;                       // ET：必须读到 EAGAIN 为止
        if (n == 0) return 0;                      // 对端关闭
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 1;  // 读干净了
        return -1;
    }
}

int main() {
    const int epfd = epoll_create1(EPOLL_CLOEXEC);
    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLET;                 // 边缘触发
    ev.data.fd = 0;                                // 这里用 stdin 演示
    epoll_ctl(epfd, EPOLL_CTL_ADD, 0, &ev);

    epoll_event out[16];
    const int n = epoll_wait(epfd, out, 16, -1);
    if (n > 0 && (out[0].events & EPOLLIN) != 0) std::printf("drain=%d\n", drain(epfd, 0));
    ::close(epfd);
}
```

::: warning epoll 的三个常见坑
**惊群**：多个线程 `epoll_wait` 同一个 epfd，一个事件可能唤醒全部。Linux 4.5+ 的 `EPOLLEXCLUSIVE` 可以缓解，但更彻底的做法是每个线程一个 epfd（SO_REUSEPORT）。

**`EPOLLONESHOT` 忘重置**：事件只报一次，处理完必须用 `EPOLL_CTL_MOD` 重新装填，否则连接永久静默。

**LT 模式下不读干净**：会立刻再次被唤醒，CPU 空转在 `epoll_wait` 与 `read` 之间，表现为“CPU 高但吞吐低”。
:::

## 4. io_uring：把系统调用也省掉

`io_uring` 是 Linux 5.1 起的完成模型。核心是两块**用户态与内核共享的内存环**：

```text
   提交侧                                  完成侧
+-------------------------------+      +-------------------------------+
| SQ ring: head/tail/array      |      | CQ ring: head/tail            |
|  +-----+-----+-----+-----+    |      |  +-----+-----+-----+-----+    |
|  | SQE | SQE | SQE | ... |    |      |  | CQE | CQE | CQE | ... |    |
|  +-----+-----+-----+-----+    |      |  +-----+-----+-----+-----+    |
+---------------+---------------+      +---------------+---------------+
        |  tail++ (用户写)                       ^ 内核写
        v                                       |
   +---------+   一次 io_uring_enter 提交 N 个   |
   |  内核    |---------------------------------+
   +---------+
```

关键机制：

| 机制 | 作用 | 代价 / 限制 |
| --- | --- | --- |
| 批量提交 | 一次 `io_uring_enter` 提交几百个请求 | 需要应用自己攒批 |
| SQPOLL | 内核线程轮询 SQ，用户态完全不进内核 | 常驻占一个核，空载也烧 CPU |
| 注册缓冲（`IORING_REGISTER_BUFFERS`） | 缓冲区只 pin 一次，之后免去每次映射/校验 | 缓冲区大小固定，动态伸缩麻烦 |
| 注册文件（`IORING_REGISTER_FILES`） | 避免每次按 fd 查表 | fd 数量上限 |
| `IORING_SETUP_IOPOLL` | 轮询块设备，绕过中断 | 只对支持轮询的设备有效，独占核 |

对高 IOPS 场景（NVMe 随机读、代理转发），`io_uring` 的收益来自两处：**系统调用从“每请求一次”变成“每批一次”**，以及**完成事件不需要唤醒线程**（可以纯轮询 CQ）。对低 IOPS、每请求几十微秒的场景，收益接近零，复杂度却很高。

::: danger 平台可用性
`io_uring` 只在 Linux 5.1+ 存在；Windows 没有对应物（IOCP 是另一套完成模型），macOS 完全不支持。WSL2 里是否可用取决于内核版本与配置，不要假设生产的行为能在这里复现。
:::

## 5. Windows：IOCP

IOCP（I/O Completion Port）自 Windows NT 起就是完成模型。用法只有四步：建端口 → 关联句柄 → 投递异步操作 → 工作线程取完成。下面这段可直接编译运行，注意需要显式链接 WinSock：`clang++ -std=c++23 -lws2_32 iocp.cpp`。

```cpp
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>

#include <cstddef>
#include <cstdio>
#include <vector>

namespace {

// SOCKET 是 UINT_PTR 而不是指针，不能直接塞进 unique_ptr；包一层 RAII 更清楚。
struct Socket {
    SOCKET s = INVALID_SOCKET;
    Socket() = default;
    explicit Socket(SOCKET h) : s(h) {}
    ~Socket() {
        if (s != INVALID_SOCKET) closesocket(s);
    }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    [[nodiscard]] SOCKET get() const noexcept { return s; }
    explicit operator bool() const noexcept { return s != INVALID_SOCKET; }
};

// 一次挂起的读操作：OVERLAPPED 必须活到完成通知被取走为止。
struct RecvOp {
    OVERLAPPED ov{};
    std::vector<char> buf = std::vector<char>(1024);
    WSABUF wsabuf{};
    RecvOp() {
        wsabuf.buf = buf.data();
        wsabuf.len = static_cast<ULONG>(buf.size());
    }
};

}  // namespace

int main() {
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;

    Socket receiver{socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)};
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(0);
    if (!receiver || bind(receiver.get(), reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
        WSACleanup();
        return 2;
    }

    // 1. 完成端口：并发度 0 表示由系统按逻辑核数决定。
    HANDLE iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 0);
    if (iocp == nullptr) {
        WSACleanup();
        return 3;
    }

    // 2. 把 socket 关联到端口；此后该 socket 上的异步完成都会入队。
    constexpr ULONG_PTR kRecvKey = 7;
    if (CreateIoCompletionPort(reinterpret_cast<HANDLE>(receiver.get()), iocp, kRecvKey, 0) ==
        nullptr) {
        CloseHandle(iocp);
        WSACleanup();
        return 4;
    }

    // 3. 投递一次异步读：函数立刻返回 WSA_IO_PENDING，而不是阻塞等数据。
    RecvOp op;
    DWORD flags = 0;
    DWORD received = 0;
    sockaddr_in from{};
    int from_len = sizeof from;
    const int rc = WSARecvFrom(receiver.get(), &op.wsabuf, 1, &received, &flags,
                               reinterpret_cast<sockaddr*>(&from), &from_len, &op.ov, nullptr);
    if (rc == SOCKET_ERROR && WSAGetLastError() != WSA_IO_PENDING) {
        CloseHandle(iocp);
        WSACleanup();
        return 5;
    }

    // 4. 有数据到达后，工作线程从队列里拿到的是“哪次操作完成了”。
    Socket sender{socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)};
    sockaddr_in target{};
    int target_len = sizeof target;
    getsockname(receiver.get(), reinterpret_cast<sockaddr*>(&target), &target_len);
    const char msg[] = "ping";
    sendto(sender.get(), msg, sizeof msg - 1, 0, reinterpret_cast<sockaddr*>(&target), target_len);

    DWORD transferred = 0;
    ULONG_PTR key = 0;
    LPOVERLAPPED done = nullptr;
    const BOOL ok = GetQueuedCompletionStatus(iocp, &transferred, &key, &done, 2000);
    std::printf("GQCS ok=%d key=%llu same_overlapped=%d bytes=%lu payload=%.*s\n",
                static_cast<int>(ok), static_cast<unsigned long long>(key),
                static_cast<int>(done == &op.ov), transferred, static_cast<int>(transferred),
                op.buf.data());

    CloseHandle(iocp);
    WSACleanup();
}
```

这段跑起来的输出形态是 `GQCS ok=1 key=7 same_overlapped=1 bytes=4 payload=ping`。注意 `same_overlapped=1`：**完成通知带回的是你投递时那个 `OVERLAPPED` 的地址**，所以你可以把 `OVERLAPPED` 嵌在更大的结构里，用 `CONTAINING_RECORD` 反查上下文。这是 IOCP 与 `epoll` 最大的思维差异——`epoll` 告诉你“fd 3 可读”，IOCP 告诉你“你上次那个请求完成了”。

## 6. mmap 与零拷贝

`mmap` 把文件页映射进地址空间，读写内存就是读写文件，省掉一次 `read` 拷贝。Windows 对应 `CreateFileMapping` + `MapViewOfFile`。

| 方式 | 拷贝次数 | 适用 | 代价 |
| --- | --- | --- | --- |
| `read` + 用户缓冲区 | 2（磁盘→page cache→用户） | 通用 | 每字节过 CPU |
| `mmap` + 直接访问 | 1（磁盘→page cache） | 随机读大文件、索引 | 缺页开销、`SIGBUS`、页表压力 |
| `mmap` + `write` | 2（仍要拷到 socket 缓冲） | 小文件发送 | 不如 `sendfile` |
| `sendfile`/`splice` | 0–1（DMA 直接到网卡） | 静态文件、代理转发 | 只能整块转发，不能修改 |
| `O_DIRECT` | 1（DMA 直达用户缓冲） | 数据库、自管理缓存 | 对齐要求、失去缓存 |

零拷贝的本质是**把数据留在内核里，只传“引用”**。它省的是 CPU 与内存带宽，不省磁盘延迟。所以：小文件、低 QPS 场景收益很小；大文件转发、视频流、日志归档收益明显。

::: warning mmap 的两个真实故障
**文件被截断时访问映射区会收到 `SIGBUS`**，不是 `SIGSEGV`，也不是返回错误码，进程直接死。要处理这个信号或避免在映射期间截断文件。

**缺页会把延迟搬进访问路径**。映射 10 GB 文件不等于读了 10 GB；第一次访问每一页都要缺页。要预热就 `MAP_POPULATE` 或顺序扫一遍，别在请求路径上首次触碰。
:::

## 7. page cache：最容易被忽略的一层

Linux 把空闲内存几乎全用作 page cache。读命中缓存时，`read` 只是内存拷贝（几微秒）；未命中才去设备（几十微秒到几毫秒）。所以“磁盘 IO 慢”这句话经常是错的——慢的是**未命中**。

| 现象 | 说明 | 检查 |
| --- | --- | --- |
| 第一次读慢，之后快 | page cache 命中 | `free -h` 的 `buff/cache` |
| 写入很快但落盘慢 | 写进 cache 就返回，回写异步 | `vm.dirty_ratio`、`iostat` 的 `await` |
| 周期性卡顿 | 脏页回写触发限流 | `/proc/vmstat` 的 `nr_dirty`、`pg_writeback` |
| 大文件扫描把缓存冲光 | 冷数据挤掉热数据 | 用 `posix_fadvise(POSIX_FADV_DONTNEED)` |

```bash
# 看某进程的缺页与缓存命中
pidstat -r -p <pid> 1
# 看设备的真实排队与利用率（%util 接近 100 说明设备饱和）
iostat -x 1
```

## 8. 小 IO 与大 IO：成本结构完全不同

同样是“从磁盘读数据”，4 KB 随机读与 1 MB 顺序读的最优写法相反：

| 维度 | 4 KB 随机读 | 1 MB 顺序读 |
| --- | --- | --- |
| 主导成本 | 每次 IO 的固定开销（syscall + 排队 + 设备寻址） | 传输本身（DMA + 内存带宽） |
| 优化方向 | 减少 syscall（批量、`io_uring`）、提高并发度 | 增大单次请求、减少中断、用 `sendfile` |
| 缓存策略 | 通常 `O_DIRECT` 或自管理缓存，避免 page cache 被冲 | 走 page cache，让预读（readahead）生效 |
| 关键指标 | IOPS、`await`、队列深度 | 吞吐 GB/s、`%util` |
| 线程模型 | 多队列 + 完成模型 | 少量线程 + 大缓冲 |

一个常被忽略的数字：**系统调用本身约 0.2–1 µs**。当设备本身的 4K 随机读要 50–100 µs 时，syscall 只占 1%–2%，批量提交的意义不大；但当你在内存盘或全闪存阵列上把单次读压到 10 µs 以下，syscall 与唤醒就会变成主要成本——这正是 `io_uring` 的收益区间。

反过来，把 4 KB 的 IO 合并成 1 MB，通常比换任何框架都有效：一次 1 MB 传输的固定开销仍然是那 0.2–1 µs，摊到 256 个 4 KB 块上几乎为零。**先看能不能合并，再考虑换模型。**

```mermaid
flowchart TD
    A["要选 IO 模型"] --> B{"连接数超过 1000？"}
    B -- "否" --> C["阻塞 IO + 线程池<br/>最简单，别过度设计"]
    B -- "是" --> D{"需要微秒级尾延迟？"}
    D -- "否" --> E["epoll + 少量 reactor 线程<br/>逻辑用状态机或协程"]
    D -- "是" --> F{"Linux 5.1+ 且能绑核？"}
    F -- "是" --> G["io_uring + SQPOLL/IOPOLL<br/>每核一个 ring"]
    F -- "否" --> H["IOCP（Windows）<br/>每核一个 GQCS 线程"]
```

## 9. IO 与线程模型的组合

模型选错，比参数调错贵得多：

| 组合 | 每连接成本 | 适用 | 不适用 |
| --- | --- | --- | --- |
| 阻塞 IO + 线程池 | 一个线程栈（MB 级） | 连接数 < 几百、逻辑复杂 | 万级连接、长连接 |
| 就绪模型 + 少量线程（reactor） | 一个 fd + 状态机 | 高并发网关、代理 | 有阻塞调用的业务逻辑 |
| 完成模型 + 每核一线程（proactor） | 一次提交 + 一个完成 | 高 IOPS、NVMe、低延迟 | 需要大量 CPU 计算的请求 |
| thread-per-core + 轮询 | 一个核独占 | 极致低延迟、DPDK/Seastar | 通用业务、核数少 |

经验规则：

1. **连接数上万 → 必须上事件驱动**，否则光是线程栈和上下文切换就吃满内存带宽。
2. **有阻塞调用（数据库驱动、DNS、文件）→ 事件循环里必须隔离**，要么丢到专用线程池，要么改成异步接口。
3. **要求 p99 稳定 → 减少唤醒**。每次唤醒都是一次调度，可能落在被别的线程占用的核上。绑核 + 轮询能显著压尾延迟，代价是空转烧电。
4. **别在同一台机器上混用**：`epoll` 线程、IOCP 线程、`io_uring` 轮询线程各自抢核，互相打断。

## 10. 平台可用性一览

| 能力 | Linux | Windows | macOS |
| --- | --- | --- | --- |
| 就绪通知 | `epoll`（2.6+） | `select`/`WSAEventSelect`（不适合高并发） | `kqueue` |
| 完成模型 | `io_uring`（5.1+）、POSIX AIO | IOCP（原生） | 无（用 `kqueue` + 线程） |
| 零拷贝发送 | `sendfile`、`splice` | `TransmitFile`、`WSASend` 分散聚集 | `sendfile` |
| 内存映射 | `mmap` | `CreateFileMapping` | `mmap` |
| 直接 IO | `O_DIRECT` | `FILE_FLAG_NO_BUFFERING` | `F_NOCACHE` |

## 11. 测量

```bash
# 系统调用分布：先看是不是 syscall 太多
strace -c -p <pid>
# 单进程 IO 与缺页
pidstat -d -r -p <pid> 1
# 设备层：利用率与排队深度
iostat -x 1
```

输出形态里最该看三列：`%util`（设备忙的比例）、`aqu-sz`（平均排队长度）、`await`（平均完成时间）。`%util` 到 100% 且 `aqu-sz` 持续 > 1，说明设备饱和，软件层再怎么调也没用。

Windows 上用 WPR 抓 `Disk I/O` 与 `File I/O` profile，在 WPA 里看每进程的 IO 大小与耗时分布；或者 `typeperf "\LogicalDisk(_Total)\Avg. Disk sec/Transfer"` 看平均每次传输耗时。

## 小结

1. IO 成本 = 系统调用 + 拷贝 + 排队 + 等待；模型演进都在砍前两项，砍不掉设备延迟。
2. 就绪模型（`epoll`）通知“你可以读了”，完成模型（IOCP、`io_uring`）通知“我替你读完了”；后者天然支持批量。
3. `epoll` 的 ET 必须配合非阻塞 fd 与“读到 `EAGAIN`”，少一条就挂连接。
4. `mmap`/`sendfile`/`O_DIRECT` 各自省一次拷贝，但把复杂度转移到对齐、缺页与缓存管理上。
5. 连接数决定模型，阻塞调用决定线程隔离，尾延迟决定要不要轮询——顺序不能反。
