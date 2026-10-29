---
title: 中断、网卡与软中断
description: IRQ 亲和性、/proc/interrupts、RPS/RFS、NAPI 与 ksoftirqd、busy polling 与 DPDK，以及中断打满一个核时怎么定位。
---

# 中断、网卡与软中断

<span class="chapter-meta">08 / SYSTEMS · 约 17 分钟</span>

有一种性能故障很迷惑人：`top` 显示某个核 100%，但那颗核上没有任何业务线程在跑，QPS 却在下降。

结论：这多半是**中断与软中断**在工作。网卡每收到一个包，硬件会打断某个核；内核在中断上下文里只做最少的事（收包、挂到队列），真正的协议栈处理被推迟到软中断，由 `ksoftirqd` 或收包现场执行。如果所有中断都落在同一个核上，那颗核就会成为整台机器的瓶颈——而它跑的“业务代码”是零。

## 1. 一个包从网卡到应用

```mermaid
flowchart TD
    N["网卡收到包"] --> M["MSI-X 中断 → 本地 APIC"]
    M --> H["硬中断上半部 ISR<br/>禁用本核中断，几微秒"]
    H --> Q["NAPI：把设备挂到 poll_list<br/>并触发 NET_RX 软中断"]
    Q --> S{"软中断何时执行？"}
    S -- "中断返回时，预算内" --> P["net_rx_action → 驱动 poll<br/>一次最多 netdev_budget 个包"]
    S -- "预算用完 / 负载高" --> K["唤醒 ksoftirqd/N<br/>以普通线程身份继续"]
    P --> T["协议栈：IP → TCP → socket 接收队列"]
    K --> T
    T --> W["唤醒阻塞在该 socket 上的线程"]
```

这条链上有四个可以调的地方，也是四个常见的瓶颈点：**中断落在哪个核**（IRQ 亲和）、**软中断在哪个核执行**（RPS）、**一次处理多少包**（NAPI budget）、**谁来执行软中断**（`ksoftirqd` 还是收包现场）。

## 2. 读 `/proc/interrupts`

这张表是排查中断问题的起点。它按 CPU 分列，每一行是一个中断源：

```text
           CPU0       CPU1       CPU2       CPU3
  0:         42          0          0          0   IO-APIC   2-edge      timer
 24:          0          0          0     128734   PCI-MSI 327680-edge      eth0-TxRx-0
 25:     982341          0          0          0   PCI-MSI 327681-edge      eth0-TxRx-1
 26:          0     912003          0          0   PCI-MSI 327682-edge      eth0-TxRx-2
 27:          0          0     873450          0   PCI-MSI 327683-edge      eth0-TxRx-3
NMI:          0          0          0          0   Non-maskable interrupts
LOC:   12345678   11234567   10987654   10543210   Local timer interrupts
```

（数值是示意，真实值随机器变化；重点是**形状**。）

读法：

- **一整列几乎为零，另一列全包了**：典型的“中断全落在 CPU0”。多队列网卡本应有 `eth0-TxRx-0..N` 多个队列，各自绑一个核。
- **某个 `eth0-TxRx-k` 行增长极快**：该队列对应的核在替整块网卡干活，说明队列数与核数不匹配，或者 RPS 没开。
- **`LOC` 行增长快**：定时器中断多，常见于高精度定时器、`timerfd` 密集或空闲核没有 `nohz`。
- **`NMI` 增长**：多半是看门狗或硬件监控，也可能是 perf 的 NMI 采样（采样本身正常）。

每秒增速这样看：

```bash
watch -n1 'grep -E "eth0|LOC" /proc/interrupts'
# 或者对整块网卡求和，隔一秒执行两次，两次结果相减就是每秒中断数
awk '/eth0/ {for (i=2;i<=NF-2;i++) s+=$i} END {print s+0}' /proc/interrupts
```

## 3. IRQ 亲和：把中断赶到“非业务核”

每个中断在 `/proc/irq/<n>/` 下有亲和性掩码。十六进制掩码与列表两种写法，改哪个都行：

```bash
# 让 24 号中断只落在 CPU 4 上（bit4）
echo 10 > /proc/irq/24/smp_affinity
# 同样的意思，用列表更直观
echo 4 > /proc/irq/24/smp_affinity_list
cat /proc/irq/24/smp_affinity_list
# 4
```

三条实践规则：

1. **业务线程用的核，不要接中断**。一旦某颗核每毫秒被中断几十次，它的缓存和 TLB 会被反复冲刷，p99 直接崩。隔离核的做法见 [/07-affinity/isolation](/07-affinity/isolation)。
2. **给中断留专门的核**。常见做法是 32 核机器上留 2–4 个核给网络中断与软中断，其余跑业务。
3. **`irqbalance` 与手动绑定只能选一个**。开着 `irqbalance` 时手动写的亲和性会被它改回去，先 `systemctl stop irqbalance`。

多队列网卡还要看队列数是否够用：

```bash
ethtool -l eth0          # 当前/最大 RX、TX 队列数
ethtool -L eth0 combined 8   # 调到 8 个组合队列（需驱动支持）
```

## 4. RPS / RFS / XPS：没有硬件多队列时的软件分摊

| 机制 | 解决什么 | 配置位置 | 代价 |
| --- | --- | --- | --- |
| RSS（硬件） | 网卡按五元组哈希把包分到多个 RX 队列 | `ethtool -L` | 无（硬件做） |
| RPS | 单队列网卡把软中断分摊到多个核 | `/sys/class/net/eth0/queues/rx-0/rps_cpus` | 跨核投递，破坏缓存局部性 |
| RFS | 让软中断跑在“应用线程所在的那个核” | `rps_flow_cnt` + `net.core.rps_sock_flow_entries` | 需要维护流表，内存开销 |
| XPS | 发送方向选择队列/核 | `/sys/class/net/eth0/queues/tx-0/xps_cpus` | 配置复杂，收益有限 |

RPS 是最常用的补丁：

```bash
# 允许 CPU 0-7 参与处理 rx-0 队列的软中断（掩码 0xff）
echo ff > /sys/class/net/eth0/queues/rx-0/rps_cpus
# RFS：全局流表条目 + 每队列条目
sysctl -w net.core.rps_sock_flow_entries=32768
echo 4096 > /sys/class/net/eth0/queues/rx-0/rps_flow_cnt
```

::: warning RPS 不是越多越好
把 `rps_cpus` 设成全核，会让同一个连接的所有包散落到不同核上，**每个核都要重新建立 TCP 控制块的热缓存**，延迟反而变差。RFS 才是“按连接粘核”的正确做法；RPS 只适合“单队列但核多”的兜底。
:::

## 5. NAPI 与预算：一次处理多少个包

NAPI 的核心是“中断 + 轮询”的混合：第一个包用中断唤醒，之后关掉该队列的中断，改用轮询批量收包，直到队列空或预算用完。

| 参数 | 默认量级 | 作用 | 调大/调小的后果 |
| --- | --- | --- | --- |
| `net.core.netdev_budget` | 300 | 一次软中断最多处理多少个包 | 调大：吞吐高、单次软中断占用久、延迟抖动大 |
| `net.core.netdev_budget_usecs` | 2000 | 一次软中断最多占用多少微秒 | 调小：更早让出 CPU，吞吐下降 |
| `net.core.netdev_max_backlog` | 1000 | 每核待处理队列长度 | 调大：抗突发，但增加排队延迟 |
| `net.core.somaxconn` | 4096 | accept 队列长度 | 与 NAPI 无关，但常一起调 |

预算用完时，内核不会一直霸占 CPU，而是唤醒 `ksoftirqd/N` 继续。这也是判断“软中断是否过载”的入口：**看 `ksoftirqd` 占了多少 CPU**。

## 6. 软中断与 `ksoftirqd`

```bash
cat /proc/softirqs
#                    CPU0       CPU1       CPU2       CPU3
#          HI:          1          0          0          0
#       TIMER:   12345678   11234567   10987654   10543210
#      NET_TX:       1024         88         64         71
#      NET_RX:    9823410       1024        987        912
#       BLOCK:       4096          0          0          0
#     TASKLET:        128          0          0          0
```

`NET_RX` 严重偏斜，就是软中断单核瓶颈的直接证据。

`ksoftirqd` 的占用可以这样看：

```bash
ps -eLo pid,tid,psr,pcpu,comm | grep ksoftirqd
#  1234  1240   0  38.2 ksoftirqd/0
```

那一行 `38.2` 说明 CPU 0 上有 38% 的时间在跑软中断。如果它接近 100%，而业务线程也在同一颗核上，两者会互相抢，表现为“CPU 满但吞吐低”。

| 现象 | 指标 | 结论 |
| --- | --- | --- |
| `si` 高且集中在 1–2 个核 | `mpstat -P ALL 1` 的 `%soft` | 软中断偏斜，查 RPS/RSS |
| `hi` 高 | `mpstat` 的 `%irq` | 硬中断风暴，多为驱动或设备问题 |
| `ksoftirqd/N` 接近 100% | `ps` 的 `pcpu` | 预算不够或单核打满，需要加队列/加核 |
| 丢包 | `/proc/net/softnet_stat` 第二列 | 处理不过来，队列溢出 |
| 延迟周期性毛刺 | `cyclictest` + 中断计数对齐 | 中断打断业务核 |

`softnet_stat` 的字段在不同内核版本有细微差异，第一列是处理数、第二列是丢弃数、第三列是 `time_squeeze`（预算用完的次数），都是十六进制。`strtonum` 是 gawk 扩展，mawk 下要换成 `"0x"$2 + 0`：

```bash
awk '{printf "cpu%d dropped=%d squeeze=%d\n", NR-1, strtonum("0x"$2), strtonum("0x"$3)}' \
    /proc/net/softnet_stat
```

## 7. busy polling：用 CPU 换延迟

默认路径是“包到了才唤醒线程”，唤醒本身要几微秒。忙轮询反过来：线程主动问网卡“有包吗”，省掉唤醒与中断。

| 手段 | 作用域 | 开关 | 代价 |
| --- | --- | --- | --- |
| `net.core.busy_poll` | 全局，`poll`/`epoll_wait` 的忙等微秒数 | `sysctl` | 空转烧 CPU |
| `SO_BUSY_POLL` | 单 socket | `setsockopt` | 需驱动支持 `ndo_busy_poll` |
| 应用层轮询（`io_uring` IOPOLL） | 单队列 | 创建 ring 时指定 | 独占核，必须绑核 |

```cpp
// Linux 专用：SO_BUSY_POLL 需要内核 3.11+ 与支持 ndo_busy_poll 的驱动。
#include <sys/socket.h>

#include <cstdio>

int enable_busy_poll(int fd, int microseconds) {
    return setsockopt(fd, SOL_SOCKET, SO_BUSY_POLL, &microseconds, sizeof microseconds);
}
```

忙轮询只在“核已经被隔离、且延迟要求是微秒级”时划算。普通服务上空转 50 µs 换 2 µs 的唤醒节省，纯属浪费电。

## 8. DPDK：把内核整个绕过去

DPDK 的思路很激进：网卡交给用户态驱动（PMD），中断关掉，核绑死，自己轮询收包。协议栈也自己实现（或接用户态栈）。

| 维度 | 内核协议栈 | DPDK |
| --- | --- | --- |
| 数据路径 | 中断 + 软中断 + 拷贝 | 用户态轮询 + 零拷贝 |
| 每包成本 | 几微秒（含唤醒与拷贝） | 几十到几百纳秒 |
| CPU 占用 | 按需 | 常驻 100%，空载也烧 |
| 功能 | 完整 TCP/IP、netfilter | 需要自己实现或接用户态栈 |
| 运维 | 标准工具链 | 独占核、大页、VFIO、驱动绑定 |
| 适用 | 通用服务 | 转发、5G UPF、高频交易 |

上 DPDK 的门槛不是代码，而是**整台机器的规划**：预留大页、隔离核、关掉该核上的所有中断与定时器、把网卡从内核驱动解绑。这也是为什么 [中断亲和与隔离](/07-affinity/isolation) 是它的前置条件。

## 9. 与隔离核配合

隔离核（`isolcpus` / `nohz_full` / `rcu_nocbs`）的目标是让某几颗核“不被打扰”。但中断默认仍可能落到它们身上，必须显式处理：

1. 把 `/proc/irq/*/smp_affinity_list` 从隔离核集合里排除，只留业务核之外的管理核。
2. `nohz_full` 的核上，定时器中断会大幅减少，但**网络中断不会自动避开**。
3. `rcu_nocbs` 把 RCU 回调移到别的核，减少隔离核上的软中断。
4. 隔离核上跑的业务若用 `SO_BUSY_POLL`，注意此时已经没有人替你收包了，poll 必须真的被调用。

一个常见配置（32 核，0–3 管理、4–31 业务）：

```bash
# 内核启动参数
isolcpus=managed_irq,domain,4-31 nohz_full=4-31 rcu_nocbs=4-31
# managed_irq 会把可管理的中断从隔离核上迁走
```

## 10. Windows 侧

Windows 没有 `/proc/interrupts`，但有等价物：

```powershell
# 网卡 RSS：队列数与每队列的 CPU
Get-NetAdapterRss -Name "以太网"
# 中断节流与合并参数
Get-NetAdapterAdvancedProperty -Name "以太网" |
    Where-Object DisplayName -match "Interrupt|Moderation|RSS"
```

| 概念 | Linux | Windows |
| --- | --- | --- |
| 多队列收包 | RSS / RPS | RSS（`Get-NetAdapterRss`） |
| 中断亲和 | `smp_affinity` | 网卡属性里的 RSS 处理器集合 / `Set-NetAdapterRss` |
| 中断合并 | `ethtool -c` | Interrupt Moderation 参数 |
| 中断耗时观测 | `/proc/interrupts`、`mpstat` | WPA 的 **DPC/ISR** 视图、`xperf -on PROC_THREAD+LOADER+DPC+INTERRUPT` |
| 软中断等价物 | `ksoftirqd` | DPC（延迟过程调用）/ 系统线程 |

Windows 上判断“中断打满一个核”，看任务管理器里 `System` 进程的 CPU 占用，或者 WPA 里 DPC 的累计时间集中在某一个 CPU 上。DPC 时间高通常意味着网卡中断合并关得太狠，或者驱动在处理大量小包。

## 小结

1. 中断路径是“硬中断做最少的事、软中断做剩下的事”，瓶颈可能出现在任何一段：亲和性、队列数、预算、执行者。
2. `/proc/interrupts` 看中断落在哪个核，`/proc/softirqs` 看软中断落在哪个核，两者偏斜就是单核瓶颈的直接证据。
3. RSS 是硬件分摊，RPS 是软件兜底，RFS 才是“按连接粘核”；三个不要混用。
4. `ksoftirqd/N` 接近 100% 或 `softnet_stat` 出现丢弃，说明预算与核数不够，加队列优先于调大 budget。
5. 忙轮询与 DPDK 都用 CPU 换延迟，前提是隔离核已经做好，否则只是把抖动换个地方。
