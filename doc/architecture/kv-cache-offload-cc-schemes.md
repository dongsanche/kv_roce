# KV Cache 卸载：两套拥塞控制方案 + IO 大小扫描

> **适用范围**：本文写的是 `urma` 读路径（CTP 事务，`--kv-proto urma`）上的两套拥塞控制方案，
> 以及当时的 IO 大小扫描结果，属于历史记录。当前的 KV-push 路径默认不开拥塞控制
> （PFC + 1825 doorbell + 1815e 请求队列），见 `kv-cache-offload-ub-roce.md` 第 3、6、7 节。
>
> 注意两处同名不同义：
>
> - 本文第 1–5 节的「方案 1」指 1825 做 RP（按流 AIMD，把 rate 带回 ASU）；KV-push 里用 `--kv-cc`
>   打开的「方案 1」是指 1825 按 QP 调整 1815e 的信用大小，两者只是都由 1825 做出反应。
>   **现行的 KV-push 方案 1 见第 6 节**（含信号方向图、时序图和信用计算流程图）。
> - 本文第 4 节的性能数字来自单 NPU 8:1 汇聚、CTP 数据面的模型，不能直接和 KV-push 的结果比较。

本文给出该场景的拓扑、方案1（1825 RP）/ 方案2（transparent CTP CC）的流程图，以及
这两套方案在不同 IO 大小下的实测性能。背景与排障细节见
`kv-cache-offload-ub-roce.md` 与 `kv-cache-offload-ub-roce-findings.md`。

## 1. 拓扑（4 ASU / 2 union / 2×1825 / 1 NPU，8:1 汇聚）

```mermaid
flowchart LR
  subgraph ASU["ASU 0..3（SSD/1815e，每台 2×200G 口）"]
    a0[ASU0]
    a1[ASU1]
    a2[ASU2]
    a3[ASU3]
  end
  subgraph UN["union（UB 总线，CBFC 无损，100ns 转发）"]
    u0[union0]
    u1[union1]
  end
  subgraph NIC["1825 / DPU（UB↔RoCE 网卡，直通 + per-flow QP）"]
    d6["1825-6<br/>2×UB口 + 2×RoCE口"]
    d7["1825-7<br/>2×UB口 + 2×RoCE口"]
  end
  rs["RoCE 交换机<br/>PFC，4×400G 入 → 1×200G 出"]
  npu["NPU（200G，收数据）"]

  a0 -- "p0 200G" --> u0
  a1 -- "p0 200G" --> u0
  a2 -- "p0 200G" --> u0
  a3 -- "p0 200G" --> u0
  a0 -- "p1 200G" --> u1
  a1 -- "p1 200G" --> u1
  a2 -- "p1 200G" --> u1
  a3 -- "p1 200G" --> u1
  u0 -- "2×400G" --> d6
  u1 -- "2×400G" --> d7
  d6 -- "2×400G" --> rs
  d7 -- "2×400G" --> rs
  rs -- "200G（瓶颈）" --> npu
```

- 每个 ASU 两个口：`p0→union0`、`p1→union1`。
- `union0→1825-6`、`union1→1825-7`，各自 2 条 400G。
- 4 ASU×2 口（200G）= 8 条 200G 流汇到 1 个 200G 的 NPU → **8:1 超订**，拥塞点在
  RoCE 交换机出口与 NPU 入口。
- UB 侧无损靠 **CBFC credit**，RoCE 侧无损靠 **PFC**。

### 1.1 三方案的信号方向（分三张图，叠加在拓扑上）

每张图：实线=数据方向（ASU→NPU，左→右）；虚线=该方案的拥塞反馈方向。

**方案1 · 1825 RP（短环，近拥塞点）**

```mermaid
flowchart LR
  a0["ASU0..3<br/>SSD/1815e"]:::asu
  u["union0/1<br/>CBFC 无损"]:::un
  d["1825-6/7 (UbDpu)<br/>UB↔RoCE 直通+QP"]:::dpu
  r["RoCE 交换机<br/>PFC，8:1 瓶颈"]:::rsw
  n["NPU<br/>收数据"]:::npu
  a0 -- "数据(→NPU)" --> u --> d --> r --> n
  r -.->|"PFC/CNP(1跳)"| d
  d -.->|"按 flow 算 rate → ASU"| a0
  classDef asu fill:#fee
  classDef un fill:#efe
  classDef dpu fill:#eef
  classDef rsw fill:#fdd
  classDef npu fill:#fee
```

1825 一跳就近感知 RoCE 拥塞 → 就地 per-flow AIMD → rate 下发 ASU。

**方案2 · transparent（长环，端到端 CTP CC）**

```mermaid
flowchart LR
  a0["ASU0..3<br/>SSD/1815e"]:::asu
  u["union0/1<br/>CBFC 无损"]:::un
  d["1825-6/7 (UbDpu)<br/>UB↔RoCE 直通+QP"]:::dpu
  r["RoCE 交换机<br/>PFC，8:1 瓶颈"]:::rsw
  n["NPU<br/>收数据"]:::npu
  a0 -- "数据(→NPU)" --> u --> d --> r --> n
  n -.->|"CNP"| r
  r -.->|"透传"| d
  d -.->|"CNP → ASU"| a0
  classDef asu fill:#fee
  classDef un fill:#efe
  classDef dpu fill:#eef
  classDef rsw fill:#fdd
  classDef npu fill:#fee
```

NPU 的 CNP 经 RoCE 交换机、1825（透传）一路回 ASU；反馈横跨整条 ASU↔NPU。

**方案3 · graded / c（逐级，两条路径都在）**

```mermaid
flowchart LR
  a0["ASU0..3<br/>SSD/1815e"]:::asu
  u["union0/1<br/>CBFC 无损"]:::un
  d["1825-6/7 (UbDpu)<br/>UB↔RoCE 直通+QP"]:::dpu
  r["RoCE 交换机<br/>PFC，8:1 瓶颈"]:::rsw
  n["NPU<br/>收数据"]:::npu
  a0 -- "数据(→NPU)" --> u --> d --> r --> n
  n -.->|"① CNP → 1825 翻译"| d
  d -.->|"① 按 VL 重发 → ASU"| a0
  r -.->|"② PFC → 1825 不排空/积压"| d
  d -.->|"② 扣 credit → union 积压"| u
  u -.->|"② 打 FECN → 1825"| d
  d -.->|"② cut-CNP(按 VL) → ASU"| a0
  classDef asu fill:#fee
  classDef un fill:#efe
  classDef dpu fill:#eef
  classDef rsw fill:#fdd
  classDef npu fill:#fee
```

① 1825 把 RoCE 的 CNP 按 VL 翻译重发给 ASU；② 1825 因 PFC 不排空 buffer 积压、扣 UB credit → union 队列涨打 FECN → 1825 再按 VL 给 ASU 发 cut-CNP。

## 2. 方案2：transparent + 端到端 CTP CC（长链路闭环）

1825 是纯透明转发；拥塞信号（FECN/CNP）由两端 Host 的 CTP CC 处理，反馈要走完整条环。

```mermaid
flowchart TD
  A["ASU 发读响应数据（CTP DATA）"] --> B["union（CBFC credit）"]
  B --> C["1825（透明直通 UB↔RoCE）"]
  C --> D["RoCE 交换机<br/>出口队列 > Kmin → 打 FECN"]
  D --> E["NPU 收数据"]
  E -->|"收到带 FECN 的数据"| F["NPU 的 CTP CC<br/>发 CNP（NPU→ASU）"]
  F --> G["1825（透明透传 CNP）"]
  G --> H["ASU 的 CTP CC<br/>收 CNP → 降 {目的Entity,VL} 速率"]
  H --> A
  style D fill:#fdd
  style F fill:#fdd
```

- 反馈路径长（ASU↔NPU 来回），收敛慢。
- 1825 不参与控速，只转发。
- 优点：0 丢包（PFC 无损）；缺点：大 IO 下 incast 易饿死个别流，尾延拉长。

## 3. 方案1：1825 RP（近拥塞点反应，短链路闭环）

1825 作为 RoCE 反应点：就地观测拥塞（下游 PFC 一跳、或拦 CNP），对**每条
{源ASU, 目的NPU, VL} flow 独立做 AIMD**，再把 rate 下发回 ASU（push 带 rate 的 CNP，
或 CQE 携带）。

```mermaid
flowchart TD
  A["ASU 发数据"] --> B["union（CBFC）"]
  B --> C["1825 DPU（RP）<br/>按 flow 入 per-flow QP 并直通"]
  C --> D["RoCE 交换机"]
  D --> E["NPU"]
  D -.->|"PFC pause（一跳，最近）"| R
  F["NPU 发 CNP（NPU→ASU）"] -.->|"经过 1825 时被拦截/观测"| R
  R["1825 观测拥塞"] --> S["1825 每条 flow 独立 AIMD<br/>收到 CNP → 乘性减（1-α/2）<br/>无 CNP → 加性增（+RpRateAi）"]
  S --> T["1825 下发 rate 给 ASU<br/>push（带 rate 的 CNP）或 CQE 携带"]
  T --> U["ASU：OnExternalRate<br/>按 1825 分配的 rate 发数据"]
  U --> A
  style R fill:#dfd
  style S fill:#dfd
```

- 拥塞信号在 1825 就地处理（离瓶颈一跳），rate 立刻下发 ASU → 反馈快、收敛快。
- 每条 flow 独立控速，重流不会连累同 NPU 下的受害流。
- 兜底：`RpCqeFallbackEnabled` 对长时间无 CQE 的流主动补推一次 rate。

## 4. IO 大小扫描结果

拓扑：4 ASU / 2 union / 2×1825 / 1 NPU（8:1），`--transport-mode CTP`，每 ASU 2 口。
8 个读任务的完成时间分布（µs）+ 有效聚合吞吐（= 总字节 / makespan；小 IO makespan 极小时该值偏乐观）。
方案：s1=`--dpu-role rp --rp-push`，s2=`--dpu-role transparent`，s3=`--dpu-role transparent --graded-backpressure`。

| IO | 方案 | 丢包 | min | p50 | p99 | max | 吞吐(Gbps) |
|----|------|------|-----|-----|-----|-----|-----------|
| 32KB | s1 | 8 | 6 | 8 | 11 | 11 | 186.1 |
| 32KB | s2 | **0** | 6 | 8 | 11 | 11 | 186.1 |
| 32KB | s3 | **0** | 6 | 8 | 11 | 11 | 186.1 |
| 64KB | s1 | 8 | 11 | 15 | 57 | 57 | 74.0 |
| 64KB | s2 | **0** | 11 | 15 | 57 | 57 | 74.0 |
| 64KB | s3 | 8 | 11 | 15 | 57 | 57 | 74.0 |
| 128KB | s1 | 24 | 56 | 59 | 65 | 65 | 128.8 |
| 128KB | s2 | **0** | 56 | 59 | 65 | 65 | 128.8 |
| 128KB | s3 | 8 | 56 | 59 | 65 | 65 | 128.8 |
| 256KB | s1 | 40 | 34 | 80 | 117 | 117 | 143.0 |
| 256KB | s2 | **0** | 32 | 55 | 86 | 86 | **196.1** |
| 256KB | s3 | 8 | 25 | 68 | 86 | 86 | 194.2 |
| 512KB | s1 | 140 | 114 | 144 | 763 | 763 | 44.0 |
| 512KB | s2 | **0** | 65 | 110 | 183 | 183 | **183.2** |
| 512KB | s3 | 18 | 53 | 153 | 214 | 216 | 155.0 |
| 1MB | s1 | 200 | 115 | 730 | 1768 | 1768 | 38.0 |
| 1MB | s2 | **0** | 84 | 306 | 1594 | 1600 | **41.9** |
| 1MB | s3 | 2 | 183 | 1015 | 2891 | 2892 | 23.2 |
| 2MB | s1 | 280 | 1192 | 2351 | 3347 | 3347 | 40.1 |
| 2MB | s2 | **0** | 343 | 2730 | 5939 | 5944 | 22.6 |
| 2MB | s3 | **0** | 384 | 2886 | 5616 | 5616 | 23.9 |
| 4MB | s1 | 372 | 2919 | 4372 | 5695 | 5696 | **47.1** |
| 4MB | s2 | **0** | 2005 | 7155 | 11577 | 11579 | 23.2 |
| 4MB | s3 | **0** | 1660 | 5612 | 9530 | 9530 | 28.2 |
| 8MB | s1 | 532 | 5397 | 7312 | 9129 | 9129 | **58.8** |
| 8MB | s2 | **0** | 7352 | 12647 | 17593 | 17594 | 30.5 |
| 8MB | s3 | **0** | 3980 | 9527 | 15097 | 15098 | 35.6 |

复现命令：

```bash
# 方案2
python3 scratch/kv-offload-incast/gen_case.py --output-dir <CASE> \
  --asu-count 4 --union-count 2 --npu-count 1 --asu-bw 200Gbps --fabric-bw 400Gbps \
  --kv-bytes <SIZE> --transport-mode CTP --dpu-role transparent
# 方案1
python3 scratch/kv-offload-incast/gen_case.py --output-dir <CASE> \
  --asu-count 4 --union-count 2 --npu-count 1 --asu-bw 200Gbps --fabric-bw 400Gbps \
  --kv-bytes <SIZE> --transport-mode CTP --dpu-role rp --rp-push
./build/scratch/ns3.44-ub-quick-example --case-path=<CASE>
```

### 结论

- **≤256KB**：三者几乎一样（SSD 50µs 延迟/建立开销主导；makespan 极小时吞吐数字偏乐观）。
  s2/s3 基本 0（或极少）丢包，s1 有零星丢包（8→40）。（注：8 个流时 p99≈max。）
- **512KB–1MB**：**s2 吞吐/p99 最好**——s3 此时把 RoCE CNP 翻译给 ASU、降速更早，反而偏慢；s1 丢包多、吞吐低。
- **≥2MB**：**s3(c) 的 p99/尾延最低**（无损反压 + CNP 翻译压住了 incast 里的饿死流）；s1 吞吐最高
  但代价是丢包（8→532）；s2 尾延最差（有流饿死，p99 与 max 一起被拉高）。
- 一句话：小 IO 三者持平；中 IO 简单透明的 s2 最优；大 IO s3 赢在尾延/公平，s1 赢在吞吐但丢包。

## 5. 已知问题（影响上表方案1 的绝对数字）

- 方案1 的丢包（40→532）**大概率**来自 union 上的 `route cannot be found`：RP 下发的
  rate/CNP 也是「NPU→ASU 通配目的端口」的包，撞上和读请求同一个 union 通配路由问题
  （union 路由表按 ASU 物理端口写死，通配/entity 选端口与落到哪个 union 不一致，详见
  findings 的排障记录）。修掉该路由问题前，方案1 的丢包数字不能算干净。
- 上表 `--dpu-role rp --rp-push` 是「周期 push rate」变体；另有 `--cqe`（CQE 携带 rate）
  变体，二者同为 1825 RP，本次未单独列列。
## 6. 现行方案 1（KV-push，`--kv-cc` / `UB_KV_CC`）

本节是 KV-push 读路径上现行方案 1 的设计。开关是 `--kv-cc`（全局量 `UB_KV_CC`），默认关闭。
它建立在「PFC 反压 + 1825 请求队列 + 1815e 请求队列」之上，只做一件事：**1825 在收到 NPU 的
CNP 时，重新计算该 QP 的信用，并把它告诉 1815e**。信用的执行方仍然是 1815e。

### 6.1 拓扑与信号方向

场景是 8 个 NPU 读 4 台 ASU，中间 2 台 1825、1 台 RoCE 交换机。多个 NPU 共用同一个 VL，
拥塞点在 RoCE 交换机发往 NPU 的出口。

```mermaid
flowchart LR
  a0["ASU 0..3<br/>SSD + 1815e<br/>按 QP 的信用决定是否推数据"]:::asu
  u["union0/1<br/>CBFC 无损"]:::un
  d["1825-6/7<br/>请求队列 + RoCE 出口<br/>按 QP 记录最近转发量"]:::dpu
  r["RoCE 交换机<br/>PFC，出口队列超阈值打 FECN"]:::rsw
  n["NPU 9..16<br/>每个 NPU 128 个 QP"]:::npu
  a0 -- "① KV_DATA（4KB 单元）" --> u --> d --> r --> n
  r -.->|"② 出口拥塞：给数据帧打 FECN"| n
  n -.->|"③ KV_CNP（每个 QP 最快 50µs 一次）"| d
  d -.->|"④ KV_CREDIT：该 QP 的新信用"| a0
  n -.->|"⑤ KV_ACK：确认收到该单元"| d
  classDef asu fill:#fee
  classDef un fill:#efe
  classDef dpu fill:#eef
  classDef rsw fill:#fdd
  classDef npu fill:#fee
```

- ① 1815e 把每个 4KB 读单元单独推给 1825，1825 转成 RDMA write 发往 NPU。
- ② RoCE 交换机发往 NPU 的出口队列超过阈值时，给经过的数据帧打 FECN 标记。
- ③ NPU 收到带标记的数据帧后回送 CNP。同一个 QP 每 50µs（`KvCnpInterval`）最多回送一个。
- ④ 1825 收到 CNP 后算出这个 QP 的新信用，用单独的 `KV_CREDIT` 帧发给 1815e。
- ⑤ NPU 的网卡确认收到数据后，1825 把确认转发给 1815e，1815e 才释放这个单元占用的信用。

### 6.2 一次 CNP 的处理时序

```mermaid
sequenceDiagram
  participant R as RoCE 交换机
  participant N as NPU
  participant D as 1825
  participant A as 1815e
  A->>D: KV_DATA（QP 的一个 4KB 单元）
  D->>R: RDMA write
  D->>D: 记一笔：该 QP 最近窗口内转发量 +4KB
  R->>N: 数据帧（拥塞时带 FECN）
  N-->>D: KV_ACK（该单元到达）
  D-->>A: KV_ACK（1815e 释放该单元的信用）
  N-->>D: KV_CNP（该 QP，最快 50µs 一次）
  D->>D: 新信用 = clamp(最近转发量 × 系数, 下限, 上限)
  Note over D: 信用有变化，标记为待发送
  A->>D: 该 QP 的下一个 KV_DATA
  D-->>A: KV_CREDIT（新信用，先于它的确认发出）
  D-->>A: KV_ACK
  A->>A: 调整该 QP 的链：已占用的不动，其余部分按新信用算
```

`KV_CREDIT` 不随确认帧捎带，而是作为单独的帧，在该 QP 下一次确认之前发出。1825 发往 ASU
的出口队列很小，放不下时先把这条信用记为待发，等出口排空后再发；同一个 QP 只保留最新的
一条。

### 6.3 1825 上的信用计算

```mermaid
flowchart TD
  S["收到 QP 的 KV_CNP"] --> K{"这个 QP 在本 1825<br/>有转发记录吗？"}
  K -- "没有" --> X["忽略"]
  K -- "有" --> W["取该 QP 最近 KvCnpWindow 内<br/>转发到 RoCE 侧的字节数<br/>（8 个时间片）"]
  W --> M["× KvCnpFactor"]
  M --> C{"低于下限？<br/>下限 = KvCnpFloorWqes 个单位<br/>（单位取 KvCnpFloorUnitBytes，<br/>为 0 时取该 QP 当前 WQE 的长度）"}
  C -- "是" --> F["取下限"]
  C -- "否" --> P["保留乘过的值"]
  F --> U{"超过上限？<br/>上限 = KvQpCreditCapBytes"}
  P --> U
  U -- "是" --> T["取上限"]
  U -- "否" --> V["作为新信用"]
  T --> Q["标记为待发送，随该 QP 的<br/>下一次确认发给 1815e"]
  V --> Q
  style S fill:#fdd
  style Q fill:#dfd
```

信用只在 CNP 到来时下降或保持，平时的回升由另一步完成：1825 周期性检查每个 QP，如果某个 QP
已经超过 `KvGrowQuiet`（默认 50µs）没有收到 CNP，并且信用低于上限，就每次加上
`KvCreditGrowBytes`（默认 128KB）。

### 6.4 1815e 如何执行信用

- 1815e 为每个（请求方 NPU, QPN）维护一条链，链的信用就是 1825 给出的值。
- 配合按单元扣信用（`--kv-charge-per-unit`）：一个 IO 启动时占一个 4KB 单元的信用，之后每推
  出一个单元再扣一个，收到该单元的确认后才归还。
- 收到 `KV_CREDIT` 时，1815e 把这条链的总额改成新值：正在进行的 IO 已占用的部分不变，
  差额加到可用部分或从可用部分扣除（可用部分可能暂时为负，等这些 IO 完成后恢复），
  然后重新检查排队的 IO。

### 6.5 参数

| 参数 | 所在 | 默认值 | 含义 |
|---|---|---|---|
| `KvCnpInterval` | NPU | 50µs | 同一个 QP 两次 CNP 的最小间隔 |
| `KvCnpWindow` | 1825 | 400µs | 统计该 QP 最近转发量的时间窗 |
| `KvCnpFactor` | 1825 | 1.0 | 新信用 = 最近转发量 × 该系数 |
| `KvCnpFloorWqes` | 1825 | 1 | 信用的下限是几个单位 |
| `KvCnpFloorUnitBytes` | 1825 | 0 | 下限的单位字节数；0 表示取该 QP 当前 WQE 的长度 |
| `KvQpCreditCapBytes` | 1825 | 2MB | 信用的上限 |
| `KvGrowQuiet` | 1825 | 50µs | 多久没有 CNP 才开始回升 |
| `KvCreditGrowBytes` | 1825 | 128KB | 每次检查回升的字节数 |

目前效果最好的一组取值（静态信用 256KB，方案 1 在此基础上按窗口下调）：

```bash
python3 scratch/kv-offload-incast/gen_case.py --output-dir <CASE> \
  --kv-proto push --kv-pfc-bp --kv-asu-queue --kv-charge-per-unit \
  --kv-chain-credit 256KB \
  --kv-cc --kv-cnp-factor 0.5 --kv-cnp-window 20us --kv-credit-grow 4KB --kv-cnp-floor-unit 4KB
```

### 6.6 测量结果

场景：8 个 NPU × 128MB，多个 NPU 共用一个 VL。吞吐单位 Gbps，括号内是 1825 端口有优先级被
PFC 暂停的时间占比。四个场景分别是：大小 IO 混合且共用 VL、大小 IO 混合且分在两个 VL、
纯 1MB 分在两个 VL、纯 1MB 共用 VL。

| 设置 | 种子 | 混合共用 VL | 混合分 VL | 1MB 分 VL | 1MB 共用 VL |
|---|---|---|---|---|---|
| 基线：4MB 信用，整个 IO 一起扣 | 1 | 571（31%） | 576（53%） | 838（30%） | 710（17%） |
| 按单元扣，信用固定 64KB，方案 1 关 | 1–3 平均 | 625（15%） | 788（6%） | 1026（5%） | 921（5%） |
| 按单元扣，方案 1 开，无静态信用上限 | 1 | 587 | 771 | 855 | 743 |
| 按单元扣，系数 0.5、窗口 20µs、回升 4KB | 1 | 627（21%） | 695（30%） | 839（19%） | 825（12%） |
| 静态信用 256KB，方案 1 关 | 1–3 平均 | 693（21%） | 615（36%） | 867（19%） | 879（11%） |
| 静态信用 256KB，方案 1 开（6.5 节的取值） | 1–3 平均 | 666（20%） | **741**（26%） | 886（12%） | 870（9%） |

- **吞吐主要来自按单元扣信用**：信用固定 64KB、方案 1 关闭，比基线吞吐高 9%–37%，PFC 暂停
  占比从 17%–53% 降到 5%–15%，带宽利用率 39% / 49% / 64% / 57%（基线为 36% / 36% / 52% / 44%）。
- **方案 1 单独没有额外收益**：不带静态信用上限时，吞吐和方案 1 关闭时处于同一水平，差异在种子波动范围内。
- **方案 1 唯一有效的用法**是和较小的静态信用（256KB）搭配：在「大小 IO 混合、分在两个 VL」
  的场景里，比同样 256KB 但方案 1 关闭时吞吐高 20%（三个种子分别是 +40%、−2%、+26%），
  并且每个种子的 PFC 暂停占比都更低；其他三个场景的吞吐没有变化。静态信用取 512KB 和 1MB
  时没有看到吞吐提升。
- **尾延迟**（种子 1，p99）：按单元扣、信用 64KB 对比基线，混合共用 VL 场景里 64KB IO 是
  8471µs 对 8751µs、1MB IO 是 4828µs 对 5755µs；混合分 VL 场景里 64KB IO 是 5680µs 对 4856µs、
  1MB IO 是 3968µs 对 10073µs；纯 1MB 分 VL 是 8099µs 对 10048µs；纯 1MB 共用 VL 是
  9015µs 对 11902µs。
- **结论**：在本节比较过的静态信用和方案 1 的组合里，最好的一组是「按单元扣信用、信用固定 64KB」，
  方案 1 默认关闭。混合流量分在多个 VL 且需要进一步压低 PFC 时，可以用 6.5 节的取值打开方案 1。
  这一组后来被 1815e 在飞上限超过，见 6.8 节。

### 6.7 试过并放弃的变体

| 变体 | 做法 | 结果 |
|---|---|---|
| PFC 暂停时压信用 | 1825 的 RoCE 出口被 PFC 暂停时，把该出口上各 QP 的信用乘以 0.5 / 0.25 / 0.1 | PFC 没有减少，吞吐下降到 433–828 Gbps |
| 大 IO 共享信用收紧 | 整个 IO 一起扣，大 IO 共享信用从 32MB 降到 1MB | 只是用吞吐换 PFC：2MB 时四个场景都只剩约 250–340 Gbps |
| 1825 动态计算大 IO 信用 | 大 IO 共享信用取 1825 最近转发量折算的值 | 吞吐下降 |
| QP 分散到 8 个出口 VL | 每个 QP 映射到不同的出口 VL | 吞吐 817–1079 Gbps，但 PFC 暂停占比 47%–70% |

### 6.8 后续：1815e 在飞上限取代固定 64KB 信用

固定 64KB 信用仍然让 PFC 暂停占 1825 端口时间的 5%–15%，吞吐停在 39%–64%。原因是它是一个与链路
无关的常数：往返时间变长时在飞数据跟着变多，变短时又喂不满。此后的实验改成按"份额 × 往返时间 +
余量"限制每条流发往一个 NPU 的在飞数据（`UB_KV_INFLIGHT_CAP`），并配套改了 1825 的接收缓冲预留
和 1815e 的 SSD 队列。

| 设置 | 混合共用 VL | 混合分 VL | 1MB 分 VL | 1MB 共用 VL |
|---|---|---|---|---|
| 按单元扣，信用固定 64KB，方案 1 关 | 630（15%） | 856（6%） | 1019（5%） | 938（5%） |
| 1815e 在飞上限（最终设置） | 1179（0%） | 1162（0%） | 1227（0%） | 1318（0%） |

都是种子 1，括号内是 PFC 暂停占比。设计、实验过程和资源占用见 `kv-cache-offload-inflight-cap-trials.md`。

## 7. 1825 按 QP 算 DCQCN 速度，1815e 按速度定链的大小（`--kv-qp-dcqcn` / `UB_KV_QP_DCQCN`）

开关是 `--kv-qp-dcqcn`（全局量 `UB_KV_QP_DCQCN`），默认关闭。它同时打开 `--kv-cc`、按 QP 挂链
（`KvChainGranularity = QP`）和按单元扣信用（`KvChargePerUnit = true`）。默认配置下模型的行为不变。

最早的做法是"1825 算出 RoCE 侧每个 QP 的速度，经 CQE 带到 1815e，由 1815e 算信用"。第 3 节的方案 1
（1825 作为 RP）里，这个速度只用来设定 1815e 的发送速率；1815e 算信用用的是另一个速度。本节把两件事
接在一起，放在 KV-push 读路径上（只有这条路径的完成帧带 QP 号）。

### 7.1 做法

- **1825**（`UbDpu`）：每个（NPU，QP）有一个 DCQCN 速度，单位 bps。收到这个 QP 的 CNP 时速度乘以
  1 − alpha ÷ 2，alpha 向 1 靠拢，每 `KvIpqcnCnpPeriod`（50µs）最多减一次。之后每 `KvIpqcnTimer`
  （55µs）加一次 `KvIpqcnRateAi`（40Mbps），减速之后已发出 `KvIpqcnByteThreshold`（10MB）以上的加
  `KvIpqcnRateHai`（100Mbps）。速度从 `KvIpqcnLineRate`（400Gbps）起步，不低于 `KvIpqcnMinRate`。
- **带到 1815e**：沿用方案 1 的完成帧，原来放信用量的字段放速度，单位 Mbit/s。
- **1815e**（`UbController`）：每个 QP 一条链，链的大小是"速度 × `KvNandCycle` ÷ 2"（400Gbps 时是
  1.83MB），不低于 2 个 4KB 单元，不超过 `KvCcMaxCreditBytes`（4MB）和 `KvChainCreditBytes` 中较小
  的一个。IO 按 4KB 单元扣链的信用，1825 确认一个单元就归还一个单元。
- 一个 NPU 的所有 QP 链仍然共用一份 `KvChainCreditBytes`（4MB）的节点总信用，这和方案 1 相同。

### 7.2 测量结果

| 场景 | 吞吐 | 占上限 | 总时长 | 72KB batch p50 / p99 | 8KB batch p50 / p99 | PFC 暂停 |
|---|---|---|---|---|---|---|
| 8 打 4，本方案 | 580Gbps | 73% | 9.26ms | 4350 / 8816µs | 295 / 665µs | 19828 次 |
| 8 打 4，不控制在飞量 | 599Gbps | 75% | — | — | — | 26692 次 |
| 8 打 4，1815e 在飞上限（第 6.8 节） | 748Gbps | 94% | 7.17ms | 5745 / 6377µs | 706 / 798µs | 0 次 |
| spine-leaf 4 个盘框，本方案 | 4618Gbps | 72% | 37.20ms | 17032 / 33667µs | 527 / 4585µs | 253789 次 |
| spine-leaf 4 个盘框，不控制在飞量 | 4601Gbps | 72% | 37.34ms | 17075 / 33956µs | 840 / 5342µs | 300485 次 |

每个数是一次运行的结果（种子 1）。本方案的吞吐和不控制在飞量相当，比 1815e 在飞上限低 22%（8 打 4）。

### 7.3 读数

1. **链的大小实际上没有按速度限制住数据。** 链一开始是 4MB，收到 CNP 之后才缩小，第一次只缩 0.2%。
   按线路速率算出的 1.83MB 也是 1815e 在飞上限（每条链约 27.8KB）的 65 倍。
2. **必须按单元扣信用。** 一个 IO 整体占链时，等待中的 IO 会把链撑到至少一个 IO 的大小（2304KB），
   按速度算的大小比它小，不起作用（8 打 4 时 327Gbps）。
3. **只测了一个种子，一个 VL。** 速度按（NPU，QP）算，多个 VL 同时跑时的情况没有测。

## 8. KV 推送接到 CTP 限速、union 按 VL 打标、三组流控方案对比

场景：8 个 ASU 打 4 个 NPU，`batch32-mixed`，种子 1。每个数是一次运行的结果，相差 15% 以内按"没有变化"
处理。定位过程见 `kv-cache-offload-long-run-diagnosis.md` 第 13 节。

### 8.1 两处始终生效的改动

1. **1825 转发 KV 帧到 RoCE 一侧时清除 union 的标记。** 在此之前，1825 降速方案的结果（包括本文档和
   `kv-cache-offload-inflight-cap-trials.md` 里 1825 降速的数字）都受 union 标记的影响：NPU 为这些标记
   回拥塞通知，1825 一直降速。Kmax 1MB、最低速率 1Gbps 的配置从 51Gbps、105.63ms 变成 539Gbps、9.96ms。
   之前记录的 1825 降速的结果需要按这个原因理解。
2. **IPQCN 的 alpha 起始值修正。** 降速后的 alpha 起始值和复位值改为 `KvIpqcnAlphaGain`（1/256）。

### 8.2 新增开关

| 开关 | 生成参数 | 默认 | 作用 |
|---|---|---|---|
| `UB_KV_CTP_CC` | `--kv-ctp-cc` | 关 | KV 数据帧按（请求 NPU，VL）的 CTP 发送速率控制；1825 看到 union 标记后通知 1815e 降速 |
| `UB_UNION_DCQCN_PER_VL_MARK` | `--union-per-vl-mark` | 关 | union 只按帧所在 VL 的队列打标，同一 NL 的另一个 VL 有积压时不再连带打标 |
| `UB_KV_INFLIGHT_SSD_TIME` | `--kv-inflight-ssd-time` | 仿真程序里 `off`，生成脚本写 `avg` | 读 SSD 的等待时间计入在飞额度（见第 9.21 节的试验记录） |

### 8.3 CTP 限速的对比矩阵

见定位文档 13.3 节的表。有在飞上限时 CTP 限速没有被触发，结果相同；没有在飞上限时，CTP 限速单独
使用是 336Gbps，比不开（590Gbps）慢，PFC 暂停少了 68%，8KB 的 p99 从 1.0ms 涨到 4.5ms。

### 8.4 连坐

见定位文档 13.4 节的表。结论：

1. 同一个 NL 里，轻载 VL 上的标记有 97% 到 100% 是连坐。
2. CTP 限速打开时，连坐会让轻载 VL 被降速，IO 延迟的 p50 从 384µs 涨到 3729µs；总吞吐只差 5%。
3. 按 VL 打标后连坐标记为 0，延迟回到对照水平，吞吐没有变化。
4. CTP 限速关闭时，这些标记不会造成降速。

### 8.5 三组流控方案

| 组 | UB 一侧 | RoCE 一侧 | 吞吐 | 完成时间 | PFC 暂停 | 8KB p50 / p99 | 72KB p50 / p99 |
|---|---|---|---|---|---|---|---|
| 不控制在飞量 | 只有 CBFC | 无响应 | 599Gbps | 8.96ms | 26692 | 289 / 1113µs | 4302 / 8401µs |
| 第 1 组 | 只有 CBFC | 1825 按 NPU 降速 | 406Gbps | 13.22ms | 12461 | 261 / 2460µs | 4711 / 10977µs |
| 第 2 组 | 1815e 在飞上限 | 1825 按 NPU 降速 | 659Gbps | 8.14ms | 0 | 350 / 1056µs | 3886 / 7398µs |
| 第 3 组 | 1815e 按每个 QP 的速度确定额度 | 1825 按每个 QP 算 DCQCN 速度，经完成通知带给 1815e | 589Gbps | 9.11ms | 24652 | 301 / 1074µs | 4467 / 8510µs |

第 2 组和默认方案（在飞上限，RoCE 一侧不响应，726Gbps、7.39ms）的差别只在 RoCE 一侧是否降速。

### 8.6 读数

1. **第 1 组比不控制慢 32%。** PFC 暂停减少一半多，但吞吐下降，延迟的 p99 上升。
2. **第 2 组和默认方案相差 9%**，在误差内。
3. **第 3 组和不控制相当。** 1825 算出的 QP 速度大部分时间在 280–390Gbps（线速 400Gbps），1815e 按
   速度定出的额度没有起到限制作用。速度是一条单独的帧，在该 QP 下一次完成通知之前发出，不是放在
   完成通知帧里。
4. **第 3 组调参没有提高吞吐。**

| 第 3 组的参数 | 吞吐 | 完成时间 | PFC 暂停 |
|---|---|---|---|
| 默认 | 589Gbps | 9.11ms | 24652 |
| 减速幅度起始值 1/64 | 606Gbps | 8.85ms | 30168 |
| 减速幅度起始值 1/16 | 577Gbps | 9.31ms | 21541 |
| 每个 QP 速度上限 50Gbps | 627Gbps | 8.57ms | 6922 |
| 每个 QP 速度上限 25Gbps | 615Gbps | 8.73ms | 1113 |

5. **生成脚本的一处修正。** `--kv-qp-dcqcn` 现在会把 1825 上的速度状态设成按 QP 区分，之前同一个
   NPU 的 8 个 QP 共用一个速度。

### 8.7 为什么在飞上限之上再加 1825 降速反而更慢

数据和证据见定位文档 13.8 节。

1. RoCE 交换机朝向 NPU 的端口按线速输送时，队列停在 300KB 左右，高于全量打标的门槛 200KB，
   所以一直在打标（56042 次）。
2. 1825 按这些标记降速，发往一个 NPU 的速度最后降到 53–90Gbps，回升很慢。
3. 最后 3ms 到达 NPU 的数据从每毫秒 98MB 降到 81、74、50MB，完成时间多了 0.75ms。

也就是说，在在飞上限已经把 UB 一侧的队列压住之后，RoCE 一侧剩下的标记来自链路满载，对它降速只会
让带宽用不满。把 RoCE 交换机的打标门槛调高后，第 2 组回到 727Gbps，和默认方案持平，见试验记录第 9.22 节。

### 8.8 RoCE 交换机的打标门槛调高后的第 2 组

生成脚本新增 `--roce-kmin`、`--roce-kmax`（默认 5120、204800），只作用于 RoCE 交换机。完整结果见试验记录第
9.22 节。

1. 门槛调到 256KB / 512KB 时，第 2 组从 659Gbps 回到 727Gbps，和默认方案（726Gbps）相同；RoCE 交换机上的
   标记从 56042 次降到 10994 次，1825 降速后的速率最低是 297Gbps（原来 53Gbps）。
2. 第 2 组没有超过默认方案。1825 降速的作用是把 RoCE 交换机端口上的队列压浅：默认门槛下打标时队列的中位数
   是 302KB，门槛调高后是 586KB。
3. `--union-kmin`、`--union-kmax` 现在只作用于 union（之前也作用于 RoCE 交换机，见定位文档 13.9 节）。

### 8.9 第 3 组为什么比默认方案慢

第 3 组 589Gbps，默认方案 726Gbps，相差 19%。定位过程见定位文档 13.10 节。

**直接原因：1825 到 RoCE 交换机的链路被暂停，堵住了发往所有 NPU 的数据。** 每条链路（1825 的一个
RoCE 侧端口）的队列是先进先出的，队列里的帧发往 4 个 NPU。RoCE 交换机暂停一条链路后，这些帧都留在
1825 里。下面的数是两个方案各运行一次、在 0.7 到 8.0ms 之间每 1µs 取一次的结果。

| 指标 | 第 3 组 | 默认方案 |
|---|---|---|
| 吞吐 | 589Gbps | 726Gbps |
| 4 条 NPU 链路合计发送（占线速） | 每微秒 18.9 帧（78%） | 每微秒 22.7 帧（94%） |
| 交换机里排队的帧（中位数） | 1186 | 223 |
| 一个 NPU 一帧没排、另一个 NPU 排了 300 帧以上的时间 | 73% | 0% |
| NPU 链路空闲的时间 | 每条 15%–17% | 一条 NPU 链路上测得 179µs，约占 2.7% |
| 1825 里等待转发的帧（中位数） | 两个 1825 分别是 1913、1319 | 0 |
| 最忙的链路被暂停的时间（两个 1825） | 70%、56% | 0 |

NPU 链路空闲时，发往它的帧大部分在 1825 里排在被暂停的链路上（中位数 345–547 帧）。NPU 链路只要
有 50 帧以上排队就按线速发送，所以带宽的差别来自"有没有数据"，不是链路或交换机送不动。

**起因：第 3 组到达一个 NPU 的数据太突发，超过了暂停门槛。** 两个方案的链路负载相同，但发往一个 NPU
的数据在时间上的集中程度不同。按"发往一个 NPU 的帧如果都由它的链路按线速排空，需要多大的队列"计算：

| | 第 3 组 | 默认方案 |
|---|---|---|
| 每 10µs 到达一个 NPU 的帧数：九成九不超过（链路能送 60 帧） | 168–193 | 113–117 |
| 每 10µs 到达一个 NPU 的帧数：最多 | 277 | 168 |
| 链路需要的队列：最大 | 4543 帧 | 284 帧 |
| 需要的队列超过暂停门槛（380 帧，约 1.5MB）的时间 | 35%–49% | 0% |

第 3 组每个 QP 的额度按 400Gbps 的速度算出，是 1.83MB（第 7.1 节），一个 QP 能把一个 2304KB 的批量连续
发出。只把信用上限调小，突发和暂停就跟着减小（下表前四行），说明额度的大小是起因。默认方案的额度按
25Gbps 的份额和往返时间（含读 SSD 的等待）算，比它小。

**调参的结果。** 每个数是一次运行。各项的吞吐都在 580–642Gbps 之间，都不到默认方案的 726Gbps。

| 第 3 组改动的参数 | 吞吐 | PFC 暂停 |
|---|---|---|
| 不改 | 589Gbps | 24652 |
| 链的信用上限 1MB | 628Gbps | — |
| 链的信用上限 512KB | 631Gbps | 19268 |
| 链的信用上限 256KB | 580Gbps | 4107 |
| NAND 周期 400µs | 601Gbps | — |
| 线速 25Gbps、NAND 周期 400µs | 622Gbps | — |
| 线速 50Gbps、NAND 周期 200µs | 596Gbps | — |
| DCQCN 回升加快 | 607Gbps | — |
| DCQCN 减速幅度起始值 1/16、回升加快 | 628Gbps | — |
| 拥塞通知间隔 10µs、回升加快 | 607Gbps | — |
| 以上三项同时 | 642Gbps | — |
| RoCE 交换机的暂停门槛调到 2 倍（`--pfc-alpha-shift 2`） | 597Gbps | 25898 |
| RoCE 交换机的暂停门槛调到 4 倍（`--pfc-alpha-shift 1`） | 644Gbps | 26109 |

信用调小后暂停变少，但吞吐没有提高：信用上限 256KB 时，1815e 有 74% 的扣减遇到信用池已满，限制从
RoCE 一侧换到了 1815e 一侧。

**读数。**

1. 第 3 组按 QP 算出的额度大，起不到限制发送的作用（第 8.6 节第 3 条）；把额度或速度压小之后，限制
   转到 1815e 的信用或发送速度上，吞吐在 580–642Gbps 之间，都到不了默认方案。
2. 默认方案在 1815e 一侧按 25Gbps 的份额限制每个 QP 的在飞量，RoCE 交换机上不产生暂停。
3. 定位文档 13.5 节第 2 条"PFC 不是第 3 组吞吐上不去的原因"已在 13.10 节修正。
4. **按 QP 算出的速度每次只降 0.2%，是算法本身决定的**（定位文档 13.10 节）：降速用 α/2，α 从 1/256 起步、
   每次只多 1/256，速率一回到线速就复位；每个 QP 每毫秒只被降速约 2 次，α 累积不起来。所以这个速度起不到
   限制发送的作用，第 8.6 节第 3 条的现象由此而来。
