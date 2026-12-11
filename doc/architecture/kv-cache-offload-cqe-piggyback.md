# CQE 捎带：架构与时序

CQE 捎带（`--kv-qp-dcqcn` / `UB_KV_QP_DCQCN`，默认关闭）是 KV-push 读路径上的一种流控方案：
1825（`UbDpu`）按（请求方 NPU，QPN）算 DCQCN 速度，经读单元的完成通知带到 1815e
（`UbController`），1815e 用这个速度决定该 QP 的信用链有多大。

名字来自最早的设计"速度放在完成通知帧里"；实现里速度是一条单独的 `KV_CREDIT` 帧，在该 QP
下一次确认之前发出（见 `kv-cache-offload-cc-schemes.md` 第 8.6 节读数 3）。下面的两张图按实现画。

打开这个开关会同时打开 `--kv-cc`、按 QP 挂链（`KvChainGranularity = QP`）和按单元扣信用
（`KvChargePerUnit = true`）。

## 1. 角色与状态

| 部件 | 位置 | 这个方案里维护的状态 |
|---|---|---|
| NPU | 计算节点 | 发读请求（WQE）；收 RDMA 写；收到带 FECN 的数据后回 CNP，同一 QP 每 50µs 最多一个 |
| union | UB 侧 | 按 VL 做 CBFC 反压 |
| RoCE 交换机 | 1825 与 NPU 之间 | 出口队列超过阈值时给数据帧打 FECN |
| 1815e（`UbController`） | ASU 存储节点 | 每（请求方 NPU，QPN）一条链 `{total, free}`；一个 NPU 的所有 QP 链共用一份节点总信用 `KvChainCreditBytes`；按 4KB 单元扣额度 |
| 1825（`UbDpu`） | ASU 存储节点 | 请求队列、接收预留、SSD 门铃；每（NPU，QPN）的 DCQCN 速度（bps）、`alpha`、上次降速时间、待发标记 |
| SSD | ASU 存储节点 | 4KB 页；NVMe SQ/CQ |

关键点：速度在 1825 上按 QP 维护，额度在 1815e 上按 QP 执行。两边通过 `KV_CREDIT` 帧
（字 = 速度，单位 Mbit/s）和读单元的确认同步。

## 2. 架构图

```mermaid
flowchart LR
  subgraph NPU["NPU 计算节点"]
    REQ["读请求引擎<br/>一批 4KB 单元的 WQE"]
    NIC["NPU 网卡<br/>RDMA 写目标"]
    CNPG["拥塞通知<br/>同一 QP 50µs 一个 CNP"]
  end

  subgraph NET["网络"]
    UN["union<br/>CBFC 按 VL 反压"]
    RSW["RoCE 交换机<br/>出口队列超阈值打 FECN"]
  end

  subgraph ASU["ASU 存储节点"]
    CTL["1815e UbController<br/>每 (NPU,QPN) 一条链<br/>节点总信用 KvChainCreditBytes"]
    DPU["1825 UbDpu<br/>请求队列 / 接收预留 / SSD 门铃<br/>每 (NPU,QPN) 的 DCQCN 速度"]
    SSD["SSD<br/>4KB 页 / SQ / CQE"]
  end

  REQ -->|"1 读请求 WQE（门铃）"| UN
  UN -->|"2"| DPU
  DPU -->|"3 预留够装整个 WQE 才放行"| CTL
  CTL -->|"4 链扣 4KB 单元额度，推单元"| DPU
  DPU -->|"5 NVMe 读：写 SQ + 敲门铃"| SSD
  SSD -->|"6 数据 DMA 到 staging，写 CQE"| DPU
  DPU -->|"7 RDMA 写"| RSW
  RSW -->|"8 数据（拥塞时带 FECN）"| NIC
  NIC -->|"9 KV_ACK"| DPU
  DPU -->|"10 单元确认：归还 4KB 额度"| CTL
  NIC -.->|"11 带 FECN 时回 KV_CNP"| DPU
  DPU -.->|"12 速度随 KV_CREDIT 帧到 1815e，重算链大小"| CTL

  classDef npu fill:#fee
  classDef asu fill:#eef
  classDef net fill:#efe
  class REQ,NIC,CNPG npu
  class CTL,DPU,SSD asu
  class UN,RSW net
```

实线是一次读单元的数据面，虚线是这个方案特有的反馈：**每个 QP 的速度从 1825 回到 1815e，而不是
由 1815e 自己估**。

## 3. 时序图

一次 4KB 读单元的完整闭环，含一次拥塞反馈和一次定时回升：

```mermaid
sequenceDiagram
  autonumber
  participant N as NPU
  participant R as RoCE 交换机
  participant D as 1825（UbDpu）
  participant C as 1815e（UbController）
  participant S as SSD

  Note over C: 链按（请求方 NPU，QPN）组织<br/>同一 NPU 的所有链共用节点总信用
  C->>C: 从该 QP 的链扣一个 4KB 单元
  C->>D: KV 单元（4KB）
  D->>S: NVMe 读命令（写 SQ，敲门铃）
  S-->>D: 数据 DMA 到 staging，写 CQE
  D->>R: RDMA 写
  R->>N: 数据（拥塞时带 FECN）
  N-->>D: KV_ACK（该单元到达）
  D-->>C: 单元确认，归还一个 4KB 单元

  opt 数据帧带 FECN
    N->>D: KV_CNP（同一 QP 每 50µs 最多一个）
    D->>D: 速度 = max(速度 × (1 − α/2), 1Gbps)<br/>α = (1 − 1/256) × α + 1/256
    D-->>C: KV_CREDIT（字 = 速度，Mbit/s）<br/>先于该 QP 的下一次确认发出
    C->>C: 链大小 = clamp(速度 × KvNandCycle ÷ 2,<br/>2 × 4KB, min(KvCcMaxCreditBytes, KvChainCreditBytes))
  end

  loop 每 KvIpqcnTimer（55µs），速度未到线速时
    D->>D: 速度 += 40Mbps<br/>（自上次降速已发 10MB 以上则 += 100Mbps）
  end
```

三处容易看错的地方：

- **额度在 1815e，速度在 1825。** 1815e 不测拥塞，它只把 1825 给的 QP 速度换算成链的大小。
- **速度是一条单独的帧。** 它不随确认帧捎带，而是作为 `KV_CREDIT` 在该 QP 下一次确认之前发出；
  同一 QP 只保留最新一条，出口队列满时先记待发。
- **扣额度发生在单元交给 SSD 之前**（2026-12-09 起）。这正是和默认方案的关键差别：1815e 里没有
  提前读出、堆在 1825 接收缓冲里的数据。

## 4. 额度与速度规则

| 量 | 规则 | 默认值 |
|---|---|---|
| 每个 QP 的链 | `速度 × KvNandCycle ÷ 2`，即"速度跑半个 NAND 周期"的字节数 | 400Gbps 时 1.83MB |
| 链下限 / 上限 | 不少于 2 个 4KB 单元；不超过 `min(KvCcMaxCreditBytes, KvChainCreditBytes)` | 4MB / 2MB |
| 节点总信用 | 一个 NPU 的所有 QP 链共用 | `KvChainCreditBytes`（模型默认 2MB，第 7 节的实验取 4MB） |
| 扣 / 还 | 按 4KB 单元扣，1825 确认一个单元还一个单元 | `KvSsdReadUnitBytes` = 4096 |
| 降速 | 收到该 QP 的 CNP：`速度 × (1 − α/2)`，`α` 向 1 靠拢；50µs 内最多一次 | `KvIpqcnCnpPeriod` 50µs、`KvIpqcnAlphaGain` 1/256 |
| 回升 | 每 55µs 加 40Mbps；自上次降速已发 10MB 以上改加 100Mbps（DCQCN HAI） | `KvIpqcnTimer` 55µs、`KvIpqcnRateAi` 40Mbps、`KvIpqcnRateHai` 100Mbps、`KvIpqcnByteThreshold` 10MB |
| 速度范围 | 从线速起步，不低于 1Gbps | `KvIpqcnLineRate` 400Gbps、`KvIpqcnMinRate` 1Gbps |

## 5. 实测上的三个结论

数据见 `kv-cache-offload-cc-schemes.md` 第 8.5、8.6、8.9、8.11 节和定位文档第 13.10、13.12 节。

1. **按速度算出的额度大部分时间不起限制作用。** 1825 算出的 QP 速度多数时候在 280–390Gbps，
   换算出的额度是默认方案（每 QP 480–500KB）的三到四倍。
2. **降速幅度太小，是算法本身决定的。** 每次只降 `α/2`，`α` 从 1/256 起步、每次只多 1/256，
   速度一回到线速就复位；每个 QP 每毫秒只被降约 2 次，所以单次降幅约 0.2%。
3. **单波比默认方案低 15%–17% 的原因仍未查到。** 改成交给 SSD 之前扣额度后，单波 589 → 603Gbps
   没有变化；把每 QP 额度压到与默认方案相同的 490KB 也只到 615Gbps。持续到达和打 1 个 NPU
   反而明显变差（20 波 691–764 → 212–222Gbps），已查到的限制是链的额度太小。

## 6. 关联文档

- 方案全貌、参数与对比矩阵：`kv-cache-offload-cc-schemes.md` 第 7、8 节
- 定位过程：`kv-cache-offload-long-run-diagnosis.md` 第 13 节
- 在飞上限（默认方案）：`kv-cache-offload-inflight-cap-design.md`、`kv-cache-offload-inflight-cap-trials.md`
