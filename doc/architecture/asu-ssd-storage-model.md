# ASU SSD 存储模型（`UbSsd`）

> 目标：给 ASU（1815e + SSD）补上存储侧建模。没有它时 ASU 的读是 0 延迟、无限带宽，
> 会低估 ASU 侧时延、把瓶颈错算到网络侧。
>
> 本文描述当前实现 `src/unified-bus/model/ub-ssd.{h,cc}`。早期设想的
> 「按 Jetty 分队列 + WRR 按请求个数调度 + 固定延迟」已被下面这版取代，差异见第 6 节。

## 1. 参数

| 属性 | 默认值 | 说明 |
|------|--------|------|
| `ReadLatency` | 73 µs | 单次 4KB 读访问延迟的中位数；每次访问抽一个对数正态随机值 |
| `WriteLatency` | 80 µs | 写访问延迟的中位数 |
| `LatencySigma` | 0.36 | 访问延迟对数正态的 σ；p99 ≈ 中位数 × exp(2.33σ) ≈ 2.3 倍 |
| `LatencySigmaLoadDelta` | 0.04 | 盘上在飞单元数达到 `LatencySigmaLoadTo` 时，σ 额外增加的量 |
| `LatencySigmaLoadFrom` / `LatencySigmaLoadTo` | 192 / 256 | 在飞单元数从 192 增到 256 的过程中，σ 线性加上 `LatencySigmaLoadDelta`（队列越深，延迟越分散） |
| `Bandwidth` | 11.6 GB/s | 单块盘的顺序带宽（PCIe 5.0 x4 NVMe 量级） |
| `BandwidthSigma` | 1.0 | 传输时间的对数正态 σ（控制器 / PCIe 抖动）；0 表示传输时间固定 |
| `SsdCount` | 5 | 一个 1815e 后面的盘数；请求按 `jettyNum % SsdCount` 落盘 |
| `LanesPerSsd` | 512 | 一块盘同时能处理多少个访问；超过的请求排队等通道 |

`LanesPerSsd` 的取值来自「带宽 × 延迟 / 4KB」：11.6 GB/s × 73 µs / 4 KB ≈ 208，取 512 留出余量，
让盘在轻载时不因通道数排队。

`gen_case.py` 的对应参数：`--ssd-read-latency`、`--ssd-write-latency`、`--ssd-latency-sigma`、
`--ssd-bandwidth`、`--ssd-bandwidth-sigma`、`--ssd-count`、`--ssd-lanes`。

## 2. 请求怎么落盘

- 每个 1815e 挂一个 `UbSsd`，里面有 `SsdCount` 块相互独立的盘，各自有通道和带宽服务器。
- 调用方用 `SubmitRead(jettyNum, bytes, done, chargeLatency)` 提交一个读单元：
  `jettyNum % SsdCount` 决定落到哪块盘，`bytes` 决定传输时间，服务完调用 `done`。
- KV-push 路径（`UbController::SubmitKvRead`）把一个 IO 按 `KvSsdReadUnitBytes`（4KB）拆成
  读单元，一次全部提交，每个单元的 `jettyNum = taskId × 64 + ioIndex`，所以同一个 IO 的
  单元落在同一块盘上。
- `urma` 路径在 `UbTransaction` 里按 TA segment 调用 `SubmitRead` / `SubmitWrite`，
  用 `chargeLatency = false` 让一个事务的固定延迟只在第一个 segment 收一次。

## 3. 两级服务

每个读单元依次经过两级，两级都会排队：

1. **访问级（通道）**：取这块盘上最先空闲的通道，占用一个随机访问延迟
   （中位数 `ReadLatency`，σ 随该盘在飞单元数增大）。`LanesPerSsd` 个通道都忙时，
   新单元要等最早的通道空出来。
2. **传输级（带宽服务器）**：访问完成后，在盘的带宽服务器上按 `bytes / Bandwidth`
   的传输时间串行传出，传输时间带 `BandwidthSigma` 的抖动。

两级都做完才触发 `done`。所以：

- **小 IO**（4KB 级）主要受访问延迟和通道数限制：一块盘每秒最多约
  `LanesPerSsd / ReadLatency` ≈ 700 万次访问。
- **大 IO** 受带宽限制：一块盘 11.6 GB/s，5 块盘合计 58 GB/s，约为 200G 网卡（25 GB/s）
  的两倍，网络侧仍是瓶颈；`SsdCount = 1` 时 SSD 成为瓶颈。

## 4. 盘内调度

同一块盘上等待的单元按 **IO 轮转**：`UbSsd::PickNext` 从上一次服务的 IO 的下一个开始，
轮流从每个 IO 的队列里取一个单元。这样一个 1MB IO 的 256 个单元不会排在某个 4KB IO
前面，小 IO 的单元能及时拿到通道。

队列的 key 是 `jettyNum`，即 KV-push 路径上的（taskId, ioIndex）。

**实际效果取决于单元提交的节奏。** 盘上有 512 条通道，单元一提交就能拿到通道，然后按提交的先后
在带宽服务器上排队。所以上面的轮转只在"盘里的单元数不超过通道数、并且是陆续提交"时才起作用；
如果一个阶段的全部单元在同一时刻提交，传输顺序就是提交顺序，先提交的那批数据整体排在前面。
实测（混合负载，一个阶段的请求一次全部交给 SSD，见 `kv-cache-offload-inflight-cap-trials.md` 3.7 节）：
一个 ASU 上 8 个 NPU 各有 16MB 小 IO，先到的 NPU 的数据先传完，8 个 NPU 的小 IO 阶段因此相隔约
0.27ms 逐个开始。

要让各个请求方的数据交错传出，需要在提交一侧控制：1815e 按 NPU 轮流提交单元，并限制已提交、
尚未推送的字节数（`KvSsdQueueBytes`，默认 24MB；`KvSsdReadAheadUnits`，默认每个 IO 64 个单元）。
这两个参数为 0 时，一个 IO 的全部单元在开始时一次提交。

## 5. 观测

`SsdServiceNotify`（写到 `SsdTrace_node_<id>.csv`）记录每个单元的服务时长和提交时盘上的
在飞数（队列深度），用来算 SSD 侧的逗留时间 p50/p99。`GetServedRequests` 和
`GetTransferBusyTime` 给出每块盘的请求数和传输忙时（利用率 = 忙时 / 运行时长）。

## 6. 与早期设想的差异

| 早期设想 | 当前实现 | 原因 |
|---|---|---|
| 固定延迟 50 µs | 对数正态随机延迟，中位数 73 µs，σ 随负载增大 | 按真实单盘 4KB 随机读的分布拟合，尾部延迟对 IO 完成时间的 p99 影响很大 |
| 按 Jetty 分 8 个队列、WRR 按请求个数加权 | 每块盘一个 IO 轮转的队列组，无权重 | 负载里 IO 大小差异大，按个数加权无法表达公平性；按 IO 轮转足够 |
| 服务时间 = 延迟 + bytes / 带宽，单服务器串行 | 每盘多通道并行访问 + 带宽服务器串行传输 | 单服务器会让 4KB 访问也互相串行，盘的 IOPS 被压到 1/延迟 量级 |
| 写方向用「延迟 ACK」简化 | `SubmitWrite` 与读同构，仅在 `urma` 路径使用 | KV-push 当前只建模读；写方向没有单独的反压建模 |
