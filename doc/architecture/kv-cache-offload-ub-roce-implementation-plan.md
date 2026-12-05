# KV Cache SSD 卸载 UB↔RoCE 网关 — 实施计划与现状

> 本文原先是第一版实施计划（`UbGateway1825` 三语义网关）。项目后来改为 KV-push 协议 +
> `UbDpu` 网卡形态，这里改成「当前状态 + 剩余工作」，原计划里已经不做的条目保留在第 5 节
> 作为记录。架构见 `kv-cache-offload-ub-roce.md`，排障过程见 `kv-cache-offload-ub-roce-findings.md`。

## 0. 目标回顾

验证推理 KV cache 卸载场景下 UB↔RoCE 异构链路的 QoS 性能，核心是
**UB 与 RoCE 之间拥塞信息的传递**。协议不保真，只求语义与性能对齐。

## 1. 已落地

| 模块 | 状态 | 说明 |
|---|---|---|
| 拓扑与 case 生成 | 完成 | `scratch/kv-offload-incast/gen_case.py`：4 ASU / 2 union / 2×1825 / RoCE 交换机 / NPU，ASU、NPU 数、带宽、负载都可参数化 |
| 网关节点 | 完成，形态已变 | 不是原计划的 `UbGateway1825`，而是 `UbDpu`（网卡，继承 `UbSwitch` 的直通路径）。node.csv 里写 `DPU`。三语义没有实现，只落地了「直通 + 请求队列 + 有界接收缓冲」 |
| 两条读路径 | 完成 | `--kv-proto urma`（CTP 事务，早期模型）和 `--kv-proto push`（KV-push，当前方案） |
| KV-push 协议 | 完成 | `UbKvHeader`（24B）：`KV_READ_REQ`、`KV_DATA`、`KV_CREDIT`、`KV_CQE`、`KV_CNP`、`KV_ACK` |
| 1825 请求队列与 doorbell | 完成 | 每 VL 一个请求队列、每 QP 一个 FIFO；接收预留能装下整个 WQE 才 doorbell |
| 1815e 请求队列 | 完成 | 按请求方 node（或 QP）挂链，链信用 + 大 IO 全局信用；信用在 1825 的 ack 到达后按帧归还 |
| 4KB 子 IO 单独推送 | 完成 | SSD 读完一个 4KB 单元就推一个，不再等整个 IO 到齐合并 |
| RDMA write 硬件 ack | 完成 | NPU 每收一个 `KV_DATA` 帧回 `KV_ACK`，1825 转给 1815e，1815e 据此归还该帧的信用 |
| SSD 模型 | 完成 | `UbSsd`：每盘多通道 + 带宽服务器，见 `asu-ssd-storage-model.md` |
| PFC 反压 | 完成 | `UB_KV_PFC_BP`：1825 被 PAUSE 时扣住 CBFC 信用并停 doorbell，反压传回 ASU |
| 方案 1（`UB_KV_CC`） | 完成，默认不开 | NPU 回 CNP，1825 按 QP 最近转发量调整 1815e 的信用；实测没有吞吐收益（分析文档第 7 节） |
| 1825 快速检测（`UB_KV_FAST_DETECT`） | 完成，默认不开 | 1825 按 RoCE 口排队长度提前通知 1815e；实测没有吞吐收益（分析文档第 6、7 节） |
| RoCE 侧 IPQCN（`UB_KV_IPQCN`） | 完成，默认不开 | 1825 按 RoCE 侧 CNP 定速；PFC 暂停占比约 1%，吞吐没有提高 |
| 1815e 在飞上限（`UB_KV_INFLIGHT_CAP`） | 完成，默认不开 | 每条流发往一个 NPU 的在飞数据不超过 份额 × 基准往返 + 余量；大 IO 也计入；等待的 IO 轮流取用 |
| 1825 按流预留接收缓冲 | 完成 | `KvWqeReserveBytes`：打开在飞上限后每条流最多预留约 56KB，缓冲保持 16MB |
| 1815e 的 SSD 队列 | 完成 | `KvSsdQueueBytes` 24MB、按请求方轮流提交、每个 IO 预读 64 个单元 |
| 在飞上限按公式算、1825 只在确认里带信息（`UB_KV_ACK_CREDIT`） | 完成，默认不开 | 速率 = NPU 端口带宽 ÷ 正在发送的 1815e 数量（1825 写在确认里），在飞上限 = 16KB + 速率 ÷ 8 × NAND 周期 × alpha ÷ 2；吞吐和 `UB_KV_INFLIGHT_CAP` 相同，份额不用手工指定（试验记录 9.17） |
| 多优先级隔离 | 未做 | 当前负载只有按 ASU 分组的两个 VL，没有 QP→VL 的优先级映射 |

## 2. 当前默认配置（KV-push）

```bash
python3 scratch/kv-offload-incast/gen_case.py --output-dir <CASE> \
    --kv-proto push --kv-pfc-bp --kv-asu-queue \
    --kv-qps-per-port 16 --kv-chain-credit 4MB --kv-big-credit 64MB
python3.12 ./ns3 run --no-build 'scratch/ub-quick-example --case-path=<CASE>'
```

生成器的 `--kv-proto` 默认值仍是 `urma`，跑当前方案时必须显式写 `--kv-proto push`。

吞吐最高的设置是在上面的命令里再加 `--kv-inflight-cap`（1815e 在飞上限：份额 50Gbps、余量 24KB、
SSD 队列 24MB、预读 64 个单元；1825 按流预留约 56KB）。8 个 NPU、每个（NPU，ASU 端口）
`1MBx8,64KBx128` 的负载下，窗口吞吐是：

| 场景 | 在飞上限 | 不开在飞上限 |
|---|---|---|
| 大小 IO 混合、共用 VL | 1179G（74%） | 571G（36%） |
| 大小 IO 混合、分 VL | 1162G（73%） | 576G（36%） |
| 纯 1MB、分 VL | 1227G（77%） | 838G（52%） |
| 纯 1MB、共用 VL | 1318G（82%） | 710G（44%） |

都是种子 1、零丢包；在飞上限下 PFC 暂停占 1825 端口时间的 0%，不开时是 17%–53%。
完整过程见 `kv-cache-offload-inflight-cap-trials.md`。

## 3. 剩余工作

- [ ] 1825 的 RoCE 口选择：现在按（ASU IP, NPU IP, QPN, VL, 1825 IP）静态哈希，QP 少时两口不均。
- [ ] RoCE 交换机 PFC 阈值默认值：实验里 1.5MB（`AlphaShift` 3）优于默认 96KB，是否改默认待定。
- [ ] 多优先级：QP→VL 映射与高优先级流在 incast 下的延迟保证。
- [ ] 显式打开 `KvReReadEnabled`（默认关闭）与 1815e 请求队列同时使用时的回归。
- [ ] 单测：`KV_ACK` 路径（NPU→1825→1815e）和信用归还目前只靠端到端 case 验证，没有单元测试。
- [ ] 在飞上限、1825 按流预留、1815e 的 SSD 队列都只靠端到端 case 验证；`KvSsdQueueBytes` 的
  轮转和额度归还没有单元测试。
- [ ] 在飞上限的余量上限由 PFC 阈值决定（32KB 时 PFC 占 4%），阈值或拓扑变化时需要重新扫描。
- [ ] 在飞上限是否作为生成器的默认值：目前是可选开关，默认不开。

## 4. 证据计划

| 指标 | 定义 | 来源 |
|---|---|---|
| 读延迟 | NPU 发出请求到 KV 全部到达，分 IO 大小 / VL 统计 p50 / p99 | `runlog/KvIoTrace_node_*.csv` |
| 吞吐 | 窗口吞吐 = 完成字节 / （最后一个完成 − 第一个请求）；稳态 = 某时间段内 sink 口平均占用 | `output/throughput.csv`、`PortTrace` |
| 丢包 | 运行时丢包计数与原因 | 运行日志 summary |
| PFC / CBFC | PAUSE 次数、信用占用 | `PfcDynamicTrace`、`CbfcTrace` |
| SSD 逗留 | 单元在 SSD 的服务时长与队列深度 | `SsdTrace_node_*.csv` |

批量跑一组场景可以用 `scratch/kv-offload-incast/run_ack_sweep.py`（多个 NPU 共用 VL、
大 IO / 小 IO / 混合）。

## 5. 原计划中未实现的部分

- `UbGateway1825` 类与三语义枚举（存储转发 / 头翻译 / 传输终结）：讨论保留在架构文档 §6.1–6.4，
  实现选择了网卡直通。
- 1825 作为两侧 DCQCN 域的端点：只在 `urma` 路径的方案 1（1825 RP）里做过，见
  `kv-cache-offload-cc-schemes.md`。
- 三语义各自的单测：没有对应实现，未写。
