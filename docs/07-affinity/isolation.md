---
title: 隔离核与 cgroup
description: 从 isolcpus、nohz_full、rcu_nocbs 到 cgroup v2 cpuset 与 systemd，把关键线程和系统负载真正分开。
---

# 隔离核与 cgroup

<span class="chapter-meta">07 / AFFINITY · 约 16 分钟</span>

绑核只对**你自己的线程**说"别离开这几颗核"，对别的线程没有任何约束：中断照样进来，`kworker` 照样调度，容器里的邻居照样抢。隔离是把这几颗核从通用调度和中断分配中拿出来，让"专属"这件事接近成立。代价是配置复杂、灵活性下降，配错还会让系统的一部分核闲着、另一部分核过载。

这一页按"代价从低到高"讲：cgroup cpuset、systemd 声明、启动参数隔离，以及容器编排里的落地方式。中断的细节留给[第 08 章](/08-systems/interrupts)，这里只说必须知道的部分。

## 四层手段，各管什么

| 手段 | 管什么 | 生效时机 | 主要代价 |
| --- | --- | --- | --- |
| 亲和性掩码 | 单个线程能跑在哪 | 运行时 | 不排他，别的线程仍可进来 |
| cgroup v2 cpuset | 一组任务能跑在哪，可分区独占 | 运行时 | 层级配置，容器里要透传 |
| `isolcpus` | 把 CPU 从通用调度域里摘出去 | 启动参数 | 需要重启；配置写死在命令行 |
| `nohz_full` + `rcu_nocbs` | 减少时钟中断与 RCU 回调干扰 | 启动参数 | 只对"一核一线程"有效，配置门槛高 |
| 实时优先级 | 抢占顺序 | 运行时 | 整机风险，见[实时调度](./realtime) |

关系可以这样理解：**cpuset 决定"谁能在哪"，`isolcpus` 决定"调度器还管不管"，`nohz_full` 决定"时钟还打不打"，实时优先级决定"谁先跑"。** 四者独立，可以叠加，也经常被误以为是一件事。

## cgroup v2：默认该先试这个

cgroup v2 的 cpuset 控制器是目前最灵活的隔离手段：不用重启，按层级继承，容器和 systemd 都原生支持。

```bash
# 1. 确认是 v2，并且父层已经把 cpuset 交下来
mount | grep cgroup2
cat /sys/fs/cgroup/cgroup.controllers          # cpuset cpu io memory ...
cat /sys/fs/cgroup/cgroup.subtree_control      # 已启用的控制器

# 2. 先让父层把 cpuset 控制器交给子层，再建子 cgroup
echo "+cpuset" > /sys/fs/cgroup/cgroup.subtree_control
mkdir /sys/fs/cgroup/latency
echo "2-5"     > /sys/fs/cgroup/latency/cpuset.cpus
echo "0"       > /sys/fs/cgroup/latency/cpuset.mems
echo $$        > /sys/fs/cgroup/latency/cgroup.procs   # 实际使用时换成服务的主进程

# 3. 查看内核实际给了什么（会被父层裁剪）
cat /sys/fs/cgroup/latency/cpuset.cpus.effective
cat /sys/fs/cgroup/latency/cpuset.mems.effective
```

`cpuset.cpus.effective` 才是"实际可用集合"。父 cgroup 只允许 0–7 时，子层写 2–9 不会报错，`effective` 会变成 2–7——这和 Linux 亲和性"与允许集合求交"的行为一致。

更彻底的一步是**分区**：

```bash
# 把这片 CPU 从负载均衡里摘出来，只给这个 cgroup 用
echo isolated > /sys/fs/cgroup/latency/cpuset.cpus.partition
cat /sys/fs/cgroup/latency/cpuset.cpus.partition    # isolated
```

`partition=isolated` 的语义接近 `isolcpus`：这些 CPU 不再参与其它 cgroup 的负载均衡，只有本 cgroup 的任务能上去。它比 `isolcpus` 好的地方是可以在运行时切换，也能和容器编排配合。要注意：要求父层允许这些 CPU，且该 cgroup 下不能有已经存在的子分区，否则写入会失败。

## systemd：把策略写进单元文件

手工写 cgroup 文件不适合生产，systemd 提供了声明式写法。几个容易混淆的选项：

| 选项 | 写到哪 | 语义 |
| --- | --- | --- |
| `CPUAffinity=2-5` | 进程初始亲和性 | 只影响启动时的掩码，进程可以自己改 |
| `AllowedCPUs=2-5` | `cpuset.cpus` | 强制约束，整个单元（含子进程）都受限 |
| `AllowedMemoryNodes=0` | `cpuset.mems` | 限定可用的内存节点 |
| `CPUQuota=200%` | `cpu.max` | 带宽限流，**不是**绑核 |
| `NUMAPolicy=bind` + `NUMAMask=0` | NUMA 策略 | 内存分配策略，属于[第 06 章](/06-numa/allocation) |
| `CPUSchedulingPolicy=fifo` / `CPUSchedulingPriority=50` | 调度类 | 实时优先级，风险见[实时调度](./realtime) |

```ini
# /etc/systemd/system/latency.service.d/affinity.conf
[Service]
AllowedCPUs=2-5
AllowedMemoryNodes=0
CPUAffinity=2-5
```

```bash
systemctl daemon-reload
systemctl restart latency.service
systemctl show -p AllowedCPUs -p CPUAffinity latency.service
```

`AllowedCPUs` 和 `CPUAffinity` 经常被同时写上，但它们的性质不同：前者是 cgroup 级强制，后者只是启动时的默认掩码。**只写 `CPUAffinity` 时，进程内部完全可以把自己的掩码放宽到整机**；只写 `AllowedCPUs`，进程再怎么写也出不去。

`AllowedCPUs` 在 slice 上设置会向下继承。把整棵服务树放进一个受限 slice，比给每个服务单独写一遍更不容易漏。

## 启动参数隔离：isolcpus、nohz_full、rcu_nocbs

需要"内核尽量别碰这几颗核"时，只能上启动参数：

```text
# 写进 /etc/default/grub 的 GRUB_CMDLINE_LINUX，改完 update-grub（Fedora：
# grub2-mkconfig -o /boot/grub2/grub.cfg）并重启
isolcpus=domain,managed_irq,2-5 nohz_full=2-5 rcu_nocbs=2-5
```

| 参数 | 作用 | 注意事项 |
| --- | --- | --- |
| `isolcpus=domain,managed_irq,2-5` | 把这些 CPU 从调度域移除，普通任务不会被迁移过去 | 只是"不主动放过去"，显式绑核仍可进入；较新的内核文档更倾向推荐 cpuset 分区 |
| `nohz_full=2-5` | 让这些 CPU 尽量停掉周期性时钟中断 | 要求该 CPU 上最多一个可运行任务；boot CPU 永远排除在外 |
| `rcu_nocbs=2-5` | 把 RCU 回调搬到别的 CPU 上执行 | 常与 `rcu_nocb_poll` 一起用，避免回调线程唤醒隔离核 |

`isolcpus` 的语义经常被误解。它**不是**"禁止别的任务使用"：

- 显式 `sched_setaffinity` 到隔离核依然成功，所以守护进程、容器运行时、你自己的线程都能进去。
- 内核线程（`kworker`、`ksoftirqd`、`migration/N`）仍可能短时间出现。
- 中断默认仍可能落在这些核上，除非同时用 `managed_irq` 或手动改 `/proc/irq/*/smp_affinity`。
- 配了 `isolcpus` 但没有任何线程绑上去，这几颗核就是纯浪费。

因此 `isolcpus` 必须和绑核一起用，且最好和 cpuset 二选一。判断是否生效：

```bash
cat /proc/cmdline                          # 确认参数在
cat /sys/devices/system/cpu/isolated       # 被隔离的 CPU 列表
cat /sys/devices/system/cpu/nohz_full      # nohz_full 生效的 CPU（内核没开 CONFIG_NO_HZ_FULL 时文件不存在）
```

在本机 WSL2（Fedora 44，内核 `6.18.54.1-microsoft-standard-WSL2`）上的实际输出（没有配置任何隔离）：

```text
$ cat /proc/cmdline
initrd=\initrd.img WSL_ROOT_INIT=1 panic=-1 nr_cpus=14 hv_utils.timesync_implicit=1 ...
console=hvc0
（中间参数略去）

$ cat /sys/devices/system/cpu/isolated
（空）

$ cat /sys/devices/system/cpu/nohz_full
cat: /sys/devices/system/cpu/nohz_full: No such file or directory
```

`isolated` 是空的，说明这台机器没有任何隔离核——这也解释了为什么前面所有绑核实验里，线程都会和系统线程共享 CPU。`nohz_full` 不是空的而是**根本不存在**：这份 WSL 内核没编进 `CONFIG_NO_HZ_FULL`，所以在 WSL2 里验证不了 tickless 相关的东西，看到报错不是参数写错了。

::: warning 隔离核要连超线程兄弟一起处理
物理核的两个超线程共享执行单元和 L1/L2。只隔离 CPU 2 而不隔离它的兄弟 CPU 3，等于留了一扇后门：别的任务在 3 上跑，照样抢 2 的算力。要么把兄弟一起隔离，要么临时关掉 SMT（`echo off > /sys/devices/system/cpu/smt/control`）或在 BIOS 里禁用。
:::

## 容器与 Kubernetes

容器里的 cpuset 由运行时写入，配置方式各不相同：

| 场景 | 配置 | 效果 |
| --- | --- | --- |
| Docker 限带宽 | `--cpus=2` | 只写 `cpu.max`，亲和性不变，仍可在所有核上跑 |
| Docker 绑核 | `--cpuset-cpus=2-5` | 写 `cpuset.cpus`，容器内只见 4 个 CPU |
| Compose | `cpuset: "2-5"` | 同上 |
| Kubernetes | `resources.requests.cpu: 4`（整数）+ Guaranteed QoS | 需要 kubelet 开启 static CPU manager，才会分配独占 cpuset |
| Kubernetes 保留核 | kubelet `--reserved-cpus=0-1` | 系统与 kube 组件不去抢这些核 |

Kubernetes 的 CPU manager 默认是 `none`，此时 request 只影响调度和 `cpu.weight`，**不会绑核**。切换成 `static` 后，只有满足"Guaranteed QoS + 整数 CPU request"的 Pod 才会拿到独占 cpuset；Burstable 的 Pod 依旧共享。

容器里最容易被忽略的一点：`nproc` 反映的是 cpuset，不是 `--cpus`。给容器 `--cpus=2` 但它仍看得见 64 个 CPU 时，按 `nproc` 起线程池就会起 64 个，然后被配额限流到 2 个核的算力——线程数远超实际并行度，上下文切换和锁竞争都会上来。

## 隔离之后，中断还在

这是隔离方案里最常见的漏洞：CPU 2–5 已经从调度域里摘出去了，但网卡中断、定时器、`irqbalance` 仍然可以把中断投到这些核上。一次网卡中断就能打断你的实时线程，把一段原本 3 µs 的工作拖成几百微秒。

必须检查的三件事：

```bash
# 1. 看每个 IRQ 落在哪些 CPU 上（列是 CPU 号）
cat /proc/interrupts | head -5

# 2. 看某个 IRQ 的亲和性掩码
cat /proc/irq/128/smp_affinity_list

# 3. 把中断挪出隔离核（需要 root，且受 irqbalance 影响）
echo 0-1 > /proc/irq/128/smp_affinity_list
```

`irqbalance` 守护进程会周期性地改写这些掩码，所以要么停掉它，要么用它的 `--banirq` / 策略文件排除关键 IRQ。`isolcpus=managed_irq` 只能影响"受管中断"的默认分配，不能阻止驱动自己指定亲和性。RPS/RFS、NAPI、软中断的细节见[第 08 章](/08-systems/interrupts)。

## 决策流程

```mermaid
flowchart TD
  A[关键线程需要稳定延迟?] -->|否| B[不隔离，只做必要的绑核]
  A -->|是| C{能重启机器?}
  C -->|否| D["cgroup v2 cpuset<br/>必要时 partition=isolated"]
  C -->|能| E{需要关掉时钟中断?}
  E -->|否| F[isolcpus 或 cpuset 分区]
  E -->|是| G["isolcpus + nohz_full + rcu_nocbs<br/>并把中断挪走"]
  D --> H[绑核 + 验证迁移为 0]
  F --> H
  G --> H
  H --> I[测量 p99 与中断分布]
```

## 陷阱与边界

- **`isolcpus` 与 cpuset 叠加会互相打架。** 先用 cpuset 圈定集合，再用 `isolcpus` 隔离，容易得到"以为在用、其实没生效"的配置。选一种，写清楚理由。
- **隔离核不是实时保证。** 没有实时优先级，隔离核上的线程仍会被同核的更高优先级任务抢占；有实时优先级而没有隔离，RT 线程会被迁移到系统核上，延迟反而更差。
- **`nohz_full` 的收益依赖负载形态。** 该 CPU 上有第二个可运行任务时，tickless 会退化；线程频繁阻塞唤醒时，收益也有限。
- **分区会让系统"看不见"这些核。** `cpuset.cpus.partition=isolated` 之后，其它 cgroup 无法使用；忘了回收，机器就一直缺这几颗核。
- **容器里改不了宿主隔离。** 容器内的 `cpuset.cpus` 受父 cgroup 限制，只能更窄，不能更宽。

## 小结

- 亲和性只是"建议内核别迁"，隔离才是"把核从通用调度里拿走"。
- 优先用 cgroup v2 cpuset：可运行时调整、层级继承、容器原生支持；`cpuset.cpus.partition=isolated` 提供接近 `isolcpus` 的独占语义。
- systemd 里 `AllowedCPUs` 是强制，`CPUAffinity` 只是初始掩码，`CPUQuota` 是限流；三者不能互相替代。
- `isolcpus`/`nohz_full`/`rcu_nocbs` 需要重启，且必须配合绑核与中断迁移才有意义。
- 隔离核上仍会有中断和内核线程；不检查 `/proc/interrupts`，隔离就只是心理安慰。
