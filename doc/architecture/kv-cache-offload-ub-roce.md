# KV Cache SSD 卸载的 UB↔RoCE 异构互联架构
## 1. 背景与目标

推理场景下将 KV cache 卸载到后端 SSD，以节省 NPU HBM。后端存储为 ASU，
计算侧为 RoCE 网络的 NPU。两侧协议不同，需要网关桥接。本项目验证该异构
链路的 **QoS 性能**，核心研究对象是 **UB 与 RoCE 之间拥塞信息如何传递**。

协议细节不保真，只要求语义与性能对齐。

## 2. 拓扑（可参数化）

```
ASU×N (SSD + 1815e，每块 2×200G 口)
   │  │  (每个 ASU 两端口分别连两个 unions)
unions (UB 总线，与 1825 一一对应，固定 100ns 转发时延)
   │  │  (2×400G 口)
1825  (UB↔RoCE 网关)
   │
交换机 (RoCE 侧)
   │
NPU (RoCE 侧，HBM 为 KV 落点)
```

- ASU 数量、NPU 数量通过 `scratch/kv-offload-incast/gen_case.py` 的参数设置。
- 当前基准：4 ASU × 2 口 × 200Gbps → 2 unions → 2×1825 → RoCE 交换机 → 8 NPU，
  每一级都是 1:1，全网 1600G。8:1 incast 变体是 1 个 NPU。
- 每个 ASU 上的 1815e 有两个 port，分别连到两个 unions；unions 与 1825 为一对一关系。
- union 不是 store-and-forward 交换机，而是**无损总线**：SWITCH 节点配 `forwardDelay=100ns`。
  它的流控取决于 `UB_KV_PFC_BP`：开启时是 CBFC credit（1815e ↔ union ↔ 1825 全程反压），
  关闭时流控为 NONE，只做缓冲、打标和 VL 调度，在飞量由 1825 的接收预留兜底。

## 3. 两条读路径与协议映射

代码保留两条读路径，由 `gen_case.py --kv-proto` 选择。当前方案是 `push`。

| | `urma`（早期模型，生成器默认值） | `push`（当前方案，`UB_KV_PUSH_MODE`） |
|---|---|---|
| 请求 | NPU 发 CTP `URMA_READ` 事务 | NPU 发 `KV_READ_REQ`，一个 WQE 一个包 |
| 数据 | CTP DATA（`NLP=0x0`），按 TA segment 回 response | `KV_DATA` 4KB 帧（`NLP=0x5`），1815e 主动推送 |
| 完成 | NPU 侧发 `CTP_CQE` | 1815e 发 `KV_CQE` |
| 确认 | CTP 自带的 ACK/重传 | NPU 网卡对每个 `KV_DATA` 帧回 `KV_ACK`（RDMA write 的硬件 ack） |
| UB 侧流控 | CBFC credit | `UB_KV_PFC_BP` 开启时为 CBFC 反压；关闭时无 credit |
| 拥塞控制 | 方案2：CTP CC 端到端 CNP；方案1：1825 RP 下发 rate | 默认无 CC（PFC + doorbell）；方案 1：`UB_KV_CC` |
| RoCE 侧流控 | PFC | PFC |

本文其余部分描述 `push` 路径。`urma` 路径上的两套拥塞控制方案见 §6.6 和
`kv-cache-offload-cc-schemes.md`，它们是历史记录。

## 4. 节点角色（当前方案）

| 节点 | node.csv 类型 | 代码 | 角色 | 流控 |
|------|------|------|------|------|
| ASU（1815e） | `DEVICE` | `UbController` + `UbSsd` | SSD 存储，请求队列，推送数据 | UB 侧，随 `UB_KV_PFC_BP` |
| union | `SWITCH` | `UbSwitch`，`forwardDelay=100ns` | UB 总线，缓冲、打标、VL 调度 | CBFC 或 NONE |
| 1825 | `DPU` | `UbDpu` | UB↔RoCE 网卡：请求队列、doorbell、接收缓冲、RoCE 出口 | UB 侧 CBFC，RoCE 侧 PFC |
| RoCE 交换机 | `SWITCH`，`PFC_DYNAMIC` | `UbSwitch` | RoCE 侧转发 | PFC |
| NPU | `DEVICE`，`PFC_DYNAMIC` | `UbApp` + `UbController` | 请求方，按 QP 发读请求，回硬件 ack | PFC |

## 5. 数据流（NOF 读语义）

- NPU 向 ASU 发一个小的读请求（`KV_READ_REQ`），带 KV 地址、长度、任务 ID 和 QPN。
- ASU 收到请求后，主动把 KV cache 数据写进 NPU 的 HBM（1825 在 RoCE 侧以 RDMA write 发出）。
- 方向：小请求 NPU→ASU，大数据 ASU→NPU。
- **incast 方向**：多个 ASU 同时向同一个 NPU 推 KV 数据（多→1 进 NPU），
  拥塞点落在 1825 的 RoCE 出口与 NPU 侧交换机。

### 5.1 一次读的完整流程

1. **NPU 发请求**：一个 WQE 一个 `KV_READ_REQ`。请求头高 16 位带 batch 内的 IO 个数
   （`KvBatchCount`，默认 1）。
2. **1825 排队**：请求进入该 VL 的请求队列，VL 内每个 QP 一个 FIFO，按 QP 轮转。
3. **1825 doorbell**：该 VL 的接收预留能装下整个 WQE 才把请求发给 ASU。
4. **1815e 拆分**：请求按 batch 拆成若干 IO，每个 IO 进请求队列并扣信用；
   IO 再按 `KvSsdReadUnitBytes`（4KB）拆成读单元，一次全部下发 SSD。
5. **1815e 推送**：每个 4KB 单元读完 SSD 就单独发出，不等整个 IO 的单元到齐。
6. **1825 转发**：数据进入该 VL 的接收缓冲，按（RoCE 口，VL）排队，逐帧发往 RoCE 侧。
7. **硬件 ack**：NPU 网卡每收到一个 `KV_DATA` 帧回一个 `KV_ACK`（对应 RDMA write 的硬件 ack）；
   1825 收到后向 1815e 回同一帧。
8. **释放信用**：1815e 收到 ack 才释放该帧的信用。
9. **完成**：batch 的最后一个 IO 发完后，1815e 向 NPU 发 `KV_CQE`。

## 6. 1825

> 迁移到最新 ns-3-ub 后，1825 实际落地为**网卡直通 + 请求队列**（见 §6.5），不再用
> 早期 `UbGateway1825` 的三语义网关实现。下面 6.1–6.4 是早期的三种语义探讨（背景），
> 保留作参考；6.5 是当前实现，6.6 是 `urma` 路径上的历史方案。

三种语义用属性（enum）切换，核心差异在于"两层拥塞信息如何跨过网关"。

### 6.1 拥塞信息的两个层次

1. **链路级无损反压**（逐跳）：UB 用 credit（CBFC），RoCE 用 PFC pause。
   共同货币是网关出口 buffer 的满度。
2. **端到端拥塞通知**（速率信号）：两侧均为 DCQCN 的 FECN/ECN 标记 + CNP 反馈。

### 6.2 存储转发（StoreAndForward）

- 收完整一个 UB 报文进 buffer，解析后重新封装成 RoCE 侧报文再发。
- 链路级反压：靠 buffer 满度隐式传递（UB 侧不回 credit，RoCE 侧触发 PFC）。
- 端到端信号：两侧各自按本段 queue 独立打 FECN/ECN，不跨网关闭环。
- 代价：整体延迟高、buffer 深。

### 6.3 头翻译（HeaderTranslation / Cut-through）

- 只改写包头（UB LPH/NTH → 以太网+RoCE 头），payload 边到边转发。
- 链路级反压：credit↔PFC 逐事件显式映射。
- 端到端信号：FECN↔ECN 逐字段直通。
- 代价：延迟最低，但字段无 1:1 映射，语义对齐成本最高。

### 6.4 传输终结（TransportTermination / Proxy）

- 1825 是两侧完整协议端点：UB 侧终结 TP 连接，RoCE 侧终结 QP，数据被完整拷贝。
- 链路级反压：完全隔断，网关同时可见两侧状态，主动映射 credit↔PFC。
- 端到端信号：两侧各自构成独立 DCQCN 域，网关在两端各做源/目的，
  内部做 QoS 映射与限速。
- 代价：状态最重、延迟最高、内存最大，但 QoS 语义最完整。

### 6.5 当前实现：`UbDpu`，请求队列 + 有界接收缓冲

1825 落地为**网卡**（`UbDpu : UbSwitch`），不再继承交换机的 store-and-forward 语义，
KV 帧走直通路径 `DirectForwardKvFrame`，不进入交换机的 ingress buffer、VOQ 和调度。

- **请求队列**：每个 VL 一个，VL 内每个 QP 一个 FIFO，按 QP 轮转、每 QP 一轮一个 WQE。
  队列容量 `PullRequestQueueCap`（4096 个包）。
- **doorbell 即许可**：只有该 VL 的接收预留加上本次 doorbell 要新增的预留不超过 `KvRxBuffersBytes`
  （默认 16MB / VL，打开在飞上限时生成器写 2MB）时才放行一个请求。预留随数据帧转发到 RoCE 口
  逐帧释放。
- **预留的两种算法**：`KvWqeReserveBytes` 为 0（默认）时一个请求预留它的整个 WQE 长度，
  所以 16MB 同时容纳 16 个 1MB IO，每条流同一时刻只有 1 个。打开 1815e 在飞上限后生成器把它写成
  约 56KB（份额 25Gbps 时约 40KB）：每条流（一个 1815e 发往一个 NPU）最多预留这么多，与这条流有多少
  WQE、多长无关，
  预留随这条流的数据转发逐步释放。同时能接纳的 IO 数量增加几十倍。这时缓冲也不再需要 16MB：
  生成器打开在飞上限时把它写成 2MB（`KvRxBuffersBytes`），实测与 16MB 的结果逐位相同；不开在飞
  上限时仍是 16MB，见 `kv-cache-offload-inflight-cap-trials.md` 9.4 节。
  见 `kv-cache-offload-inflight-cap-trials.md` 3.3–3.5 节。
- **接收缓冲与出口**：到达的数据按（RoCE 口，VL）排队。端口发送队列只留 2 帧
  （`RoceEgressBytes`），排空时在各 VL 间逐帧轮转补帧。
- **QP 走哪个 RoCE 口**：对（ASU IP，NPU IP，QPN，VL，1825 IP）做哈希取模，每个 QP 固定。
  QP 少时两个 RoCE 口会不均衡。
- **PFC 反压**（`UB_KV_PFC_BP`）：收到 PAUSE 后停住该（RoCE 口，VL）的发送，并停住数据
  走该口的 QP 的 doorbell；帧转发到 RoCE 口之后才把它的 CBFC 信用还给 union，
  反压经 union 传回 1815e。不开时 1825 收到 PAUSE 不减速（`HonorRocePfcPause` 默认 false）。
- **硬件 ack 的转接**：1825 收到 NPU 的 `KV_ACK` 后，向服务该 QP 的 1815e 回同一帧，
  1815e 据此释放信用。UB 出口暂时放不下的 ack 留在队列里，由周期重试发出，不丢弃。
- 可选的 lane 限速（`KvLaneRateBps`、`KvLanePaceDynamic`）：把每个（RoCE 口，VL）限速到
  固定值或按 sink 动态调整。实测不划算，见 findings §0.6。

### 6.6 历史：`urma` 路径上的方案 1 / 方案 2

早期数据走 CTP 事务（`--kv-proto urma`），1825 按 `{源 ASU, 目的 NPU, VL}` 建流状态，
两套拥塞控制用 `--dpu-role` 切换：

- **方案2（端到端 CTP CC，`--dpu-role transparent`）**：FECN 标记 → NPU 发 CNP → ASU 降速，
  反馈要走完整条 ASU↔NPU 链路。1825 不参与控速，只透传 CNP。
- **方案1（1825 RP，`--dpu-role rp`）**：1825 对每条流独立做 AIMD，看到该流 CNP 就乘性减，
  无 CNP 就加性增。rate 有两种下发方式：`--rp-push` 周期推送，或 `--cqe` 由 NPU 的
  `CTP_CQE` 带回 ASU（`OnExternalRate`）。RP 模式不透传 CNP，避免和 ASU 的 DCQCN 双重降速。
  实测收敛比方案2 快 3.6~3.9 倍（findings §17–18）。
- 这套方案在 4MB/8:1 下有已知 bug：直通路径先还 credit 再转发，RoCE 出口被 PFC 反压满时
  丢包（findings §18.4）。

`UbDpu` 里对应的 RP 属性（`Rp*`）和 `CcRole` 仍然保留，只对 `urma` 路径有效。

## 7. 1815e 与 SSD

- **请求队列**（`UB_KV_ASU_QUEUE`）：请求按 batch 拆成 IO，每个 IO 挂在请求方 node 的链上
  （`KvChainGranularity` 可改为按 QP），出队时一次性扣掉整个 IO 的字节。达到
  `KvBigIoThresholdBytes`（128KB）的 IO 还要再扣全局信用。
- **信用**：链信用 `KvChainCreditBytes`（默认 2MB），全局信用 `KvBigCreditBytes`（默认 8MB）。
  IO 开始读 SSD 时一次性扣掉整个长度，之后每收到一帧的 ack 归还一帧，所以信用覆盖
  SSD 读、VL 队列、推送、1825 转发直到 NPU 网卡确认；下游停住时信用被占住，
  后面的 IO 停在请求队列里不再读 SSD。
- **SSD 模型**（`UbSsd`）：每个 1815e 挂 `SsdCount` 块盘，每盘 `LanesPerSsd` 条并行通道负责
  访问延迟，再由盘自己的带宽服务器传出数据。详见 `asu-ssd-storage-model.md`。
- **在飞上限**（`UB_KV_INFLIGHT_CAP`，可选，当前性能最好的设置）：每条流发往一个 NPU、尚未被 NPU
  网卡确认的字节数不超过 `KvInflightShareBps × 基准往返时间 + KvInflightMarginBytes`
  （50Gbps、24KB，取整到 4KB 单元，不低于 2 个单元）。基准往返时间是 1ms 窗口内的最小值。
  大 IO 也计入，不再使用全局信用；收到拥塞通知不做乘法降速。等待在飞量的 IO 轮流取用，
  一个 IO 推出一个单元后重新排队。
- **SSD 队列**（`KvSsdQueueBytes` 24MB，`KvSsdReadAheadUnits` 64）：已交给 SSD 或已读回、尚未推送的
  字节数不超过上限；IO 按请求方排队、轮流提交，一个单元推送后才补交下一个。
- 这两项都关闭时，行为与之前相同：一个 IO 开始时把全部单元交给 SSD，信用在 IO 开始时按整个长度扣除。
- **交换机的 PFC 暂停阈值**：动态阈值 = 剩余共享缓存 >> `AlphaShift`，共享缓存 12MB。生成器默认
  `AlphaShift` 3（空闲时约 1.5MB）；原来的默认值 7 只有 96KB，按 NPU 口 200Gbps 只够排 3.8µs。
  它要和在飞上限一起用：在飞上限让一个 NPU 口上所有流的在飞数据之和低于阈值，暂停降到 0；
  不开在飞上限时阈值调大后暂停仍占端口时间的 30%。

当前方案的完整描述（机制、参数、运行方法、结果、代价）见 `kv-cache-offload-inflight-cap-design.md`；
每一步的实验过程见 `kv-cache-offload-inflight-cap-trials.md`。

## 8. QoS 模型

- 每个 port 16 个 VL。当前负载里 VL 按 ASU 分配（`--pri-high` / `--pri-low`），
  所有 NPU 发往同一组 ASU 的读请求共用同一个 VL，RoCE 交换机的 PFC 也按这个 VL 暂停。
- NPU 对每个（目的 ASU，ASU 端口，优先级）维护一组 QP（`KvQpsPerPort`），请求按在飞字节
  最少分配到 QP；同一 VL 内各组轮转发请求。
- 多优先级隔离（QP→VL 映射）尚未实现，是后续工作。

## 9. 建模边界

- RoCE 侧不建模真实 RoCE 报文：复用 UB 节点，仅替换 L2 流控为 PFC。
  RDMA write 的硬件 ack 用 `KV_ACK` 帧近似，每个 4KB 数据帧回一个。
- KV cache 访问模式与规模由推理模型参数或 `--incast-phases` 生成，ASU/NPU 数量参数化。
- KV-push 协议没有 PSN 和重传：无损靠 UB 侧 credit/接收预留和 RoCE 侧 PFC，
  NPU 超时后不重发，只记录错误（请求后 `KvRequestTimeout` 内没有收到任何数据的 WQE）。
  丢一个请求，对应的任务就不会完成。`KvReReadEnabled` 默认关闭，显式打开时保留超时重读，供有丢包的场景使用。

## 10. 术语约定

- 复用 `CONTEXT.md` 中的 UB 术语（Entity、VL、TP channel、CBFC、CAQM、DCQCN、
  PFC、credit、FECN/ECN、CNP 等）。
- "RoCE 侧 / UB 侧"表示拓扑域，不改变其中节点的 TB 协议栈语义。

## 11. 排障与参数结论

incast 卡死、headroom 定容、PFC/DCQCN 分工、尾丢与重传的完整排查与参数讨论，
见 `kv-cache-offload-ub-roce-findings.md`；当前方案的关键参数和实测性能在其第 0 节。
从 ECN 标记到 PFC 暂停的反应时间分析、base 方案和快速检测的实测见
`kv-cache-offload-ecn-pfc-reaction-analysis.md`。当前方案（1815e 在飞上限，加上 1825 按流预留接收
缓冲、1815e 的 SSD 队列、交换机暂停阈值）的完整描述见 `kv-cache-offload-inflight-cap-design.md`，
按时间顺序的实验过程和资源占用见 `kv-cache-offload-inflight-cap-trials.md`。多个 ASU 打少数 NPU 的
场景（8 个 ASU、16 个端口、每个（NPU，ASU 端口）2 个 QP，打 1 个或 4 个 NPU）：打 1 个 NPU 时各种
设置都是 95%–98%，打 4 个 NPU 时不开在飞上限 57%、开在飞上限 91%–92% 且 PFC 暂停为 0。
