// SPDX-License-Identifier: GPL-2.0-only
#include "ns3/ub-dpu.h"
#include "ns3/ub-utils.h"

#include "ns3/ub-datatype.h"
#include "ns3/ub-datalink.h"
#include "ns3/ub-header.h"
#include "ns3/ub-network-address.h"
#include "ns3/ub-pfc.h"
#include "ns3/ub-port.h"
#include "ns3/enum.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <set>

namespace ns3 {

NS_OBJECT_ENSURE_REGISTERED(UbDpu);
NS_LOG_COMPONENT_DEFINE("UbDpu");

UbDpu::UbDpu() = default;

UbDpu::~UbDpu() = default;

TypeId
UbDpu::GetTypeId()
{
    static TypeId tid =
        TypeId("ns3::UbDpu")
            .SetParent<UbSwitch>()
            .SetGroupName("UnifiedBus")
            .AddConstructor<UbDpu>()
            .AddAttribute("UbFlowControl",
                          "Flow-control mechanism for UB-side ports.",
                          EnumValue(FcType::CBFC),
                          MakeEnumAccessor<FcType>(&UbDpu::m_ubFlowControlType),
                          MakeEnumChecker(FcType::NONE, "NONE",
                                          FcType::CBFC, "CBFC",
                                          FcType::CBFC_SHARED, "CBFC_SHARED"))
            .AddAttribute("RoceFlowControl",
                          "Flow-control mechanism for RoCE-side ports.",
                          EnumValue(FcType::PFC_DYNAMIC_PAPER),
                          MakeEnumAccessor<FcType>(&UbDpu::m_roceFlowControlType),
                          MakeEnumChecker(FcType::NONE, "NONE",
                                          FcType::PFC_FIXED, "PFC_FIXED",
                                          FcType::PFC_DYNAMIC, "PFC_DYNAMIC",
                                           FcType::PFC_DYNAMIC_PAPER, "PFC_DYNAMIC_PAPER"))
            .AddAttribute("HonorRocePfcPause",
                           "When true, a VL's RoCE egress is held while the RoCE switch "
                           "PFC-pauses it and restarts on the resume frame. When false (the "
                           "real 1825 behavior) the 1825 keeps sending at its own pace and "
                           "never throttles on a received pause.",
                           BooleanValue(false),
                           MakeBooleanAccessor(&UbDpu::m_honorRocePfcPause),
                           MakeBooleanChecker())
            .AddAttribute("CcRole",
                          "Congestion-control role of the DPU: TRANSPARENT (pure forwarder) or "
                          "RP (RoCE reaction point that rate-limits data toward the RoCE side).",
                          EnumValue(CcRole::TRANSPARENT),
                          MakeEnumAccessor<CcRole>(&UbDpu::m_ccRole),
                          MakeEnumChecker(CcRole::TRANSPARENT, "TRANSPARENT",
                                          CcRole::RP, "RP"))
            .AddAttribute("GradedBackpressure",
                          "When true, the DPU acts as a per-side CC terminus for graded hop-by-hop "
                          "backpressure: on receiving an FECN-marked ASU->NPU data packet (the union "
                          "marks it from its own local backlog), the DPU sends a local cut-CNP back "
                          "to the source ASU, so each hop runs its own local CC.",
                          BooleanValue(false),
                          MakeBooleanAccessor(&UbDpu::m_gradedBackpressureEnabled),
                          MakeBooleanChecker())
            .AddAttribute("GradedCnpInterval",
                          "Minimum interval between local cut-CNPs sent to one flow when "
                          "GradedBackpressure is on.",
                          TimeValue(MicroSeconds(50)),
                          MakeTimeAccessor(&UbDpu::m_gradedCnpInterval),
                          MakeTimeChecker())
            .AddAttribute("PullMode",
                          "1825 doorbell pull: NPU READ/WRITE requests queue on this DPU (the "
                          "1825 request queue) and are actively doorbell-delivered to the "
                          "source ASU while the flow's in-flight data stays below "
                          "PullWindowBytes. The request delivery is the grant; the ASU side "
                          "carries no CBFC credit in this mode.",
                          BooleanValue(false),
                          MakeBooleanAccessor(&UbDpu::m_pullMode),
                          MakeBooleanChecker())
            .AddAttribute("KvRxBuffersBytes",
                          "KV-push: per-VL receive buffer on the 1825 (bytes). A request is "
                          "doorbelled only when the buffer can absorb the whole WQE, so this "
                          "bounds the backlog and the WQE concurrency per VL.",
                          UintegerValue(16 * 1024 * 1024),
                          MakeUintegerAccessor(&UbDpu::m_kvRxBuffersBytes),
                          MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvWqeReserveBytes",
                          "KV-push: with the 1815e in-flight cap on, each flow (one 1815e pushing "
                          "to one requester) reserves at most this much of the receive buffer, "
                          "whatever the number and length of its WQEs (the 1815e has at most its "
                          "cap of the flow on the way); the hold shrinks as the flow's data is "
                          "forwarded. 0: every WQE reserves its whole length.",
                          UintegerValue(0),
                          MakeUintegerAccessor(&UbDpu::m_kvWqeReserveBytes),
                          MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvEgressVlCount",
                          "1825 RoCE egress: number of egress VLs the data is spread over (see "
                          "KvEgressVlMode). 1 = the request's own VL, as before.",
                          UintegerValue(1),
                          MakeUintegerAccessor(&UbDpu::m_kvEgressVlCount),
                          MakeUintegerChecker<uint32_t>())
            .AddAttribute("KvEgressVlMode",
                          "1825 RoCE egress: QP spreads the QPs of every requester over the egress "
                          "VLs (requesters share each VL); NPU gives each group of requesters its own.",
                          EnumValue(KvEgressVlMode::KV_EGRESS_VL_QP),
                          MakeEnumAccessor<KvEgressVlMode>(&UbDpu::m_kvEgressVlMode),
                          MakeEnumChecker(KvEgressVlMode::KV_EGRESS_VL_QP, "QP",
                                          KvEgressVlMode::KV_EGRESS_VL_NPU, "NPU"))
            .AddAttribute("KvEgressVlBase",
                          "1825 RoCE egress: first egress VL of the requester groups.",
                          UintegerValue(1),
                          MakeUintegerAccessor(&UbDpu::m_kvEgressVlBase),
                          MakeUintegerChecker<uint32_t>())
            .AddAttribute("KvCnpWindow",
                           "KV-push scheme 1: on a QP's CNP the 1825 sets the QP's credit at the 1815e to what "
                           "it forwarded for that QP over this recent window (times KvCnpFactor, at least "
                           "KvCnpFloorWqes WQEs). The window must cover the SSD round trip.",
                           TimeValue(MicroSeconds(50)),
                           MakeTimeAccessor(&UbDpu::m_kvCnpWindow),
                           MakeTimeChecker())
            .AddAttribute("RoceEgressBytes",
                           "Capacity of each RoCE-side port's transmit queue (bytes): like a MAC "
                           "FIFO it holds a couple of frames, refilled per frame by round robin over "
                           "the VLs, so a PFC PAUSE leaves at most this much of a VL still going out.",
                           UintegerValue(2 * 4140),
                           MakeUintegerAccessor(&UbDpu::m_roceEgressBytes),
                           MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvIpqcnCnpPeriod",
                          "1825 RoCE IPQCN (UB_KV_IPQCN): the least time between two rate "
                          "decreases for one destination NPU; the CNPs of all its QPs in that "
                          "time count as one.",
                          TimeValue(MicroSeconds(50)),
                          MakeTimeAccessor(&UbDpu::m_kvIpqcnCnpPeriod),
                          MakeTimeChecker())
            .AddAttribute("KvIpqcnAlphaGain",
                          "1825 RoCE IPQCN: g of the alpha update alpha = (1 - g) alpha + g after "
                          "a decrease.",
                          DoubleValue(1.0 / 256.0),
                          MakeDoubleAccessor(&UbDpu::m_kvIpqcnAlphaGain),
                          MakeDoubleChecker<double>(0.0, 1.0))
            .AddAttribute("KvIpqcnLineRate",
                          "1825 RoCE IPQCN: the most a destination NPU's sending rate may be.",
                          DataRateValue(DataRate("400Gbps")),
                          MakeDataRateAccessor(&UbDpu::m_kvIpqcnLineRate),
                          MakeDataRateChecker())
            .AddAttribute("KvIpqcnInitialRate",
                          "1825 RoCE IPQCN: a destination NPU's sending rate until its first CNP.",
                          DataRateValue(DataRate("400Gbps")),
                          MakeDataRateAccessor(&UbDpu::m_kvIpqcnInitialRate),
                          MakeDataRateChecker())
            .AddAttribute("KvIpqcnMinRate",
                          "1825 RoCE IPQCN: the least a destination NPU's sending rate may be "
                          "cut to.",
                          DataRateValue(DataRate("1Gbps")),
                          MakeDataRateAccessor(&UbDpu::m_kvIpqcnMinRate),
                          MakeDataRateChecker())
            .AddAttribute("KvIpqcnRateAi",
                          "1825 RoCE IPQCN: target rate increase per recovery event (DCQCN AI).",
                          DataRateValue(DataRate("40Mbps")),
                          MakeDataRateAccessor(&UbDpu::m_kvIpqcnRateAi),
                          MakeDataRateChecker())
            .AddAttribute("KvIpqcnRateHai",
                          "1825 RoCE IPQCN: target rate increase per recovery event once both "
                          "counters passed KvIpqcnFastRecovery (DCQCN HAI).",
                          DataRateValue(DataRate("100Mbps")),
                          MakeDataRateAccessor(&UbDpu::m_kvIpqcnRateHai),
                          MakeDataRateChecker())
            .AddAttribute("KvIpqcnTimer",
                          "1825 RoCE IPQCN: period of the timer-driven rate increase (DCQCN "
                          "rate increase timer).",
                          TimeValue(MicroSeconds(55)),
                          MakeTimeAccessor(&UbDpu::m_kvIpqcnTimer),
                          MakeTimeChecker())
            .AddAttribute("KvIpqcnByteThreshold",
                          "1825 RoCE IPQCN: bytes sent without a CNP per byte-counter-driven rate "
                          "increase (DCQCN byte counter).",
                          UintegerValue(10 * 1024 * 1024),
                          MakeUintegerAccessor(&UbDpu::m_kvIpqcnByteThreshold),
                          MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvIpqcnFastRecovery",
                          "1825 RoCE IPQCN: timer and byte events of fast recovery (DCQCN "
                          "RPG_THRESHOLD); the hyper increase starts after that many of both.",
                          UintegerValue(5),
                          MakeUintegerAccessor(&UbDpu::m_kvIpqcnFastRecovery),
                          MakeUintegerChecker<uint32_t>())
            .AddAttribute("KvIpqcnBurstBytes",
                          "1825 RoCE IPQCN: the most bytes a destination NPU's pacer may send at "
                          "once.",
                          UintegerValue(8 * 1024),
                          MakeUintegerAccessor(&UbDpu::m_kvIpqcnBurstBytes),
                          MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvNpuShareBps",
                          "1825 fast detection (UB_KV_FAST_DETECT): the part of the NPU's port this "
                          "1825 may fill; sending more than it is the first sign of congestion.",
                          DataRateValue(DataRate("100Gbps")),
                          MakeDataRateAccessor(&UbDpu::m_kvNpuShareBps),
                          MakeDataRateChecker())
            .AddAttribute("KvRateWindow",
                          "1825 fast detection: the window the bytes sent to an NPU are counted over.",
                          TimeValue(MicroSeconds(10)),
                          MakeTimeAccessor(&UbDpu::m_kvRateWindow),
                          MakeTimeChecker())
            .AddAttribute("KvQueueTargetBytes",
                          "1825 fast detection: the excess round trip to an NPU, as bytes at "
                          "KvNpuLineRate, from which the 1825 reports the NPU congested.",
                          UintegerValue(32 * 1024),
                          MakeUintegerAccessor(&UbDpu::m_kvQueueTargetBytes),
                          MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvRttBaseWindow",
                          "1825 fast detection: length of the window whose least round trip is the "
                          "unloaded one (kept for two windows).",
                          TimeValue(MilliSeconds(1)),
                          MakeTimeAccessor(&UbDpu::m_kvRttBaseWindow),
                          MakeTimeChecker())
            .AddAttribute("KvNpuSignalPeriod",
                          "1825 fast detection: the least time between two congestion words of one "
                          "NPU, whatever raised them.",
                          TimeValue(MicroSeconds(5)),
                          MakeTimeAccessor(&UbDpu::m_kvNpuSignalPeriod),
                          MakeTimeChecker())
            .AddAttribute("KvNpuLineRate",
                          "1825 fast detection: the NPU's port rate, to turn an excess round trip "
                          "into queued bytes.",
                          DataRateValue(DataRate("200Gbps")),
                          MakeDataRateAccessor(&UbDpu::m_kvNpuLineRate),
                          MakeDataRateChecker())
            .AddAttribute("KvAckActiveHold",
                          "1825 ack credit (UB_KV_ACK_CREDIT): a 1815e counts among those sending to "
                          "a requester until this long after its last data frame went to the RoCE side.",
                          TimeValue(MicroSeconds(100)),
                          MakeTimeAccessor(&UbDpu::m_kvAckActiveHold),
                          MakeTimeChecker())
            .AddAttribute("KvAckQueueBytes",
                          "1825 ack credit: the queue on the way to a requester, taken as the excess "
                          "of its frames' forward-to-ack delay over the least one at KvNpuLineRate, "
                          "from which its acks report congestion.",
                          UintegerValue(256 * 1024),
                          MakeUintegerAccessor(&UbDpu::m_kvAckQueueBytes),
                          MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvAckRateWindow",
                          "1825 ack credit: the time over which the bytes forwarded to a requester "
                          "are compared with KvNpuLineRate.",
                          TimeValue(MilliSeconds(1)),
                          MakeTimeAccessor(&UbDpu::m_kvAckRateWindow),
                          MakeTimeChecker())
            .AddAttribute("KvCnpSignalOnly",
                          "KV push: on a CNP the 1825 only tells the 1815e that the requester's QP "
                          "met congestion; it computes no credit (the 1815e sizes its node credit "
                          "itself, UbController::KvNodeCredit).",
                          BooleanValue(false),
                          MakeBooleanAccessor(&UbDpu::m_kvCnpSignalOnly),
                          MakeBooleanChecker())
            .AddAttribute("KvCnpFactor",
                           "KV-push scheme 1: multiplier applied to the QP's recent forwarded bytes.",
                           DoubleValue(1.0),
                           MakeDoubleAccessor(&UbDpu::m_kvCnpFactor),
                           MakeDoubleChecker<double>(0.0))
            .AddAttribute("KvPfcCreditFactor",
                           "KV-push scheme 1: when the RoCE side PFC-pauses one of the 1825's egress "
                           "(port, VL), every requester with credit on it keeps this share of its "
                           "current credit (at least the CNP floor), sent to the 1815e at once. "
                           "0 = off. Make it smaller than KvCnpFactor: a pause is a stronger "
                           "congestion signal than a CNP.",
                           DoubleValue(0.0),
                           MakeDoubleAccessor(&UbDpu::m_kvPfcCreditFactor),
                           MakeDoubleChecker<double>(0.0, 1.0))
            .AddAttribute("KvGrowQuiet",
                           "KV-push scheme 1: once a QP has had no CNP for this long, its CQEs tell the 1815e to "
                           "grow the QP's credit again.",
                           TimeValue(MicroSeconds(50)),
                           MakeTimeAccessor(&UbDpu::m_kvGrowQuiet),
                           MakeTimeChecker())
            .AddAttribute("KvCnpFloorWqes",
                           "KV-push scheme 1: credit after a CNP never drops below this many of the QP's WQEs. A "
                           "QP needs two in flight to overlap an SSD read with the push of the previous one.",
                           UintegerValue(1),
                           MakeUintegerAccessor(&UbDpu::m_kvCnpFloorWqes),
                           MakeUintegerChecker<uint32_t>(1, 64))
            .AddAttribute("KvCnpFloorUnitBytes",
                           "KV-push scheme 1: with KvCnpFloorWqes this is the size of what one floor step covers, "
                           "bytes. 0 = one WQE of the QP (a whole IO). Set it to the 1815e's SSD unit "
                           "(KvSsdReadUnitBytes) when the 1815e charges its credit per unit (KvChargePerUnit): "
                           "the credit after a CNP may then go down to a few units, about nothing.",
                           UintegerValue(0),
                           MakeUintegerAccessor(&UbDpu::m_kvCnpFloorUnitBytes),
                           MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvQpCreditCapBytes",
                           "KV-push scheme 1: credit a QP starts with at the 1825 and grows back to (the 1815e's "
                           "chain credit).",
                           UintegerValue(2 * 1024 * 1024),
                           MakeUintegerAccessor(&UbDpu::m_kvQpCreditCapBytes),
                           MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvLaneRateBps",
                          "RoCE egress pacing per (port, VL) lane in bit/s: the sink's rate over the "
                          "lanes feeding it. 0 = uncapped.",
                          UintegerValue(0),
                          MakeUintegerAccessor(&UbDpu::m_kvLaneRateBps),
                          MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvLaneBurstBytes",
                          "Burst size of the per-lane pacing (bytes).",
                          UintegerValue(32 * 1024),
                          MakeUintegerAccessor(&UbDpu::m_kvLaneBurstBytes),
                          MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvLanePaceDynamic",
                          "1825 RoCE egress pacing: each sink's cap (KvSinkCapInitBps, halved on a PFC "
                          "pause, +KvSinkCapStepBps per tick when quiet, up to KvSinkCapMaxBps) is split "
                          "over its lanes with backlog here, within the port's KvLanePortBps.",
                          BooleanValue(false),
                          MakeBooleanAccessor(&UbDpu::m_kvLanePaceDynamic),
                          MakeBooleanChecker())
            .AddAttribute("KvSinkCapInitBps", "", UintegerValue(100ull * 1000 * 1000 * 1000),
                          MakeUintegerAccessor(&UbDpu::m_kvSinkCapInitBps), MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvSinkCapMaxBps", "", UintegerValue(200ull * 1000 * 1000 * 1000),
                          MakeUintegerAccessor(&UbDpu::m_kvSinkCapMaxBps), MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvSinkCapStepBps", "", UintegerValue(5ull * 1000 * 1000 * 1000),
                          MakeUintegerAccessor(&UbDpu::m_kvSinkCapStepBps), MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvLanePortBps", "", UintegerValue(400ull * 1000 * 1000 * 1000),
                          MakeUintegerAccessor(&UbDpu::m_kvLanePortBps), MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvGlobalCreditDynamic",
                          "KV-push scheme 1: the 1825 also sizes each 1815e's global big-IO credit "
                          "from the bytes it recently forwarded for that 1815e x KvCreditTime.",
                          BooleanValue(false),
                          MakeBooleanAccessor(&UbDpu::m_kvGlobalCreditDynamic),
                          MakeBooleanChecker())
            .AddAttribute("KvCreditIncast",
                          "KV-push scheme 1: size a QP's credit from the incast it sits in instead of "
                          "its recent throughput: KvLaneShareBps / (active QPs on its lane) x KvCreditTime.",
                          BooleanValue(false),
                          MakeBooleanAccessor(&UbDpu::m_kvCreditIncast),
                          MakeBooleanChecker())
            .AddAttribute("KvLaneShareBps",
                          "KV-push scheme 1 (KvCreditIncast): the sink's rate divided by the lanes that "
                          "feed it, bit/s.",
                          UintegerValue(50ull * 1000 * 1000 * 1000),
                          MakeUintegerAccessor(&UbDpu::m_kvLaneShareBps),
                          MakeUintegerChecker<uint64_t>())
            .AddAttribute("KvCreditTime",
                          "KV-push scheme 1 (KvCreditIncast): time of flight the credit must cover "
                          "(SSD read + queueing + push).",
                          TimeValue(MicroSeconds(600)),
                          MakeTimeAccessor(&UbDpu::m_kvCreditTime),
                          MakeTimeChecker())
            .AddAttribute("KvCreditPerQp",
                          "KV-push scheme 1: the credit the 1825 computes and carries on RDMA "
                          "completions is per QP; otherwise one credit per requester node.",
                          BooleanValue(true),
                          MakeBooleanAccessor(&UbDpu::m_kvCreditPerQp),
                          MakeBooleanChecker())
            .AddAttribute("KvCreditGrowBytes",
                           "KV-push scheme 1: bytes added to a QP's credit after KvGrowQuiet without a CNP, carried "
                           "to the 1815e on the next RDMA completion.",
                           UintegerValue(128 * 1024),
                           MakeUintegerAccessor(&UbDpu::m_kvCreditGrowBytes),
                           MakeUintegerChecker<uint64_t>())
            .AddAttribute("PullWindowBytes",
                          "Pull mode: per-flow in-flight window (bytes). Doorbells pause while "
                          "arrived-minus-forwarded data PLUS the response bytes promised by "
                          "already-doorbelled requests exceed this -- the 1825 pull speed that "
                          "bounds the union buffer.",
                          UintegerValue(1024 * 1024),
                          MakeUintegerAccessor(&UbDpu::m_pullWindowBytes),
                          MakeUintegerChecker<uint64_t>())
            .AddAttribute("PullRequestQueueCap",
                          "Pull mode: max queued request packets per flow (1825 request queue "
                          "capacity); excess requests are dropped and counted.",
                          UintegerValue(4096),
                          MakeUintegerAccessor(&UbDpu::m_pullRequestQueueCap),
                          MakeUintegerChecker<uint32_t>())
            .AddAttribute("RpPushEnabled",
                          "When true, the RP actively pushes its per-flow rate back to each "
                          "source ASU on every allocation update.",
                          BooleanValue(false),
                          MakeBooleanAccessor(&UbDpu::m_rpPushEnabled),
                          MakeBooleanChecker())
            .AddAttribute("RpCqeFallbackEnabled",
                          "When true and RpPushEnabled is false, the RP additionally pushes the "
                          "per-flow rate to any ASU whose flow has not produced a completion (CQE) "
                          "for longer than RpCqeFallbackInterval, so stalled flows still receive "
                          "a rate update.",
                          BooleanValue(false),
                          MakeBooleanAccessor(&UbDpu::m_rpCqeFallbackEnabled),
                          MakeBooleanChecker())
            .AddAttribute("RpCqeFallbackInterval",
                          "Minimum gap since the last observed CQE before the RP pushes a fallback "
                          "rate to a flow (only active when RpCqeFallbackEnabled is true).",
                          TimeValue(MicroSeconds(250)),
                          MakeTimeAccessor(&UbDpu::m_rpCqeFallbackInterval),
                          MakeTimeChecker())
            .AddAttribute("RpPfcFeedbackEnabled",
                          "When true, a received PFC pause immediately triggers the RP to "
                          "reallocate and push rates. Set false to rely only on CNP feedback.",
                          BooleanValue(true),
                          MakeBooleanAccessor(&UbDpu::m_rpPfcFeedbackEnabled),
                          MakeBooleanChecker())
            .AddAttribute("RpLineRate",
                          "Line rate used to clamp RP per-flow rates when CcRole == RP.",
                          DataRateValue(DataRate("400Gbps")),
                          MakeDataRateAccessor(&UbDpu::m_rpLineRate),
                          MakeDataRateChecker())
            .AddAttribute("RpInitialRate",
                          "Initial per-flow rate when a flow is first observed in RP mode.",
                          DataRateValue(DataRate("400Gbps")),
                          MakeDataRateAccessor(&UbDpu::m_rpInitialRate),
                          MakeDataRateChecker())
            .AddAttribute("RpRateAi",
                          "Additive-increase step for a destination's available-bandwidth estimate.",
                          DataRateValue(DataRate("100Mbps")),
                          MakeDataRateAccessor(&UbDpu::m_rpRateAi),
                          MakeDataRateChecker())
            .AddAttribute("RpUpdateInterval",
                          "Interval at which the RP recomputes per-destination bandwidth "
                          "estimates and reallocates rates across flows.",
                          TimeValue(MicroSeconds(55)),
                          MakeTimeAccessor(&UbDpu::m_rpUpdateInterval),
                          MakeTimeChecker())
            .AddAttribute("RpAlphaGain",
                          "Multiplicative-decrease factor applied to a destination's bandwidth "
                          "estimate when a CNP for it is seen.",
                          DoubleValue(0.00390625),
                          MakeDoubleAccessor(&UbDpu::m_rpAlphaGain),
                          MakeDoubleChecker<double>(0.0, 1.0))
            .AddAttribute("RpBacklogThreshold",
                          "RoCE egress backlog in bytes above which the RP treats itself as "
                          "congested and cuts per-destination bandwidth immediately (fast "
                          "CNP-independent feedback).",
                          UintegerValue(65536),
                          MakeUintegerAccessor(&UbDpu::m_rpBacklogThreshold),
                          MakeUintegerChecker<uint64_t>());
    return tid;
}

void
UbDpu::SetPortSide(uint32_t portId, PortSide side)
{
    if (portId >= m_portSides.size())
    {
        m_portSides.resize(portId + 1, PortSide::UB);
    }
    m_portSides[portId] = side;
    if (side == PortSide::ROCE)
    {
        Ptr<UbPort> port = DynamicCast<UbPort>(GetObject<Node>()->GetDevice(portId));
        if (port != nullptr && port->GetUbQueue() != nullptr)
        {
            port->GetUbQueue()->SetAttribute("MaxEgressBytes", UintegerValue(m_roceEgressBytes));
        }
    }
}

UbDpu::PortSide
UbDpu::GetPortSide(uint32_t portId) const
{
    if (portId >= m_portSides.size())
    {
        return PortSide::UB;
    }
    return m_portSides[portId];
}

bool
UbDpu::IsUbSide(uint32_t portId) const
{
    return GetPortSide(portId) == PortSide::UB;
}

bool
UbDpu::IsRoceSide(uint32_t portId) const
{
    return GetPortSide(portId) == PortSide::ROCE;
}

FcType
UbDpu::GetFlowControlTypeForPort(uint32_t portId) const
{
    return IsRoceSide(portId) ? m_roceFlowControlType : m_ubFlowControlType;
}

DataRate
UbDpu::DeriveRoceLineRate() const
{
    DataRate best{"0bps"};
    Ptr<Node> node = GetObject<Node>();
    if (node != nullptr)
    {
        for (uint32_t index = 0; index < node->GetNDevices(); ++index)
        {
            if (!IsRoceSide(index))
            {
                continue;
            }
            Ptr<UbPort> port = DynamicCast<UbPort>(node->GetDevice(index));
            if (port != nullptr && port->GetDataRate() > best)
            {
                best = port->GetDataRate();
            }
        }
    }
    return best.GetBitRate() == 0 ? m_rpLineRate : best;
}

UbDpu::DpuFlowState&
UbDpu::GetOrCreateFlowState(const DpuFlowKey& key)
{
    auto it = m_flowStates.find(key);
    if (it == m_flowStates.end())
    {
        DpuFlowState state;
        state.currentRate = m_rpInitialRate;
        state.nextSendTime = Simulator::Now();
        state.lastCqeTime = Simulator::Now();
        state.senderStarted = true;
        it = m_flowStates.emplace(key, std::move(state)).first;
    }
    return it->second;
}

void
UbDpu::OnCnpSeen(const DpuFlowKey& key)
{
    // A CNP is a congestion signal for exactly this {ASU -> NPU, VL} flow. Mark only it (not the
    // whole destination NPU) so a heavy flow's CNP never drags the victim's rate down. The
    // periodic pass applies the multiplicative decrease; we do not recompute immediately because
    // CNPs arrive at the CcCnpInterval and an immediate halving per CNP collapses too fast.
    GetOrCreateFlowState(key).congested = true;
}

void
UbDpu::PushRateToAsu(const DpuFlowKey& key, DataRate rate, CtpOpcode opcode)
{
    Ptr<Node> node = GetObject<Node>();
    if (node == nullptr)
    {
        return;
    }

    Ptr<Packet> packet = Create<Packet>();

    // UbCnpExtTph is the CNP payload; it must be the inner-most header (added first).
    UbCnpExtTph ext;
    ext.SetRateMbps(static_cast<uint32_t>(rate.GetBitRate() / 1000000ULL));
    packet->AddHeader(ext);

    UbCompactEidHeader eidHeader;
    eidHeader.SetSourceEid(1);
    eidHeader.SetDestinationEid(1);
    packet->AddHeader(eidHeader);

    UbCompactUpiHeader upiHeader;
    upiHeader.SetUpi(0);
    packet->AddHeader(upiHeader);

    UbCtpHeader ctpHeader;
    ctpHeader.SetTPOpcode(opcode);
    ctpHeader.SetNlp(UB_CTPH_NLP_UPI16_EID40_TAH);
    packet->AddHeader(ctpHeader);

    UbCna16NetworkHeader cnaHeader;
    cnaHeader.SetScna(static_cast<uint16_t>(utils::NodeIdToCna16(key.destinationNodeId)));
    cnaHeader.SetDcna(static_cast<uint16_t>(utils::NodeIdToCna16(key.sourceNodeId)));
    cnaHeader.SetServiceLevel(key.vl);
    cnaHeader.SetNlp(UB_CNA_NLP_CTPH);
    packet->AddHeader(cnaHeader);

    UbDataLink::AddPacketHeader(packet,
                                false,
                                false,
                                key.vl,
                                key.vl,
                                RoutingType::PER_FLOW_SHORTEST_PATHS,
                                UbDatalinkHeaderConfig::PACKET_CNA16);

    for (uint32_t port = 0; port < node->GetNDevices(); ++port)
    {
        if (!IsUbSide(port))
        {
            continue;
        }
        SendPacket(packet->Copy(), port, port, key.vl);
    }
}

void
UbDpu::SendCutCnp(const DpuFlowKey& key)
{
    Ptr<Node> node = GetObject<Node>();
    if (node == nullptr)
    {
        return;
    }

    // Plain CTP_CNP (no UbCnpExtTph rate carrier): the ASU's CTP CC receives it with rate=0 and
    // applies the multiplicative decrease (OnCnpReceived). Sent from the DPU on behalf of the
    // destination NPU (scna=NPU, dcna=ASU) so the ASU's per-{NPU,VL} send rate is cut locally.
    Ptr<Packet> packet = Create<Packet>();

    UbCompactEidHeader eidHeader;
    eidHeader.SetSourceEid(1);
    eidHeader.SetDestinationEid(1);
    packet->AddHeader(eidHeader);

    UbCompactUpiHeader upiHeader;
    upiHeader.SetUpi(0);
    packet->AddHeader(upiHeader);

    UbCtpHeader ctpHeader;
    ctpHeader.SetTPOpcode(CtpOpcode::CTP_CNP);
    ctpHeader.SetNlp(UB_CTPH_NLP_UPI16_EID40_TAH);
    packet->AddHeader(ctpHeader);

    UbCna16NetworkHeader cnaHeader;
    cnaHeader.SetScna(static_cast<uint16_t>(utils::NodeIdToCna16(key.destinationNodeId)));
    cnaHeader.SetDcna(static_cast<uint16_t>(utils::NodeIdToCna16(key.sourceNodeId)));
    cnaHeader.SetServiceLevel(key.vl);
    cnaHeader.SetNlp(UB_CNA_NLP_CTPH);
    packet->AddHeader(cnaHeader);

    UbDataLink::AddPacketHeader(packet,
                                false,
                                false,
                                key.vl,
                                key.vl,
                                RoutingType::PER_FLOW_SHORTEST_PATHS,
                                UbDatalinkHeaderConfig::PACKET_CNA16);

    for (uint32_t port = 0; port < node->GetNDevices(); ++port)
    {
        if (!IsUbSide(port))
        {
            continue;
        }
        SendPacket(packet->Copy(), port, port, key.vl);
    }
}

void
UbDpu::TryDoorbell(const DpuFlowKey& key)
{
    if (!m_pullMode)
    {
        return;
    }
    DpuFlowState& flow = GetOrCreateFlowState(key);
    if (flow.pendingRequests.empty())
    {
        return;
    }
    Ptr<Node> node = GetObject<Node>();
    if (node == nullptr)
    {
        return;
    }
    // The request delivery IS the pull grant: doorbell the 1825 request queue to the ASU
    // while the flow's in-flight load (arrived-minus-forwarded data PLUS the response bytes
    // already promised by doorbelled requests) stays below the pull window. The reservation
    // is what prevents an emptied window from dumping the whole request backlog at once and
    // flooding the union with a burst that bypasses the window.
    while (!flow.pendingRequests.empty() &&
           flow.pullOutstandingBytes + flow.pullDoorbellReserved < m_pullWindowBytes)
    {
        const PendingPacket& front = flow.pendingRequests.front();
        Ptr<UbPort> outDevice = DynamicCast<UbPort>(node->GetDevice(front.inPortId));
        if (outDevice == nullptr)
        {
            break;
        }
        if (!outDevice->EnqueueToEgress(std::make_tuple(front.inPortId, key.vl, front.packet)))
        {
            break; // UB egress full: hold the doorbell, retry on the next drain/arrival
        }
        outDevice->TriggerTransmit();
        // One request segment yields one response segment (observed 2048 requests per 8MB
        // read): reserve a full MTU per doorbell and settle it as the data actually arrives.
        flow.pullDoorbellReserved += UB_MTU_BYTE;
        flow.pendingRequests.pop();
    }
}

void
UbDpu::RecomputeAllocation()
{
    const DataRate line = DeriveRoceLineRate();
    const uint64_t lineBps = line.GetBitRate();
    const uint64_t aiBps = m_rpRateAi.GetBitRate();
    const Time now = Simulator::Now();

    for (auto& entry : m_flowStates)
    {
        const DpuFlowKey& key = entry.first;
        DpuFlowState& flow = entry.second;

        const uint64_t cur = flow.currentRate.GetBitRate();
        uint64_t next = cur;
        if (flow.congested)
        {
            // Multiplicative decrease on this flow only, so a heavy flow's CNP never drags the
            // victim's rate down with it.
            const double cutFactor = 1.0 - flow.alpha / 2.0;
            next = std::max<uint64_t>(
                1u, std::min<uint64_t>(static_cast<uint64_t>(static_cast<double>(cur) * cutFactor),
                                       lineBps));
            flow.alpha = (1.0 - m_rpAlphaGain) * flow.alpha + m_rpAlphaGain;
        }
        else
        {
            next = std::min<uint64_t>(cur + aiBps, lineBps);
        }
        flow.currentRate = DataRate(next);
        flow.congested = false;

        if (m_rpPushEnabled)
        {
            PushRateToAsu(key, flow.currentRate);
        }
        else if (m_rpCqeFallbackEnabled && now - flow.lastCqeTime >= m_rpCqeFallbackInterval)
        {
            // No completion for this flow recently: push its current AIMD rate anyway so a
            // stalled flow is not left without any rate update.
            PushRateToAsu(key, flow.currentRate);
        }
    }

    m_allocEvent = Simulator::Schedule(m_rpUpdateInterval, &UbDpu::RecomputeAllocation, this);
}

void
UbDpu::RecomputeKvLaneRates()
{
    // Each sink's cap over the lanes (ports) of this gateway that have backlog for it.
    std::map<std::pair<uint32_t, uint8_t>, uint64_t> desired;
    std::map<uint32_t, uint64_t> perPort;
    std::map<uint8_t, uint32_t> active;
    for (const auto& lane : m_kvLanes)
    {
        if (!lane.second.empty())
        {
            ++active[lane.first.second];
        }
    }
    for (const auto& entry : active)
    {
        const uint8_t vl = entry.first;
        const uint64_t cap = m_kvSinkCapBps.count(vl) ? m_kvSinkCapBps[vl] : m_kvSinkCapInitBps;
        for (const auto& lane : m_kvLanes)
        {
            if (lane.first.second == vl && !lane.second.empty())
            {
                desired[lane.first] = cap / entry.second;
                perPort[lane.first.first] += cap / entry.second;
            }
        }
    }
    for (const auto& entry : desired)
    {
        const uint64_t budget = perPort[entry.first.first];
        const double scale = budget > m_kvLanePortBps ? static_cast<double>(m_kvLanePortBps) / budget : 1.0;
        m_kvLaneRate[entry.first] = static_cast<uint64_t>(entry.second * scale);
    }
}

void
UbDpu::OnPfcPause(uint32_t portId, uint8_t vl)
{
    if (m_kvLanePaceDynamic)
    {
        uint64_t& cap = m_kvSinkCapBps[vl];
        cap = std::max(cap > 0 ? cap / 2 : m_kvSinkCapInitBps / 2, m_kvSinkCapInitBps / 8);
        m_kvSinkLastPause[vl] = Simulator::Now();
    }
    KvPressOnPfcPause(portId, vl);
    if (KvFastEnabled())
    {
        KvFastOnPause(portId, vl);
    }
    if (KvAckCreditEnabled())
    {
        m_kvAckPaused.emplace(portId, vl);
    }
    if (m_ccRole != CcRole::RP || !m_rpPfcFeedbackEnabled)
    {
        return;
    }

    // Mark every flow at this VL as congested: the RoCE side just paused this VL, which is the
    // fastest CNP-independent congestion signal the DPU can observe.
    bool affected = false;
    for (auto& entry : m_flowStates)
    {
        if (entry.first.vl == vl)
        {
            entry.second.congested = true;
            affected = true;
        }
    }
    if (!affected)
    {
        return;
    }

    if (m_allocEvent.IsPending())
    {
        m_allocEvent.Cancel();
    }
    RecomputeAllocation();
}

void
UbDpu::OnPfcResume(uint32_t portId, uint8_t vl)
{
    m_kvAckPaused.erase({portId, vl});
    TrySendKv(vl);
    TryKvDoorbell(vl);
    for (auto& entry : m_flowStates)
    {
        if (entry.first.vl == vl && entry.second.roceOutPort == portId)
        {
            TrySendQp(entry.first);
        }
    }
}

bool
UbDpu::DirectForwardCtpDataPacket(Ptr<Packet> packet,
                                  const ParsedCtpHeaders& headers,
                                  uint32_t inPort,
                                  uint32_t outPort,
                                  uint32_t priority)
{
    if (headers.isCna24)
    {
        return false;
    }

    Ptr<Node> node = GetObject<Node>();
    if (node == nullptr)
    {
        return false;
    }
    Ptr<UbPort> inDevice = DynamicCast<UbPort>(node->GetDevice(inPort));
    if (inDevice == nullptr)
    {
        return false;
    }

    const uint8_t vl = headers.datalinkPacketHeader.GetPacketVL();
    const uint16_t scna = headers.cna16NetworkHeader.GetScna();
    const uint16_t dcna = headers.cna16NetworkHeader.GetDcna();

    // 网卡 QP 视图：发往 RoCE 侧的数据（response，scna=ASU → dcna=NPU）按 flow 入 QP 队列；
    // 反向（RoCE→UB，request/CNP）直接转回 UB 侧，不建 QP。
    if (IsRoceSide(outPort))
    {
        DpuFlowKey key{Cna16ToNodeId(scna), Cna16ToNodeId(dcna), vl};
        DpuFlowState& flow = GetOrCreateFlowState(key);
        flow.roceOutPort = outPort;

        // Pull mode arrival accounting: this WQE's data has entered the DPU. The burst flag
        // arms the next token issue once the burst goes quiet AND everything has been
        // forwarded (CheckPullQuiet) -- that is the 1825 pull-speed bound on the union.
        if (m_pullMode)
        {
            flow.pullOutstandingBytes += packet->GetSize();
            // Settle the doorbell reservation: the promised response bytes have arrived.
            const uint64_t arrived = packet->GetSize();
            flow.pullDoorbellReserved =
                flow.pullDoorbellReserved > arrived ? flow.pullDoorbellReserved - arrived : 0;
        }

        // Start the periodic allocation loop on the first observed data packet, so rate control
        // works without relying on PFC feedback.
        if (m_ccRole == CcRole::RP && !m_allocEvent.IsPending())
        {
            m_allocEvent =
                Simulator::Schedule(m_rpUpdateInterval, &UbDpu::RecomputeAllocation, this);
        }

        // Graded hop-by-hop backpressure (scheme 3): the union marks FECN on this ASU->NPU data
        // from its own local backlog; the DPU (as the UB-side receiver) turns that into a local
        // cut-CNP back to the source ASU, so the ASU's CTP CC slows locally (each hop CC).
        if (m_gradedBackpressureEnabled && headers.cna16NetworkHeader.GetFecn() != 0)
        {
            const Time gradedNow = Simulator::Now();
            if (flow.lastCutCnpTime.IsZero() ||
                gradedNow - flow.lastCutCnpTime >= m_gradedCnpInterval)
            {
                flow.lastCutCnpTime = gradedNow;
                SendCutCnp(key);
            }
        }

        // Hold the packet in the per-flow QP. The UB-side CBFC credit is NOT returned here; it is
        // returned only once TrySendQp actually forwards the packet to the RoCE egress, so a
        // PFC-paused / full egress backpressures the upstream ASU instead of dropping.
        // Small packets (TAACKs / CNP echoes) take the unscheduled lane so acks never queue
        // behind the data backlog (otherwise PFC backpressure starves the request pump).
        if (packet->GetSize() <= 256)
        {
            flow.pendingControl.push(PendingPacket{packet, inPort});
        }
        else
        {
            flow.pending.push(PendingPacket{packet, inPort});
        }
        TrySendQp(key);
        if (!m_retryEvent.IsPending())
        {
            m_retryEvent = Simulator::Schedule(m_rpUpdateInterval, &UbDpu::RetryHeldFlows, this);
        }
        return true;
    }

    // RoCE→UB 方向（request/CNP/CQE 等）：透传回 UB 侧，并顺带观测控制帧。
    if (IsPortCbfc(outPort))
    {
        // Scheme 3 (graded) ONLY, gated on GradedBackpressure + TRANSPARENT (schemes 1/2 untouched):
        // translate the RoCE-domain CNP into a per-VL UB-side CNP and re-emit it to the ASU
        // (CTP CC is per-VL), consuming the original.
        if (m_gradedBackpressureEnabled && m_ccRole == CcRole::TRANSPARENT &&
            headers.ctpHeader.GetTPOpcode() == static_cast<uint8_t>(CtpOpcode::CTP_CNP))
        {
            SendCutCnp(DpuFlowKey{Cna16ToNodeId(dcna), Cna16ToNodeId(scna), vl});
            return true;
        }

        if (m_ccRole == CcRole::RP)
        {
            const uint8_t tpOpcode = headers.ctpHeader.GetTPOpcode();
            if (tpOpcode == static_cast<uint8_t>(CtpOpcode::CTP_CNP))
            {
                // The DPU is the reaction point: consume the end-to-end CNP instead of passing
                // it through, so the ASU's own DCQCN does not cut the rate a second time on top
                // of the RP's allocation. Mark the {ASU -> NPU} flow congested; the allocator
                // picks it up on the next periodic pass.
                OnCnpSeen(DpuFlowKey{Cna16ToNodeId(dcna), Cna16ToNodeId(scna), vl});
                return true;
            }
            else if (tpOpcode == static_cast<uint8_t>(CtpOpcode::CTP_CQE))
            {
                // Read completion back to the ASU: rewrite the rate field with this flow's
                // current allocation and forward the updated CQE (the responder rate-limits from
                // it). Consume the original so only the rate-bearing CQE reaches the ASU.
                DpuFlowKey key{Cna16ToNodeId(dcna), Cna16ToNodeId(scna), vl};
                auto flowIt = m_flowStates.find(key);
                if (flowIt != m_flowStates.end())
                {
                    flowIt->second.lastCqeTime = Simulator::Now();
                    PushRateToAsu(key, flowIt->second.currentRate, CtpOpcode::CTP_CQE);
                }
                return true;
            }
        }

        Ptr<UbPort> outDevice = DynamicCast<UbPort>(node->GetDevice(outPort));
        if (outDevice == nullptr)
        {
            return false;
        }
        // 1825 request queue + active doorbell (pull mode): NPU READ/WRITE requests
        // (CTP_DATA) queue on this DPU and are doorbell-delivered to the ASU under the
        // pull-window gate; CNP/CQE/PULL control packets pass through immediately
        // (latency-critical). The request delivery itself is the pull grant.
        if (m_pullMode && headers.ctpHeader.GetTPOpcode() == static_cast<uint8_t>(CtpOpcode::CTP_DATA))
        {
            const DpuFlowKey pullKey{Cna16ToNodeId(dcna), Cna16ToNodeId(scna), vl};
            DpuFlowState& pullFlow = GetOrCreateFlowState(pullKey);
            // Record the UB egress port in the pending entry; TryDoorbell forwards there.
            if (pullFlow.pendingRequests.size() >= m_pullRequestQueueCap)
            {
                // 1825 request queue full: the NPU's outstanding window exceeds this DPU's
                // request buffering. Count it (a real device would NAK / withhold SQ credit).
                ++pullFlow.pullRequestDrops;
                utils::UbUtils::RecordRuntimePacketDrop("1825 request queue full");
                return true;
            }
            pullFlow.pendingRequests.push(PendingPacket{packet, outPort});
            TryDoorbell(pullKey);
            return true;
        }
        outDevice->EnqueueToEgress(std::make_tuple(inPort, priority, packet));
        outDevice->TriggerTransmit();
        return true;
    }

    return false;
}

void
UbDpu::TrySendQp(const DpuFlowKey& key)
{
    auto it = m_flowStates.find(key);
    if (it == m_flowStates.end())
    {
        return;
    }
    DpuFlowState& flow = it->second;
    Ptr<Node> node = GetObject<Node>();
    if (node == nullptr)
    {
        return;
    }
    Ptr<UbPort> outDevice = DynamicCast<UbPort>(node->GetDevice(flow.roceOutPort));
    if (outDevice == nullptr)
    {
        return;
    }

    // If the RoCE egress VL is currently PFC-paused, hold the whole QP (no credit returned, so the
    // upstream ASU is backpressured rather than allowed to keep flooding the switch).
    if (IsRoceVlPaused(flow.roceOutPort, key.vl))
    {
        return;
    }

    Ptr<UbEgressQueue> egress = outDevice->GetUbQueue();
    const uint64_t rateBps = std::max<uint64_t>(1u, flow.currentRate.GetBitRate());
    bool sent = false;
    // Unscheduled lane first: small packets (TAACKs / CNP echoes) drain ahead of the data
    // backlog so acks survive PFC backpressure (request-pump starvation otherwise deadlocks
    // pull mode's request-driven response generation).
    while (!flow.pendingControl.empty())
    {
        const PendingPacket& front = flow.pendingControl.front();
        if (egress != nullptr && !egress->CanEnqueue(front.packet->GetSize()))
        {
            break; // egress queue byte limit reached: hold, retry later
        }
        if (!outDevice->EnqueueToEgress(std::make_tuple(flow.roceOutPort, key.vl, front.packet)))
        {
            break; // egress rejected the packet: hold
        }
        Ptr<UbPort> inDevice = DynamicCast<UbPort>(node->GetDevice(front.inPortId));
        if (inDevice != nullptr && IsPortCbfc(front.inPortId))
        {
            UbFlowControlEventContext ctx;
            ctx.packet = front.packet;
            ctx.inPortId = front.inPortId;
            ctx.outPortId = flow.roceOutPort;
            ctx.priority = key.vl;
            ctx.upstreamCreditAlreadyReturned = false;
            inDevice->GetFlowControl()->OnIngressReleased(ctx);
        }
        if (m_pullMode)
        {
            flow.pullOutstandingBytes = flow.pullOutstandingBytes > front.packet->GetSize()
                                            ? flow.pullOutstandingBytes - front.packet->GetSize()
                                            : 0;
        }
        flow.pendingControl.pop();
        sent = true;
    }
    while (!flow.pending.empty())
    {
        const PendingPacket& front = flow.pending.front();
        if (egress != nullptr && !egress->CanEnqueue(front.packet->GetSize()))
        {
            break; // egress queue byte limit reached: hold, retry later
        }
        if (!outDevice->EnqueueToEgress(std::make_tuple(flow.roceOutPort, key.vl, front.packet)))
        {
            break; // egress rejected the packet: hold
        }

        // The packet actually left the NIC toward the RoCE side, so return the UB-side CBFC credit
        // to the upstream ASU now (this is the point where backpressure is released).
        Ptr<UbPort> inDevice = DynamicCast<UbPort>(node->GetDevice(front.inPortId));
        if (inDevice != nullptr && IsPortCbfc(front.inPortId))
        {
            UbFlowControlEventContext ctx;
            ctx.packet = front.packet;
            ctx.inPortId = front.inPortId;
            ctx.outPortId = flow.roceOutPort;
            ctx.priority = key.vl;
            ctx.upstreamCreditAlreadyReturned = false;
            inDevice->GetFlowControl()->OnIngressReleased(ctx);
        }

        // Pull mode: the flow's in-flight data drained toward the RoCE wire; the pull window
        // re-opens (doorbell re-fires after this loop).
        if (m_pullMode)
        {
            flow.pullOutstandingBytes = flow.pullOutstandingBytes > front.packet->GetSize()
                                            ? flow.pullOutstandingBytes - front.packet->GetSize()
                                            : 0;
        }
        const double seconds =
            static_cast<double>(front.packet->GetSize()) * 8.0 / static_cast<double>(rateBps);
        flow.nextSendTime = Simulator::Now() + Seconds(seconds);
        flow.pending.pop();
        sent = true;
    }
    if (sent)
    {
        outDevice->TriggerTransmit();
    }
    if (m_pullMode)
    {
        // Data left the flow: the pull window opened, doorbell queued requests again.
        TryDoorbell(key);
    }
}

bool
UbDpu::DirectForwardKvFrame(Ptr<Packet> packet, uint32_t inPort, uint32_t outPort)
{
    static const bool kvPush = []() {
        BooleanValue enabled;
        return GlobalValue::GetValueByNameFailSafe("UB_KV_PUSH_MODE", enabled) && enabled.Get();
    }();
    if (!kvPush)
    {
        return false;
    }
        Ptr<Node> node = GetObject<Node>();
    if (node == nullptr)
    {
        return false;
    }
    Ptr<Packet> view = packet->Copy();
    UbDatalinkPacketHeader dlHeader;
    UbCna16NetworkHeader cnaHeader;
    UbKvHeader kvHeader;
    view->RemoveHeader(dlHeader);
    view->RemoveHeader(cnaHeader);
    view->RemoveHeader(kvHeader);
    const uint8_t vl = dlHeader.GetPacketVL();
    const uint32_t dcna = utils::Cna16ToNodeId(cnaHeader.GetDcna());
    const uint32_t scna = utils::Cna16ToNodeId(cnaHeader.GetScna());

    if (IsRoceSide(inPort))
    {
        if (kvHeader.GetOpcode() == static_cast<uint8_t>(KvOpcode::KV_CNP))
        {
            if (KvIpqcnEnabled())
            {
                KvIpqcnOnCnp(scna); // the destination address of the data is congested
            }
            if (m_kvCnpSignalOnly)
            {
                // Node credit (base scheme). With scheme 1 on as well the QP's credit is still
                // sized from its recent window; the node's rate is cut on the signal.
                if (KvCcEnabled())
                {
                    HandleKvCcFrame(packet, outPort);
                }
                SendKvCnpSignal(packet, outPort);
                return true;
            }
            return !KvCcEnabled() || HandleKvCcFrame(packet, outPort);
        }
        if (kvHeader.GetOpcode() == static_cast<uint8_t>(KvOpcode::KV_ACK))
        {
            // The requester's NIC acknowledged a 4KB RDMA write this 1825 sent: ack the 1815e
            // that serves the QP. A QP this gateway did not doorbell is left to route on.
            return HandleKvAck(packet, outPort);
        }
        // NPU -> ASU request: enters the 1825's PER-VL request queue; doorbelled when the
        // per-VL receive buffer can absorb the whole WQE (see TryKvDoorbell).
        if (kvHeader.GetOpcode() != static_cast<uint8_t>(KvOpcode::KV_READ_REQ))
        {
            return false;
        }
        KvVlState& st = m_kvVl[vl];
        const uint32_t taskId = kvHeader.GetTaskId();
        if (KvCcEnabled() && m_kvCompletedTasks.count(taskId) != 0)
        {
            return true; // a re-read that outlived its WQE: the CQE has already released the credit
        }
        const uint32_t qpn = kvHeader.GetQpn();
        const auto queuedQp = st.requests.find(qpn);
        if (queuedQp != st.requests.end())
        {
            for (const PendingPacket& queued : queuedQp->second.fifo)
            {
                if (queued.kvTaskId == taskId)
                {
                    return true; // this WQE is already queued (a re-read that caught up with it)
                }
            }
        }
        if (st.queuedRequests >= m_pullRequestQueueCap)
        {
            utils::UbUtils::RecordRuntimePacketDrop("1825 KV request queue full");
            return true;
        }
        PendingPacket request{packet, outPort, taskId};
        request.kvQpn = qpn;
        request.kvNpu = scna;
        request.kvLength = kvHeader.GetLength();
        request.kvRocePort = KvQpRocePort(qpn, dcna, scna, vl, outPort);
        request.kvAsu = dcna;
        (void)KvEgressVl(scna, qpn, vl); // the QP gets its egress VL
        st.requests[qpn].fifo.push_back(request);
        ++st.queuedRequests;
                TryKvDoorbell(vl);
        return true;
    }
    if (IsPortCbfc(inPort))
    {
        // ASU -> NPU: push data / the WQE-done marker land in the per-VL receive buffer and
        // are forwarded to the RoCE egress as it drains (per-VL FIFO: same-VL flows share it).
        if (kvHeader.GetOpcode() == static_cast<uint8_t>(KvOpcode::KV_DATA) ||
            kvHeader.GetOpcode() == static_cast<uint8_t>(KvOpcode::KV_CQE))
        {
            if (kvHeader.GetOpcode() == static_cast<uint8_t>(KvOpcode::KV_CQE))
            {
                // The 1815e completed the IO: re-reads still queued for it are obsolete.
                m_kvCompletedTasks.insert(kvHeader.GetTaskId());
            }
            if (cnaHeader.GetFecn() != 0)
            {
                // A union switch marked this frame on the UB side. That is the 1815e <-> 1825
                // hop's congestion: it is not carried onto the RoCE wire (the NPU would echo a
                // CNP and the 1825 would slow down for it); under UB_KV_CTP_CC the 1825 tells
                // the 1815e instead, as CTP's receiver does.
                packet->RemoveHeader(dlHeader);
                packet->RemoveHeader(cnaHeader);
                packet->RemoveHeader(kvHeader);
                cnaHeader.SetFecn(0);
                packet->AddHeader(kvHeader);
                packet->AddHeader(cnaHeader);
                UbDataLink::AddPacketHeader(packet,
                                            dlHeader.GetCredit(),
                                            dlHeader.GetACK(),
                                            dlHeader.GetCreditTargetVL(),
                                            dlHeader.GetPacketVL(),
                                            dlHeader.GetRoutingType(),
                                            static_cast<UbDatalinkHeaderConfig>(dlHeader.GetConfig()));
                if (KvCtpCcEnabled())
                {
                    SendKvUbCnp(inPort, vl, scna);
                }
            }
            PendingPacket entry{packet, outPort, kvHeader.GetTaskId(), inPort};
            entry.srcNode = scna;
            entry.kvBytes = kvHeader.GetLength();
            entry.kvLength =
                kvHeader.GetOpcode() == static_cast<uint8_t>(KvOpcode::KV_DATA) ? entry.kvBytes : 0;
            entry.kvNpu = dcna;
            entry.kvQpn = kvHeader.GetQpn();
            entry.kvUbVl = vl;
            const uint8_t evl = KvEgressVl(dcna, entry.kvQpn, vl);
            m_kvLanes[{outPort, evl}].push_back(entry);
            TrySendKv(evl);
            if (!m_retryEvent.IsPending())
            {
                m_retryEvent = Simulator::Schedule(m_rpUpdateInterval, &UbDpu::RetryHeldFlows, this);
            }
            return true;
        }
        return false;
    }
    return false;
}

bool
UbDpu::HandleKvCcFrame(Ptr<Packet> packet, uint32_t outPort)
{
    UbDatalinkPacketHeader dlHeader;
    UbCna16NetworkHeader cnaHeader;
    UbKvHeader kvHeader;
    packet->RemoveHeader(dlHeader);
    packet->RemoveHeader(cnaHeader);
    packet->RemoveHeader(kvHeader);
    const Time now = Simulator::Now();
    const uint32_t requester = utils::Cna16ToNodeId(cnaHeader.GetScna());
    KvQpCredit& qp = m_kvQpCredit[KvCreditKey(requester, kvHeader.GetQpn())];

    // Scheme 1: on the QP's CNP it may now have as much credit as it got through in the recent
    // window, never less than KvCnpFloorWqes of its WQEs.
    if (!qp.known)
    {
        return true;
    }
    if (KvQpDcqcnEnabled())
    {
        // Per-QP DCQCN: the CNP cuts the QP's rate; the word to the 1815e is that rate.
        KvQpDcqcnCut(KvCreditKey(requester, kvHeader.GetQpn()), qp);
        return true;
    }
    const uint64_t recent = KvRecentForwarded(qp);
    const uint64_t sized = static_cast<uint64_t>(static_cast<double>(recent) * m_kvCnpFactor);
    // Never above the static credit (KvQpCreditCapBytes): the window may lower a credit, not
    // raise it above what the requester's node holds without scheme 1.
    const uint64_t credit = std::min(std::max(sized, KvCnpFloorBytes(qp)), m_kvQpCreditCapBytes);
    qp.lastCnp = now;
    if (credit != qp.credit)
    {
        qp.credit = credit;
        qp.creditChanged = true; // carried to the 1815e on the QP's next RDMA completion
    }
    return true;
}

bool
UbDpu::KvQpDcqcnEnabled()
{
    static const bool enabled = []() {
        BooleanValue on;
        return GlobalValue::GetValueByNameFailSafe("UB_KV_QP_DCQCN", on) && on.Get();
    }();
    return enabled;
}

void
UbDpu::KvQpDcqcnCut(uint64_t key, KvQpCredit& qp)
{
    // DCQCN multiplicative decrease on the QP's CNP: rate *= 1 - alpha / 2 and alpha moves
    // toward 1, at most one cut per KvIpqcnCnpPeriod however many CNPs arrive. The rate starts
    // at KvIpqcnLineRate and never falls below KvIpqcnMinRate; the word to the 1815e is the
    // rate in Mbit/s, which sizes the QP's chain there.
    const Time now = Simulator::Now();
    const uint64_t lineRate = m_kvIpqcnLineRate.GetBitRate();
    if (qp.credit == 0)
    {
        qp.credit = lineRate;
        qp.dcqcnAlpha = 1.0 / 256.0;
    }
    if (qp.lastCnp > Time(0) && now - qp.lastCnp < m_kvIpqcnCnpPeriod)
    {
        return;
    }
    qp.lastCnp = now;
    qp.bytesSinceCut = 0;
    qp.credit = std::max(m_kvIpqcnMinRate.GetBitRate(),
                         static_cast<uint64_t>(static_cast<double>(qp.credit) *
                                               (1.0 - qp.dcqcnAlpha / 2.0)));
    qp.dcqcnAlpha = (1.0 - m_kvIpqcnAlphaGain) * qp.dcqcnAlpha + m_kvIpqcnAlphaGain;
    qp.creditChanged = true;
    utils::UbUtils::KvQpRateNotify(GetObject<Node>()->GetId(),
                                   static_cast<uint32_t>(key >> 32),
                                   static_cast<uint32_t>(key),
                                   "CUT",
                                   qp.credit / 1000000ULL);
    if (!qp.rateEvent.IsPending())
    {
        qp.rateEvent =
            Simulator::Schedule(m_kvIpqcnTimer, &UbDpu::KvQpDcqcnIncrease, this, key);
    }
}

void
UbDpu::KvQpDcqcnIncrease(uint64_t key)
{
    // DCQCN rate increase event: KvIpqcnRateHai once KvIpqcnByteThreshold left the QP since
    // its last cut, else KvIpqcnRateAi; back at the line rate the timer stops and alpha resets.
    const auto it = m_kvQpCredit.find(key);
    if (it == m_kvQpCredit.end())
    {
        return;
    }
    KvQpCredit& qp = it->second;
    qp.rateEvent = EventId();
    const uint64_t lineRate = m_kvIpqcnLineRate.GetBitRate();
    const uint64_t step = qp.bytesSinceCut >= m_kvIpqcnByteThreshold
                              ? m_kvIpqcnRateHai.GetBitRate()
                              : m_kvIpqcnRateAi.GetBitRate();
    qp.credit = std::min(qp.credit + step, lineRate);
    if (qp.credit >= lineRate)
    {
        qp.dcqcnAlpha = 1.0 / 256.0;
    }
    else
    {
        qp.rateEvent =
            Simulator::Schedule(m_kvIpqcnTimer, &UbDpu::KvQpDcqcnIncrease, this, key);
    }
    qp.creditChanged = true;
    utils::UbUtils::KvQpRateNotify(GetObject<Node>()->GetId(),
                                   static_cast<uint32_t>(key >> 32),
                                   static_cast<uint32_t>(key),
                                   "INC",
                                   qp.credit / 1000000ULL);
}

void
UbDpu::RecomputeKvQpCreditIncast()
{
    // Fair share from the incast: each lane toward a sink gets KvLaneShareBps, split over the
    // QPs that forwarded in the window; the credit is the share held for KvCreditTime.
    std::map<std::pair<uint32_t, uint8_t>, uint32_t> active;
    for (const auto& entry : m_kvQpCredit)
    {
        if (entry.second.known && entry.second.recent > 0)
        {
            ++active[{entry.second.lanePort, entry.second.laneVl}];
        }
    }
    for (auto& entry : m_kvQpCredit)
    {
        KvQpCredit& qp = entry.second;
        if (!qp.known)
        {
            continue;
        }
        const auto it = active.find({qp.lanePort, qp.laneVl});
        const uint32_t n = it == active.end() ? 1 : std::max(1u, it->second);
        const uint64_t share =
            static_cast<uint64_t>(static_cast<double>(m_kvLaneShareBps) / 8.0 / n * m_kvCreditTime.GetSeconds());
        const uint64_t credit = std::max(share, KvCnpFloorBytes(qp));
        if (credit != qp.credit)
        {
            qp.credit = credit;
            qp.creditChanged = true;
        }
    }
}

uint64_t
UbDpu::KvCnpFloorBytes(const KvQpCredit& qp) const
{
    return static_cast<uint64_t>(m_kvCnpFloorWqes) *
           (m_kvCnpFloorUnitBytes > 0 ? m_kvCnpFloorUnitBytes : qp.wqeLength);
}

void
UbDpu::KvPressOnPfcPause(uint32_t portId, uint8_t vl)
{
    // The RoCE side paused this lane: the requesters whose data it holds are pressing on their
    // NPU links. Each keeps KvPfcCreditFactor of its current credit (at least the floor), and
    // the new credit goes to the 1815e at once: no data (so no ack) leaves a paused lane.
    if (m_kvPfcCreditFactor <= 0.0 || !KvCcEnabled())
    {
        return;
    }
    const Time now = Simulator::Now();
    for (auto& entry : m_kvQpCredit)
    {
        KvQpCredit& qp = entry.second;
        if (!qp.known || qp.rocePort != portId || qp.laneVl != vl)
        {
            continue;
        }
        // A credit the 1825 has not sized yet is the 1815e's static one.
        const uint64_t current = qp.credit > 0 ? qp.credit : m_kvQpCreditCapBytes;
        const uint64_t pressed =
            std::max(static_cast<uint64_t>(static_cast<double>(current) * m_kvPfcCreditFactor),
                     KvCnpFloorBytes(qp));
        qp.credit = std::min(pressed, m_kvQpCreditCapBytes);
        qp.lastCnp = now; // no growth before the lane has been quiet for KvGrowQuiet
        qp.creditChanged = true;
        if (qp.asuNode != 0 || qp.asuPort != 0)
        {
            const uint32_t requester =
                m_kvCreditPerQp ? static_cast<uint32_t>(entry.first >> 32) : static_cast<uint32_t>(entry.first);
            const uint64_t word = KvQpDcqcnEnabled() ? qp.credit / 1000000ULL : qp.credit;
            QueueKvCredit(qp.asuPort, qp.ubVl, qp.asuNode, requester, qp.lastQpn, word);
            qp.creditChanged = false;
        }
    }
}

void
UbDpu::RecomputeKvQpCredit()
{
    if (!KvCcEnabled())
    {
        return;
    }
    if (KvQpDcqcnEnabled())
    {
        return; // the QP's word is its DCQCN rate: only its CNPs and increase timer move it
    }
    if (m_kvCreditIncast)
    {
        RecomputeKvQpCreditIncast();
    }
    if (m_kvGlobalCreditDynamic)
    {
        // Global credit per 1815e = what this 1825 recently got through for it, held for
        // KvCreditTime; never below the longest WQE so a big IO can always start.
        uint64_t longest = 0;
        for (const auto& entry : m_kvQpCredit)
        {
            longest = std::max(longest, entry.second.wqeLength);
        }
        for (auto& entry : m_kvAsuCredit)
        {
            KvAsuCredit& asu = entry.second;
            const uint64_t recent = KvWindowSum(asu.window, asu.windowStart, m_kvCnpWindow);
            const uint64_t sized = static_cast<uint64_t>(
                static_cast<double>(recent) / m_kvCnpWindow.GetSeconds() * m_kvCreditTime.GetSeconds());
            const uint64_t credit = std::max(sized, longest);
            if (credit != asu.credit)
            {
                asu.credit = credit;
                Ptr<Node> node = GetObject<Node>();
                if (node != nullptr && node->GetDevice(asu.asuPort) != nullptr)
                {
                    // qpn = UB_KV_CREDIT_GLOBAL names the 1815e's global credit; the requester
                    // field carries this 1825 so the 1815e can sum its gateways.
                    if (!SendKvCredit(asu.asuPort, 1, entry.first, node->GetId(), UB_KV_CREDIT_GLOBAL, true,
                              credit))
            {
                utils::UbUtils::RecordRuntimePacketDrop("1825 KV credit egress full");
            }
                }
            }
        }
        return;
    }
    if (m_kvCreditIncast)
    {
        return;
    }
    const Time now = Simulator::Now();
    for (auto& entry : m_kvQpCredit)
    {
        KvQpCredit& qp = entry.second;
        if (!qp.known || now - qp.lastCnp <= m_kvGrowQuiet || qp.credit >= m_kvQpCreditCapBytes)
        {
            continue;
        }
        const uint64_t grown = std::min(qp.credit + m_kvCreditGrowBytes, m_kvQpCreditCapBytes);
        if (grown != qp.credit)
        {
            qp.credit = grown;
            qp.creditChanged = true;
        }
    }
}


void
UbDpu::KvCountForwarded(KvQpCredit& qp, uint64_t bytes)
{
    qp.bytesSinceCut += bytes; // the byte counter of the per-QP DCQCN rate
    const Time slice = m_kvCnpWindow / static_cast<int64_t>(KV_WINDOW_SLICES);
    if (slice.IsZero())
    {
        return;
    }
    Time now = Simulator::Now();
    while (now - qp.windowStart >= slice)
    {
        qp.windowStart += slice;
        for (size_t i = 0; i + 1 < qp.window.size(); ++i)
        {
            qp.window[i] = qp.window[i + 1];
        }
        qp.window.back() = 0;
    }
    qp.window.back() += bytes;
}

void
UbDpu::KvWindowAdd(std::array<uint64_t, KV_WINDOW_SLICES>& window,
                   Time& windowStart,
                   uint64_t bytes,
                   Time windowLength)
{
    const Time slice = windowLength / static_cast<int64_t>(KV_WINDOW_SLICES);
    if (slice.IsZero())
    {
        return;
    }
    Time now = Simulator::Now();
    while (now - windowStart >= slice)
    {
        windowStart += slice;
        for (size_t i = 0; i + 1 < window.size(); ++i)
        {
            window[i] = window[i + 1];
        }
        window.back() = 0;
    }
    window.back() += bytes;
}

uint64_t
UbDpu::KvWindowSum(std::array<uint64_t, KV_WINDOW_SLICES>& window, Time& windowStart, Time windowLength)
{
    KvWindowAdd(window, windowStart, 0, windowLength);
    uint64_t sum = 0;
    for (uint64_t slice : window)
    {
        sum += slice;
    }
    return sum;
}

uint64_t
UbDpu::KvRecentForwarded(KvQpCredit& qp)
{
    KvCountForwarded(qp, 0); // age the window to now
    uint64_t sum = 0;
    for (uint64_t slice : qp.window)
    {
        sum += slice;
    }
    return sum;
}

bool
UbDpu::KvCcEnabled()
{
    static const bool enabled = []() {
        BooleanValue cc;
        return GlobalValue::GetValueByNameFailSafe("UB_KV_CC", cc) && cc.Get();
    }();
    return enabled;
}

void
UbDpu::KvWqeRelease(uint64_t bytes, uint8_t vl)
{
    uint64_t& reserved = m_kvVl[vl].reservedBytes;
    reserved = reserved > bytes ? reserved - bytes : 0;
}

bool
UbDpu::KvPfcBpEnabled()
{
    static const bool enabled = []() {
        BooleanValue bp;
        return GlobalValue::GetValueByNameFailSafe("UB_KV_PFC_BP", bp) && bp.Get();
    }();
    return enabled;
}

uint32_t
UbDpu::KvQpRocePort(uint32_t qpn, uint32_t asuNode, uint32_t npuNode, uint8_t vl, uint32_t ubPort)
{
    const uint64_t qpKey = KvQpKey(npuNode, qpn);
    const auto cached = m_kvQpRocePort.find(qpKey);
    if (cached != m_kvQpRocePort.end())
    {
        return cached->second;
    }
    // The QP's data (ASU -> NPU on this VL) is routed exactly like UbSwitch::HandleKvPacket
    // routes it, so the port below is the one its pushed frames leave on.
    RoutingKey key{};
    key.sip = utils::NodeIdToIp(asuNode).Get();
    key.dip = utils::NodeIdToIp(npuNode).Get();
    key.priority = vl;
    key.sport = static_cast<uint16_t>(qpn); // like RoCE: the QP picks the path
    bool selectedShortestPath = false;
    const int outPort =
        GetRoutingProcess()->GetOutPortAfterFailure(key, selectedShortestPath, ubPort, false);
    m_kvQpRocePort[qpKey] = outPort < 0 ? ubPort : static_cast<uint32_t>(outPort);
    return m_kvQpRocePort[qpKey];
}

uint64_t
UbDpu::KvCreditKey(uint32_t npu, uint32_t qpn)
{
    return m_kvCreditPerQp ? KvQpKey(npu, qpn) : npu;
}

uint64_t
UbDpu::KvQpKey(uint32_t npu, uint32_t qpn)
{
    return (static_cast<uint64_t>(npu) << 32) | qpn;
}

bool
UbDpu::KvAsuQueueEnabled()
{
    static const bool enabled = []() {
        BooleanValue q;
        return GlobalValue::GetValueByNameFailSafe("UB_KV_ASU_QUEUE", q) && q.Get();
    }();
    return enabled;
}

void
UbDpu::SendKvCnpSignal(Ptr<Packet> cnp, uint32_t outPort)
{
    (void)outPort;
    UbDatalinkPacketHeader dlHeader;
    UbCna16NetworkHeader cnaHeader;
    UbKvHeader kvHeader;
    Ptr<Packet> view = cnp->Copy();
    view->RemoveHeader(dlHeader);
    view->RemoveHeader(cnaHeader);
    view->RemoveHeader(kvHeader);
    const uint32_t requester = utils::Cna16ToNodeId(cnaHeader.GetScna());
    const uint32_t qpn = kvHeader.GetQpn();
    const auto asu = m_kvQpAsu.find(KvQpKey(requester, qpn));
    if (asu == m_kvQpAsu.end())
    {
        return; // not one of this gateway's QPs
    }
    // One waiting word per requester node: CNPs of its QPs that arrive while it waits count once.
    // The key keeps apart scheme 1's credit word of the same node (KvCreditPerQp off).
    constexpr uint64_t SIGNAL_WORD = 1ULL << 63;
    KvCreditPending& pending =
        m_kvCreditPending[KvQpKey(asu->second.first, requester) | SIGNAL_WORD];
    pending = KvCreditPending{asu->second.second, kvHeader.GetVl(), asu->second.first, requester, qpn, 0,
                              false};
    FlushKvCredits();
}

void
UbDpu::SendKvNodeSignal(uint32_t npu, uint8_t ubVl)
{
    // The node credit's congestion word for a requester, raised by the 1825 itself: the 1815e
    // that serves the NPU is the one of any of its QPs.
    const auto asu = m_kvQpAsu.lower_bound(KvQpKey(npu, 0));
    if (asu == m_kvQpAsu.end() || static_cast<uint32_t>(asu->first >> 32) != npu)
    {
        return; // not one of this gateway's requesters
    }
    constexpr uint64_t SIGNAL_WORD = 1ULL << 63;
    KvCreditPending& pending =
        m_kvCreditPending[KvQpKey(asu->second.first, npu) | SIGNAL_WORD];
    pending = KvCreditPending{asu->second.second, ubVl, asu->second.first, npu,
                              static_cast<uint32_t>(asu->first), 0, false};
    FlushKvCredits();
}

bool
UbDpu::KvFastEnabled()
{
    static const bool enabled = []() {
        BooleanValue on;
        return GlobalValue::GetValueByNameFailSafe("UB_KV_FAST_DETECT", on) && on.Get();
    }();
    return enabled;
}

void
UbDpu::KvFastSignal(uint32_t npu, uint8_t ubVl)
{
    if (ubVl == 0)
    {
        return; // the word travels as data on the VL of the frames it is about
    }
    KvFastState& state = m_kvFast[npu];
    const Time now = Simulator::Now();
    if (state.lastSignal.IsStrictlyPositive() && now - state.lastSignal < m_kvNpuSignalPeriod)
    {
        return;
    }
    state.lastSignal = now;
    SendKvNodeSignal(npu, ubVl);
}

void
UbDpu::KvFastOnSent(uint32_t npu, uint32_t bytes, uint8_t ubVl)
{
    KvFastState& state = m_kvFast[npu];
    const Time now = Simulator::Now();
    state.ubVl = ubVl;
    state.sentAt.push_back(now.GetNanoSeconds());
    KvWindowAdd(state.window, state.windowStart, bytes, m_kvRateWindow);
    // Above the NPU's share while its round trip grows: the port is filling.
    const uint64_t sent = KvWindowSum(state.window, state.windowStart, m_kvRateWindow);
    const double rateBps = static_cast<double>(sent) / m_kvRateWindow.GetSeconds() * 8.0;
    if (rateBps > static_cast<double>(m_kvNpuShareBps.GetBitRate()) && state.smoothNs > 0.0 &&
        state.smoothNs > state.prevSmoothNs)
    {
        KvFastSignal(npu, ubVl);
    }
}

void
UbDpu::KvFastOnAck(uint32_t npu)
{
    const auto it = m_kvFast.find(npu);
    if (it == m_kvFast.end() || it->second.sentAt.empty())
    {
        return; // not one of this gateway's frames
    }
    KvFastState& state = it->second;
    // Frames of one NPU leave over the gateway's ports in order of their send times; the acks
    // may swap two frames that took different ports, which errs by less than a frame time.
    const int64_t now = Simulator::Now().GetNanoSeconds();
    const int64_t delay = now - state.sentAt.front();
    state.sentAt.pop_front();
    if (!state.baseKnown || now - state.baseStart > m_kvRttBaseWindow.GetNanoSeconds())
    {
        state.prevBaseNs = state.baseNs;
        state.baseNs = delay;
        state.baseStart = now;
        state.baseKnown = true;
    }
    else
    {
        state.baseNs = std::min(state.baseNs, delay);
    }
    const int64_t base = state.prevBaseNs > 0 ? std::min(state.prevBaseNs, state.baseNs) : state.baseNs;
    const double excessNs = static_cast<double>(std::max<int64_t>(0, delay - base));
    state.prevSmoothNs = state.smoothNs;
    state.smoothNs += (excessNs - state.smoothNs) / 8.0;
    // The excess round trip is the queue on the way to the NPU.
    const double queuedBytes = excessNs * 1e-9 * static_cast<double>(m_kvNpuLineRate.GetBitRate()) / 8.0;
    if (queuedBytes > static_cast<double>(m_kvQueueTargetBytes))
    {
        KvFastSignal(npu, state.ubVl);
    }
}

void
UbDpu::KvFastOnPause(uint32_t portId, uint8_t vl)
{
    // The switch paused this egress VL: every NPU with frames waiting on it fills that port.
    std::map<uint32_t, uint8_t> requesters;
    for (const auto& frame : m_kvLanes[{portId, vl}])
    {
        if (frame.kvBytes > 0)
        {
            requesters.emplace(frame.kvNpu, frame.kvUbVl); // the first frame's VL
        }
    }
    for (const auto& requester : requesters)
    {
        KvFastSignal(requester.first, requester.second);
    }
}

bool
UbDpu::SendKvCredit(uint32_t ubPort,
                    uint8_t vl,
                    uint32_t asuNode,
                    uint32_t requester,
                    uint32_t qpn,
                    bool withCredit,
                    uint64_t credit)
{
    Ptr<Node> node = GetObject<Node>();
    if (node == nullptr)
    {
        return false;
    }
    UbKvHeader kv;
    kv.SetOpcode(static_cast<uint8_t>(KvOpcode::KV_CREDIT));
    kv.SetVl(vl);
    kv.SetLength(withCredit ? static_cast<uint32_t>(credit) : 0);
    kv.SetQpn(qpn);
    kv.SetTaskId(requester); // the QP is (requester, QPN)
    kv.SetKvAddr(withCredit ? 1 : 0);
    Ptr<Packet> packet = Create<Packet>(0);
    packet->AddHeader(kv);
    UbCna16NetworkHeader cnaHeader;
    cnaHeader.SetScna(static_cast<uint16_t>(utils::NodeIdToCna16(node->GetId())));
    cnaHeader.SetDcna(static_cast<uint16_t>(utils::NodeIdToCna16(asuNode)));
    cnaHeader.SetServiceLevel(vl);
    cnaHeader.SetNlp(UB_CNA_NLP_KVPUSH);
    packet->AddHeader(cnaHeader);
    UbDataLink::AddPacketHeader(packet,
                                false,
                                false,
                                vl,
                                vl,
                                RoutingType::PER_FLOW_SHORTEST_PATHS,
                                UbDatalinkHeaderConfig::PACKET_CNA16);
    Ptr<UbPort> outDev = DynamicCast<UbPort>(node->GetDevice(ubPort));
    if (outDev == nullptr)
    {
        return false;
    }
    // The UB egress holds two MTU-sized packets and is mostly full of requests the CBFC credit
    // holds back: ask before trying, so a retried word is not counted as a drop.
    if (!outDev->GetUbQueue()->CanEnqueue(packet->GetSize()) ||
        !outDev->EnqueueToEgress(std::make_tuple(ubPort, vl, packet)))
    {
        return false; // the caller queues it or records the drop
    }
    outDev->TriggerTransmit();
    return true;
}

bool
UbDpu::KvCtpCcEnabled()
{
    static const bool enabled = []() {
        BooleanValue on;
        return GlobalValue::GetValueByNameFailSafe("UB_KV_CTP_CC", on) && on.Get();
    }();
    return enabled;
}

bool
UbDpu::SendKvUbCnp(uint32_t ubPort, uint8_t vl, uint32_t asuNode)
{
    Ptr<Node> node = GetObject<Node>();
    if (node == nullptr)
    {
        return false;
    }
    const Time now = Simulator::Now();
    const auto last = m_kvUbCnpLast.find({asuNode, vl});
    if (last != m_kvUbCnpLast.end() && now - last->second < m_kvUbCnpInterval)
    {
        return false; // rate limited: CTP's receiver sends one CNP per interval per flow
    }
    if (std::getenv("KVDBG_CTPCC"))
    {
        utils::UbUtils::KvQpRateNotify(GetObject<Node>()->GetId(), asuNode, vl,
                                       last != m_kvUbCnpLast.end() ? "UBCNPSKIP" : "UBCNPTRY", 0);
    }
    m_kvUbCnpLast[{asuNode, vl}] = now;

    UbKvHeader kv;
    kv.SetOpcode(static_cast<uint8_t>(KvOpcode::KV_UB_CNP));
    kv.SetVl(vl);
    Ptr<Packet> packet = Create<Packet>(0);
    packet->AddHeader(kv);
    UbCna16NetworkHeader cnaHeader;
    cnaHeader.SetScna(static_cast<uint16_t>(utils::NodeIdToCna16(node->GetId())));
    cnaHeader.SetDcna(static_cast<uint16_t>(utils::NodeIdToCna16(asuNode)));
    cnaHeader.SetServiceLevel(vl);
    cnaHeader.SetNlp(UB_CNA_NLP_KVPUSH);
    packet->AddHeader(cnaHeader);
    UbDataLink::AddPacketHeader(packet,
                                false,
                                false,
                                vl,
                                vl,
                                RoutingType::PER_FLOW_SHORTEST_PATHS,
                                UbDatalinkHeaderConfig::PACKET_CNA16);
    Ptr<UbPort> outDev = DynamicCast<UbPort>(node->GetDevice(ubPort));
    if (outDev == nullptr || !outDev->GetUbQueue()->CanEnqueue(packet->GetSize()) ||
        !outDev->EnqueueToEgress(std::make_tuple(ubPort, vl, packet)))
    {
        return false;
    }
    outDev->TriggerTransmit();
    if (std::getenv("KVDBG_CTPCC"))
    {
        utils::UbUtils::KvQpRateNotify(GetObject<Node>()->GetId(), asuNode, vl, "UBCNPTX", 0);
    }
    return true;
}

void
UbDpu::QueueKvCredit(uint32_t ubPort,
                     uint8_t vl,
                     uint32_t asuNode,
                     uint32_t requester,
                     uint32_t qpn,
                     uint64_t credit)
{
    // Not sent now (the UB egress had no room): one pending word per QP, replaced by a newer
    // one, sent when an egress drains.
    KvCreditPending& pending = m_kvCreditPending[KvQpKey(asuNode, KvQpKey(requester, qpn))];
    pending = KvCreditPending{ubPort, vl, asuNode, requester, qpn, credit, true};
    FlushKvCredits();
}

void
UbDpu::FlushKvCredits()
{
    if (m_kvFlushingCredits)
    {
        return; // the transmit a word triggered drained a port: the outer loop continues
    }
    m_kvFlushingCredits = true;
    auto it = m_kvCreditPending.begin();
    while (it != m_kvCreditPending.end())
    {
        const KvCreditPending& c = it->second;
        if (SendKvCredit(c.ubPort, c.vl, c.asuNode, c.requester, c.qpn, c.withCredit, c.credit))
        {
            it = m_kvCreditPending.erase(it);
        }
        else
        {
            ++it; // this port has no room; the others may still go
        }
    }
    m_kvFlushingCredits = false;
}

bool
UbDpu::HandleKvAck(Ptr<Packet> packet, uint32_t outPort)
{
    (void)outPort;
    UbDatalinkPacketHeader dlHeader;
    UbCna16NetworkHeader cnaHeader;
    UbKvHeader kvHeader;
    packet->RemoveHeader(dlHeader);
    packet->RemoveHeader(cnaHeader);
    packet->RemoveHeader(kvHeader);
    const uint32_t requester = utils::Cna16ToNodeId(cnaHeader.GetScna());
    const uint32_t qpn = kvHeader.GetQpn();
    const auto asu = m_kvQpAsu.find(KvQpKey(requester, qpn));
    if (asu == m_kvQpAsu.end())
    {
        return false; // not one of this gateway's QPs: let the frame route to the ASU
    }
    // Scheme 1: a QP credit that changed since its last notification goes to the 1815e as its
    // own frame, ahead of the ack.
    if (KvCcEnabled())
    {
        KvQpCredit& qp = m_kvQpCredit[KvCreditKey(requester, qpn)];
        if (qp.known && qp.creditChanged)
        {
            // The per-QP DCQCN word is the rate in Mbit/s (the credit field is 32 bits).
            const uint64_t word = KvQpDcqcnEnabled() ? qp.credit / 1000000ULL : qp.credit;
            if (!SendKvCredit(asu->second.second, kvHeader.GetVl(), asu->second.first, requester, qpn,
                              true, word))
            {
                utils::UbUtils::RecordRuntimePacketDrop("1825 KV credit egress full");
            }
            qp.creditChanged = false;
        }
    }
    if (KvFastEnabled())
    {
        KvFastOnAck(requester); // one hardware ack per data frame: the frame's round trip
    }
    const uint64_t word = KvAckCreditEnabled() ? KvAckWord(requester) : 0;
    m_kvAckPending.push_back(KvAckPending{asu->second.second,
                                          kvHeader.GetVl(),
                                          asu->second.first,
                                          kvHeader.GetTaskId(),
                                          kvHeader.GetOffset(),
                                          kvHeader.GetLength(),
                                          requester,
                                          word});
    FlushKvAcks();
    return true;
}

bool
UbDpu::KvAckCreditEnabled()
{
    static const bool enabled = []() {
        BooleanValue on;
        return GlobalValue::GetValueByNameFailSafe("UB_KV_ACK_CREDIT", on) && on.Get();
    }();
    return enabled;
}

uint64_t
UbDpu::KvAckWord(uint32_t requester)
{
    KvAckState& state = m_kvAck[requester];
    const Time now = Simulator::Now();
    const int64_t nowNs = now.GetNanoSeconds();
    // Senders: the 1815es whose last data frame for the requester went out within the hold.
    uint32_t senders = 0;
    for (auto asu = state.senders.begin(); asu != state.senders.end();)
    {
        if (nowNs - asu->second >= m_kvAckActiveHold.GetNanoSeconds())
        {
            asu = state.senders.erase(asu);
        }
        else
        {
            ++senders;
            ++asu;
        }
    }
    // The queue on the way to the requester: the excess of this frame's forward-to-ack delay
    // over the least one seen, as bytes at the NPU's line rate. Frames of one requester leave
    // over the gateway's ports in order of their send times, as the fast detection assumes.
    bool congested = false;
    if (!state.sentAt.empty())
    {
        const int64_t delay = nowNs - state.sentAt.front();
        state.sentAt.pop_front();
        if (!state.baseKnown || nowNs - state.baseStart > m_kvRttBaseWindow.GetNanoSeconds())
        {
            state.prevBaseNs = state.baseNs;
            state.baseNs = delay;
            state.baseStart = nowNs;
            state.baseKnown = true;
        }
        else
        {
            state.baseNs = std::min(state.baseNs, delay);
        }
        const int64_t base =
            state.prevBaseNs > 0 ? std::min(state.prevBaseNs, state.baseNs) : state.baseNs;
        state.smoothNs += (static_cast<double>(std::max<int64_t>(0, delay - base)) - state.smoothNs) / 8.0;
        const double queuedBytes =
            state.smoothNs * 1e-9 * static_cast<double>(m_kvNpuLineRate.GetBitRate()) / 8.0;
        congested = queuedBytes > static_cast<double>(m_kvAckQueueBytes);
    }
    // ... or frames of the requester held in a lane that RoCE PFC paused.
    if (!congested)
    {
        for (const auto& lane : m_kvAckPaused)
        {
            const auto frames = m_kvLanes.find(lane);
            if (frames == m_kvLanes.end())
            {
                continue;
            }
            for (const auto& frame : frames->second)
            {
                if (frame.kvNpu == requester && frame.kvBytes > 0)
                {
                    congested = true;
                    break;
                }
            }
            if (congested)
            {
                break;
            }
        }
    }
    // How full the requester's port ran: the window's bytes against its line rate, in sixteenths.
    const uint64_t sent = KvWindowSum(state.window, state.windowStart, m_kvAckRateWindow);
    uint64_t full = 0;
    if (!state.windowFrom.IsZero() && now - state.windowFrom >= m_kvAckRateWindow)
    {
        const double utilization = static_cast<double>(sent) * 8.0 /
                                   (m_kvAckRateWindow.GetSeconds() * m_kvNpuLineRate.GetBitRate());
        full = static_cast<uint64_t>(std::ceil(utilization * 16.0));
        full = std::min<uint64_t>(full, 16);
    }
    return static_cast<uint64_t>(std::min<uint32_t>(senders, 0xFFFFu)) |
           (congested ? UB_KV_ACK_CONGESTED : 0) | (full << UB_KV_ACK_FULL_SHIFT);
}

bool
UbDpu::SendKvAck(const KvAckPending& ack)
{
    Ptr<Node> node = GetObject<Node>();
    if (node == nullptr)
    {
        m_kvAckPending.pop_front();
        return true;
    }
    UbKvHeader kv;
    kv.SetOpcode(static_cast<uint8_t>(KvOpcode::KV_ACK));
    kv.SetVl(ack.vl);
    kv.SetLength(ack.bytes);
    kv.SetTaskId(ack.taskId);
    kv.SetOffset(ack.offset);
    kv.SetSeq(ack.offset / 4096);
    if (KvAckCreditEnabled())
    {
        kv.SetKvAddr(ack.word); // the 1825's word rides in the unused address
    }
    Ptr<Packet> packet = Create<Packet>(0);
    packet->AddHeader(kv);
    UbCna16NetworkHeader cnaHeader;
    cnaHeader.SetScna(static_cast<uint16_t>(utils::NodeIdToCna16(node->GetId())));
    cnaHeader.SetDcna(static_cast<uint16_t>(utils::NodeIdToCna16(ack.asu)));
    cnaHeader.SetServiceLevel(ack.vl);
    cnaHeader.SetNlp(UB_CNA_NLP_KVPUSH);
    packet->AddHeader(cnaHeader);
    UbDataLink::AddPacketHeader(packet,
                                false,
                                false,
                                ack.vl,
                                ack.vl,
                                RoutingType::PER_FLOW_SHORTEST_PATHS,
                                UbDatalinkHeaderConfig::PACKET_CNA16);
    Ptr<UbPort> outDev = DynamicCast<UbPort>(node->GetDevice(ack.ubPort));
    if (outDev == nullptr)
    {
        utils::UbUtils::RecordRuntimePacketDrop("1825 KV ack without a UB port");
        m_kvAckPending.pop_front();
        return true;
    }
    if (!outDev->EnqueueToEgress(std::make_tuple(ack.ubPort, ack.vl, packet)))
    {
        // No room right now: the 1815e must still get this ack or its credit never frees,
        // so it waits here and the retry tick sends it.
        if (!m_kvAckRetryEvent.IsPending())
        {
            m_kvAckRetryEvent =
                Simulator::Schedule(m_rpUpdateInterval, &UbDpu::FlushKvAcks, this);
        }
        return false;
    }
    outDev->TriggerTransmit();
    m_kvAckPending.pop_front();
    return true;
}

void
UbDpu::FlushKvAcks()
{
    while (!m_kvAckPending.empty() && SendKvAck(m_kvAckPending.front()))
    {
    }
}

void
UbDpu::TryKvDoorbell(uint8_t vl)
{
    KvVlState& st = m_kvVl[vl];
    Ptr<Node> node = GetObject<Node>();
    if (node == nullptr || st.requests.empty())
    {
        return;
    }
    const bool cc = KvCcEnabled();
    const bool bp = KvPfcBpEnabled();
    // Requests of WQEs that completed while still queued here are not looked for here: the
    // requester does not re-read on a lossless fabric (KvReReadEnabled is false), so there are
    // none, and a scan of the queue per completion is quadratic in the number of WQEs.
    // Round robin over the QPs of this VL, one WQE per QP per turn: no QP's backlog holds the
    // doorbells of the others. A request that cannot be served stays at its QP's FIFO head.
    while (!st.requests.empty())
    {
        auto it = st.requests.upper_bound(st.lastServedQpn);
        if (it == st.requests.end())
        {
            it = st.requests.begin();
        }
        const auto first = it;
        bool served = false;
        do
        {
            std::deque<PendingPacket>& fifo = it->second.fifo;
            if (!fifo.empty())
            {
                const PendingPacket front = fifo.front();
                const uint64_t length = front.kvLength;
                // What the doorbell adds to the receive-buffer reservation: the WQE's whole
                // length, or with KvWqeReserveBytes what its flow's hold still lacks.
                const auto flowHold =
                    m_kvWqeReserveBytes > 0 ? m_kvFlowHold.find({front.kvNpu, front.kvAsu})
                                            : m_kvFlowHold.end();
                uint64_t reserve = length;
                if (m_kvWqeReserveBytes > 0)
                {
                    const uint64_t left =
                        length + (flowHold != m_kvFlowHold.end() ? flowHold->second.left : 0);
                    const uint64_t held = flowHold != m_kvFlowHold.end() ? flowHold->second.held : 0;
                    reserve = std::min(m_kvWqeReserveBytes, left) - held;
                }
                // PFC-paused lane (the requester's egress VL): no doorbell until resume
                bool held = bp && IsRoceVlPaused(front.kvRocePort, KvEgressVl(front.kvNpu, front.kvQpn, vl));
                if (!held && st.reservedBytes + reserve > m_kvRxBuffersBytes)
                {
                    // would overflow the receive buffer: wait for the RoCE side to drain
                    held = true;
                }
                if (!held)
                {
                    Ptr<UbPort> outDev = DynamicCast<UbPort>(node->GetDevice(front.inPortId));
                    if (outDev != nullptr &&
                        outDev->EnqueueToEgress(std::make_tuple(front.inPortId, vl, front.packet)))
                    {
                        outDev->TriggerTransmit();
                        st.reservedBytes += reserve;
                        if (m_kvWqeReserveBytes > 0)
                        {
                            // The flow's WQE adds to what the flow may still have on the way.
                            KvFlowHold& hold = m_kvFlowHold[{front.kvNpu, front.kvAsu}];
                            hold.vl = static_cast<uint8_t>(vl);
                            hold.left += length;
                            hold.held = std::min(m_kvWqeReserveBytes, hold.left);
                        }
                        if (cc)
                        {
                            // Scheme 1: which 1815e serves the QP and how long its current WQE is
                            // (the floor of its credit is so many of the IO it is pushing, not of
                            // the longest IO it ever pushed).
                            KvQpCredit& qp = m_kvQpCredit[KvCreditKey(front.kvNpu, front.kvQpn)];
                            if (!qp.known && !KvQpDcqcnEnabled()) // the DCQCN word starts at 0 = line rate
                            {
                                qp.credit = m_kvQpCreditCapBytes;
                            }
                            qp.known = true;
                            qp.wqeLength = length;
                        }
                        // Every mode: the acks of this QP's data go back to this 1815e, on the
                        // port its request came from.
                        m_kvQpAsu[KvQpKey(front.kvNpu, front.kvQpn)] = {front.kvAsu, front.inPortId};
                        fifo.pop_front();
                        --st.queuedRequests;
                        st.lastServedQpn = front.kvQpn;
                        served = true;
                    }
                }
            }
            it = std::next(it);
            if (it == st.requests.end())
            {
                it = st.requests.begin();
            }
        } while (!served && it != first);
        if (!served)
        {
            break;
        }
        for (auto it = st.requests.begin(); it != st.requests.end();)
        {
            it = it->second.fifo.empty() ? st.requests.erase(it) : std::next(it);
        }
    }
}

bool
UbDpu::ForwardKvFrame(uint32_t portId, uint8_t vl)
{
    // Moves the head frame of lane (portId, vl) onto the RoCE wire when that lane may send and
    // the port's transmit queue has room; tells whether a frame went out.
    const auto lane = m_kvLanes.find({portId, vl});
    if (lane == m_kvLanes.end() || lane->second.empty())
    {
        return false;
    }
    Ptr<Node> node = GetObject<Node>();
    Ptr<UbPort> outDevice = node != nullptr ? DynamicCast<UbPort>(node->GetDevice(portId)) : nullptr;
    if (std::getenv("KVDBG_TRY"))
    {
        utils::UbUtils::KvQpRateNotify(GetObject<Node>()->GetId(), 0, vl, "FWDTRY", lane->second.size());
    }
    if (outDevice == nullptr || IsRoceVlPaused(portId, vl))
    {
        if (std::getenv("KVDBG_WAIT"))
        {
            utils::UbUtils::KvQpRateNotify(GetObject<Node>()->GetId(), 0, vl, "PAUSED", lane->second.size());
        }
        return false; // RoCE PFC has paused this VL on this port: hold in the receive buffer
    }
    // IPQCN: the lane holds the frames of several NPUs; send the first whose NPU's pacer
    // lets it (otherwise a slowed NPU would hold back the others behind its frames).
    size_t pick = 0;
    if (KvIpqcnEnabled())
    {
        const size_t limit = std::min<size_t>(lane->second.size(), 128);
        while (pick < limit && !KvIpqcnHasToken(lane->second[pick].kvNpu,
                                                lane->second[pick].packet->GetSize()))
        {
            ++pick;
        }
        if (pick == limit)
        {
            Time wait = Time::Max();
            for (size_t k = 0; k < limit; ++k)
            {
                wait = std::min(wait,
                                KvIpqcnWaitTime(lane->second[k].kvNpu, lane->second[k].packet->GetSize()));
            }
            if (std::getenv("KVDBG_WAIT"))
            {
                const KvIpqcnState& st = m_kvIpqcn[lane->second.front().kvNpu];
                utils::UbUtils::KvQpRateNotify(GetObject<Node>()->GetId(),
                                               lane->second.front().kvNpu,
                                               vl,
                                               "IPWAIT",
                                               (st.currentBps / 1000000ULL) * 100000 + lane->second.size());
            }
            ScheduleKvLaneRetry(portId, vl, wait); // the pacer schedules the retry
            return false;
        }
    }
    const PendingPacket front = lane->second[pick];
    Ptr<UbEgressQueue> egress = outDevice->GetUbQueue();
    if (egress != nullptr && !egress->CanEnqueue(front.packet->GetSize()))
    {
        if (std::getenv("KVDBG_WAIT"))
        {
            utils::UbUtils::KvQpRateNotify(GetObject<Node>()->GetId(), 0, vl, "EQFULL", lane->second.size());
        }
        return false; // transmit queue full
    }
    if ((m_kvLaneRateBps > 0 || m_kvLanePaceDynamic) &&
        !KvLaneToken(portId, vl, static_cast<uint32_t>(front.packet->GetSize())))
    {
        return false; // this lane has used its share: the pacer schedules the retry
    }
    if (!outDevice->EnqueueToEgress(std::make_tuple(portId, vl, front.packet)))
    {
        if (std::getenv("KVDBG_WAIT"))
        {
            utils::UbUtils::KvQpRateNotify(GetObject<Node>()->GetId(), 0, vl, "EQREJ", lane->second.size());
        }
        return false;
    }
    // Off the lane before the transmit trigger: an idle port sends at once and refills itself
    // through OnEgressQueueDrained, which must not see this frame at the lane head again.
    lane->second.erase(lane->second.begin() + static_cast<std::ptrdiff_t>(pick));
    outDevice->TriggerTransmit();
    if (KvIpqcnEnabled())
    {
        const uint32_t sent = static_cast<uint32_t>(front.packet->GetSize());
        KvIpqcnTakeToken(front.kvNpu, sent);
        KvIpqcnOnSent(front.kvNpu, sent);
    }
    if (KvFastEnabled() && front.kvBytes > 0)
    {
        KvFastOnSent(front.kvNpu, static_cast<uint32_t>(front.kvBytes), front.kvUbVl);
    }
    if (KvAckCreditEnabled() && front.kvBytes > 0)
    {
        KvAckState& state = m_kvAck[front.kvNpu];
        state.senders[front.srcNode] = Simulator::Now().GetNanoSeconds();
        state.sentAt.push_back(Simulator::Now().GetNanoSeconds());
        if (state.windowFrom.IsZero())
        {
            state.windowFrom = Simulator::Now();
        }
        KvWindowAdd(state.window, state.windowStart, front.kvBytes, m_kvAckRateWindow);
    }
    if (KvCcEnabled() && front.kvBytes > 0)
    {
        // Scheme 1: the QP's recent forwarded bytes size its credit at the next CNP; the new
        // size travels to the 1815e on the ack of the QP's next acknowledged frame.
        KvQpCredit& qp = m_kvQpCredit[KvCreditKey(front.kvNpu, front.kvQpn)];
        KvCountForwarded(qp, front.kvBytes);
        qp.recent = KvRecentForwarded(qp);
        qp.lanePort = front.inPortId;
        qp.laneVl = vl;
        qp.rocePort = portId;
        qp.asuNode = front.kvAsu;
        qp.asuPort = front.inPortId;
        qp.ubVl = front.kvUbVl;
        qp.lastQpn = front.kvQpn;
        if (m_kvGlobalCreditDynamic)
        {
            KvAsuCredit& asu = m_kvAsuCredit[front.srcNode];
            KvWindowAdd(asu.window, asu.windowStart, front.kvBytes, m_kvCnpWindow);
            asu.asuPort = front.srcPort;
        }
    }
    // Forwarded to the RoCE wire: release the reservation (a WQE forwards exactly its
    // own length over its lifetime, so the DONE marker only saturates the accounting).
    if (m_kvWqeReserveBytes > 0)
    {
        // A flow's hold follows what the flow can still have on the way; its completion
        // marker carries no data and changes nothing.
        if (front.kvLength > 0)
        {
            const auto hold = m_kvFlowHold.find({front.kvNpu, front.srcNode});
            if (hold != m_kvFlowHold.end())
            {
                KvFlowHold& w = hold->second;
                w.left = w.left > front.kvBytes ? w.left - front.kvBytes : 0;
                const uint64_t want = std::min(m_kvWqeReserveBytes, w.left);
                KvWqeRelease(w.held - want, w.vl);
                w.held = want;
                if (w.left == 0)
                {
                    m_kvFlowHold.erase(hold);
                }
            }
        }
    }
    else
    {
        const uint64_t size = front.packet->GetSize();
        uint64_t& reserved = m_kvVl[front.kvUbVl].reservedBytes;
        reserved = reserved > size ? reserved - size : 0;
    }
    if (KvPfcBpEnabled() && IsPortCbfc(front.srcPort))
    {
        // The frame left for the RoCE side: hand its UB-side CBFC credit back to the
        // union now, so a paused egress withholds credit instead of overflowing.
        Ptr<UbPort> inDevice = DynamicCast<UbPort>(node->GetDevice(front.srcPort));
        if (inDevice != nullptr)
        {
            UbFlowControlEventContext ctx;
            ctx.packet = front.packet;
            ctx.inPortId = front.srcPort;
            ctx.outPortId = portId;
            ctx.priority = front.kvUbVl;
            ctx.upstreamCreditAlreadyReturned = false;
            inDevice->GetFlowControl()->OnIngressReleased(ctx);
        }
    }
    if (vl != front.kvUbVl)
    {
        // The frame leaves on its requester's egress VL, not on the VL it was pushed on.
        UbDatalinkPacketHeader dlHeader;
        front.packet->RemoveHeader(dlHeader);
        dlHeader.SetPacketVL(vl);
        front.packet->AddHeader(dlHeader);
    }
    return true;
}

uint8_t
UbDpu::KvEgressVl(uint32_t npu, uint32_t qpn, uint8_t vl)
{
    if (m_kvEgressVlCount <= 1)
    {
        return vl;
    }
    // QPs (or requesters) are numbered in the order they first appear, so the VLs are filled evenly.
    const uint64_t key = m_kvEgressVlMode == KvEgressVlMode::KV_EGRESS_VL_QP ? KvQpKey(npu, qpn) : npu;
    const auto inserted = m_kvEgressIndex.emplace(key, static_cast<uint32_t>(m_kvEgressIndex.size()));
    return static_cast<uint8_t>(m_kvEgressVlBase + inserted.first->second % m_kvEgressVlCount);
}

bool
UbDpu::KvLaneToken(uint32_t port, uint8_t vl, uint32_t bytes)
{
    const Time now = Simulator::Now();
    KvLanePacer& pacer = m_kvLanePacer[{port, vl}];
    if (pacer.last.IsZero())
    {
        pacer.last = now;
        pacer.tokens = static_cast<double>(m_kvLaneBurstBytes);
    }
    const uint64_t rateBps =
        m_kvLanePaceDynamic ? m_kvLaneRate[{port, vl}] : m_kvLaneRateBps;
    const double rate = static_cast<double>(rateBps) / 8.0; // bytes per second
    if (rate <= 0.0)
    {
        ScheduleKvLaneRetry(port, vl, m_rpUpdateInterval);
        return false; // this lane has no share right now
    }
    pacer.tokens = std::min(static_cast<double>(m_kvLaneBurstBytes),
                            pacer.tokens + (now - pacer.last).GetSeconds() * rate);
    pacer.last = now;
    if (pacer.tokens + 1e-6 >= bytes)
    {
        pacer.tokens = std::max(0.0, pacer.tokens - bytes);
        return true;
    }
    // never sooner than the simulator's time step: a zero-delay retry would spin
    ScheduleKvLaneRetry(port, vl, Seconds(std::max(1e-9, (bytes - pacer.tokens) / rate)));
    return false;
}

bool
UbDpu::KvIpqcnEnabled()
{
    static const bool enabled = []() {
        BooleanValue on;
        return GlobalValue::GetValueByNameFailSafe("UB_KV_IPQCN", on) && on.Get();
    }();
    return enabled;
}

void
UbDpu::KvIpqcnOnCnp(uint32_t npu)
{
    KvIpqcnState& state = m_kvIpqcn[npu];
    const uint64_t lineRate = m_kvIpqcnLineRate.GetBitRate();
    const Time now = Simulator::Now();
    if (state.currentBps == 0)
    {
        state.currentBps = std::min(m_kvIpqcnInitialRate.GetBitRate(), lineRate);
        state.targetBps = state.currentBps;
        state.lastCut = now - m_kvIpqcnCnpPeriod;
        state.alpha = m_kvIpqcnAlphaGain; // DCQCN: the first cut is alpha / 2 with alpha at its start
    }
    utils::UbUtils::KvQpRateNotify(GetObject<Node>()->GetId(), npu, 0, "IPCNP", state.currentBps / 1000000ULL);
    // The NPU's QPs each send their own CNPs: within one period they count as one congestion.
    if (now - state.lastCut < m_kvIpqcnCnpPeriod)
    {
        return;
    }
    state.lastCut = now;
    utils::UbUtils::KvQpRateNotify(GetObject<Node>()->GetId(), npu, 0, "IPCUT", state.currentBps / 1000000ULL);
    state.targetBps = state.currentBps;
    state.currentBps = std::max<uint64_t>(
        m_kvIpqcnMinRate.GetBitRate(),
        static_cast<uint64_t>(static_cast<double>(state.currentBps) * (1.0 - state.alpha / 2.0)));
    state.alpha = (1.0 - m_kvIpqcnAlphaGain) * state.alpha + m_kvIpqcnAlphaGain;
    state.timeEvents = 0;
    state.byteEvents = 0;
    state.bytesSinceEvent = 0;
    utils::UbUtils::KvQpRateNotify(GetObject<Node>()->GetId(), npu, 0, "IPNEW", state.currentBps / 1000000ULL);
    if (!state.timerEvent.IsPending())
    {
        state.timerEvent = Simulator::Schedule(m_kvIpqcnTimer, &UbDpu::KvIpqcnOnTimer, this, npu);
    }
}

void
UbDpu::KvIpqcnIncrease(uint32_t npu)
{
    const auto it = m_kvIpqcn.find(npu);
    if (it == m_kvIpqcn.end())
    {
        return;
    }
    KvIpqcnState& state = it->second;
    const uint64_t lineRate = m_kvIpqcnLineRate.GetBitRate();
    if (state.timeEvents <= m_kvIpqcnFastRecovery && state.byteEvents <= m_kvIpqcnFastRecovery)
    {
        state.currentBps = (state.currentBps + state.targetBps) / 2; // fast recovery
    }
    else
    {
        const bool hyper = state.timeEvents > m_kvIpqcnFastRecovery &&
                           state.byteEvents > m_kvIpqcnFastRecovery;
        const uint64_t step = hyper ? m_kvIpqcnRateHai.GetBitRate() : m_kvIpqcnRateAi.GetBitRate();
        state.targetBps = std::min(state.targetBps + step, lineRate);
        state.currentBps = (state.currentBps + state.targetBps) / 2;
    }
}

void
UbDpu::KvIpqcnOnTimer(uint32_t npu)
{
    const auto it = m_kvIpqcn.find(npu);
    if (it == m_kvIpqcn.end())
    {
        return;
    }
    KvIpqcnState& state = it->second;
    state.timerEvent = EventId();
    ++state.timeEvents;
    ++state.timeEvents;
    KvIpqcnIncrease(npu);
    if (state.currentBps < m_kvIpqcnLineRate.GetBitRate())
    {
        state.timerEvent = Simulator::Schedule(m_kvIpqcnTimer, &UbDpu::KvIpqcnOnTimer, this, npu);
    }
    else
    {
        state.alpha = m_kvIpqcnAlphaGain; // back at line rate: a new congestion cuts as a first one would
    }
}

void
UbDpu::KvIpqcnOnSent(uint32_t npu, uint32_t bytes)
{
    const auto it = m_kvIpqcn.find(npu);
    if (it == m_kvIpqcn.end() || m_kvIpqcnByteThreshold == 0)
    {
        return;
    }
    KvIpqcnState& state = it->second;
    state.bytesSinceEvent += bytes;
    if (state.bytesSinceEvent >= m_kvIpqcnByteThreshold)
    {
        state.bytesSinceEvent -= m_kvIpqcnByteThreshold;
        ++state.byteEvents;
        KvIpqcnIncrease(npu);
    }
}

bool
UbDpu::KvIpqcnHasToken(uint32_t npu, uint32_t bytes)
{
    KvIpqcnState& state = m_kvIpqcn[npu];
    const Time now = Simulator::Now();
    if (state.last != now)
    {
        // The bucket holds a burst, but never less than the frame asking (else a frame larger
        // than the burst would never fit).
        const double burst = static_cast<double>(std::max<uint64_t>(m_kvIpqcnBurstBytes, bytes));
        if (state.last.IsZero() && state.tokens == 0.0)
        {
            state.tokens = burst;
        }
        const uint64_t rateBps = state.currentBps > 0 ? state.currentBps
                                                     : std::min(m_kvIpqcnInitialRate.GetBitRate(),
                                                                m_kvIpqcnLineRate.GetBitRate());
        state.tokens = std::min(burst, state.tokens + (now - state.last).GetSeconds() *
                                                   static_cast<double>(rateBps) / 8.0);
        state.last = now;
    }
    return state.tokens + 1e-6 >= static_cast<double>(bytes);
}

Time
UbDpu::KvIpqcnWaitTime(uint32_t npu, uint32_t bytes) const
{
    const auto it = m_kvIpqcn.find(npu);
    const uint64_t rateBps = it != m_kvIpqcn.end() && it->second.currentBps > 0
                                 ? it->second.currentBps
                                 : std::min(m_kvIpqcnInitialRate.GetBitRate(), m_kvIpqcnLineRate.GetBitRate());
    const double tokens = it != m_kvIpqcn.end() ? it->second.tokens : 0.0;
    const double rate = static_cast<double>(rateBps) / 8.0;
    return Seconds(rate > 0.0 ? std::max(1e-9, (static_cast<double>(bytes) - tokens) / rate) : 1e-9);
}

void
UbDpu::KvIpqcnTakeToken(uint32_t npu, uint32_t bytes)
{
    KvIpqcnState& state = m_kvIpqcn[npu];
    state.tokens = std::max(0.0, state.tokens - static_cast<double>(bytes));
}

void
UbDpu::ScheduleKvLaneRetry(uint32_t port, uint8_t vl, Time delay)
{
    EventId& event = m_kvPaceEvent[{port, vl}];
    if (!event.IsPending())
    {
        event = Simulator::Schedule(delay, &UbDpu::TrySendKv, this, vl);
    }
}

void
UbDpu::OnEgressQueueDrained(Ptr<UbPort> port)
{
    // The port's transmit queue ran empty: refill it one frame per lane per turn, round robin over
    // the lanes (egress VLs) that have frames for this port, so the wire carries the VLs interleaved
    // instead of a whole queue of one VL. Paused VLs are skipped and keep their frames.
    const uint32_t portId = port->GetIfIndex();
    if (!m_kvCreditPending.empty())
    {
        FlushKvCredits(); // a UB port drained: credit words pressed by a PFC pause may fit now
    }
    if (!IsRoceSide(portId))
    {
        return;
    }
    std::vector<uint8_t> vls;
    for (const auto& entry : m_kvLanes)
    {
        if (entry.first.first == portId && !entry.second.empty())
        {
            vls.push_back(entry.first.second);
        }
    }
    if (vls.empty())
    {
        return;
    }
    size_t next = 0;
    for (; next < vls.size() && vls[next] <= m_roceRrVl[portId]; ++next)
    {
    }
    bool any;
    do
    {
        any = false;
        for (size_t k = 0; k < vls.size(); ++k)
        {
            const size_t idx = (next + k) % vls.size();
            if (ForwardKvFrame(portId, vls[idx]))
            {
                m_roceRrVl[portId] = vls[idx];
                next = (idx + 1) % vls.size();
                any = true;
                break;
            }
        }
    } while (any);
    // Reservations released: the request queues may now fit the next whole WQEs.
    TryKvDoorbells();
}

void
UbDpu::TrySendKv(uint8_t vl)
{
    // An idle port starts at once with the frame that arrived on this VL; a busy port is
    // refilled per frame by the round robin in OnEgressQueueDrained.
    Ptr<Node> node = GetObject<Node>();
    if (node == nullptr)
    {
        return;
    }
    bool sent = false;
    for (auto& lane : m_kvLanes)
    {
        if (lane.first.second != vl || lane.second.empty())
        {
            continue;
        }
        Ptr<UbPort> outDevice = DynamicCast<UbPort>(node->GetDevice(lane.first.first));
        if (outDevice != nullptr && outDevice->IsBusy() && std::getenv("KVDBG_WAIT"))
        {
            utils::UbUtils::KvQpRateNotify(GetObject<Node>()->GetId(), 0, vl, "LANEBUSY", lane.second.size());
        }
        if (outDevice != nullptr && !outDevice->IsBusy() && ForwardKvFrame(lane.first.first, vl))
        {
            OnEgressQueueDrained(outDevice);
            sent = true;
        }
    }
    if (sent)
    {
        TryKvDoorbells();
    }
    else
    {
        TryKvDoorbell(vl); // the request VL when the egress VL is the request's own
    }
}

void
UbDpu::TryKvDoorbells()
{
    for (const auto& entry : m_kvVl)
    {
        TryKvDoorbell(entry.first);
    }
}

void
UbDpu::RetryHeldFlows()
{
    for (auto& entry : m_flowStates)
    {
        TrySendQp(entry.first);
        TryDoorbell(entry.first);
    }
    std::set<uint8_t> vls;
    for (const auto& entry : m_kvLanes)
    {
        vls.insert(entry.first.second);
    }
    for (const auto& entry : m_kvSinkLastPause)
    {
        vls.insert(entry.first);
    }
    for (uint8_t vl : vls)
    {
        TrySendKv(vl);
    }
    if (!m_kvAckPending.empty())
    {
        FlushKvAcks();
    }
    RecomputeKvQpCredit();
    if (m_kvLanePaceDynamic)
    {
        const Time now = Simulator::Now();
        for (uint8_t vl : vls)
        {
            const auto last = m_kvSinkLastPause.find(vl);
            if (last == m_kvSinkLastPause.end() || now - last->second > MicroSeconds(200))
            {
                uint64_t& cap = m_kvSinkCapBps[vl];
                cap = std::min((cap ? cap : m_kvSinkCapInitBps) + m_kvSinkCapStepBps, m_kvSinkCapMaxBps);
            }
        }
        RecomputeKvLaneRates();
    }
    m_retryEvent = Simulator::Schedule(m_rpUpdateInterval, &UbDpu::RetryHeldFlows, this);
}

bool
UbDpu::IsRoceVlPaused(uint32_t portId, uint8_t vl) const
{
    if (!m_honorRocePfcPause && !KvPfcBpEnabled())
    {
        return false;
    }
    Ptr<Node> node = GetObject<Node>();
    if (node == nullptr)
    {
        return false;
    }
    Ptr<UbPort> port = DynamicCast<UbPort>(node->GetDevice(portId));
    if (port == nullptr)
    {
        return false;
    }
    Ptr<UbPfc> pfc = DynamicCast<UbPfc>(port->GetFlowControl());
    return pfc != nullptr && pfc->IsVlPaused(vl);
}

void
UbDpu::ExamineCtpDataPacket(Ptr<Packet> packet,
                            const ParsedCtpHeaders& headers,
                            uint32_t inPort,
                            uint32_t outPort,
                            Time* pacingDelay)
{
    (void)packet;
    (void)headers;
    (void)inPort;
    (void)outPort;
    // DPU rate control happens in DirectForwardCtpDataPacket (per-flow AIMD + rate delivery to
    // the ASU). No egress pacing here; the ASU honors the pushed/CQE-carried rate itself.
    *pacingDelay = Time(0);
}

void
UbDpu::DoDispose()
{
    m_allocEvent.Cancel();
    m_retryEvent.Cancel();
    for (auto& entry : m_kvIpqcn)
    {
        entry.second.timerEvent.Cancel();
    }
    m_kvIpqcn.clear();
    m_kvFast.clear();
    m_flowStates.clear();
    m_portSides.clear();
    UbSwitch::DoDispose();
}

} // namespace ns3