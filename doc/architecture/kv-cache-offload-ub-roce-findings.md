# KV Cache 卸载 UB↔RoCE 网关 — 排障与参数结论

本文沉淀 4-ASU → 2-union → 2×1825 → RoCE-switch → NPU 拓扑在 **8:1 超额认购
（1 个 NPU）下卡死**的根因排查与参数讨论。原始架构见 `kv-cache-offload-ub-roce.md`，
实施计划见 `kv-cache-offload-ub-roce-implementation-plan.md`。

KV-push 路径**当前**的场景、流程和关键机制见第 0 节；第 1–18 节是早期 URMA READ 模型的排障记录，
第 19 节是 KV-push 的迭代过程，第 20 节是 1815e 在飞上限的结论，与前文冲突时以第 0 节和第 20 节为准。

## 0. 当前方案总览（场景、流程、关键机制）

### 0.1 场景

```mermaid
flowchart LR
  subgraph ASU["ASU 0–3（1815e + 每台 5 块 SSD）"]
    a0["ASU 0"]
    a1["ASU 1"]
    a2["ASU 2"]
    a3["ASU 3"]
  end
  subgraph UN["union（UB 总线，CBFC 无损，100ns 转发）"]
    u4["union 节点 4"]
    u5["union 节点 5"]
  end
  subgraph DPU["1825（UB↔RoCE 网关）"]
    d6["节点 6<br/>UB 口 0/1，RoCE 口 2/3"]
    d7["节点 7<br/>UB 口 0/1，RoCE 口 2/3"]
  end
  sw["RoCE 交换机<br/>节点 8，PFC"]
  subgraph NPU["NPU 9–16（请求方）"]
    n["8 个 NPU，各 1 个 200G 口"]
  end
  a0 -- "端口0" --> u4
  a1 -- "端口0" --> u4
  a2 -- "端口0" --> u4
  a3 -- "端口0" --> u4
  a0 -- "端口1" --> u5
  a1 -- "端口1" --> u5
  a2 -- "端口1" --> u5
  a3 -- "端口1" --> u5
  u4 -- "口4/5 → 节点6 口0/1，2×400G" --> d6
  u5 -- "口4/5 → 节点7 口0/1，2×400G" --> d7
  d6 -- "RoCE 口2/3 → 交换机 口0/1，2×400G" --> sw
  d7 -- "RoCE 口2/3 → 交换机 口2/3，2×400G" --> sw
  sw -- "口4–11 → NPU 9–16，各 200G" --> n
  classDef asu fill:#fee
  classDef un fill:#efe
  classDef dpu fill:#eef
  classDef rsw fill:#fdd
  classDef npu fill:#fee
  class a0,a1,a2,a3 asu
  class u4,u5 un
  class d6,d7 dpu
  class sw rsw
  class n npu
```

| 节点 | 角色 | 端口与带宽 |
|---|---|---|
| ASU 0–3 | 1815e，每台 5 块 SSD | 端口 0 接 union 节点 4，端口 1 接 union 节点 5，各 200G |
| union 节点 4 / 5 | UB 总线交换 | 各 4 个 200G 口接 ASU，2 个 400G 口接一个 1825 |
| 1825 节点 6 / 7 | UB↔RoCE 网关 | 2 个 400G UB 口接 union，2 个 400G RoCE 口接交换机；节点 6 服务所有 ASU 的端口 0，节点 7 服务端口 1 |
| RoCE 交换机（节点 8） | PFC 交换 | 端口 0–3 各 400G 接两个 1825，端口 4–11 各 200G 接 NPU 9–16 |
| NPU 9–16 | 请求方 | 各 1 个 200G 口 |

每一级都是 1:1：ASU 侧 8×200G = 两个 1825 的 8×400G RoCE 口 = 8 个 NPU 的 200G，全网 1600G。
饱和负载：每个 NPU 对每个 ASU 的每个端口各发 16 个 1MB 读（每 NPU 128 个 WQE，全网 1024 个，
共 1 GiB），t=0 全部下发。VL 按请求方 NPU 编号划分（NPU 9 → VL1，…，NPU 16 → VL8），
所以 RoCE 交换机的 PFC 按请求方 NPU 暂停。

### 0.2 一次读的流程

```mermaid
sequenceDiagram
    participant NPU as NPU（请求方）
    participant SW as RoCE 交换机（节点 8）
    participant G as 1825（节点 6 或 7）
    participant U as union（节点 4 或 5）
    participant A as 1815e（ASU）
    participant S as SSD
    NPU->>NPU: 任务进各 QP 组的发送队列，组间轮转、每组一轮发一个
    NPU->>SW: READ_REQ（ASU 端口号、QPN、长度）
    SW->>G: 按 ASU 端口号交给对应的 1825
    G->>G: 入该 VL 的请求队列（每 QP 一个 FIFO，按 QP 轮转）
    G->>G: 接收预留能装下整个 WQE 才放行
    G->>U: doorbell（即 READ_REQ）
    U->>A: 转发
    A->>A: 进请求队列：按请求方 node 挂链，扣链信用，大 IO 再扣全局信用
    A->>S: 按 4KB 子 IO 一次全部下发
    S-->>A: 子 IO 逐个读完
    A-->>U: 每个子 IO 读完就单独推（进该 ASU 端口的 VL 队列，不等整个 IO）
    U-->>G: 转发（CBFC 无损）
    G-->>U: 转发到 RoCE 口后归还 CBFC 信用
    G->>G: 数据进该 VL 的接收缓冲，按（RoCE 口，VL）排队
    SW-->>G: PFC PAUSE / RESUME（按入口端口和优先级）
    G-->>SW: 转发到 RoCE 口；被暂停的（口，VL）停止发送并停住相关 QP 的 doorbell
    SW-->>NPU: 数据帧
    NPU-->>SW: KV_ACK（硬件 ack：网卡每收一个数据帧回一个）
    SW-->>G: KV_ACK
    G-->>U: KV_ACK（原帧转给推出这份数据的 1815e）
    U-->>A: KV_ACK
    A->>A: 归还这一帧的信用（链信用，大 IO 再还全局信用）
    A-->>NPU: CQE（请求的最后一个 IO 发完后）
```

### 0.3 1815e 侧一个 IO 的生命周期

```mermaid
flowchart TD
    r["READ_REQ 到达 1815e"] --> q["进请求队列：按请求方 node 挂链"]
    q --> c{"链信用够整个 IO？<br/>大 IO 还要全局信用够"}
    c -- "否" --> w["留在链上等待"]
    w --> c
    c -- "是" --> s["扣整个 IO 的信用，按 4KB 子 IO 一次全部下发 SSD"]
    s --> v["子 IO 读完一个就进该 ASU 端口的 VL 队列推一个"]
    v --> e["数据帧经 1825 以 RDMA write 发到 NPU"]
    e --> k["NPU 网卡回 KV_ACK，经 1825 转回"]
    k --> b["归还这一帧的信用"]
    b --> cqe{"请求的最后一个 IO 发完？"}
    cqe -- "是，最后一个 IO" --> d["CQE 给 NPU"]
    cqe -- "否" --> v
```

### 0.4 关键机制

> 本表是在飞上限加入之前的机制。在飞上限、1825 按流预留和 1815e 的 SSD 队列见第 20 节。

| 位置 | 机制 | 关键参数（实验取值） | 作用与实测 |
|---|---|---|---|
| NPU | 请求按 QP 发出：每个（目的 ASU，ASU 端口，优先级）一组 QP，同一 VL 内各组轮转、每组一轮发一个，VL 间低编号优先 | `KvQpsPerPort`（2 / 4 / 8 / 16） | 请求均匀落到各 ASU。QP 按请求逐个创建，QPN 在各组之间交错，否则 1825 按 QPN 轮转会变成按 ASU 口逐个扫描（见 19.29） |
| NPU | 一个请求 = 一个 WQE；或一个 batch，头部带 IO 个数 | `KvBatchCount`（默认 1） | batch 内每个 IO 在 1815e 各自挂链、各自计信用 |
| NPU | 无损 fabric 上关闭重读 | `KvReReadEnabled`（默认 false） | 避免重复数据 |
| 1825 | 请求队列：每 VL 一个，VL 内每 QP 一个 FIFO，按 QP 轮转、每 QP 一轮一个 WQE | — | 一个 QP 的积压不挡其他 QP 的 doorbell |
| 1825 | doorbell 即允许推整个 WQE：该 VL 的接收预留加上 WQE 长度不超过缓冲才放行；预留随帧转发到 RoCE 口逐帧释放 | `KvRxBuffersBytes` 16MB / VL | 限制在飞量。16MB 最合适：8MB 吞吐 −2%，4MB −9%（PFC 几乎消失但喂不饱），32MB 无增益 |
| 1825 | 数据按（RoCE 口，VL）排队；端口队列只留 2 帧，排空时在各 VL 间逐帧轮转补帧 | `RoceEgressBytes` 2 帧 | PFC 暂停时不留长尾 |
| 1825 | PFC 反压：收到 PAUSE 停该（RoCE 口，VL）的发送，并停住数据走该口的 QP 的 doorbell；RESUME 后恢复 | `UB_KV_PFC_BP` | 暂停期间不再向交换机灌数据；此模式下 1825 收到 PAUSE 即停（默认 `HonorRocePfcPause` 为 false，不开反压时不调速） |
| 1825 | 转发到 RoCE 口后把该帧的 CBFC 信用还给 union | — | 被暂停的 VL 扣住信用，反压传回 ASU |
| 1825 | QP 走哪个 RoCE 口：对（ASU IP，NPU IP，QPN，VL，1825 IP）做 MurmurHash3 取模，每个 QP 固定 | 静态 | 与 RoCE ECMP 一致。QP 少时两个口不均衡，是稳态剩余损失的主要来源；QP 多了分得均匀 |
| union | CBFC 无损总线，100ns 转发 | `HeadroomPerPortBytes` = NPU 数 × 1MiB（8MB），`SharedPoolBytes` 12MB | 兜住被暂停 VL 的数据；2MB 时丢包、IO 完不成 |
| 1815e | 请求队列：按请求方 node 挂链（可选按 QP），链信用按字节；大 IO 另需全局信用 | `KvChainCreditBytes` 4MB（默认 2MB），`KvBigIoThresholdBytes` 128KB，`KvBigCreditBytes` 64MB（默认 8MB） | 限制在飞量；信用从读 SSD 起一直占到 NPU 网卡确认，下游停住时后面的 IO 不再读 SSD |
| 1815e | IO 按 4KB 子 IO 读 SSD，一次全部下发；每个子 IO 读完就单独推送，不等整个 IO 到齐 | `KvSsdReadUnitBytes` 4KB | 子 IO 是排队和推送的最小单位；一个 IO 的子 IO 在 VL 队列里按读完顺序出现 |
| 1815e | 信用按帧归还：NPU 网卡每确认一个数据帧（`KV_ACK`），1815e 归还这一帧的链信用，大 IO 同时归还全局信用 | — | 信用覆盖 SSD 读 → 推送 → 1825 转发 → RoCE 送达整条路径 |
| 1815e | VL 间 DWRR | `KvEgressIoBurstBytes` 2MB | 一个 VL 一轮最多发的字节数 |
| 1815e | CQE 由 1815e 在请求的最后一个 IO 发出后回给 NPU | — | 取代 NPU 发 CQE |
| SSD | 每盘独立排队；访问延迟对数正态，带宽服务器带抖动 | `SsdCount` 5，`LanesPerSsd` 512，`ReadLatency` 73µs，`LatencySigma` 0.36，`Bandwidth` 11.6GB/s | 按真实单盘 4KB 随机读数据拟合 |
| RoCE 交换机 | PFC 监控入口端口按优先级的队列，动态阈值 = 共享池 >> AlphaShift | `AlphaShift` 7（阈值 96KB） | 96KB 只够 sink 口排 3.8µs，暂停常把队列排空；1.5MB（AlphaShift 3）PAUSE 少约 40%，稳态高约 2 个点 |
| NPU / 1825 | RDMA write 的硬件 ack：NPU 网卡每收一个 `KV_DATA` 帧回一个 `KV_ACK`，1825 把它转给推出该数据的 1815e；UB 出口暂时放不下的 ack 留在 1825 队列里重试，不丢弃 | — | 1815e 据此归还信用；每个 4KB 数据帧对应一个约 60B 的 ack 帧 |
| 方案 1（可选） | NPU 收到 FECN 回 CNP，1825 按 QP 最近 400µs 的转发量算信用（下限 1 个 WQE），信用变化时用 `KV_CREDIT` 帧带给 1815e | `UB_KV_CC`，`KvCnpWindow` 400µs，`KvCnpFloorWqes` 1 | 吞吐与静态 node 链相同（2 QP：1259G 对 1258G；16 QP：1374G 对 1384G），SSD p99 更差 |
| lane 限速（可选） | 1825 把每个（RoCE 口，VL）限速到固定值或按 sink 动态调整 | `KvLaneRateBps`，`KvLanePaceDynamic` | 静态 50G 能消掉 PFC（PAUSE 为 0），但窗口吞吐只有 62–64%（不限速 79%），稳态 84–86% |

### 0.5 当前性能

> 本节的数据是在飞上限加入之前几轮实验的结果，对应"固定信用"阶段。之后在 1815e 上加了在飞上限，
> 四个场景的利用率从 36%–64% 提高到 73%–82%，最新数据见第 20 节和
> `kv-cache-offload-inflight-cap-trials.md`；本节内容保留作对照。

条件同 0.1；NPU 按 QP 轮转发请求、QP 编号交错之后的最新数据；全部零丢包。
窗口吞吐 = 首个请求到最后一个完成；稳态 = 4 倍负载下 1–20ms 的 sink 口平均占用。

每 NPU 128 个 WQE（全网 1 GiB）：

| 每 NPU 对每个（ASU，端口）的 QP 数 | 窗口吞吐 | 稳态 sink 占用 | 1825 节点 6 RoCE 口 2/3 | 1825 节点 7 RoCE 口 2/3 | 加 PFC 阈值 1.5MB 后 |
|---|---|---|---|---|---|
| 2 | 1258G (79%) | 92.3% | 80% / 100% | 97% / 93% | 1256G (78%)，稳态 94.0% |
| 4 | 1303G (81%) | 93.3% | 87% / 95% | 91% / 100% | 1303G (81%)，稳态 94.7% |
| 8 | 1345G (84%) | 94.4% | 90% / 98% | 95% / 94% | 1365G (85%)，稳态 94.9% |
| 16 | 1384G (87%) | 93.6% | 86% / 98% | 92% / 98% | 1357G (85%)，稳态 93.4% |

每 NPU 512 个 WQE（全网 4 GiB）：

| 变体 | 窗口吞吐 | 稳态 sink 占用 | ASU 端口占用 | PAUSE 次数 |
|---|---|---|---|---|
| 2 QP，node 链 4MB | 1251G (78%) | 91.6% | 94.8% | 53118 |
| 2 QP + PFC 阈值 1.5MB | 1243G (78%) | 93.4% | 96.7% | 30958 |
| 8 QP + PFC 阈值 1.5MB | 1410G (88%) | 94.3% | 97.0% | 34153 |
| 16 QP | 1355G (85%) | 91.7% | 96.7% | 47492 |
| **16 QP + PFC 阈值 1.5MB** | **1440G (90%)** | **95.4%** | 99.7% | 28287 |
| 16 QP，两段式 incast（先 8×1MB，完成后 128×64KB） | 1436G (90%) | 94.9% | 99.0% | 60363 |
| 上行 + PFC 阈值 1.5MB | 1413G (88%) | 95.3% | 99.3% | 63640 |

读法：

- **QP 数是现在最有效的杠杆**：每 NPU 对每个（ASU，端口）的 QP 从 2 加到 16，窗口吞吐从 79% 升到 87%，
  原因是 1825 两个 RoCE 口的静态哈希分得均匀了。超过 16 个没有意义，每个组只有 16 个请求，多出的 QP 用不到。
- **稳态停在 94–95%**：剩余损失是 PFC 暂停抖动，任一时刻 1825 每个 RoCE 口大约有一条 lane 处于暂停。
- **窗口比稳态低**（16 QP + PFC 阈值 1.5MB 是 90% 对 95.4%，2 QP 是 78% 对 91.6%），差值是有限突发的
  首尾：启动段约 0.4ms（首批 IO 等 SSD 合并），排空段 1–2ms（末批 IO 走完流水线）。
- **1815e 侧的机制不改变吞吐**：方案 1 与静态 node 链相同（见上表）；per-QP 链、动态全局信用、不开队列在此前
  一轮里与 node 链也都在 ±0.5% 内（1217–1222G，QP 编号交错修复之前测的）。请求队列的收益是 SSD 尾延迟
  （4 倍负载下逗留 p99 727µs，不开队列 1209µs）。
- **两段式 incast（先大 IO 后小 IO）**与纯 1MB 负载相当（4 倍负载下 90%），小 IO 阶段本身略低（1 倍负载下 82% 对 87%）。

上面两张表是旧流程（1815e 等 IO 的全部单元读回后整 IO 推送、SSD 读完即归还信用）的数据。

**按 4KB 单元推送、1825 收到 NPU NIC 的硬件确认后归还信用**（当前实现，0.2–0.4 的流程）与旧流程的对比。
条件：4 个 ASU、8 个 NPU、2 个 union，每个（NPU，ASU 端口）16 个 QP，node 链信用 4MB，大 IO 全局信用 64MB，
不开方案 1（`UB_KV_CC=false`）；"共用 VL" 是所有 NPU 和 ASU 都在 VL1，"分 VL" 是 ASU 分在两个 VL 上。
每个（NPU，ASU 端口）的各阶段数据量相同（16MB）。每个 NPU 一次发出全部请求，所以 1825 的请求队列上限
（`PullRequestQueueCap`）设为 262144，否则超出的请求被丢弃、任务不会完成（默认 4096 时 64KB 和 4KB 场景卡住）。
全部零丢包，全部任务完成。窗口吞吐单位 Gbps，延迟单位 µs。

| 场景 | 窗口吞吐 新 / 旧 | p50 新 / 旧 | p99 新 / 旧 |
|---|---|---|---|
| 共用 VL，1MB×16 | 710 / 636（+12%） | 5736 / 7016（−18%） | 11902 / 13276（−10%） |
| 共用 VL，64KB×256 | 1133 / 1076（+5%） | 3905 / 4021（−3%） | 7477 / 7816（−4%） |
| 共用 VL，4KB×4096 | 1354 / 1346（+0.6%） | 3181 / 3189 | 6180 / 6192 |
| 共用 VL，1MB×8 + 64KB×128 | 571 / 536（+7%） | 1MB 3059 / 3455（−11%）；64KB 5156 / 5672（−9%） | 1MB 5755 / 6727（−14%）；64KB 8751 / 9068（−3%） |
| 分 VL，1MB×16 | 838 / 767（+9%） | 4608 / 5089（−9%） | 10048 / 10982（−9%） |
| 分 VL，64KB×256 | 1081 / 1045（+3%） | 3652 / 3755（−3%） | 7782 / 8031（−3%） |
| 分 VL，1MB×8 + 64KB×128 | 576 / 528（+9%） | 1MB 2360 / 2662（−11%）；64KB 1809 / 2238（−19%） | 1MB 10073 / 10505（−4%）；64KB 4856 / 5494（−12%） |

读法：

- **收益集中在 1MB IO**：窗口吞吐提高 9–12%，p50 降低 9–18%。一个 1MB IO 有 256 个单元，旧流程要等 256 个
  单元全部从 SSD 读回才开始推送，新流程每个单元读回就推送，首个数据提前约一个 IO 的 SSD 读取时间。
- **64KB IO 收益小**（吞吐 3–5%），**4KB IO 没有变化**：IO 越小，"等整个 IO 读回"的时间越短，两种流程的差别也越小。
- **混合负载里 64KB 的延迟也降低**（共用 VL −9%，分 VL −19%）：1MB IO 不再整块占用 1815e 出口，小 IO 的数据帧
  排在 1MB 数据后面的时间变短。
- 分 VL 的混合场景里 1MB 的最差值变差（11495 对 10640µs），p99 略有改善，样本只有 512 个，暂不下结论。

**开启方案 1**（`UB_KV_CC=true`）时同样 7 个场景的新旧对比，条件同上，全部零丢包、全部任务完成：

| 场景 | 窗口吞吐 新 / 旧 | p50 新 / 旧 | p99 新 / 旧 |
|---|---|---|---|
| 共用 VL，1MB×16 | 729 / 649（+12%） | 5919 / 6744（−12%） | 11338 / 13047（−13%） |
| 共用 VL，64KB×256 | 1129 / 1077（+5%） | 3827 / 4028（−5%） | 7459 / 7802（−4%） |
| 共用 VL，4KB×4096 | 1344 / 1342（+0.1%） | 3199 / 3198 | 6194 / 6206 |
| 共用 VL，1MB×8 + 64KB×128 | 557 / 440（+27%） | 1MB 2973 / 3601（−17%）；64KB 5722 / 2264（+153%） | 1MB 5695 / 10323（−45%）；64KB 9248 / 4897（+89%） |
| 分 VL，1MB×16 | 806 / 776（+4%） | 4663 / 5022（−7%） | 10154 / 10797（−6%） |
| 分 VL，64KB×256 | 1079 / 1057（+2%） | 3654 / 3726（−2%） | 7796 / 7972（−2%） |
| 分 VL，1MB×8 + 64KB×128 | 523 / 547（−4%） | 1MB 2424 / 2654（−9%）；64KB 1803 / 2203（−18%） | 1MB 10433 / 7750（+35%）；64KB 5857 / 4922（+19%） |

读法：

- **纯 1MB、64KB、4KB 场景**：方案 1 下新流程的收益与不开方案 1 时一致，1MB 吞吐 +4–12%，64KB +2–5%，4KB 不变。
- **共用 VL 的混合场景，新旧流程的差别最大**：旧流程是 64KB 快、1MB 慢（64KB p50 2264µs，1MB p99 10323µs），
  吞吐只有 440G；新流程是 1MB 快（p99 5695µs）、64KB 慢（p50 5722µs），吞吐 557G（+27%）。
- **分 VL 的混合场景新流程略差**：吞吐 −4%，1MB p99 +35%，64KB p99 +19%；1MB 样本只有 512 个，暂不下结论。
- **方案 1 本身没有带来额外收益**：与不开方案 1 的新流程相比，纯 1MB、64KB 场景的吞吐相差在 3% 以内，
  两个混合场景更低（共用 VL 557 对 571G，分 VL 523 对 576G）。

**NPU 超时不重读**：`KvReReadEnabled` 默认关闭（生成器也只在 `--kv-keep-reread` 时打开），NPU 超时后不重发请求，
只记录错误：请求发出后 `KvRequestTimeout`（5ms）内没有收到任何数据的 WQE 会被计数并打印（每个 NPU 最多打印
10 条，结束时打印总数），WQE 本身继续等数据。因此 1825 不再在任务完成时扫描请求队列里已完成任务的请求
（这段扫描曾使方案 1 下 4KB 场景的仿真耗时从约 1.5 分钟增加到约 17 分钟）。去掉扫描后上表 7 个场景的
结果与去掉前逐项相同，4KB 场景仿真耗时 94 秒。
这批用例里报出的超时都不是丢失：4KB 场景每个 NPU 有 5600–7600 个 WQE 超时（约 19%），全部任务最终完成，
原因是 5ms 的超时短于 6.4ms 的整体完成时间；共用 VL 混合场景每个 NPU 有 5–1030 个，64KB 场景约 690 个，
1MB 场景 47–87 个。要把超时错误限定为真正的丢失，需要把 `KvRequestTimeout` 调到大于最长的排队等待时间。

### 0.6 已知问题与待定事项

1. **1825 两个 RoCE 口的负载由静态哈希决定**：QP 少时会有一侧长期饱和、另一侧空闲（2 QP 时节点 6 的 RoCE 口 3
   在 100%、口 2 只有 80%）。多 QP 能缓解，但是否让 1825 按 WQE 动态选口尚未决定。
2. **RoCE 交换机的 PFC 阈值 96KB 偏小**：1.5MB 更好，生成器的默认值仍是 7（96KB），是否改默认待定。
3. **方案 1 在这个拓扑里没有吞吐收益**：它只能减少 1815e 的在飞量，而瓶颈在下游的 RoCE 口。
4. **lane 限速不划算**：消掉 PFC 的代价是稳态低 10–25%。
5. **关闭重读后请求丢失无法恢复**：NPU 超时只记录错误，一个请求丢了，它的任务就不会完成（例如 1825 请求队列
   满时丢掉的请求）。同时 1825 不再清理队列里已完成任务的请求，如果显式打开 `KvReReadEnabled` 又开方案 1，
   一个在任务完成前已进入 1825 队列的重读请求会被放行一次，1815e 会多读一次。

## 1. 结论速览

| 问题 | 结论 |
|------|------|
| 8:1 incast 卡死根因 | UB 侧（union/1825）入口 headroom 默认 64KB，兜不住 CBFC 初始 credit（~1MB）的突发 |
| 修复 | `HeadroomPerPortBytes` 64KB → **2MB**（2×初始 credit） |
| DCQCN | 端到端是通的（mark→FECN→CNP→降速），不是卡点 |
| PFC | 监控 ingress 不是 egress，不需要"看见 egress" |
| 丢包位置 | union/1825 的 ingress 准入（CBFC 侧），**不是** RoCE switch 的 egress |
| 重传为何不恢复 | 尾丢不触发 NAK 快传；超时重传又撞满 buffer 再丢 |

## 2. 更正过的关键事实（排查中得出的正确结论）

### 2.1 DCQCN 反馈环是通的

实测（打开 `UB_CONGESTION_CONTROL_TRACE_ENABLE` + 探针）：

1. RoCE switch 打 FECN：627 次（`DcqcnMarkTrace`）。
2. FECN 标记**确实传到** NPU（709 个标记包，`mode=4 fecn=1`）。
3. NPU 生成 CNP（`hasSentCnp` 0→1）。
4. CNP 到达 ASU（28 次 `CNP_RX`），`OnSenderCongestionNotification` 执行降速。

> 早期"FECN 标记丢了 / 不发 CNP"是探针加错分支（只打未标记包）导致的误判，已更正。

### 2.2 PFC 监控 ingress，不监控 egress

PFC（IEEE 802.1Qbb）是**接收端口按优先级监控自己的 ingress（RX）缓冲**，
越 XOFF 就发 pause。它跟 egress 输出队列没有直接关系。ns3-ub 自己的
`src/unified-bus/doc/switch-buffer-architecture.md` 也写明：InPort 视图管 PFC，
OutPort 视图（VOQ+egress）管 DCQCN/ECN。

> 所以"PFC 需要看见 egress 吗"——不需要。正确的表述是"ingress 缓冲有没有正确反映拥塞"。

### 2.3 丢包点在 UB 侧 ingress，不是 RoCE egress

探针统计丢包位置（`RecordRuntimePacketDrop("ingress buffer full")`）：

| 位置 | 次数 |
|------|------|
| union（node 4） | 411 |
| union（node 5） | 253 |
| 1825（node 6） | 573 |
| 1825（node 7） | 595 |
| RoCE switch（node 8） | **0** |

丢包原因是 **"ingress buffer full"（入口准入），不是 "egress queue buffer full"**。
congestion 下沉到 RoCE switch(8:1) 反压不回来，数据在 union/1825 的 ingress
共享池里堆，入口准入丢包。

## 3. 根因：headroom 过小

### 3.1 三层缓冲归属（`ub-queue-manager.cc`）

| 缓冲 | 参数 | 归属 | 当前值 |
|------|------|------|--------|
| reserve | `ReservePerQueueBytes` | 每个 (port, VL) 队列保底 | 0 |
| shared | `SharedPoolBytes` | **全交换机共享** | 12MB |
| headroom | `HeadroomPerPortBytes` | **每个 ingress port 独立**（port 内所有 VL 共享） | 原 64KB → 2MB |

headroom 的 Occupancy 是 `m_hdrmBytes[inPort][priority]` 按 (端口, 优先级) 记账，
`GetIngressPortOccupancy(inPort)` 把同一 inPort 的所有 VL 相加得到 `portHdrmUsed`，
判断 `portHdrmUsed + pSize > m_headroomPerPortBytes` 即丢——限值按 port 卡，非全局。

丢包条件（`CheckIngressAdmission`）：

```
headroom 满（port 内 VL 合计 > HeadroomPerPortBytes）且 shared > xoff → 丢弃
```

### 3.2 为什么 64KB 会卡、2MB 就好

headroom 要兜的是"发端在反压生效前还能注入的量"。UB 侧是 **CBFC credit 制**：

- 发送端被授予 `CbfcInitCreditCell 6553 × 160B ≈ 1MB` 初始 credit；
- 在"别再发了"（不再还 credit）生效前，发送端可以**合法地再灌 ~1MB**；
- 64KB headroom 远小于这 ~1MB 突发 → 直接丢包。

实测（4-ASU 8:1，4MB/流）：

| Headroom | 结果 |
|----------|------|
| 64KB（旧默认） | ❌ 卡死 |
| 512KB | ✅ 完成（557 丢包）|
| **2MB** | ✅ **0 丢包** |

修复：`scratch/kv-offload-incast/gen_case.py` 的 `HeadroomPerPortBytes "2097152"`。

## 4. 为什么"尾丢"不靠重传恢复（三层因果链）

### 4.1 尾丢不触发 NAK 快传

NAK 快传的触发条件：接收端**先收到后面的包（PSN=N+1），发现中间 N 缺号**，才发 NAK。

"尾丢"丢的是**最新到达的包**（入口准入放不进去），接收端拿到连续前缀 `0..K`，
只是在等 `K+1`——`K+1` 后面没有包来"揭示这个洞"，所以**没有乱序缺口，不发 NAK**。
实测 `NAK_RCVD`（ASU 收到 NAK）计数 = **0**。

### 4.2 超时重传（RTO）又逃不出去

RTO 会触发：发送端等不到 `K+1` 的 ACK，超时后重发 `K+1`。但重发的包又被同一个
仍然满着的 buffer 再丢一次，形成：

```
尾丢 → RTO 超时 → 重传 → 又被丢 → RTO（翻倍）→ 重传 → 又丢 → ...（最多 MaxRetransAttempts=7 后放弃）
```

根子还是 buffer 一直满：DCQCN 降速和 CBFC credit 反压都有**反馈延迟**，这段空窗里
发送端仍在灌，headroom 太小兜不住。

### 4.3 headroom 要兜的是 credit，不是 BDP

| 机制 | 发端在反压生效前能灌多少 | headroom 兜的量 |
|------|--------------------------|-----------------|
| PFC（RoCE，商用交换机） | 只受 BDP 限制（无 credit，pause 一到就停） | ≈ **BDP**（几十~几百 KB） |
| CBFC（UB 侧） | 手里有 ~1MB 初始 credit | ≈ **初始 credit（~1MB）** |

- BDP 50KB = 400G × 1μs 的"线上在飞"数据量。
- CBFC 发端一开始就拿 1MB credit，可合法再灌 1MB，headroom 要兜的是这个。
- 所以"BDP 50KB 却要 2MB headroom"不矛盾：BDP 管 PFC/线缆在飞，credit 管 CBFC 发端的发送额度。

## 5. 参数讨论小结

| 参数 | 讨论结论 |
|------|----------|
| headroom | 每 ingress port 独立（非全局）；UB 侧按 CBFC 初始 credit（~1MB）配，不是 BDP；2MB 合理 |
| egress 队列 | 真实交换机是几十~几百 KB（不是"几个 MTU"，也不是 512KB 的锅）；调小不解决卡死 |
| SharedPoolBytes | 全交换机共享的大池子（12MB） |
| PFC vs DCQCN | PFC 盯 ingress，DCQCN/ECN 盯 egress，分工天然如此 |
| 模块实现 | union = `UbSwitch`(CBFC)；1825 = `UbGateway1825`(CBFC+PFC)；缓冲账务共用 `UbQueueManager` |

## 6. 走过的弯路（避免再踩）

1. ~~PFC 看不见 egress → bug~~：错。PFC 本就不看 egress，方向整个错。
2. ~~FECN 标记丢了 / 不发 CNP~~：错。探针加错分支，DCQCN 环是通的。
3. ~~egress 队列太大（512KB）是根因~~：错。丢包是 ingress buffer full，不是 egress queue full；调小 egress 不解决。
4. ~~CBFC credit 链卡死~~：错。credit 在正常流动（CONTROL_SEND / CREDIT_RESTORE 各 544 次）。

真正的根因是第 3 节的 **headroom 过小**。

## 7. 结果（headroom 修复后）

- 8:1 incast（4 ASU → 1 NPU，4MB/流）：0 丢包跑通。
- 混合 VL QoS（VL1 高 / VL7 低）：0 丢包，隔离可观测：

| 优先级 | P50 | P99 |
|--------|-----|-----|
| 高（VL 1） | 6346 μs | **6352 μs** |
| 低（VL 7） | 6515 μs | **6846 μs** |

- 单优先级全扫（priority 1–8，4MB/流）：全部 0 丢包跑通。之前观察到的
  "priority 3/4 卡死"是同一个 headroom 问题的症状（旧 64KB 下所有优先级都丢包，
  3/4 的特定时序导致重传未收敛成硬卡），不是独立 bug。

## 8. 架构对齐：总线 union + 1825 流控 + DCQCN 按端口定速

从前几节不丢包后，进一步按真实架构对齐了三处建模语义（详见
`kv-cache-offload-ub-roce.md` 第 5.1 节）。关键结论：

### 8.1 union 是总线，不是 store-and-forward 交换机

- union 建模为**无损总线**：固定 `forwardDelay=100ns` + CBFC（credit）。
  不需要新节点类型，`SWITCH` 节点配 `forwardDelay=100ns` + CBFC 即可。
- 曾尝试把 union 设成 `FlowControl=NONE`（误读"总线=无流控"），结果在 8:1 incast 下
  首轮突发即打穿 headroom 丢包；改回 CBFC 才无损。**总线 = 低时延(100ns) + 无损(CBFC)**，
  不是无流控。

### 8.2 1825 的 buffer 控制 1815e 发送速度（credit + pull WQE）

- 1825 有一个接收 buffer（`SharedPoolBytes` + `HeadroomPerPortBytes`），buffer 有空位才授
  CBFC credit 给 1815e，1815e 拿 credit 才拉 WQE 发数据；buffer 满就停授 credit，1815e 停发。
- credit 量 = `CbfcInitCreditCell`(6553 cell ≈ 1MB)，headroom 2MB（2× 初始 credit）兜住瞬发
  来势；已验证 0 丢包。
- 流控点在**发送端点**：读方向由 1815e（DCQCN + CBFC credit），写方向由 1825。DCQCN 只是速率
  微调（FECN/CNP→降速），无损本身靠 CBFC credit 保证。

### 8.3 DCQCN 按发送端口定速（不再用全局 fabric 值）

- 原配置 `UbHostDcqcn::LineRate/InitialRate = {fabric_bw}`(=400G) 是错的：1815e/NPU 实为 200G NIC。
- 新增 GlobalValue `UB_DCQCN_USE_PORT_RATE`（默认 `false`，向后兼容），`UbHostDcqcn::OnTpAttached`
  在开启时从**发送端口的线速**（topology.csv 里 `SetDataRate` 的值）推导 LineRate/InitialRate：
  1815e/NPU=200G、1825 RoCE=400G。
- KV-cache 用例打开该开关（`global UB_DCQCN_USE_PORT_RATE "true"`）；实测 ASU 的 DCQCN 起始速率
  从 400G 变成 200G，unified-bus 单测保持 PASS（默认关闭，不影响既有测试）。

### 8.4 三态拥塞传导结论（对照）

同一 incast 下三种 1825 语义的实操差异（8MB × 8 流 → 1 NPU）：

| 语义 | PFC pause | 丢包 | 拥塞怎么跨 1825 |
|------|-----------|------|----------------|
| 存储转发 | 1903 | 0 | buffer 满度反压穿透（union/ASU credit 掉到 0）|
| 头翻译(cut-through) | 6 | 8941 | 不反压、靠丢包+重传 |
| 传输终结 | 397 | 0 | 不跨（两侧独立 DCQCN 域）|

即「存储转发=反压穿透 / 头翻译=丢包穿透 / 传输终结=隔离」，可用 credit 掉深 + PFC 次数 + 丢包数
三个量分开测。
## 9. CTP 下的 TT 中继缺口（待修）

切换到 CTP 传输 + TRANSPORT_TERMINATION 后，发现 1825 目前**不是耦合中继**：

- traffic.csv 里 UB 侧读（`1825→ASU`）和 RoCE 侧读（`NPU→1825`）都是 `phase=0`、无
  `dependOnPhases` 依赖 → 两侧是**两个独立 URMA_READ**。
- 结果：1815e 的控速（CBFC credit + CTP CNP）只压住了 UB 侧（ASU→1825 这段），
  RoCE 侧（1825→NPU）从 1825 已有的 buffer 直接回数据、**不等 UB 侧那一读**，照旧线速灌
  8 条流到 NPU → RoCE switch 出口打爆 → PFC 兜不住 → 丢包。

**修法**：给 `NPU→1825` 的 RoCE 侧读加 `dependOnPhases`，依赖 `1825→ASU` 的 UB 侧读，让
1825 变成「先读 ASU、再回 NPU」的真中继，1815e 的控速才会沿 credit 链传导到 RoCE 侧。

## 10. CTP 下 TT 模式「route cannot be found」根因与修复

TT + CTP 初次跑通后，RoCE 侧仍有 **54 个丢包**，`First drop reason: route cannot be found`，
全部集中在 **RoCE switch（node 8）**，且丢的是 **CNP（拥塞通知）包**，不是数据包。

### 10.1 根因链

1. NPU 收到 FECN 标记的读响应数据（1825→NPU）后，按 `m_cnpInterval` 发 CNP 回 1825 降速。
   此 CNP 由 `UbCtpTransportService::SendCnp` 构建。
2. `SendCnp` 只写 `NodeIdToCna16(dstNode)`（**通配目的端，无端口**），且不写 `SetLb`
   （lb 恒为 0）。
3. CNP 到达 RoCE switch，走 `ResolveCtpOutput` 的 entity 解析分支：
   `SelectCtpEntityMemberPort(dstEntity, lb=0) = ports[0 % 4]`。
   TT 模式下 1825 是 UB_DEVICE，默认 entity 1 的 member ports 是**全部 4 个口**（0/1 UB 侧 +
   2/3 RoCE 侧）；`ports[0]` 是 **UB 侧 port 0**。
4. RoCE switch 的 `routing_table.csv` 只配了 `dstNode=1825, dstPortId=2/3`（RoCE 侧），
   **没有 port 0 的路由** → `route cannot be found` 丢包（每侧 27 次，共 54）。

### 10.2 修复

CNP 应回发到**被标记数据包的源端口**（即 1825 的 RoCE 端口 2/3），而非按 entity 通配均衡
（均衡可能选中 UB 侧端口）。改动很小：

- `SendCnp` 增加 `dstPortId` 入参，`SetDcna` 由 `NodeIdToCna16(dstNode)` 改为
  `NodeIdToCna16(dstNode, dstPortId)`（`dstPortId == UINT32_MAX` 时保持通配）。
- 调用点（FECN 处理处）从 `cnaHeader.GetScna()` 解出被标记数据包的源端口，传给 `SendCnp`。

修复后 TT+CTP / SF+CTP / TT+RTP 三个组合均 `Simulation finished`、**0 丢包**，
unified-bus 单测全绿。

> 教训：TT 模式 1825 的默认 CTP entity 横跨 UB/RoCE 两侧端口，后面任何"按 entity 通配
> 解析目的端口 + 默认 lb=0"的控制包回发（如 CNP），都会命中 `ports[0]`（UB 侧）而走到
> 没有路由的一侧。真正的中继应该让 1825 的两侧各自暴露独立 entity，而不是共用一个
> 全端口 entity。

## 11. CNP 修复后的无损性能（吞吐与突发扫描）

CNP 修复后（§10），4-ASU / 2-union / 2×1825 / 1-NPU（8:1 汇聚）TT+CTP 场景 0 丢包、
无损，吞吐贴着 200G 出口线速走。

### 11.1 读语义（先对齐模型）

`URMA_READ` = 读事务：请求小、响应大。NPU 发小读命令，ASU 作为**数据发送方**主动把
数据写回（`READ` → 生成 `READ_RESPONSE`，ub-transaction.cc）。实测不对称度：NPU 出口只发
~361KB（8 个读请求），回收 33.78MB 数据，约 1:93。TT 模式下这是"两段代理读"：
`NPU→1825`（RoCE）+ `1825→ASU`（UB），数据 ASU→网关→NPU。

### 11.2 吞吐随突发增大逼近线速

单 200G NPU 出口，8 条读竞争（`--transport-mode CTP --ctp-rate-ai 20Gbps`）：

| kv/读 | 总数据 | makespan | 有效吞吐 | vs 200G |
|-------|-------|----------|---------|---------|
| 4MB | 32MB | 1422 µs | 188.8 Gbps | 94.4% |
| 8MB | 64MB | 2807 µs | 191.2 Gbps | 95.6% |
| 16MB | 128MB | 5530 µs | 194.2 Gbps | 97.1% |
| 32MB | 256MB | 10929 µs | 196.5 Gbps | 98.2% |
| 64MB | 512MB | 21753 µs | 197.4 Gbps | 98.7% |

- **0 丢包**一直到 512MB 总量，重传未触发。
- 固定开销（读建立、CC 爬升）被大负载摊薄 → 越接近线速。
- UB 侧 CBFC credit 掉到 ~850KB（初始 ~1MB）就稳住、不到零：**限速由速率差决定，不由
  突发总量决定**，突发变大只拉长 makespan。

## 12. 拥塞控制分层：DCQCN 只在 RoCE 侧激活，UB 侧只有 credit 窗口

开 `UB_CONGESTION_CONTROL_TRACE_ENABLE`（4MB 场景）：

| 位置 | FECN 标记 | CNP |
|------|----------|-----|
| RoCE switch → NPU（8:1 瓶颈） | **3732 次** | NPU→网关 75 个 |
| union → 网关（UB 侧） | **1 次** | 网关→ASU ~1 个 |

- **RoCE 侧才是 DCQCN 主战场**：200G 出口打满 → switch 打 3732 次 FECN → NPU 发 75 个
  CNP → 网关降速。
- **UB 侧没有拥塞可标**：网关 16MB buffer 把 ASU 突发整个吃掉，union→网关队列几乎从没
  超过 Kmin，DCQCN 不启动。
- 所以 UB 侧看到的 credit 降到 ~850KB **不是"拥塞反压"**，是 credit 窗口的正常在飞限制
  （ASU 想发 400G，网关只能 ~100G 吐）。TT 模式 proxy 的 buffer 把两个拥塞域"完全隔断"
  （§6.4），UB 域无拥塞、RoCE 域才是 DCQCN+PFC 叠加。

## 13. 受害流（HOL 阻塞）验证：多 incast 场景

### 13.1 credit 真实粒度是 NL，比 VL 更粗

`ub-cbfc.h`：CBFC credit 按 **NL（网络通道）** 记账，`UB_VL_PER_NL=2` 即 2 个 VL 共用一个
信用池，"exhausting that pool blocks every VL in the group together"。受害流的成立条件：
**同一信用池（或同一 priority）里的两条流 → 去不同目的地 → 只有一个拥塞**。单 NPU 拓扑
（所有流同汇一个口）不满足，所以 §11 里看不到受害流。

### 13.2 多 incast 场景（`--workload multi-incast`）

给 `gen_case.py` 新增 `--workload multi-incast`：NPU0 读 `ASU1..N`（incast），其余每个 NPU
只读 `ASU0`（专属无辜源）。用 `--asu-bw 100Gbps --fabric-bw 400Gbps` 把网关逼成**单 RoCE
口**，让所有流共享同一条 400G 链路，ECMP 不打散。

场景：4 ASU(100G) → union → 网关(400G 单口) → switch → NPU0/NPU1(各 200G)。
NPU0 读 ASU1/2/3（incast 300G→200G），NPU1 读 ASU0（专属源、无辜）。`--pri-high 1
--pri-low 1` 让四流同 priority。

### 13.3 结果与三层分解（如何分辨受害 vs 带宽竞争）

分辨方法：**baseline 定参考 + 量链路利用率判是否真打满 + 换 priority 做 A/B 拆层**。

| 场景 | NPU1 读 4MB 完成时间 | 增量 |
|------|--------------------|------|
| 受害流单独（baseline） | 338.6 µs | — |
| +incast，受害流换 pri7 | 436.2 µs | +97.6 µs |
| +incast，受害流同 pri1 | 504.5 µs | +165.9 µs |

链路利用率实测：共享 400G 链路只跑 **248 Gbps（62%，有空闲）**，受害专属源 ASU0 被压到
**67 Gbps（低于自身 100G）** → 不是"公平带宽竞争"（那要链路打满、源不亏），是纯反压。

三层分解：

- **+97.6 µs（pri7 那段）**：CBFC 反压穿过网关 buffer——网关 RoCE 侧被 incast 堵 → buffer
  涨 → UB 侧停授 credit → 专属源 ASU0 也被压慢。**不看 priority**（与网关 buffer 共享有关）。
- **+68.3 µs（pri1 比 pri7 多）**：RoCE 侧 **PFC 按 priority 的 HOL**。

结论：单 NPU 拓扑没受害流，多 incast 拓扑有；粗粒度（per-NL credit + per-priority PFC）
反压确实伤及无辜流，priority 隔离只能减轻（+68µs 可被消掉）、不能根除（+97µs 的网关
buffer 穿孔反压仍在）。

### 13.4 新增产物

- `scratch/kv-offload-incast/gen_case.py`：新增 `--workload multi-incast` 分支
  （`targets = asu_ids[1:] if npu_idx == 0 else [asu_ids[0]]`）。
- 复现命令：
  `python3 scratch/kv-offload-incast/gen_case.py --output-dir <CASE> --asu-count 4 --npu-count 2
  --union-count 1 --asu-bw 100Gbps --fabric-bw 400Gbps --gateway-mode STORE_AND_FORWARD
  --transport-mode CTP --ctp-rate-ai 20Gbps --kv-bytes 4MB --workload multi-incast --pri-high 1 --pri-low 1`

---

> 以下第 14–16 节是迁移到最新 open-usim `ns-3-ub` 后新增的内容。迁移时移除了
> 旧实现的污染项：`UbGateway1825`（双流控网关）、`relay`/`CQE`/`per-NL(UB_VL_PER_NL)`、
> `union-marking-scope`、`tt_mode`、`UB_DCQCN_USE_PORT_RATE` 等，相关旧结论（§5 的
> `UbGateway1825`、§13 的 `UB_VL_PER_NL`、§8.3 的 `UB_DCQCN_USE_PORT_RATE`）不再适用。

## 14. victim 流饿死：多优先级下低优先 VL 被 SP + PFC 全局阈值双重饿死

### 14.1 现象

`--workload multi-incast --pri-high 1 --pri-low 7`（NPU0 高优先读 ASU0/1/2，NPU1 低优先读 ASU3）
下，低优先 victim（VL7）的 response 收不到，读不完成、request 反复重传。早期现象被
误判成多个根因（详见 §14.5），最终用日志逐跳定位才钉死。

### 14.2 真实根因（数据钉死）

1. **DPU 出口 SP 调度饿死 VL7**：victim 的 544 个 response 到 DPU6 后，`VOQ[port3][VL7]`
   大部分时间空（源头供给慢），DWRR 没得转。早期误判"DWRR 失衡"——实际 `SEL/SEND`
   日志显示 VL1/VL7 完全公平交替，deficit 机制正确。
2. **源头 ASU3 只发 544 个就停**：Jetty inflight 窗口 `m_inflightMax=512`（`ub-function.h`），
   发了 544 个、只有 34 个到 NPU10、ACK 只回 34 个 → 未 ACK 510 ≈ 512 → 窗口满 → ASU3 停发。
3. 恶性循环：response 堆 DPU → 到 NPU 少 → ACK 少 → 窗口满 → 源头停发 → 供给断。

### 14.3 根子的根子：UbDpu 错用交换机语义

迁移初期 `UbDpu : public UbSwitch`，继承了交换机的
`ingress buffer 记账 + VOQ + DWRR 调度 + CBFC credit 反压`。DPU 是网卡，本该
「UB 口收一个、RoCE 口发一个」直通，结果被套上交换机才有的 buffer 排队，victim 的
response 在 DPU 内部堆积出不去。

## 15. 修复：DPU 网卡直通 + RoCE 侧 QP（per-flow）

### 15.1 直通转发

`UbSwitch` 加 `DirectForwardCtpDataPacket` 钩子，`UbDpu` override：UB→RoCE 的数据
直接 `EnqueueToEgress` + `TriggerTransmit`，**跳过 ingress buffer 记账、VOQ、DWRR 调度**；
转发即 `OnIngressReleased` 释放 UB 侧 CBFC credit。

### 15.2 RoCE 侧 QP = per-flow 队列

`DpuFlowKey{源 ASU, 目的 NPU, VL}` 即一个 QP/TP，`DpuFlowState` 挂 `pending` 队列。
UB 侧收数据按 flow 入对应 QP 队列再发 RoCE 侧；RoCE→UB 方向（request/CNP）直接透传。
UB 侧仍按 VL 管理 CBFC credit（per-VL），RoCE 侧按 flow（QP）。

### 15.3 效果

victim 从卡死（137KB）→ 完整 16.9MB，16/16 任务、0 丢包；RTP / CTP 同优先级 /
RP 多优先级回归全过。

## 16. 另一个真实 bug：node.csv 的 flowControl 列没被解析

### 16.1 现象

方案1（1825 RP）跑多优先级时 588 丢包（`ingress buffer full`），incast 只发 8.85MB
（应 48MB）。排查发现 RoCE8 的 PFC pause 从没触发（`PFC-EVAL` 全 `pause=false`）。

### 16.2 根因

`gen_case.py` 在 `node.csv` 里写了 `flowControl` 列（RoCE8 = `PFC_DYNAMIC`），但
`ub-utils.cc` 的节点解析**只读到 `rocePortCount`，没读 `flowControl`**。于是 RoCE8 一直
是默认 CBFC（不是 PFC），PFC 反压从不生效，incast 满速灌爆 CBFC 的 ingress headroom 丢包。

### 16.3 修复

`NodeEle` / `UbStructuredNodeConfig` 增加 `flowControl` 字段，`CreateNode` 里
`SetAttribute("FlowControl", ...)`。修复后方案1 立即 0 丢包、16/16。

## 17. 方案1 vs 方案2 性能（PFC 反馈是关键）

两种拥塞方案（详见架构文档 §3）：

- **方案2（CTP CC 端到端）**：FECN 标记 → NPU 发 CNP → ASU 降速（长链路反馈）。
- **方案1（1825 RP）**：1825 收 PFC/CNP → 按 ASU 流量比例分配 rate → 发带 rate 的 CNP 下发 ASU。

`--dpu-role rp --rp-push --rp-pfc-feedback`（`RpPfcFeedbackEnabled`）切换是否用 PFC 感知。
实测（multi-incast，pri-low 7，DWRR）：

| 方案 | victim 均值 | incast 均值 |
|------|------------|------------|
| 方案2（CTP CC） | 1594 µs | 5096 µs |
| 方案1 不用 PFC（只靠 CNP） | 1594 µs | 5096 µs |
| 方案1 用 PFC | **439 µs** | **1296 µs** |

- 方案1 **去掉 PFC 后性能与方案2 完全一致**（都是端到端 CNP 反馈）。
- 方案1 快 3.6~3.9 倍的全部来源是 **PFC 近距离反馈**（RoCE8 一跳 pause 到 1825，就地分配
  下发 ASU），不是「集中式分配算法」本身。

即 1825 的价值在「离拥塞点近、能用链路层 PFC 立即感知」，而非「它算 rate 算得多聪明」。

## 18. 方案1 重做：CNP 死代码 → per-flow 重构 → CQE 携带 → 直通反压 bug

本节记录方案1（1825 RP）在迁移后的一次较大重做，以及重做中暴露出的一个数据面反压 bug。
时间顺序：先发现 CNP 观测是死代码，再把分配从「目的 NPU 池」改成 per-flow，再落地
「CQE 携带 rate」，最后在 4MB/8:1 压测时发现直通路径的反压 bug。

### 18.1 CNP 观测是死代码（"方案1 只靠 CNP"从没生效过）

**现象**：`--dpu-role rp --rp-pfc-feedback=false`（只靠 CNP）下，DPU 的 rate 从不变化，
结果与方案2（端到端 CTP CC）完全一致。

**根因**：`UbDpu::DirectForwardCtpDataPacket` 把所有 CNA16 包（包括 NPU→ASU 方向的 CNP）
都直接透传（UB↔RoCE 直通），`ExamineCtpDataPacket` 里的 `CTP_CNP → OnCnpSeen` 分支
**永远走不到**。所以 §17 里「方案1 不用 PFC = 方案2」的真正原因不是「CNP 稀疏」，
而是 DPU 压根收不到 CNP。

**修复**：把 CNP 观测挪进 `DirectForwardCtpDataPacket` 的 RoCE→UB 透传分支。

### 18.2 分配粒度重构：从「目的 NPU 池」到 per-flow AIMD

**问题**：原实现里 `DpuDestState`（`m_destStates`）按 **目的 NPU 一个带宽池** 记账，
`OnCnpSeen` 把 flow 级 CNP 映射成「整个 NPU 池砍半」。一条重流的 CNP 会连带把同 NPU
下的受害流（别的 VL/源）一起压没——与「1825 做 per-flow 控速」的设计目的矛盾。

**修复**：删除 `DpuDestState` / `RpAllocAlgo`（PROPORTIONAL/MAXMIN/WEIGHTED 三选一）。
每个 `DpuFlowState`（`{源 ASU, 目的 NPU, VL}`）独立维护 `currentRate + alpha + congested`，
在 `RecomputeAllocation`（55µs）里逐 flow 做 AIMD：

- 该 flow 看到 CNP → 乘性减（`rate *= 1 - alpha/2`）；
- 无 CNP → 加性增（`rate += RpRateAi`）；
- clamp 到 RoCE 线速。

CNP 只标记它自己那条 flow，受害流不再被连坐。

### 18.3 CQE 携带 rate（RP 不透传 CNP）

**目标**：CNP 稀疏（`CcCnpInterval` 50µs 下 4MB 一个读只 ~3 个 CNP），改用「读完成 CQE
（小 IO 下频率高）携带 rate」，不依赖 PFC。

改动：

- `CtpOpcode` 新增 `CTP_CQE = 0x2`（2-bit 字段装得下）。
- `UbCtpTransportService::SendCompletion`：NPU 读完成（`UbApp::OnTaskCompletedVisible`，
  `CqeEnabled` 打开）发一个带 `UbCnpExtTph(rate=0)` 的 CQE 回 ASU。
- DPU 在 RoCE→UB 看到 `CTP_CQE`，把该 flow 的 `currentRate` 写进 CQE rate 字段再发回
  ASU（`PushRateToAsu(..., CTP_CQE)`），原始 CQE 吞掉。
- ASU 收到 `CTP_CQE` 解析 rate → `OnExternalRate` 限速。
- **RP 模式不透传 CNP**（吞掉），避免 ASU 自己的 DCQCN 和 RP 双重降速。
- 兜底：`RpCqeFallbackEnabled` 下，对超过 `RpCqeFallbackInterval`（默认 250µs）没收到
  CQE 的 flow 主动补推一次 rate，防止流卡死时收不到 rate 更新。

**1MB 实测**（4 ASU → 1 NPU，CTP）：

| 模式 | incast 重流完成时间 |
|------|--------------------|
| transparent（方案2） | 1670 µs |
| rppush（方案1 + PFC） | 169 µs |
| cqe（方案1 + CQE 携带） | 169 µs |

cqe 与 rppush 打平、比 transparent 快 ~10×；之前 CNP 双重惩罚导致的过限消失。

### 18.4 DPU 直通反压 bug（4MB / 8:1 丢包，待修）

**现象**：同样 4 ASU / 2 union / 2×1825 / 1 NPU（8:1 汇聚）下，`--kv-bytes 4MB` 有
**29096 个 `ingress buffer full` 丢包**，任务卡死、exit 超时；1MB 则 0 丢包。

**根因（数据钉死）**：`UbDpu::DirectForwardCtpDataPacket`（UB→RoCE 方向）现在的顺序是：

1. 一收到 ASU 的包，先 `OnIngressReleased` **无条件把 CBFC credit 还给上游**；
2. 然后才 `flow.pending.push` + `TrySendQp` 转发到 RoCE egress。

当 RoCE egress 被下游 PFC 反压住（egress 队列 `MaxEgressBytes`=512KB 满），
`EnqueueToEgress` 失败丢包，但 credit 已经还回去 → 上游 ASU 继续灌 → union/1825 的
ingress buffer（12MB shared + 2MB headroom）被打爆 → `ingress buffer full` 丢包。

即**不是水线/缓冲不够，而是直通路径把反压链切断了**：credit 应该「转发成功才还」，
现在变成了「收到就还」。PFC/CBFC 水线再低也救不了，因为 DPU 这个网卡在数据面直接丢，
没把自己的下游拥塞传导到上游。

**待修**：把 credit 归还（`OnIngressReleased`）挪到「真正被 RoCE egress 收下之后」：
`DirectForward` 收到先 `pending.push` 不还 credit；`TrySendQp` 检查
`UbEgressQueue::CanEnqueue`，有空间才 enqueue + 还 credit + pop，没空间留在 `pending`；
并补一个 egress 排空后的重试钩子，否则 pending 里的包没人发。

## 19. union per-NL「误打标」受控实验：假设被证伪，风暴真因是自打标

背景：union（CBFC 总线交换机）按 NL(2 VL) 聚合打 ECN（`VlPerNl=2`）。此前担心
「同 NL 内低优 VL 积压会连坐高优 VL」（[NL-MARK] 强制打标时确实 VL6/VL7 一起被标）。
为干净验证，做了两件事：

1. **union-only 阈值**（`UB_UNION_DCQCN_KMIN/KMAX/PMAX` 三个 GlobalValue，默认与
   `UbSwitchDcqcn` 一致 5120/204800/0.01）：只改 union 打标灵敏度，RoCE 交换机保持默认，
   gen_case 用 `--union-kmin/--union-kmax/--union-pmax` 下发。
2. **DcqcnMarkTrace 增强**：新增 `vl`（被标包所在 VL）和 `vl_backlog_bytes`
   （NL 内 per-VL 积压，如 `vl6=4124;vl7=0`）两列，直接归因每次 mark。

### 19.1 敏感化风暴复现（RoCE 侧零参与）

s3 + 8MB + `--union-kmin 1024 --union-kmax 8192 --union-pmax 0.1`：union 打标 760 次
（p 最高 1.0），**RoCE 交换机（node8）无任何打标 trace**，每 ASU 收 330–420 个翻译后
cut-CNP → 速率乘性崩到亚 1G → makespan 148ms + 1056 丢包。即之前全局调阈值看到的风暴，
单靠 union 打标即可完整复现。默认值回归：与旧基线逐字节一致（0 丢包）。

### 19.2 同 NL vs 隔离 NL 受控对比：连坐不成立

处理组 `--pri-high 6 --pri-low 7`（VL6/VL7 同处 NL3）vs 对照组 `--pri-high 4`
（VL4 独占 NL2，VL7 独占 NL3），其余全同：

| 指标 | 同 NL (6,7) | 隔离 NL (4 / 7) |
|---|---|---|
| 高优 VL 被标次数 | 355 (vl6) | 376 (vl4) |
| 低优 VL7 被标次数 | 388 | 381 |
| 被标时 own backlog min/avg/max | 4124/4124/4124 | 4124/4178/8248 |
| 被标时 sibling backlog 均值 | ~11B (vl6)；0 (vl7) | 0；0 |
| own≤1400B（≈空）的 mark 数 | **0** | **0** |
| 每 ASU CNP 数 | 328–408（各自 VL） | 328–400（各自 VL） |
| 任务完成时间 | 114–140µs | 114–143µs |

**结论：两组统计不可区分，跨 VL 连坐为 0。** 每次 mark 时被标 VL 自己的 VOQ 就是
~4124B，兄弟 VL 几乎总是空的（NL 聚合 ≈ own）。机理：SP 调度 + CBFC credit 阻塞轮转
下，union 出口 VOQ 是「单 VL 独占式」建排（一个 VL 攒到 ~4124B 打标/降速/排空，换下一个），
两个 VL 的 VOQ 极少同时非空，所以 per-NL(2) 打标 ≡ per-VL 打标。

之前 [NL-MARK] 的「VL6 跟着 VL7 被标」只在强制打标（人为拉满积压）下出现，
自然 dynamics 不触发。

### 19.3 推论：不存在「只打拥塞 VL」的 Kmin 窗口

所有 VL 共享同一 ~4124B 操作点（credit 周期的吸引子），而默认 Kmin=5120 恰好高于它
（union 从不打标）。一旦把 Kmin 降到 4124 以下让 union 开始打标，所有 VL 会一起自打标
（风暴）；不存在只让「拥塞 VL」被打、无辜 VL 幸免的窗口。要按 VL 区分 congestion，
需 per-VL 阈值/占有率归一化，而不是 NL 聚合或全局 Kmin。

（次要观察：同 NL 组 vl7 own 最大 4124，隔离组可达 24744——mark 随机性导致轨迹分岔，
不影响归因结论。）

### 19.4 修正：19.2 的"连坐不成立"结论存在设计缺陷，受害流实验补测

19.2 的对照实验有个自我削弱的设计问题：两条"无辜流"本身都是 8MB 对称大流，自己也会把
VOQ 堆到 ~4124B > Kmin=1024 **自打标**——实验测的是"饱和自打标之上 NL 共享额外多打几枪"
（=0），而**不是**"自己绝不拥塞的流是否会被同 NL 兄弟积压打中"。误打标的定义要求受害流
own < Kmin <= 聚合，该实验里根本不存在这种流。

补测（受害流实验）：ASU0 = 10 个 4KB 小读、间隔 16µs（own 积压 ~1-2 包），ASU1-3 =
6 个 8MB 大流；Kmin=3072 卡在受害流 own 积压（<3KB）与大流钉点（4124B）之间，
Pmax=1.0（先测"能不能发生"）。同 NL（受害 VL6）vs 隔离 NL（受害 VL4）两臂。

**结果：两臂受害 VL 都是 0 mark**（大流各 2553 mark，own 恒 4124，sibling 恒 0）。
Pmax=1.0 下受害包经过时聚合 = 4124+1408 > Kmin → p≈0.48，若真与大流同队应得 ~13 个
mark，实测 0 —— 不是没设计好，是**受害包根本没在队列非空期穿过**。

### 19.5 机理收口：积压停在源头，union 队列 97% 时间是空的

1µs 粒度 QueueTrace 采样（拥塞窗口 40-250µs，union node4 出口 port4）：
**3145 个采样只有 89 个非零（2.8%），峰值恰好 4124B**。即：

- 所谓"VOQ 钉在 4124"不是常驻队列，而是 **CBFC 信用批次的瞬态幅度**：一批信用到账、
  突发 ~4124B 一次入队、µs 级排空，然后队列回到 0。之前所有 mark 采样到的 4124 只是
  "突发经过时的幅度"，不是持续水位。
- 反压链的实际形态：RoCE 侧 8:1 汇聚 → PFC/信用一路回传 → **积压被停在源头**
  （ASU 的 CBFC 信用窗口 + 被 CNP 砍崩的 CTP CC 发送窗口），而不是停在 union 队列里。
  union 出口 VOQ、union ingress、DPU UB 侧 ingress 三处采样全部接近空
  （node4 ingress max 44B；DPU node6 UB ingress avg 195B）。
- 因此受害流的包几乎总在"空窗期"穿过 union 出口：聚合 = own 1-2 包 < Kmin → 不打标。
  要误打标成立，需要受害包**恰好与同 NL 大流的突发同队**（µs 级窗口，2.8% 占用率），
  轻流量流撞上的概率近零。

### 19.6 中间结论（后被 19.8 推翻，保留作过程记录）

1. ~~NL 聚合打标在本拓扑/本负载下无害~~——当时的三组实验（对称大流对照、10 包受害流、
   DWRR 对照、1000 包受害流）全部 0 false-mark。
2. 方法论教训（仍然有效）：19.2 的对照实验在两臂都自打标饱和时测增量，天然检测不到
   误打标；测"误伤"必须让受害流的 own 积压低于 Kmin（Kmin 卡窗口式设计），
   并把 Pmax 拉到 1 排除随机性，再按 `vl_backlog_bytes` 列归因到每一个 mark。

### 19.7 为什么五组实验都是 0：CC 反馈环把驻留堆积压没了

1000 包受害流实验（19.5）期望 ~13 个 false-mark，实测 0——不是概率而是结构性错过。
1µs QueueTrace 采样显示 union 出口 VOQ 97% 时间为空，而这是 **CTP CC 开启**的直接后果：

    大流自打标 -> cut-CNP 风暴 -> 大流源头速率崩到 ~1G
    -> 注入速率 << 链路速率 -> union 出口每 ms 只有 ~2-5 个 credit 批次
    -> VOQ 只在批次瞬间 ~4124B、us 级排空 -> 受害包(1/ms)撞不上 0.1% 占空窗口

即"union 出口无驻留"是 CC 反馈环的**平衡态**，不是架构不变量。

### 19.8 连坐证实：PFC 主导驻留时 per-NL 打标 100% 误伤受害流

反压的正确打开方式（也是真实 RoCE incast 的形态）：**源头不响应 CNP、PFC/credit 反压
主导**。实验：`--no-cc` 关掉 ASU 源头 CTP CC，但 `UB_CC_ENABLED=true` 保留 union ECN
打标（network_attribute 手工改），大流持续全速灌。

受害流：1000 个 1408B 读、间隔 1us（own 积压 ~1.4KB）；大流：6x8MB（VL7）；
Kmin=3072（> own 1.4KB、在大流驻留之下）、Pmax=1.0。同 NL（受害 VL6）vs 隔离 NL（VL4）。

| 指标 | 同 NL (受害=vl6) | 隔离 NL (受害=vl4) |
|---|---|---|
| union node4 出口 VOQ 驻留 | port4: 37.2% 时间非空、均值 650KB、峰值 1.0MB | （同型） |
| 受害 VL false-mark（sibling>own） | **621，占受害包 62%** | **0** |
| 受害 own / sibling backlog | 1436B / 820KB avg、1.0MB max | own 1.4KB < Kmin，永不触发 |
| 大流 vl7 marks | 5358（全部 own-driven） | 5360（同型，控制干净） |

**因果链（与用户描述完全一致）**：

    vl7 大流在 RoCE 侧 8:1 汇聚被 PFC 反压
    -> DPU 转发不成功、不还 vl7 的 CBFC credit（per-VL credit）
    -> union 出口 vl7 VOQ 驻留堆积（MB 级，37-93% 时间非空）
    -> 受害 vl6（RoCE 侧畅通、credit 正常归还）的包持续穿过 union 出口
    -> NL 聚合 = own 1.4KB + vl7 820KB >> Kmin -> 被打标
    -> 62% 的受害包被 FECN（Pmax=1 敏感化下）
    -> DPU 翻译成 cut-CNP 发回 ASU，无辜流被降速（CcEnabled=true 时）

隔离 NL 臂里同一个受害流 0 mark，证明误打标完全来自 NL 共享，且与两条臂大流自身
的 5358/5360 marks 同型对照干净。

### 19.9 最终结论（替代 19.6）

1. **per-NL(2) 打标的跨 VL 连坐是真实存在的机制**，触发条件 = 同 NL 内一条 VL 的
   RoCE 侧路径拥塞（credit 断供驻留堆积）+ 另一条 VL 畅通。受害流自身拥塞为零
   （own 1.4KB << Kmin）时仍被 62% 误打。
2. 之前"无影响"的表象是 **CTP CC 开启时 CNP 反馈环把源头砍崩、驻留堆积被压没** 的
   平衡态——它是 CC 过度限速的副产品，不能当作 per-NL 无害的证据。真实 RoCE 里
   PFC 反压驻留是 incast 常态，19.8 的形态比 19.5 更接近现实。
3. 设计含义：union 的 NL 聚合粒度在"兄弟 VL 反压驻留"时会把畅通 VL 一起打标。
   若要保护高优/受害流，需要 per-VL own-backlog 归因打标（`GetOutPortVlBacklogBytes`
   已具备该能力），或把不同业务类分到不同 NL。
4. 观测工具：`DcqcnMarkTrace` 的 `vl_backlog_bytes` 列可以直接量化 false-mark
   （sibling>own）比例，是这套实验得以成立的关键。


### 19.10 受害流在两个 regime 的实测性能（TaskTrace 权威口径）

测量口径修正：PACKET_TRACE 关闭时 `task_statistics.csv` 的完成时间列不可靠（恒定出现
~500µs 伪影偏移）；权威口径是 runlog `TaskTrace_node_*.csv` 的 WQE Starts/Completes
事件。同一条受害流（1000x1408B、间隔 1µs、ASU0/VL6 高优），仅切换全局 CC：

| 受害流指标 | CC 全开（Kmin=3072） | CC 全关（Kmin=3072） |
|---|---|---|
| false marks | 0 | **621（62%）** |
| 收到 cut-CNP | 0 | 0（CC 关，标记成哑弹） |
| 完成 p50 | 0.55µs | 0.78µs |
| 完成 p99 | 0.63µs | **4.77µs（7.6x）** |
| 完成 max | 0.75µs | **11.16µs（15x）** |
| 大流 makespan | ~395-427ms（CNP 风暴压垮） | 0.8-2.6ms（近线速） |
| 系统聚合吞吐 | ~0.9G | **~148G（200G 瓶颈的 74%）** |

读法：

1. **CC 全开：受害流完美**（p50 0.55µs = 线路 RTT 底），但代价是大流被 CNP 风暴压到
   0.17G/条、系统聚合塌到 ~1G——受害流的"赢"以整体欠吞吐为代价。自愈机理：大流响应
   CNP → 驻留被排干 → union 无积压可打 → 连坐消失（自动回到安全象限）。
2. **CC 全关：受害流尾巴真实变差**（p99 7.6x、max 15x）——来自与 6 条线速大流共享
   200G 瓶颈口的 HOL/PFC 排队，与标记无关（标记本身不加延迟）；62% 的 false marks
   是哑弹但潜伏在报文里。
3. **危险象限（大流不理 CNP + 受害流理）无法用全局开关构造**：一旦 621 个 false
   marks 被受害流的 CC 消费，按 GradedCnpInterval 节流的 cut-CNP 会乘性砍速——同一套
   砍速机制已在 CC 全开臂实测（大流 1800 次 CNP_RATE_CUT → 0.17G 崩溃）。要定量测该
   象限需要 per-node/per-VL CcEnabled（候选：GlobalValue UB_CC_DISABLED_NODES 或
   node.csv 列），留作后续。
4. 参考点：默认 Kmin(5120) 下 union 永不打标，CC 全开即纯 s3 基线（聚合 35.6G），
   CC 全关为 182G（91% 线速）——即整个打标故事只发生在敏感化阈值区间内。

### 19.11 危险象限定量：multi-incast + 非对称 CC（默认 union 阈值）

工具：新增 `UB_CC_DISABLED_NODES` global（逗号分隔节点表，表中节点的 CTP sender 忽略
CNP/外部速率=CC 盲；`OnCnpReceived`/`OnExternalRate` 均受其门控），gen_case 加
`--cc-disabled-nodes`。由此可构造"大流 CC 盲 + 受害流 CC 开"的危险象限。

场景：multi-incast，4 ASU / 2 union / 2 NPU，`--high-asu-count 3`——NPU0 读 ASU0-2
（6x8MB bulk，VL6），NPU1 读 ASU3（2x8MB，受害 VL）。受害流自身对 NPU1 是 2:1 小
incast（自拥塞打标合法）。四臂除 CC 配置与受害 VL 外完全相同，**union 阈值全默认**
（Kmin 5120 / Kmax 204800 / Pmax 0.01）：

| 臂 | CC 配置 | 受害 VL | NPU0 批 (48MB) | NPU1 批 (16MB) | 丢包 |
|---|---|---|---|---|---|
| A | 大流盲(0,1,2)+受害开，同 NL | VL7 (NL3, 重流 VL6 同 NL) | 2.41ms / 159G | **19.1ms / 6.7G** | 182 |
| B | 同 A 但受害隔离 NL | VL8 (NL4) | 2.45ms / 157G | 8.15ms / 15.7G | 184 |
| C | 全 CC 盲（标记成哑弹） | VL7 (NL3) | 2.46ms / 156G | **1.11ms / 115G** | 188 |
| D | 全 CC 开（= 现默认 s3） | VL7 (NL3) | 8.36ms / 45.9G | 2.59ms / 49.4G | 0 |

A 臂受害轨迹（CtpSenderTrace）：t=14.8µs 2 刀自拥塞砍速（100→25G，RoCE 侧合法）→
t=82-136µs union 6 个 false mark（own=4124B=单包 vs sibling VL6 驻留 150KB-970KB，
QueueTrace：出口 32-91% 时间非空、均值 540KB-1.5MB > Kmax → p=1）→ 8 刀连环
（25G→0.79G）→ t=292µs 第 7 个 mark → 20Mbps；剩余 16MB 在爬速中拖成 13.3-19.1ms。

**读法**：

1. **NL 连坐税（A vs B）**：同一受害流仅因与重流同 NL，NPU1 批吞吐 15.7G→6.7G
   （**-57%**），批时间 +10.9ms（+134%）——全部由 7 个 sibling-driven false mark
   （B 臂为 0）造成；**union 默认阈值即触发**（驻留 > Kmax 时 p=1，无需敏感化）。
2. **消费税（A vs C）**：false mark 不被 CC 消费时是哑弹（C：1541 个 mark、0 伤害、
   批 115G 近线速）；被消费后 7 个 mark 就足够把批吞吐打掉 94%（115G→6.7G）。
   伤害 = 标记 x 消费，两个条件缺一不可。
3. **自愈税（D vs A/B/C）**：全 CC 开时无 false mark（重流自砍、驻留消失），但 NPU0
   批吞吐 45.9G vs 盲臂 159G（**-71%**，RoCE 侧 CNP 风暴），NPU1 也只 49.4G——
   即"安全"是用系统级欠吞吐换的（Regime A 老病）。
4. 丢包：三盲臂 182-188（非无损），D 0——无损与高吞吐在本配置下不可兼得。

### 19.12 系统级结论（回答"推理 incast 场景何时伤最深"）

定量回答：**错峰多组 prefill（多 NPU 端到端不同拥塞态）+ bulk 受害流 + 施害方对 CNP
反应迟钝（真实 PFC 瞬态如此）+ 同 NL 编排**时，受害 NPU 的 batch 吞吐被 NL 连坐单独
打掉 ~57%（15.7→6.7G），全链只需 7 个 false mark、14 刀砍速；修复方向 =
per-VL own-backlog 归因打标（19.9）或业务类分 NL。单组对称 incast / decode 小读 /
全 CC 收敛态（当前默认）均不触发，但默认态的系统吞吐本身被 CNP 风暴压到 1/3——
两个病各自独立，都需要修。

### 19.13 per-WQE 1825 pull（WIP：机制已通、两个完成阻塞待修）

真实架构对齐（用户确认）：1825 = pull（B），union = 通道化固定映射 + buffer + per-NL 打标，
1815e 侧无 CBFC credit（pull token 是唯一流控）。实现（`--pull-mode`，默认关）：

- `CTP_PULL` opcode（1825→1815e per-WQE grant token）
- DPU pull 引擎（per DpuFlowState）：bootstrap（首个请求包过路时发首 token）+
  burst-quiet 状态机（数据突发停止 `PullQuietTime`(10µs) 且 outstanding(到达−转发)==0 且
  burstSeen → 发下一个 token = "1825 pull 速度"对 union 的上限保护）+ 单播 token（按流的
  最后 UB 入口端口，双 union 广播会双倍 grant）
- 1815e 侧门（`SendResponseSegment` 数据分支）：新 WQE（按 `GetTaskId()`——每请求分段有
  自己的 TA SSN，tassn 不是 WQE 身份）消耗一个 token；饥饿 WQE 段在 pending 队列里轮转
  （不阻塞已授权 WQE 的队头）
- 1815e 端口 CBFC credit 解绑（`UB_PULL_MODE` → DEVICE 端口 CbfcInitCreditCell=巨大）
- DPU per-flow pending 拆 unscheduled/ack 优先通道（≤256B 小包先出——防止 TAACK 被
  PFC 冻结的数据积压队头阻塞，真实 NIC 的 ack 队列语义）

**已验证工作**：bootstrap/burst-complete token 全链路触发（打印实测）；task0 的 WQE 整流
（每 ASU 511-2048 段）；union 无 "ingress buffer full" 丢包（credit 解绑 + pull 窗口约束）；
pull 关闭时零行为变化（8/8 任务回归通过）。

**两个未修的完成阻塞（WIP）**：
1. pull + CC 开：CNP 风暴的 debt rescale（`OnCnpReceived` 把 nextAvailableSendTime 重标定
   到极远）把 1815e 发送冻结——CC 老病 + pull 串行化放大（incast 时长变长 → 风暴充分发展）。
2. pull + no-cc：请求泵在 ~512 段/WQE 停摆——NPU 的 requester 窗口推进依赖的应答回路在
   pull 模式下断（ASU 小包 Tx=0），ack 优先通道未解锁，停点在 NPU 泵或请求退役逻辑，
   需专项调试 CTP 请求/退役回路。

参数与语义备注：union 出口 VOQ 仍由 union→1825 credit（转发成功才还）约束 = pull 速度的
包级实现；union 打标/per-NL 语义不变（§19 全部结论在 pull 架构下位置不变）。


### 19.14 架构修正（用户确认）：union/1825 的精确职责 → pull 改为 doorbell

修正后的真实模型（覆盖 19.13 的 token 设计）：

- **union 只做两件事**：per-NL ECN 打标 + VL 调度（SP/DWRR）。即 VOQ buffer + 标记 +
  仲裁，**没有** ingress 准入门/丢包，也不是 CBFC credit 的终结者。
- **1825 只做两件事**：RoCE↔UB 转换；**请求队列 + 主动 doorbell**——NPU 的读写请求在
  1825 排队，1825 按自己的节奏（pull 速度）把请求发给 1815e。
- **1815e 无 credit**：收到 doorbell 请求才生成响应→响应生成被请求投递自然节流。

推导：**请求的投递本身就是授权**。19.13 实现的 CTP_PULL token / ASU 侧 WQE 门是多余
抽象，应删除；改为 1825 侧请求队列 + doorbell 节流（门：该流在飞数据 outstanding <
PullWindowBytes，即 pull 速度对 union 的上限保护；数据排空后继续放行请求）。请求与
应答（CNP/CQE）分流：CTP_DATA（RoCE→UB）进请求队列；CTP_CNP/CTP_CQE 直通（延迟敏感）。


### 19.15 doorbell 重构验证（pull 模式跑通）

按 19.14 重构后（删除 CTP_PULL token/ASU 门；1825 请求队列 + doorbell；union 去掉准入
丢包；请求/控制分流：CTP_DATA 入请求队列，CNP/CQE 直通），实测：

| 用例 | 结果 |
|---|---|
| pull + no-cc | **8/8 任务完成**，0 丢包，per-task 1.2-2.8ms（≈ 线速制约，与 pull-off 基线同量级） |
| pull + 打标开 + CTP CC 关 | 8/8 完成，0 丢包，同性能；union per-NL 打标正常触发（vl1=3435、vl7=3745），
  对称 incast 下 sibling-driven false=0（与 §19 结论一致：都"有罪"时无连坐表象） |
| pull-off 回归 | 与改动前一致（8/8） |

之前 19.13 的两个阻塞定位结论：token/ASU 门方案的死锁根因是**请求-应答反馈环被 token
机制干扰**（请求泵在 ~512 段停摆）；改成"请求投递即授权"的 doorbell 后自然消失。
pull+CC 开（CNP 风暴 pacing 债务冻结）仍为 CC 侧老病（19.13 第 1 条），与 doorbell 架构
正交，待 CC 恢复机制修复后复测。

架构现状（与用户确认真实硬件一致）：union = VOQ buffer + per-NL ECN 打标 + SP/DWRR；
1825 = RoCE↔UB 转换 + 请求队列/主动 doorbell（PullWindowBytes=1MB 默认，门 = 在飞数据
< 窗口）；1815e = 无 CBFC credit，按 doorbell 请求生成响应。


### 19.16 doorbell 窗口漏洞修复：请求配额 + 队列容量（回答"1825 会不会被打爆"）

漏洞（用户指出）：原 doorbell 门只数 `outstanding = 已到达 − 已转发`，**已 doorbell 但
响应未到的请求不占窗口**。RoCE 阻塞期间请求在 1825 请求队列堆积；窗口一腾空，doorbell
一次性清空队列 → 1815e 同时生成 N 个响应 → N×4KB 数据洪峰绕过 1MB 窗口 → union/
1825 pending 被打爆。且请求队列原本无界。

修复（`PullWindowBytes` 语义扩展 + `PullRequestQueueCap`）：
- `pullDoorbellReserved`：每 doorbell 一个请求段即预记 UB_MTU(4KB) 响应字节（实测
  2048 请求段/8MB 读 = 1:1 段映射）；数据到达时结算（reserved −= 到达字节）。门变为
  `outstanding + reserved < PullWindowBytes` → **在飞（已放行请求 + 已到达数据）恒 ≤ 窗口**。
- 请求队列上限 `PullRequestQueueCap`（默认 4096 包/flow）；超限丢包并计数
  （`1825 request queue full`，真实设备语义为 NAK/扣 SQ credit）。

验证：pull+no-cc 8/8 完成、0 丢包、per-task mean 1953µs（修复前 1961µs，性能无损）。
现在的完整不变量：每流 在飞请求承诺 + 数据 ≤ 1MB 窗口；请求队列 ≤ 4096 包；
union 在飞 ≤ 窗口 × 流数（≤ 12.5MB pool，自洽）。


### 19.17 KV-push 协议（UB 之上的简单自定义包头，跑通）

按用户定义实现（`--kv-proto push`，`UB_KV_PUSH_MODE` global）：NPU 每任务发**一条**读请求
（`KV_READ_REQ{kvAddr,length,taskId}`，40B），ASU 收到后**主动推送**数据（4KB `KV_DATA` 帧
流），1825 按转发进度回 `KV_CREDIT`，NPU 收齐 `length` 字节即完成。协议帧 = UB CNA16 +
NLP=0x5（模拟器本地值，LDST_BYPASS=0x4 先例）+ 28B `UbKvHeader`（opcode/vl/length32/
taskId/addr/offset/seq），**无 PSN/重传**（UB 无损 + 信用流控保证）。

实现要点：
- 请求：NPU app 每任务 1 包（对比 CTP 模式 2048 包/8MB，请求开销 1.1%→0.002%）
- 推送：ASU 侧 push 引擎在 **UbController**（ASU 无 UbApp，controller 是接收方）
- 1825：请求队列+doorbell（`kvPushActive` 每流一次一个 WQE）+ 转发即回信用（64KB 批）
- union：KV 帧与 CTP 同等 per-NL ECN 打标；**默认 Kmin 即自然触发**（实测 14816 次，
  因推送流在 1MB 窗口内突发成驻留，union 出口排队超 5120B）
- 发送路径：设备侧走 CTP 的 per-(port,VL) TX 队列（allocator 驱动），设备无路由表
  → KV 帧本地投递优先于路由解析

实测（8×8MB incast，pull 架构 + 固定映射）：

| 指标 | KV-push | CTP pull 基线 |
|---|---|---|
| 任务完成 | 8/8，0 丢包 | 8/8，0 丢包 |
| 聚合吞吐 | **147 Gbps（73%）** | 182 Gbps（91%） |
| 请求数 | **8 个** | 16384 个 |
| union 打标 | 14816（默认 Kmin） | 0（无驻留） |

差距分析（147 vs 182）：初始窗口 1MB/流 + 信用 64KB 批回 + 每流 WQE 串行
（DONE→下一请求 doorbell 的空档）——可用更大窗口/更小信用批/请求流水化收窄。

调试中修掉的 bug（对后续有用）：① 设备节点无路由表 → KV 本地投递必须先于路由；
② HandleKvPacket 已剥 KV 头，接收方二次剥头读到垃圾 opcode（双剥头）；③ DPU flow key
在 RoCE→UB 和 UB→RoCE 两个方向的 scna/dcna 语义相反（{ASU,NPU} 位置反了 → 数据帧查错
flow state → 信用永不回 → 推送停摆）。

已知限制：KV 路径绕过 WQE 机制，`task_statistics.csv` 完成时间列为空、TaskTrace 无记录；
性能口径用 PortTrace（NPU 首帧到末帧）。


### 19.18 KV-push 正确架构上的误打标四象限（B 实验）

修正架构（固定 lane + doorbell + KV-push）上重跑 §19.11 的 multi-incast 受害实验：
NPU0 组 6x8MB 重流（VL6），NPU1 组 2x8MB 受害（同 NL 臂 VL7 / 隔离臂 VL4），默认
union 阈值（Kmin 5120），`--kv-proto push`。修好两个阻塞后两臂均 8/8 全量完成、0 丢包：

| 指标 | A 同 NL (victim=VL7) | B 隔离 NL (victim=VL4) |
|---|---|---|
| union 误打（sibling>own） | **vl7: 190/226 (84%)**；vl6: 144/7553 | **0**（三个 VL 全 own-driven） |
| 被误打时 own/sibling | vl7 own 128KB / sib 924KB | — |
| victim 完成时间 | 715µs | 717µs |
| 重流完成时间 | 2542µs | 2489µs |
| 丢包 | 0 | 0 |

**结论**：

1. **NL 连坐在 KV-push 架构下同样真实**：A 臂 victim 84% 的 ECN 打标由重流 VL6 的
   924KB 驻留驱动（own 仅 128KB），B 臂同 dynamics 下 0 误打——归因依然靠
   `vl_backlog_bytes` 列（§19 机制在新架构完整重现）。
2. **但伤害为零**：两臂 victim 完成时间完全一致（715 vs 717µs）。原因：KV-push
   协议的推送节拍由 1825 信用窗口控制（结构流控），**FECN 没有任何消费路径**——
   KV 帧没有 CNP 反馈环，误打标是无害观测信号。CTP 时代的"消费税"象限（§19.11
   中 -57% 吞吐）在 KV-push 下结构性消失。
3. **SP 饿死仍在**：A 臂 victim 数据也出现 own 驻留（128KB）——它和重流共 union5
   出口竞争 + RoCE 侧 PFC，两个旧病仍影响公平性，与打标无关。
4. 调试中修好的两个架构 bug（对多 NPU 部署关键，已随代码提交）：
   - **push 出口必须跟随 REQ 入口**（`KvPushTask.ubPort`）：FirstUbPort 固定 p0 会让
     REQ 走 gw7-union5 而 push 走 gw6-union4，flow 状态分裂跨网关 → 信用永不回 →
     victim 窗口死锁。单 NPU 因路径收敛侥幸通过。
   - **KV 帧本地投递必须先于路由解析**（设备节点无路由表）。

设计含义：在 KV-push 这类"结构流控 + 无 CC 反馈"的协议上，union per-NL 聚合打标
不构成性能风险（当前形态）；若未来要给 KV 流加 CC（如背压式或显式速率），A 臂的
84% 误打率就是届时会被放大的隐患——per-VL own-backlog 归因打标（§19.9）仍是
正确的预防性修法。


### 19.19 union 职责收口：KV 模式下 ASU 侧 credit 解绑 + 准入移除

用户纠偏：union 只做 ECN 打标 + VL 调度。19.18 的跑法里 `UB_PULL_MODE=false`，导致两个
违规层仍然活跃：① ASU→union 链的 CBFC credit 是 **union 授给 1815e 的**（1MB/VL——
违反"1815e 无 credit"）；② union ingress 准入门。

修复：`UB_KV_PUSH_MODE` 触发与 pull 模式相同的两项——DEVICE 端口 credit 解绑、
union 准入跳过。保留 union→1825 链的 credit（**方向澄清**：那是 **1825 授给 union 的
接收窗口**，规范 §4.6 credit 永远是接收方授的，union 在该链被动被节流、不违反"只做
两件事"）；正是这层让积压停在 union VOQ（924KB 级），ECN 打标才有意义——若也移除，
积压将全部转移到 1825 pending，union 打标退化为死代码。

复跑 A/B 两臂（union 无 credit/无准入）：均 8/8 全量完成、0 丢包、性能持平
（NPU9 2422/2399µs，NPU10 696/717µs），打标照常触发且 **A 臂连坐依旧**（u4 vl7:
4 marks 全部 sibling-driven；u5 vl6 7177 own-driven）。结论：union 纯化后 §19.18 的
四象限结论不变——连坐机制存在（同 NL）、无害（无 CC 消费环）、隔离 NL 即消除。


### 19.20 union 信用彻底退场（含反向）

用户最终定案：**union 不应该有 credit——任何方向都不做信用终结点**。19.19 只解绑了
ASU 侧；反方向上 union 仍作为接收方向 1825 的 UB 口授予发送信用（doorbell/KV_CREDIT/
cut-CNP 的通道）。修复：KV/pull 模式下 **DPU 的 UB 侧端口发送信用也解绑**（RoCE 侧
PFC 口不受影响）。反向流量天然有界（KV_CREDIT 按转发字节生成、请求按 WQE 生成、
CNP 按 50µs 节流），无溢出风险——实测两臂复跑 8/8 全量完成、0 丢包，victim 稳定在
~720µs（多次重跑确认 2587µs 是单次波动非系统性副作用）。

最终信用拓扑（KV-push 模式）：

| 链路/方向 | 信用 | 说明 |
|---|---|---|
| ASU→union（数据） | **无** | 1815e 无 credit，doorbell 节拍即流控 |
| union→1825（数据） | 1825 授（接收窗口） | 唯一保留：1825 的接收能力，积压停靠在 union VOQ 供打标 |
| 1825→union（控制） | **无**（本次解绑） | union 不再作为接收方节流 1825 |
| union→ASU（控制） | ASU 授（接收语义） | union 被动 |
| RoCE 侧 | PFC per-VL | 不变 |

union 最终职责（与用户定义一致）：**buffer + per-NL ECN 打标 + SP/DWRR VL 调度**，
无任何信用授受的决策角色。


### 19.21 union 信用退场的完成态（并推翻"接收窗口保留"论）

用户追问"union 不应该给 1825 credit"后彻底收口：

1. **DPU UB 口发送信用解绑**（19.20 已做）——union 不再向 1825 的控制通道授信。
2. **union FlowControl = NONE**（本次）——union 不再作为接收方向 ASU 侧返信（入口
   27472 控制帧 → 0）；打标/调度不依赖 FC。
3. **VlPerNl 打标配置与 FC 类型解耦**（`nodeType=="SWITCH"` 判定，不再要求 CBFC）——
   FC=NONE 后 per-NL 打标继续工作（u5: 10907/11038 marks 带归因列）。
4. **教训（未提交的实现）**：尝试同时解绑 union 出口发送信用（1825 授的接收窗口）
   → union VOQ 线速排空到 1825 的无界 pending → 积压不再停在 union → 打标退化为
   per-port 无归因。**回退**：union→1825 数据方向的接收窗口是打标语义的物理前提，
   必须保留（它是 1825 的授信，union 依旧只是被动方——不违反"union 无 credit 决策"）。

### 19.22 KV 窗口推送模式物理性关闭了 NL 连坐窗口（四象限复测终值）

union 纯化（FC=NONE）后复测 A/B 两臂（各 3 跑稳定）：

| 指标 | A 同 NL (victim=VL7) | B 隔离 NL (victim=VL4) |
|---|---|---|
| victim union 出口积压 | **0B（全程）** | 0B |
| victim 被误打 | **0** | 0 |
| 重流 own-driven marks | 10907 | 11038 |
| victim 完成时间 | 678µs | 678µs |
| 重流完成时间 | 2033µs | 2033µs |
| 丢包 | 0 | 0 |

**结论（推翻 19.18 的"84% 连坐"在 KV 架构下的形态）**：CBFC 时代 victim 被连坐的
前提是 union 入口信用断供制造的"整批驻留"（victim 几百 KB 与重流同队）。KV 窗口
推送下 ASU 无信用、按 1MB/流信用窗匀速推——victim 帧与重流帧**交错稀疏到达**，
union 出口只有重流驻留，victim 穿过即走（零积压、零打标）。**per-NL 聚合打标的
连坐窗口被 KV 推送模式物理性关闭**，与 NL 编排无关（A=B 完全一致）。

架构终态（用户定案对齐）：

- **1815e**：无 credit，按 1825 KV_CREDIT 窗口推送
- **union**：buffer + per-NL ECN 打标 + SP/DWRR——**无任何信用授受的决策角色**
  （入口无准入/无授信/无返信；出口被 1825 的接收窗口被动节流=积压停靠位置）
- **1825**：转换 + 请求队列/doorbell + KV 推送信用窗 + union→1825 数据接收窗口
- **RoCE**：PFC per-VL


### 19.23 终态性能基准 + 1825 队列压力测试

credit 退场终态（19.21-19.22）下的基准与压测（均 0 丢包）：

| 场景 | 数据量 | 结果 | 聚合吞吐 |
|---|---|---|---|
| 单 NPU 8x8MB | 64MB | 16384/16384 帧 | **189 Gbps（94.5% 线速）** |
| 双 NPU 四象限 A/B 臂 | 48/16MB | 全量 | 各瓶颈口 189 Gbps |
| 请求队列压测：256 WQE（每流 64 个排队） | 2GB | 524288/524288 帧 | **189 Gbps 持续** |
| 大 WQE 压测：8x32MB | 256MB | 65536/65536 帧 | 189 Gbps |

性能结论：credit 退场把 KV-push 从首版的 147G 提升到 **189G**（超 CTP pull 基线 182G），
增益来自删除 union/DPU 信用控制帧的链路开销与逐跳门控。长流水（256 WQE）不掉速。

队列安全结论：
1. **请求队列（1825）**：压测每流 63 排队 + 1 活跃（容量 4096 的 1.5%），0 丢。队列
   深度天然上界 = NPU 每 outstanding 读数（SQ 深度）；超限走计数丢包（"1825 KV
   request queue full"），配置上界需与 NPU SQ 深度匹配（§19.16 参数关系）。
2. **数据 pending（1825）**：无显式上限的 std::queue，但被 **KV 信用窗口隐式约束**：
   信用转发 RoCE 成功才回补 → 每流在飞（已发未转发）≤ 1MB 窗口 → 8 流 ≤ 8MB 总量。
   实测三种压力下 0 丢包；数学上界 = 流数 × PullWindowBytes。
3. **union VOQ**：FC=NONE 后只承载 KV 窗口突发的瞬态（打标观测到 p50 1.3MB 的批驻留，
   §19.22），无常驻拥塞。

即：**1825 的两个队列都打不爆**——请求队列被 doorbell 串行化+NPU SQ 深度约束（有计数
兜底），数据 pending 被 KV 信用窗口结构性封顶。


### 19.24 用户三问的验证结论 + KV 协议三 bug 修复

验证场景：ASU0 重流 4x8MB（VL6，持续拥塞 ~2ms）+ 三类 64KB 受害流各 32 个
（同 VL6 / 同 NL 兄弟 VL7 / 隔离 VL5，间隔 40µs），DWRR，KV-push 终态架构。

先修掉验证中暴露的三个 KV 协议 bug（都会污染结论）：

1. **早到 DONE 的错误完成**（NPU）：DONE 帧可比自己的尾部数据早到 1-8 帧（fabric 内
   某处小帧超前，未定位到具体队列）；原 DONE 分支无条件完成 → 21/100 任务"完成"时
   字节数不足、尾部数据到达后被去重 guard 挡住永不触发。修复：DONE 只在
   bytes>=expected 时才完成；**字节计数（DATA 路径）是权威完成语义**。
2. **ASU 共享信用池多任务并发泵**（controller）：同流 {dst,vl} 的 32 个 WQE 在信用
   到达时全部并发推送，与 1825 的每流单 WQE 串行（kvPushActive）不一致。修复：
   `m_kvFlowOrder` 每流 FIFO，只有队头任务泵，完成后退役下一个（PumpKvFlow）。
3. **每次 doorbell 全额授窗**（DPU）：32 次激活 × 1MB = 32MB 授信，破坏
   在飞<=窗口不变量。修复：`kvWindowOutstanding` 记账，doorbell 只补足到窗口。

修复后 100/100 完成、0 丢包，回归（单 NPU/四象限两臂）全过。

**三问判定（修复后的干净数据）**：

| 用户问题 | 判定 | 证据 |
|---|---|---|
| 1. RoCE 拥塞传不到 UBC | **成立（无显式信号）** | 拥塞时的唯一传播是每流信用回补变慢（隐式）；UBC 域内**无任何显式拥塞通知**——union 打标全程 0 次触发（积压停在 1825 的 per-flow pending，union 只有过路瞬态，per-NL 打标成为死代码） |
| 2. UBC 堵住时会错误打标 | **终态架构下不再复现** | 持续拥塞 2ms 下 union 出口积压从未过 Kmin（5120B）→ 0 marks → 0 误打。CBFC 时代的 84% 连坐是积压停在 union 时的病；KV 窗口模式把积压挪到 1825 per-flow pending 后结构性消失 |
| 3. VL 级控制产生受害流 | **该负载下不再复现** | 同 VL 受害流 p50=11µs ≈ 同 NL 9µs ≈ 隔离 9µs（n=32 全完成）：per-flow 信用窗 + per-flow pending 让受害流绕开了重流的窗口停顿；共享 VOQ 的 HOL 只剩 <2µs 瞬态 |

**推论（问题 1 是真缺口）**：拥塞观测点已随积压一起移到 1825（per-flow pending 深度 +
RoCE PFC 状态），但 1825 不向外发任何显式拥塞信号——ASU 只能"不知道为什么地停在窗口"。
若未来需要自适应行为（区分暂态窗口摊销 vs 下游拥塞），应在 1825 的 KV_CREDIT 上加
拥塞标志位（或独立信号帧），让源头能感知并主动让速。这是下一层网关模型的自然演进点。


### 19.25 1825 模型按用户定案重构：per-VL 请求队列 + doorbell=整个 WQE + 有界接收缓冲

用户定案（取代 19.17 以来的 per-flow 信用窗模型——那是从方案1 的 DpuFlowKey 继承的
实现选择，非硬件事实）：
- **请求队列 per-VL**（NPU 的读写请求在 1825 上按 VL 排队）
- **doorbell 一个请求 = 允许 1815e 推完整个请求**（WQE 级，无中间节拍）
- 1825 接收缓冲必须 ≥ 能吃下整个 WQE，否则溢出

重构实现：
- `KvVlState`（per-VL）：`requests`（请求队列）、`pending`（接收缓冲：已到未发 RoCE）、
  `reservedBytes`（已 doorbell 未转发完的 WQE 字节）
- `TryKvDoorbell(vl)`：**准入门控**——只有 `reserved + WQE.length <= KvRxBuffersBytes`
  才放行 doorbell，放行即预留整个 WQE 长度；并发 WQE 数 = 缓冲 / WQE 大小
- `TrySendKv(vl)`：per-VL FIFO 转发到 RoCE 出口，转发成功释放预留 → 再尝试 doorbell
- **KV_CREDIT 信用窗整体删除**：1815e 收到请求后直接线速推完整个 WQE，无 per-flow
  推送状态；doorbell 准入是唯一的积压控制点
- `KvRxBuffersBytes` 属性（默认 16MB/VL）

回归：单 NPU / 四象限两臂 / 验证 case 全部全量完成、0 丢包。

**三问在新模型下的判定（证据）**：

| 问题 | 判定 | 证据 |
|---|---|---|
| 1. RoCE 拥塞传不到 UBC | **结构性解决**：RoCE 停 → 预留不释放 → 不再 doorbell → 请求在 per-VL 队列等；1825 永不要求 union 运送自己装不下的量。仍无显式信号（源头只是收不到 doorbell） | 1825 RoCE 出口峰值仅 4–60KB |
| 2. UBC 堵住会错误打标 | **不成立**：union 从不积压（预留保证 1825 总能收）→ 0 marks | node4/5 无 mark 文件 |
| 3. VL 级控制产生受害流 | **真实重现，但来源不是请求队列**：同 VL / 同 NL / 隔离三类受害流 E2E **完全相同**（p50 均 237µs，原信用窗模型 9µs），因为 HOL 发生在 **node8→NPU 的共享出口队列**（单口 200G 跨 VL FIFO），被整个 WQE 的 8MB 突发填满（VOQ 峰值 5.4MB），任何 VL 的小流都排在后面 | node8 p4 VOQ 峰值 5.4MB；受害 64KB 排 237µs |

**结论**：doorbell=整 WQE 模型下，1825 自身的积压被预留门控精确约束（问题 1/2 消失），
但代价是把突发整个推到 RoCE 侧——受害流问题从 1825 转移到了 RoCE 交换机的共享
出口，且与 VL 编排无关（跨 VL）。缓解只能在 RoCE 侧：出口 per-VL 调度（SP 让控制/小
流量 VL 优先）或限制 WQE 突发（回到某种节拍，与定案 1 冲突）。


### 19.26 问题三的干净分离：跨 VL 零影响，同 VL 的 per-VL 队列 HOL 是本体

19.25 里"三类受害流都 237µs"混进了一个伪影。SSD 延迟归零后（`UbSsd::ReadLatency=0`，
16MB/VL 缓冲，DWRR，重流 4x8MB VL6 持续 ~1.7ms）：

| 受害流（64KB×32，间隔 40µs） | E2E p50 / p90 | 结论 |
|---|---|---|
| VL5 隔离 | 10 / 10µs | 与重流共存零影响 |
| VL7（同 NL） | 10 / 10µs | 同上 |
| **同 VL6** | **280 / 731µs** | **真实受害**：per-VL 请求队列 HOL |

伪影来源：KV 路径每个 WQE 走 `UbSsd::SubmitRead`，64KB 小读也收整 50µs 首访延迟且
ASU 内串行 → 32 个间隔 40µs 的受害请求在 SSD 队列排队，E2E 随序号线性增长到 237µs。
这与网络无关（隔离 VL 的受害流在 SSD=0 时 10µs 即证明）。**后续 KV 实验必须把
SSD 延迟当独立变量**。

**问题三的真正机理（per-VL 请求队列 + doorbell=整 WQE 的必然结果）**：
VL6 上重流的 8MB WQE 占满预留（缓冲 16MB → 两个并发），同 VL 的小请求必须等到
`reserved + 64KB <= 16MB` 才被 doorbell → 排在整 WQE 后面。缓冲 8MB 时更严重
（1703µs：只容一个 WQE，小请求等它整个推完）。

**SP 出口调度不能解**：把受害流提到 VL1 + SP 调度，p50 仅 232µs（node8 出口里已排队
的重流帧不可抢占），且低优先级 VL7 被压到 973µs。出口调度只能影响"新到帧"的顺序，
救不了"排在门外"的请求。

**真正的解只能在 1825 的请求队列**（积压门控所在）：
1. 请求队列内按长度优先（短 WQE 插队）——小请求先 doorbell，预留 64KB 几乎总能满足
2. 或 per-VL 队列内保留小请求配额（类似 RoCE 的 reserved/scheduling per priority）
3. 或缓冲预留按请求长度分级（大 WQE 限并发，小 WQE 不受限）


### 19.27 RoCE 交换机缓冲"降到正常值"实验：PFC 真正启用后系统挂死

用户要求把 RoCE 交换机（node8）的缓冲降到正常值看效果。实验揭示的事实链：

**先修一个隐藏 bug**：19.21 把 union 设成 FC=NONE 时用的是 `nodeType == "SWITCH"`，
而 node8 也是 SWITCH 节点——于是 **RoCE 交换机被错误地设成了 NONE，PFC 被整体关掉**。
这就是 19.25/19.26 里 node8 能堆到 48.5MB 而零 pause 的真正原因——不是 PFC 触发条件不对，
是它根本没在跑。修复：NONE 只给 node.csv 里没写 PFC 类型的 SWITCH（即 union）。

**PFC 真正启用后的实测（8x8MB incast，缓冲仍为默认 12.5MB）**：
node8 从 t≈194µs 起向网关发 PFC pause（VL1/VL7 轮流 pause/resume，共 34 帧），
网关遵守 pause 停止转发 → 1825 接收缓冲填满 → 预留不释放 → 停 doorbell。**反压链
确实通了**——RoCE 拥塞第一次真正传导到了 1825 和源头。但系统**在完成 30–94% 时挂死**
（多次运行结果不一：7439 / 15294 / 5221 / 16384 帧），event loop 空转到 475ms。

挂死的机理：node8 的 PFC resume 评估是**事件驱动**的（`OnIngressEnqueued/Released` →
`CheckPfcThreshold`），只在有包进出 ingress 时才重新决策。一旦网关被 pause、node8
的 ingress 排空，就没有事件再触发评估；若此刻某个 VL 的 `shared_bytes` 仍停在 xoff 与
xon 之间（`resume = !pause && shared <= xon`），它既不 pause 也不 resume，网关就永远
停在 pause 态。KV 协议又没有重传/超时，整个流水线永久停摆。最后一次 resume 在
t≈3357µs 发出，但网关 Tx 已在 2290–2563µs 停止，之后不再恢复。

**这证实了用户最初的三个判断**：① RoCE 拥塞传不到 UBC——现在能传了，但传过去之后
系统无法自愈；② 没有自适应速率，源头只能"停"不能"让"；③ 没有重传，任何一段停住
都是永久的。model 1（doorbell=整 WQE、无节拍、无重传）在 PFC 真正工作的 RoCE
缓冲下**不能自稳**——这是架构级的结论，不是 bug。

**工作区状态**：union-scope 修复保留（正确性优先）；该 case 在 PFC 启用下会挂死，
这是待解决的核心问题，不是可以回滚掩盖的。

### 19.28 PFC 反压 + 方案 1 + 1815e 请求队列：从挂死到多 NPU 可稳

**挂死根因**（接 19.27）：`TrySendKv` 只 kick 多口批次的最后一个口，另一个口闲置但 egress
队列积着 126 帧。修复为逐口 kick；另加 `OnPfcResume` 钩子；默认 `HonorRocePfcPause=false`
（1825 收到 PFC 不调速，除非开 PFC 反压模式）。

**用户定案的两条链路**（均已实现，见 `UB_KV_PFC_BP` / `UB_KV_CC` 全局开关与 gen_case 旗标）：

| 链路 | 机理 |
|---|---|
| PFC 反压 `--kv-pfc-bp` | 1825 停该 VL 在该 RoCE 口的发送 + 停该 QP 的 doorbell（按 QP 预测 RoCE 口）；ASU/union 保留 CBFC；union→1825 每 (口, VL) 授信 8MB；1825 转发后回 CBFC。此模式默认关 NPU 重读 |
| 方案 1 `--kv-cc` | NPU 收 FECN 发 CNP → 1825 per-QP 字节 credit AIMD → CQE 捎带 → 1815e 调速；QP 身份 = (请求方 NPU, QPN)，1825/ASU 两侧一致 |

**KV 路由修正**：请求必须携带 dstPort（ASU 口 0/1），否则 3 个 ASU 被哈希到同一网关。

**多 NPU 基准**（4 ASU / 2 union / 2 网关，1MB×每 QP 16 WQE，全部完成，零丢包）：

| 模式 | 4 NPU / 800G | 8 NPU / 1600G |
|---|---|---|
| 全关 | 404G (51%) | 954G (60%) |
| 仅方案 1 | 556G (69%) | 941G (59%) |
| 仅 PFC 反压 | 556G (70%) | 839G (52%) |
| 方案 1 + PFC 反压 | 549G (69%) | 806G (50%) |
| PFC 反压 + 按 NPU 分 VL + DWRR + headroom | 728G (91%) | 1263G (79%) |

**1815e 请求队列（基础版）**（`UB_KV_ASU_QUEUE` / `--kv-asu-queue`）：信用按字节计，node 信用
（`KvNodeCreditBytes`，默认 2MB）和全局信用（`KvBigCreditBytes`，默认 8MB）都是固定参数。每个请求方
node 一条 FIFO 链，所有大 IO 另共享一条全局链：
- 小 IO（< `KvBigIoThresholdBytes` 128KB）到达：node 信用够 → 扣整长度、直接读；不够 → 入 node 链。
- 大 IO 到达：node 信用和全局信用都够 → 双扣整长度、直接读；任一不够 → 入 node 链（不扣）。
- 大 IO 从 node 链出队：node 够且全局够 → 双扣、读；node 够、全局不够 → 扣 node、转到全局链；
  node 不够 → 留在 node 链。全局链上的大 IO 等全局信用够时扣全局、读。
- **信用在 1815e 发出数据时归还**：每发出一个 4KB 帧还 4KB（大 IO 同时还 node 和全局），信用只覆盖
  "已读出 SSD、还没发出去"的数据；发出去后的在飞量由 CBFC/PFC 和 1825 自己的预留兜着。
- 信用更新触发出队，另有 10µs 周期检查兜底。基础版 1825 不发 `KV_CREDIT`（见下面方案 1）。

注：早先一版把信用回授点放在 1825 转发到 RoCE 时（逐帧、攒批回传），1MB 多 NPU 下比不开队列低
2–3%（node 1–4MB × 全局 8–16MB 都一样，与额度无关）——PFC 暂停期间 1825 不转发、信用不回，1815e
只能停；改到 1815e 发出时归还后差距消失。

**队列模式挂死根因**（8 NPU，固定在 349/1024 停摆）：CBFC 端点 sink 漏了 KV 帧。
`UbSwitch::HandleKvPacket` 的本地交付分支没有像 CTP/LDST sink 那样调用 `OnIngressEnqueued`，
ASU 收到 READ_REQ / KV_CREDIT 后**从不回授接收信用**。union→ASU 方向的初始信用 6553 格
（1MB，每小帧 1 格）只能单向消耗：非队列模式每口只收 ~128 个 READ_REQ 永远碰不到上限；
队列模式每个 IO 带十几个信用帧，约 350 个 IO 后 union 对 ASU `BLOCK`，信用帧积压在 union，
各 ASU 恰有一个池失联 504K → 全线停摆。修复：sink 分支补 `OnIngressEnqueued`，信用经捎带
回到 union。

**信用帧批量（历史，现已不逐帧回传）**：曾出现"通道一空即冲刷"逐帧执行导致 89888 数据帧对应
48248 个信用帧；改为攒批 + 2µs 冲刷后降到每 ~15 个数据帧一个。基础版改为 1815e 本地归还后，
1825 不再逐帧回传信用。

**基础版基准**（8 NPU，零丢包，node 2MB / 全局 8MB；括号内为不开队列只开 PFC 反压）：

| 负载 | 基础版 |
|---|---|
| 1MB | 846G (53%)（839G, 52%） |
| 1MB + 按 NPU 分 VL + DWRR | 1268G (79%)（1263G, 79%） |
| 96KB | 1184G (74%)（962G, 60%） |
| 64KB | 1050G (66%)（1050G, 66%） |
| 8KB | 1262G (79%)（1262G, 79%） |

4 NPU 1MB：559G (70%)（556G）；单 NPU 197G。大小 IO 交替挂同一 node 链（1MB/64KB）512/512 完成。

**方案 1（per-QP，`--kv-cc`，隐含请求队列）**：基础版里"node"全部换成 QP（请求方 NPU + QPN，一个 QP 只对
一个 ASU）：每个 QP 一份信用（初值 `KvChainCreditBytes` 2MB）、一条链；大 IO 仍另过全局信用和全局链。
1825 不再卡 doorbell，旧的 AIMD（CNP 减半、55µs 加 128KB）已删，改为：
- **缩**：NPU 收到 FECN 回 CNP 给 1825；1825 把该 QP 在最近窗口（`KvCnpWindow` 50µs）内转发到 RoCE 的
  字节数 × `KvCnpFactor`（1.0）作为新 credit（下限取该 QP 最长的 WQE），用 `KV_CREDIT` 发给 1815e；
  1815e 改总额，在跑的 IO 照旧占着，触发出队。
- **涨**：该 QP 超过 `KvGrowQuiet`（50µs）没收到 CNP，之后它的每个 CQE 被 1825 打标；1815e 每收到一个
  打标的 CQE 把该 QP 信用 +`KvCreditGrowBytes`（128KB），上限为初值 2MB。

实测（bp 模式，零丢包）：1MB 时每个 QP 在 50µs 内的转发量中位只有 480KB（0–1132KB），低于 1 个 WQE，
下限生效——每次 CNP 都把信用设到 1MB，之后每个安静 CQE 涨 128KB 回到 2MB；所以 1MB 下方案 1 等价于
"每个 QP 最多 1–2 个 WQE 在飞"，对吞吐几乎无影响（8 NPU 848G vs 基础版 846G；4 NPU 576G vs 559G；
分 VL 1259G vs 1268G）。96KB 小 IO 时窗口值生效（转发量中位 192KB，信用在 96K–600K 间浮动），
吞吐 1092G 比基础版 1184G 低 8%——这是拥塞信号下主动收缩在飞量的代价。大小 IO 交替挂同一 QP 链
512/512 完成。非 bp（有损）模式下方案 1 有大量丢包和重读（1MB 单 NPU 199193 帧丢包，36Gbps），
有损模式不是当前重点。

**1825 RoCE 出口模型真实化**：原模型把出口队列做成调度器之后的 512KB FIFO，`TrySendKv` 哪个 VL 先到就
填满哪个，端口发送循环不看 PFC——收到 PAUSE 后 FIFO 里的帧照发（探针：node8 的 VOQ 在 PAUSE 后 10µs 内
从 23 帧涨到 131 帧，≈512KB 的单 VL 尾巴），node8 的暂停因此拖到中位 16µs、最长 85µs。真实硬件里调度器
直接跳过被暂停的优先级，漏出的只有 MAC FIFO 的几帧 + 反应延迟（400G 下约 50KB）。改为：`UbSwitch` 加
`OnEgressQueueDrained` 钩子，1825 在端口队列排空时按 VL **逐帧轮转**从 lane 补帧，端口队列只留 2 帧
（`RoceEgressBytes`）。改后暂停变为中位 1.39µs、最长 3.74µs、次数 11715（尾巴消失，抖动显露），但吞吐
不变：分 VL 8 NPU 1261G (79%)、4 NPU 760G (95%)、单 NPU 197G，共享 VL 811G (51%，比原模型低 4%——
原来的尾巴起了平滑作用)。node8 的 AlphaShift 3–6、滞回 32–128KB 在新模型下全是 1263–1270G，一条平线。

**结论：79% 是零余量系统的结构性损耗**。分 VL 后每个 sink 恰好由 4 条 50G 的 lane 喂满 200G，入流均值 =
出口速率（零漂移），队列在"空"（出口空闲）和"xoff"（暂停）两道墙之间随机游走，撞墙时间与两墙距离无关。
单修过冲（把暂存帧抽回 lane）只会把暂停碎成 10 倍、吞吐掉到 1140G；1825 出口按 VL 限速到 50G 掉到 968G
（被暂停过的 sink 追不回）。要突破只能给系统留余量（任一级不过载）、降低 incast 比、或让负载不是 t=0 全打。

**SSD 模型真实化**（`UbSsd` 重写）：原来是把 5 块盘合成一个串行服务器（带宽相乘、常数延迟），且所有实验
延迟设 0。现在每个 1815e 挂 `SsdCount`(5) 块盘，请求按 taskId 落盘、每盘一个 FIFO；每盘 `LanesPerSsd`(16)
条并行通道承担访问延迟（每次抽对数正态随机延迟，中位 `ReadLatency` 80µs、`LatencySigma` 0.6 即 p99≈3.3×），
再用盘自己的带宽服务器（12GB/s）串行传出——小 IO 受通道/延迟限制、大 IO 受带宽限制，两个阶段都排队，
利用率越高尾部越大。新增 `SsdTrace_node_*.csv`（每请求的 SSD 逗留时长与到达时队列深度，`UB_SSD_TRACE_ENABLE`）。

压力→尾延迟验证（8 NPU 分 VL，1MB，每 ASU 读 256MB）：

| 每 ASU 盘数 | 吞吐 | SSD 逗留 p50 / p99 / max | 到达深度 p50 / max |
|---|---|---|---|
| 1 NPU, 5 盘（极低压力） | 191G | 176 / 338 / 390µs | 0 / 1 |
| 5 盘 | 1204G (75%) | 290 / 606 / 799µs | 2 / 8 |
| 4 盘 | 1054G (66%) | 352 / 832 / 1028µs | 3 / 11 |
| 3 盘 | 952G (60%) | 443 / 753 / 840µs | 4 / 9 |
| 2 盘（饱和） | 692G (43%) | 661 / 1168 / 1293µs | 7 / 14 |

**真实 SSD 下 credit 开始起作用**（之前延迟 0 时 credit 从不是约束）：

| credit 设定 | 吞吐 | SSD 逗留 p50 / p99 |
|---|---|---|
| 全局 8MB（默认） | 974G (61%)，SSD 到达深度 p50=1（喂不饱） | 219 / 522µs |
| 全局 16 / 32 / 64MB | 1204G (75%)，饱和 | 290 / 606µs |
| 全局 32M + 链 1MB | 914G (57%) | 216 / 542µs |
| 全局 32M + 链 4MB | 1195G (75%) | 419 / 753µs |
| 全局 32M + 链 16MB | 1137G (71%)（太深，SSD 排队反噬） | 416 / 798µs |
| 方案 1，全局 32M | 1185G (74%) | 286 / 753µs |
| 方案 1，全局 8M | 1001G (63%) | 208 / 507µs |
| 对照：延迟 0，全局 8M | 1254G (78%) | — |

结论：credit 太小 SSD 队列深度不够（8MB 时吞吐掉 19%），太大 SSD 排队加深、尾延迟上升还略掉吞吐；
最优在全局 16–32MB、链 2MB。SSD 本身在 60% 利用率下让吞吐从 78% 降到 75%。默认 `--kv-big-credit 8MB`
偏小，建议 32MB。

**方案 1 在真实 SSD 下"更差"是参数失配，不是粒度问题**：每个 NPU 在每个 ASU 口只有 1 个 QP，per-QP 链与
node 链结构相同，方案 1 与基础版的唯一差别是 CNP 收缩。原参数下限 1 个 WQE、窗口 50µs，在有 SSD 延迟时
不成立：一个 QP 要满速必须有两个 IO 重叠（一个在 SSD 里读 80µs+83µs，一个在推 331µs），只剩 1 个时流水线
串行，只有线速的 60%；窗口 50µs 又短于往返（SSD 80µs + 推 + 信用回传 + 排队），每次 CNP 都把窗口压到 BDP
以下。延迟为 0 时往返 ≈ 30µs、读写几乎不占时间，所以此前完全看不出来。校准后（`KvCnpFloorWqes` 2、
`KvCnpWindow` 400µs，已改为默认）：

| 场景（真实 SSD，全局 credit 32MB） | 基础版 | 方案 1 原参数 | 方案 1 校准后 |
|---|---|---|---|
| 1MB，1 NPU | 191G | 182G | 192G |
| 1MB，8 NPU 分 VL | 1204G | 1185G | 1189G |
| 96KB，8 NPU 分 VL | 1181G | 1070G | 1210G |
| 64KB，8 NPU 分 VL | 1114G | 1013G | 1183G |
| 1MB，8 NPU 共享 VL | 779G | 716G | 727G（共享 VL 本身抖动 ±8%） |

**NPU-ASU 间多 QP**（`--kv-qps-per-port N`，每（ASU 口， 优先级）N 个 QP，请求发给在飞 WQE 最少的 QP；
当前负载走 2 个 ASU 口，N=2 即每对 4 个 QP；QPN 已加进路由哈希 `sport`，不同 QP 可走不同链路，与 RoCE 一致）。
QP 数的作用完全取决于**每 QP 的在飞深度**：
- 链 credit 2MB（默认）：每 QP 可同时挂 21 个 96KB 或 2 个 1MB，没有 per-QP 瓶颈 → QP 数对吞吐无影响
  （1MB 8 NPU 分 VL：2QP 1204G、4QP 1191G、8QP ~1180G）。
- 每 QP 只允许 1 个 IO 在飞（链 credit = 1 个 IO，即真实 per-QP credit = 1 WQE 的情形）：

| 8 NPU 分 VL | 2QP | 4QP | 8QP | 16QP |
|---|---|---|---|---|
| 96KB | 301G (19%) | 506G (32%) | 782G (49%) | 1102G (69%) |
| 64KB | 200G (12%) | 326G (20%) | 527G (33%) | 802G (50%) |
| 1MB | — | 1130G (71%) | 1123G (70%) | 1075G (67%) |

  小 IO 下吞吐随 QP 数近似线性增长（每 QP 每 RTT 只出一个 IO，要到 16 个 QP 才接近网络天花板），
  端到端 p50 从 10.4ms 降到 2.7ms；1MB 下 4 个 QP 就够了，再多只增加 SSD 排队。
- 路径分集是双刃剑：QP 少时随机哈希会把 QP 不均匀地撒到网关的两个 RoCE 口（如 5/3），过载的 lane 被
  PFC 暂停——分 VL 下 4QP −7%、共享 VL 下 +5%。真实 1825 若按轮转把 QP 分到口上可避免。

**1815e 结构按硬件修正后，细粒度的收益显现了**。此前模型是"整 WQE 一次读 SSD、以 4KB 帧进 VL 队列、
帧级交错发出"；真实 1815e 是 **WQE 拆成 4KB 读 SSD → 内存里合并成大 IO → 整个 IO 进 VL 队列 → 被服务时连续
发完**。已改：`KvSsdReadUnitBytes`（4KB，一个 IO 的所有 4KB 读一次性下发，到齐后 `StartKvPush`）、
`KvEgressIoBurstBytes`（2MB，ASU 口每 VL 的 DWRR quantum，整 IO 连续发出）、SSD 通道数默认 256（4KB 读要靠
并行度才够到盘带宽）。另一个修正：链 credit 小于一个 WQE 时大 IO 永远开不了，现在至少放行 1 个。

同等总预算下 node 链 vs per-QP 链（每 node 每 ASU 的链信用之和相同；4QP；混合 1MB/8KB）：

| | node 链 2MB | per-QP 链 4×512KB | node 链 8MB | per-QP 链 4×2MB |
|---|---|---|---|---|
| 匀速 64%：8KB p50 / p99 | **970 / 1400µs** | **144 / 455µs** | 167 / 449µs | 159 / 448µs |
| 匀速 64%：1MB p50 / p99 | 1806 / 3126µs | 1240 / 1878µs | 1459 / 2145µs | 1459 / 2146µs |
| 匀速 64%：吞吐 | 720G | 781G | 781G | 781G |
| 饱和 1MB：吞吐 | 727G (45%) | 781G (49%) | 994G (62%) | 1001G (63%) |

注意上表的 2MB 对 4×512KB 并非等预算：512KB 的链会被 clamp 到 1MB（一个 WQE 的下限），4 条链实际是 4MB。
真正等预算（每 node 每 ASU 实际 4MB）见下面 (B) 之后的结果。

注意：饱和 1MB 下所有变体都从 ~1200G 掉到 ~1000G——4KB 读让 SSD 成为新的限制（每 ASU 256MB = 65536 个 4KB
读，通道 256/盘）。通道数、4KB 延迟这两个 SSD 参数现在直接决定性能，需要真实值。

**信用改为子 IO 级（用户定案）**：每个 4KB 子 IO 下发时扣、SSD 读完即还（不再等数据发出）；合并后的大 IO
进 VL 队列不占信用。大 IO 出链的门槛不变（链信用与全局信用都要 ≥ 整长度），但扣下的信用随 4KB 读完成逐个
归还。**CQE 方向修正**：CQE 由 1815e 在发完一个 IO 的数据后发给 NPU（取代原 DONE 帧；NPU 收到 CQE 时数据
未齐则按丢包处理），NPU 不再发 CQE；方案 1 的"涨"改为 1815e 本地在发送完成且距上次收缩超过 `KvGrowQuiet`
时 +128KB。修了一个由此引入的 bug：涨的上限取了配置的链 credit（512KB），把 clamp 到 1MB 的链反而压回 512K，
队头 1MB 的 IO 永远开不了（饱和下 per-QP 链掉到 448G）；现在涨不低于当前总额、出队时也 clamp。

等预算（每 node 每 ASU 实际 4MB）、4QP、混合 1MB/8KB、真实 1815e 结构、真实 SSD：

| | node 链 4MB | per-QP 链 4×1MB |
|---|---|---|
| 匀速 64%：吞吐 | 781G | 781G |
| 匀速 64%：1MB p50 / p99 | 1451 / 2140µs | 1240 / 1878µs |
| 匀速 64%：8KB p50 / p99 | 170 / 448µs | 144 / 455µs |
| 饱和 1MB：吞吐 | 998G (62%) | 1005G (63%) |

结论（修正）：**同等预算下 per-QP 链的收益是延迟低 12–15%，吞吐相同**；之前"6–7 倍"是预算不等造成的。
真正决定性能的是每 node 每 ASU 的在飞 IO 数：node 链 2MB（2 个 IO）在 4KB 拆读下跟不上——匀速 64% 只有
707G、饱和 719G，8KB p50 514µs；4MB 时 781G / 998G。per-QP 链的每链下限 1 个 WQE，4 个 QP 天然就是 4 个 IO
在飞，这是它在紧预算下看起来更好的原因。

**方案 1 的信用更新改为随 rc_roce_cqe（用户定案）**：1825 每完成一个 4KB RDMA（RC）消息，就向 1815e 回一个
rc_roce_cqe（`KV_CREDIT` 帧，带 QPN 与请求方）；1825 自己算 QP 信用——CNP 时 `max(该 QP 最近 400µs 转发量,
KvCnpFloorWqes × WQE)`，之后每 50µs 无 CNP 加 128KB 直到上限 `KvQpCreditCapBytes`（= 1815e 的链 credit）——
**只在信用变化时**把它放在下一个 rc_roce_cqe 里带回；1815e 收到后按"改总额、在跑的不动"套用，1815e 本地
不再自己涨。1815e 其余信用逻辑不变。结果与之前的方案 1 一致（等预算 4MB/node/ASU，4QP）：匀速 64% 下
per-QP 链 4×1MB 对 node 链 4MB：1MB p50 1243 vs 1459µs、8KB p50 138 vs 159µs、吞吐同为 781G；饱和 1016 vs 983G。

**饱和 1MB 吞吐为什么停在 ~1000G（62%）**：分解 NPU9 的 1MB IO（node 链 4MB）——等信用 3.8ms（积压）→
SSD 阶段 713µs（第一个 4KB 下发到最后一个读完）→ 合并后到 NPU 收完 310µs。ASU 口 80 个 100µs 桶里 18 个
全空（口空闲 22%），其余满线速；node8 PAUSE 从 ~1500 涨到 13076。原因是 **4KB 拆读后的合并尾部**：一个 IO
要等它 256 个 4KB 读里最慢的那个回来才能进 VL 队列，读延迟是对数正态（σ=0.6，p99≈3.3× 中位），合并时间
因此极不均匀 → IO 成 bunch 到达 → 口一阵空闲一阵 1MB 突发 → PFC 暂停放大。验证：σ=0.1 → 1141G (71%)，
σ=0.3 → 1120G (70%)，σ=0.6 → 983G；延迟 0 → 1168G (73%)。其他因素都不是：SSD 通道 512/1024/2048 结果
完全相同（在飞数由 credit 决定，通道没满）；帧级交错出口 990G（与整 IO 连续发相同）；链 credit 8MB 1000G，
2MB 736G（在飞太少 SSD 喂不饱）。所以现在吞吐由两道天花板决定：node8 零余量 PFC（平滑输入 ~79%，1MB 突发
~73%）和 SSD 4KB 读延迟的方差（再压到 62%）；1815e 的信用/队列逻辑决定的是延迟和 SSD 深度，不是这两道。
可能的出路口：让 VL 队列按子块（如 64KB）接纳已读完的部分而不是等整个 IO 合并完（需要用户确认硬件是否允许），
或降低 SSD 读延迟方差。

**规模放大：16 ASU（32 口）打 8 NPU**（每 ASU 2 口接 2 个 24 口 union，每 union 8×400G 进网关，node8 16 口进
8 NPU；每 NPU 64 个 QP；ASU 侧 offered 800G 对 200G；负载 16 WQE × 16 ASU = 每 NPU 256 个 IO）。结果比 4 ASU
好得多：

| 16 ASU，饱和 | 吞吐 | SSD 逗留 p50 / p99 |
|---|---|---|
| 8 NPU 分 VL，不开队列 | 1425G (89%) | 450 / **4756µs** |
| 8 NPU 分 VL，node 链 4MB | **1442G (90%)** | 448 / **952µs** |
| 8 NPU 分 VL，per-QP 链 4×1MB | 1375G (86%) | 453 / 975µs |
| 8 NPU 共享 VL，node 链 4MB | 1029G (64%) | 417 / 922µs |
| 8 NPU 分 VL，96KB | 1520G (95%) | 347 / 880µs |
| 4 NPU 分 VL | 750G (94%) | — |
| 1 NPU | 194G (97%) | — |

为什么 4 ASU 是 62% 而 16 ASU 是 90%：① SSD 聚合 IOPS 变 4 倍，合并尾部的排队明显变短（逗留 p50 448 vs 647µs）；
② 每个 sink 由 16 条 12.5G 的 lane 喂（4 ASU 时是 4 条 50G），一次 PFC 暂停只切掉 1/16 的输入而不是 1/4，
且 16 路聚合更平滑，node8 零余量 PFC 的损耗随之缩小。VL 隔离在大规模下仍是主因（共享 VL 64% vs 90%）。
请求队列的收益依旧是 SSD 尾延迟（p99 952 vs 4756µs，5 倍），方案 1 在这个规模下 −5%。

**"并发更多吞吐更高"是假象，真正起作用的是 ASU 侧的余量**。受控实验（总容量都压到 1600G，1:1）：

| 拓扑 | 每 sink 的 lane | 吞吐 |
|---|---|---|
| 4 ASU × 200G（基线） | 4 × 50G | 983G (62%) |
| (a) 16 ASU × 50G，400G 链路，1:1 | 4 × 50G | 1113G (70%) |
| (b) 16 ASU × 50G，100G 链路，1:1 | 16 × 12.5G | 993G (62%) |
| (c) 16 ASU × 200G，100G 链路，ASU 侧 4:1 | 16 × 12.5G | 1411G (88%) |
| 16 ASU × 200G，400G 链路，ASU 侧 4:1 | 16 × 12.5G | 1442G (90%) |

拆解：ASU 侧从 8 个 200G 口换成 32 个 50G 口（总容量不变）62→70%，来自每 ASU 负载减半、合并尾部排队
变短；网关链路细化到 16 条 12.5G lane 没有收益反而 −8%（(b) 比 (a) 差——"暂停一条只丢 1/16"的猜想不成立，
慢链路上 1MB 突发持续更久）；70→90% 这一段全是 ASU 侧 4:1 过配带来的——ASU 口只跑 25% 负载，整 IO 突发和
合并尾部在到达零余量的 node8 之前就被稀释了。所以 16 ASU 拓扑的 90% 是真实的（那个拓扑确实有 4 倍余量），
但原因是过配而不是并发；等容量下更细的扇入只值 +13%。

**并行 incast 数扫描**（拓扑固定，改变同时被打的 sink 数；饱和 1MB；分 VL；node 链 4MB；4QP；真实 SSD；
真实 1815e 结构）：

| 并行 incast 数 | 4 ASU fabric（1600G）：带宽比 / 聚合 / 每 sink / fabric 利用率 | 16 ASU fabric（6400G）：带宽比 / 聚合 / 每 sink |
|---|---|---|
| 1 | 8:1 / 166G / 166G / 10% | 32:1 / 194G / 194G |
| 2 | 4:1 / 328G / 164G / 20% | 16:1 / 379G / 190G |
| 4 | 2:1 / 624G / 156G / 39% | 8:1 / 750G / 188G |
| 8 | 1:1 / 983G / 123G / 61% | 4:1 / 1442G / 180G |

并行 incast 越多，聚合越高、每个 sink 越低。每 sink 的下降幅度取决于 fabric 余量：4 ASU（最终 1:1）从 166G
掉到 123G（−26%），16 ASU（最终 4:1）只从 194G 掉到 180G（−7%）。单 sink 时 4 ASU 只有 166G（83%）而非
线速，是在飞 IO 数（4 ASU × 4MB credit）不够盖住 SSD 合并尾部；16 ASU 有 64 个 IO 在飞，194G。

**真实混跑场景**（4KB 30% / 32KB 30% / 256KB 25% / 1MB 15%，字节上 1MB 占 67%；每 NPU 256 个 IO 随机打散、
匀速 64%；8 NPU 分 VL；4QP；真实 SSD；真实 1815e 结构）：

| 4 ASU | 吞吐（offered 808G） | 4KB p50 / p99 | 32KB p50 / p99 | 256KB p50 / p99 | 1MB p50 / p99 |
|---|---|---|---|---|---|
| 不开队列 | 808G | 461 / 939µs | 471 / 1005 | 532 / 1026 | 725 / 1154 |
| node 链 4MB | 808G | 484 / 977 | 489 / 1022 | 531 / 1054 | 733 / 1123 |
| **per-QP 链 4×1MB** | **649G（跟不上）** | 460 / 1435 | 475 / 1554 | 532 / 1383 | **1122 / 3222** |
| node 链 8MB | 808G | 477 / 950 | 485 / 1009 | 538 / 1026 | 723 / 1155 |
| per-QP 链 4×2MB | 800G | 489 / 949 | 502 / 941 | 549 / 1000 | 750 / 1257 |

结论：混跑场景下 per-QP 链**更差**。原因是信用碎片化——1MB 的 IO 只能用自己 QP 那条链的信用，而那条链
的信用正被大量小 IO（85% 的 IO 小于 1MB）占着，大 IO 要等它们读完；node 链是一个共享池，大 IO 能用池里
任何空闲部分。紧预算下 per-QP 吞吐 −20%、1MB p99 3 倍；松预算下仍略差。小 IO 延迟各变体完全一样（信用在
SSD 读完即还，小 IO 在 node 链上并不被挡）。此前"1MB 75% + 8KB 25%"场景里 per-QP 的 12–15% 延迟收益，
在这个更真实的大小分布下不成立。**按这些结果，1815e 上按 node 建链 + 共享信用优于 per-QP 链。**

**方案 1 的收益出现在 QP 间拥塞不对称的场景（此前所有场景都是对称的，所以测不出）**。此前对比还有一处
方法错误：拿"per-QP 链 + 动态收缩"对比"node 链 + 静态信用"，把粒度和动态收缩混在一起。现已把两者拆成独立开关：
`KvChainGranularity`（node / qp，1815e 链粒度）、`KvCreditPerQp`（1825 算的信用按 node 还是按 QP）、`--kv-cc`
（有无动态收缩）。SSD 也改为按 IO 轮转服务（对结果几乎无影响，小 IO 的等待不在 SSD 的 FIFO）。

对称饱和混跑（offered 2×）的分解：静态 node 链 4MB 1042G；动态 node 粒度 1051G（动态收缩本身不伤吞吐）；
动态 node 粒度 + QP 链 4×1MB 873G（1MB 链的碎片化 −17%）；动态 QP 粒度 + QP 链 818G（再 −6%）。

不对称场景（共享 VL，60% 的 IO 打 ASU0 使其路径饱和，其余三个 ASU 轻载；混跑；总 offered 64%；8 NPU；4QP）：

| | 吞吐 | 热路径 p50 / p99 | 冷路径 p50 / p99 |
|---|---|---|---|
| 静态 node 链 4MB | 449G | 910 / 4635µs | 452 / 4260µs |
| 动态，node 粒度 | 508G (+13%) | 1002 / 4046 | 463 / 4062 |
| 动态，node 粒度信用 + QP 链 4×2MB | 563G (+25%) | 1084 / 3947 | 454 / 3769 |
| **动态，QP 粒度信用 + QP 链 4×2MB（完整方案 1）** | **570G (+27%)** | 1077 / 4107 | 460 / 4460 |

**但这个 +27% 在等预算下不成立**。把总信用配平（node 链 8MB 对 QP 链 4×2MB）后：

| 热点 60%、负载 64%、混跑 | 吞吐 | 热路径 p50 / p99 | 冷路径 p50 / p99 |
|---|---|---|---|
| node 链 4MB 静态 | 423G | 801 / 2594 | 433 / 1846 |
| node 链 8MB 静态（等总量） | 496G | 927 / 2386 | 436 / 1959 |
| QP 链 4×2MB 静态 | 491G | 923 / 2322 | 436 / 1976 |
| QP 链 4×2MB + 动态 node 粒度 | 503G | 966 / 2220 | 458 / 1986 |
| QP 链 4×2MB + 动态 QP 粒度（方案 1） | 490G | 923 / 2353 | 434 / 1944 |
| node 链 8MB + 动态 node 粒度 | 495G | 947 / 2495 | 424 / 2022 |
| 方案 1，信用可收缩（下限 1，窗口 100µs，涨 32KB） | 489G | 912 / 2298 | 436 / 1861 |

上表的 +16～27% 全部来自信用预算翻倍（4MB → 8MB），与链粒度、信用粒度、动态控制都无关。
系统扫描过的维度：热点程度 40/60/80%、总负载 40/64/90%、共享 VL 与分 VL、有损、突发（100µs on / 300µs off）、
每 ASU 4/8 个 QP、16 ASU、方案 1 参数（窗口 100/400/1000µs，涨 32–512KB，下限 1/2/4）。表面上方案 1 在
热点 ≥60% 时领先 +7～27%，但没有一个在等预算下成立：吞吐差异都在 ±2% 内，冷路径 p99 最多好 ~4%（噪声级）。
另外当"下限 = 初始信用"时信用永远不会收缩，方案 1 退化为静态 QP 链。

**结论**：在这个模型里没有找到方案 1（per-QP 链 + 1825 按 QP 调信用）在等预算下对吞吐有优势的场景。
对吞吐有效的杠杆只有三个：信用预算（在飞 IO 数）、VL 隔离、fabric 余量。

**SSD 模型按真实单盘数据拟合**（用户提供：4KB 随机读，QD32 → 2.824M IOPS、均值 89µs、p99 210µs；QD24 →
2.378M、79µs、169µs；QD 为每队列，盘上 8 队列，Little 定律反推在飞 256 / 192）。反推：访问级对数正态中位 73µs、
σ 0.36（QD24 → QD32 涨到 0.40，`LatencySigmaLoadDelta/From/To` = 0.04 / 192 / 256），共享带宽服务器 11.6GB/s
（4KB × 2.824M = 11.6GB/s，已顶到 PCIe 带宽）且服务时间带对数正态抖动（`BandwidthSigma` 1.0），通道 512（带宽先
到顶，不是通道）。均值 +10µs 来自带宽服务器 81%→97% 的排队，p99 +41µs 来自其指数型等待尾巴。Python 复刻
在 N=192/256 下拟合出 2.37–2.44M / p99 171 与 2.80–2.90M / p99 182–185（p99 略低于实测 210，差值由 σ 随负载
变宽补上）。此前模型的两个错误由此纠正：σ 0.6 过肥（p99/均值 3.3，真实 2.1–2.4）；256 通道使通道先于带宽饱和，
所以表现不出利用率敏感性（修正后的复刻显示 256 通道在 30–95% 利用率下 p99 是平的 ~320µs）。

拟合 SSD 下的关键场景（括号内为旧 SSD 的值）：

| 场景 | 吞吐 | 备注 |
|---|---|---|
| 饱和 1MB，4 ASU，8 NPU 分 VL，不开队列 | 1082G (68%)（984） | SSD 逗留 p99 4493µs |
| 同上，node 链 4MB / 8MB | 1118G (70%) / 1093G（983 / —） | SSD p99 773 / 1329µs |
| 混跑饱和 2×，node 链 4MB / 8MB / 方案 1 | 1189 / 1185 / 1183G（1042 / 1055 / 1069） | 4KB p50 644 / 755 / 755µs |
| 不对称热点 60%，node 链 4MB / 8MB / 方案 1 | 577 / 577 / 577G（423 / 496 / 490） | 冷路径 p50 197 / 210 / 205µs |
| 16 ASU 饱和 1MB，node 链 4MB | 1497G (94%)（1442） | |

结论变化：SSD 尾部变薄后，各处吞吐高 7–14%（合并尾部的 bunch 效应减弱）；**信用预算不再影响吞吐**（4MB =
8MB = 方案 1，预算少的小 IO 延迟反而更好）；方案 1 与 node 链在所有场景完全一致。请求队列的收益依旧是把
SSD 逗留 p99 压低 6 倍。合并尾部效应减弱后，node8 零余量 PFC 成为唯一的吞吐天花板（4 ASU 70%、16 ASU 94%）。

**全局信用也由 1825 算**（用户定案，`KvGlobalCreditDynamic`）：每个 1825 对每个 1815e 统计最近 400µs 内为它转发
出去的字节数（= 交换机侧实际放过去的带宽），`全局份额 = 最近转发量 ÷ 400µs × KvCreditTime`，下限为最长的 WQE；
变化时发 `KV_CREDIT`（`qpn = UB_KV_CREDIT_GLOBAL`，请求方字段 = 1825 的节点号）给 1815e；1815e 把各网关的
份额相加作为全局信用总额（`m_kvBigPerGateway`）。链信用静态 4MB、(B) 归还点不变，饱和 1MB 8 NPU 分 VL 4QP：

| 全局信用 | 吞吐 | SSD 逗留 p50 / p99 |
|---|---|---|
| 静态 8MB | 874G (55%) | 242 / 418µs |
| 静态 64MB | 1118G (70%) | 368 / 773µs |
| **动态 T=200 / 400 / 600 / 1000 / 2000µs** | 1092 / 1093 / 1086 / 1091 / 1102G (68–69%) | ~380 / ~800µs |

混跑饱和：动态 T=600 1186G（静态 1189）；不对称热点：573G（静态 577）。全局信用随实际放过去的带宽自整定到
~21MB（140G × 600µs × 2 网关），吞吐在最优静态值的 2–3% 以内，而且不会像静态 8MB 那样把 SSD 饿死（874G）——
价值在于免整定和鲁棒，不是吞吐。

**请求是 batch：按 batch 内每个 IO 挂链和计信用（用户定案）**：READ_REQ 头部带 batch 命令，一个大请求 = 32 × 72KB
（2.25MB），小请求 = 32 × 8KB（256KB）；1815e 把一个请求拆成 32 个 IO，**每个 IO 各自挂链、各自扣还信用、
各自合并推送**，最后一个 IO 发出后才回 CQE。实现：`KvBatchCount`（NPU 侧，写在 kvAddr[63:48]），
`m_kvBatchLeft` 跟踪 batch 内未发 IO；大小 IO 阈值改为 32KB（72KB 是大 IO，8KB 是小 IO）。 SSD 仍按 4KB 单元读、
合并按 IO、信用按字节。

饱和、交替 32×72KB / 32×8KB、每 NPU 256 个 batch、8 NPU 分 VL、4QP：

| 变体 | 吞吐 | ASU 口占用 | PAUSE | 大 batch p50 / p99 |
|---|---|---|---|---|
| 不开队列 | 1008G (63%) | 64% | 11699 | 6469 / 10798µs |
| node 链 1MB（14 个大 IO） | 906G (57%) | 57% | 5334 | 6648 / 11688 |
| node 链 4MB（56 个大 IO） | **1071G (67%)** | 68% | 16185 | 6063 / 10367 |
| node 链 8MB | 1057G (66%) | 67% | 16141 | 6095 / 10404 |
| 方案 1 QP 链 4×1MB | 1056G (66%) | 67% | 14927 | 6523 / 10447 |
| 8 ASU（2:1） | 1381G (86%) | 44% | **0** | 9125 / 15445 |
| 16 ASU（4:1） | 1458G (91%) | 23% | **0** | 16653 / 29096 |

按 IO 挂链后，队列变体不再被"整 batch 信用"拖累：node 链 4MB 从 939G 升到 1071G（+14%），方案 1 从 986G 升到
1056G，信用碎片化问题消失（一个 72KB IO 只需 72KB 信用）。但 1:1 的天花板没变（ASU 口仍只有 64–68% 占用，
空隙来自合并抖动的相位重叠），ASU 侧留余量仍是唯一能到 86–91% 且 PFC 零触发的办法。

**验证**：单 NPU 队列模式 128/128 零丢包；smoke `2nodes_single-tp` 正常；当前构建配置为
`--disable-tests`，test-runner 目标不存在，单元测试未跑。

### 19.29 19.28 的性能结论带着两个负载侧缺陷（更正）

19.28 里"node8 零余量 PFC 是唯一的吞吐天花板"和"PFC 阈值不改吞吐"两条结论，都是在下面第一个缺陷还在的
时候测的，以第 0 节为准。

**缺陷一：NPU 按任务表顺序发请求，ASU 被串行投入。** `traffic.csv` 里每个 NPU 的请求按 ASU 分组（ASU0 的
16 个在前），NPU 模型又按 taskId 顺序发出；1825 的请求队列对到达的请求有预留就立刻 doorbell。于是每个 VL
最先到的 16 个 WQE 全是 ASU0 的，占满 16MB 预留，ASU1–3 的请求要等 ASU0 的 WQE 转发过去才逐个放行。
表现是 ASU 口依次上线、依次下线：ASU0 端口 0 从 0.25ms 起 100%，ASU2、ASU3 到 0.75–1.0ms 才开始发。
前 50µs 到达各 ASU 口的 READ_REQ：ASU0 的两个口 126/124，其余六个口合计 6 个。

把请求顺序打散后，同样的机制下 1MB 饱和负载从 1118G (70%) 升到 1271G (79%)，batch 负载从 1006G (63%)
升到 1280G (80%)。正式修复是把 NPU 改成按 QP 组轮转发请求（第 0.4 节），请求均匀到达各 ASU 口，
启动段亏损从 1.12ms 降到 0.39ms。

**PFC 阈值的结论随之更正。** 在分组顺序下把阈值从 96KB 提到 1.5MB 没有效果（1120G 对 1118G），这就是
此前"阈值不改吞吐"的来源。请求顺序修正后，4 倍负载下阈值 1.5MB 让稳态 sink 占用从 95.0% 升到 97.3%，
PAUSE 从 60052 降到 30975，窗口从 88% 升到 91%；再大到 6MB 没有额外收益。

**稳态和窗口是两个口径。** 4 倍负载下按 250µs 分段：ASU 端口和 1825 的 RoCE 口在稳态都接近线速，窗口
平均值低是因为首尾两段——启动段约 0.4ms（首批 IO 等 SSD 合并），排空段 1–2ms（末批 IO 走完流水线）。
1 倍负载的窗口亏损 2.32ms 里启动段占 1.12ms、稳态占 0.32ms、排空段占 0.88ms。

**1825 两个 RoCE 口的负载由静态哈希决定。** 数据帧走哪个 RoCE 口由（ASU IP，NPU IP，QPN，VL，1825 IP）的
MurmurHash3 取模决定，每个 QP 固定。用 Python 复现这个哈希，QP 数为 2 时落到 1825 节点 6 两个 RoCE 口上的
QP 是 29/35，节点 7 是 40/24，和实测的饱和方向一致（节点 6 的口 3 满，节点 7 的口 2 满）。QP 少时一次哈希
就能让一个口超载 20% 以上，被超载口上的 QP 又不能挪到另一个口。

**缺陷二：QP 编号连续分配，1825 的按 QP 轮转退化成按 ASU 口逐个扫描。** 增加 QP 数时发现 16 QP 和
32 QP 反而更差（1170G、1231G），ASU 口在运行中间出现 1–2.5ms 的完全空闲。探针显示 1825 节点 7 挡住
doorbell 的原因全部是"预留满"，而放行顺序是 ASU3 → ASU0 → ASU1 → ASU2 各一轮。原因：每组 QP 的编号是
连续的一段（ASU0 端口 1 的 16 个 QP 是 33–48，ASU1 的是 97–112），每个 QP 又只带一个请求，1825 按 QPN
顺序轮转就成了按组顺序扫描。修复为 QP 按请求逐个创建，编号在各组之间交错；修复后各 ASU 口的 READ_REQ
均匀到达。

QP 数扫描（1MB 饱和，1 倍负载，修复后）：

| 每 NPU 对每个（ASU，端口）的 QP 数 | 窗口吞吐 | 稳态 sink 占用 | 1825 节点 6 RoCE 口 2/3 | 1825 节点 7 RoCE 口 2/3 |
|---|---|---|---|---|
| 2 | 1258G (79%) | 92.3% | 80% / 100% | 97% / 93% |
| 4 | 1303G (81%) | 93.3% | 87% / 95% | 91% / 100% |
| 8 | 1345G (84%) | 94.4% | 90% / 98% | 95% / 94% |
| 16 | 1384G (87%) | 93.6% | 86% / 98% | 92% / 98% |
| 16 + PFC 阈值 1.5MB | 1357G (85%) | 93.4% | 90% / 98% | 85% / 100% |

**两段式 incast（先大 IO 后小 IO）。** 每个 NPU 对每个 ASU 端口先发 8 个 1MB，全部完成后发 128 个 64KB
（`--incast-phases "1MBx8,64KBx128"`，总字节与 16 个 1MB 相同）。1 倍负载下 16 QP 为 1305G (82%)，
比纯 1MB 的 1384G 低，小 IO 阶段本身只有约 90% 稳态；4 倍负载（每 NPU 4 个这样的 incast 并行）为
1436G (90%)，与纯 1MB 的 1440G 相当。

**工具变更。** `gen_case.py` 新增 `--headroom-bytes`（默认 NPU 数 × 1MiB；此前实验靠临时脚本补成 8MB，
2MB 时基线丢 2567 个包、44 个 IO 完不成）、`--shuffle-seed`、`--pfc-alpha-shift`、`--incast-phases`、
`--incast-count`；NPU 侧新增按 QP 组轮转发请求和 QP 按请求逐个创建。

**验证**：重建零报错；smoke `2nodes_single-tp` 零丢包；本节所有运行零丢包、全部 IO 完成。

## 20. 1815e 在飞上限：从 36%–64% 到 73%–82%

完整的过程、每一步的数据和途中修复的问题单独记在 `kv-cache-offload-inflight-cap-trials.md`，
这里只留结论。条件同 0.1 节，8 个 NPU，每个（NPU，ASU 端口）`1MBx8,64KBx128`，种子 1，零丢包。

| 场景 | node 链 4MB | 按单元扣、信用 64KB | 在飞上限（最终设置） | 在飞上限的 PFC 暂停占比 |
|---|---|---|---|---|
| 大小 IO 混合、共用 VL | 571（36%） | 630（39%） | 1179（74%） | 0% |
| 大小 IO 混合、分 VL | 576（36%） | 856（54%） | 1162（73%） | 0% |
| 纯 1MB、分 VL | 838（52%） | 1019（64%） | 1227（77%） | 0% |
| 纯 1MB、共用 VL | 710（44%） | 938（59%） | 1318（82%） | 0% |

以上是 8 个 NPU 读 4 个 ASU 的场景。换成 8 个 ASU（16 个 200Gbps 端口）、每个（NPU，ASU 端口）
2 个 QP、打 1 个或 4 个 NPU 时：打 1 个 NPU 各种设置都是 95%–98%（在飞上限把 PFC 暂停从 32%
降到 0%–2%）；打 4 个 NPU、1MB 和 64KB 混合时不开在飞上限 57%、固定 64KB 信用 50%、开在飞
上限 89%–91%；72KB 和 8KB 混合时不开 86%、开 93%–94%。数据和读数见
`kv-cache-offload-inflight-cap-trials.md` 第 9 节。

**最终设置**（`--kv-inflight-cap`）：

| 机制 | 参数 | 取值 |
|---|---|---|
| 1815e 在飞上限：每条流发往一个 NPU、未被确认的字节数 | `KvInflightShareBps` × 基准往返 + `KvInflightMarginBytes` | 50Gbps、24KB，即 7 个 4KB 单元 |
| 1825 接收缓冲按流预留 | `KvWqeReserveBytes` | 约 56KB，缓冲仍是 16MB |
| 1815e 的 SSD 队列按请求方轮转、总量有界 | `KvSsdQueueBytes`、`KvSsdReadAheadUnits` | 24MB、64 个单元 |

**三条结论**：

1. **只限在飞数据不够。** 在飞上限单独就能把 PFC 暂停从几万次降到 0，但吞吐不变（混合共用 VL 512G）。
   多数 IO 那时没有到 1815e：1825 按"整个 WQE"预留接收缓冲，全系统同一时刻只有 32 个 1MB IO 在飞。
2. **1825 的缓冲不需要放大。** 把缓冲直接改成 128MB 时是 983G；保持 16MB、把预留改成按流计算后是
   1039G，两者相同。
3. **SSD 一侧也要按请求方公平。** 一个阶段的所有请求一开始就把全部单元交给 SSD，SSD 按提交顺序
   传输，8 个 NPU 的小 IO 阶段相隔约 0.27ms 逐个开始。1815e 改成按请求方轮流提交后，混合共用 VL
   从 1039G 到 1184G。

**资源**：1825 接收缓冲没有变化；ASU 一侧多了不超过 24MB 的 SSD 队列上限（此前没有上限，大 IO 阶段
一个 ASU 的 128MB 都在队列里）。**代价**：1MB IO 的 p50 从约 4.0ms 升到约 5.9ms。

**仍然存在的损失**：阶段切换时每个 NPU 有一段没有数据的时间（小 IO 要等大 IO 全部完成，再等一次
SSD 延迟，约 0.75ms，回升约 0.5ms）；稳态是 1450–1500G（91%–94%），受每条流 7 个单元的在飞上限
约束，余量加到 32KB 时 PFC 暂停又占到 4%；收尾约 0.75ms。

**之后的四处配套改动**（数据和读数见 `kv-cache-offload-inflight-cap-trials.md` 第 9 节）：

| 改动 | 参数 | 结果 |
|---|---|---|
| 份额按拓扑取值：8 个 ASU 打少数 NPU 时每条流 25Gbps | `KvInflightShareBps` | 8 个 ASU 打 4 个 NPU：不开在飞上限 453G（57%），开在飞上限 727G（91%） |
| 1825 接收缓冲从 16MB 缩到 2MB | `KvRxBuffersBytes` | 2MB 到 16MB 的结果逐位相同；1MB 降到 626G；再小仿真卡住 |
| 交换机 PFC 暂停阈值从 96KB 调到约 1.5MB | `AlphaShift` 3（生成器默认） | 开在飞上限时暂停从 22427 次降到 0，吞吐不变；不开时暂停仍占 30% |

当前方案的完整描述见 `kv-cache-offload-inflight-cap-design.md`。

### 19.30 更正 19.22：不控制在飞量时，推送模式下 NL 连坐会重新出现

19.22 的结论"KV 窗口推送模式关闭了 NL 连坐窗口"是在有在飞量控制、union 队列很浅的条件下得到的。
2026 年 12 月在 8 个 ASU 打 4 个 NPU、不控制在飞量、CTP 限速打开（`--kv-ctp-cc`）的条件下复测，
连坐重新出现：

- ASU 0、1 走 VL2（1/4 的数据），ASU 2–7 走 VL3，两组在同一个 NL 里。轻载的 VL2 上 352 次标记里
  341 次是连坐；轻载 VL 的 IO 延迟 p50 从 384µs（分到不同 NL）涨到 3729µs。
- 按 VL 打标（`--union-per-vl-mark`，默认关闭）后连坐为 0，延迟回到对照水平，总吞吐没有变化。
- CTP 限速关闭时，这些标记不会造成降速。

完整的数据见 `kv-cache-offload-long-run-diagnosis.md` 13.4 节。
