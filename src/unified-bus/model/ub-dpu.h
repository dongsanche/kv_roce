// SPDX-License-Identifier: GPL-2.0-only
#ifndef UB_DPU_H
#define UB_DPU_H

#include "ns3/ub-switch.h"

#include "ns3/data-rate.h"
#include "ns3/event-id.h"

#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <tuple>
#include <queue>
#include <array>
#include <deque>
#include <utility>
#include <vector>

namespace ns3 {

/**
 * @brief 独立 DPU/网卡节点（如 1825）的数据面。
 *
 * DPU 是 UB 域和 RoCE 域之间的网卡，不是交换机：
 * - 端口流控按端口侧归置：UB 侧 CBFC、RoCE 侧 PFC；
 * - 端口侧由 node.csv 的 rocePortCount 决定（末尾 rocePortCount 个端口为 RoCE 侧，
 *   其余为 UB 侧，与 UbGateway1825 的端口分侧约定一致）。
 *
 * 拥塞控制角色由 CcRole 属性决定：
 * - TRANSPARENT（默认）：纯透明转发，不参与端到端拥塞控制（IsCongestionMarkingEnabled = false），
 *   限速点在上游主机（ASU）的 CTP CC。
 * - RP：DPU 作为 RoCE 反应点（限速点）。它对每条 {源 ASU, 目的 NPU, VL} 流独立做 AIMD 控速：
 *   观测该流的 CNP（乘性减）或长时间无拥塞信号（加性增），把算出的 rate 写到 CQE 字段发回
 *   ASU，ASU 据此调速。拥塞状态按流维护，一条流拥塞不会连累同 NPU 下的其它流。
 */
class UbDpu : public UbSwitch
{
  public:
    enum class PortSide : uint8_t
    {
        UB = 0,
        ROCE = 1,
    };

    enum class CcRole : uint8_t
    {
        TRANSPARENT = 0,
        RP = 1,
    };
    // 1825 RoCE egress with more than one egress VL: what picks a frame's egress VL.
    enum class KvEgressVlMode : uint8_t
    {
        KV_EGRESS_VL_QP = 0,   // the QP: every requester's QPs are spread over all egress VLs
        KV_EGRESS_VL_NPU = 1,  // the requester node: one egress VL per group of requesters
    };

    UbDpu();
    ~UbDpu() override;

    static TypeId GetTypeId();

    void SetPortSide(uint32_t portId, PortSide side);
    PortSide GetPortSide(uint32_t portId) const;
    bool IsUbSide(uint32_t portId) const;
    bool IsRoceSide(uint32_t portId) const;

    FcType GetFlowControlTypeForPort(uint32_t portId) const override;
    bool IsCongestionMarkingEnabled() const override { return false; }

  protected:
    void ExamineCtpDataPacket(Ptr<Packet> packet,
                              const ParsedCtpHeaders& headers,
                              uint32_t inPort,
                              uint32_t outPort,
                              Time* pacingDelay) override;
    void OnPfcPause(uint32_t portId, uint8_t vl) override;
    void OnPfcResume(uint32_t portId, uint8_t vl) override;
    bool DirectForwardCtpDataPacket(Ptr<Packet> packet,
                                    const ParsedCtpHeaders& headers,
                                    uint32_t inPort,
                                    uint32_t outPort,
                                    uint32_t priority) override;
    void DoDispose() override;

  private:
    struct DpuFlowKey
    {
        uint32_t sourceNodeId{0};
        uint32_t destinationNodeId{0};
        uint8_t vl{0};

        bool operator<(const DpuFlowKey& other) const
        {
            if (sourceNodeId != other.sourceNodeId)
            {
                return sourceNodeId < other.sourceNodeId;
            }
            if (destinationNodeId != other.destinationNodeId)
            {
                return destinationNodeId < other.destinationNodeId;
            }
            return vl < other.vl;
        }
    };

    struct PendingPacket
    {
        Ptr<Packet> packet;
        uint32_t inPortId{0};
        uint32_t kvTaskId{0};
        uint32_t srcPort{0};
        uint32_t kvQpn{0};
        uint32_t kvNpu{0}; // requester node: a QP is (requester, QPN), QPNs are per-requester
        uint32_t kvRocePort{0};
        uint64_t kvLength{0};
        uint32_t srcNode{0}; // data frames: the ASU that pushed them
        uint64_t kvBytes{0}; // data frames: payload bytes
        uint32_t kvAsu{0};   // READ_REQ: the 1815e the request goes to
        uint8_t kvUbVl{0};   // data frames: the VL they arrived on from the 1815e (their CBFC credit)
    };

    struct DpuFlowState
    {
        DataRate currentRate{0};
        double alpha{1.0};
        bool congested{false};
        Time nextSendTime{0};
        Time lastCqeTime{0};
        Time lastCutCnpTime{0};
        bool senderStarted{false};
        uint32_t roceOutPort{0};
        std::queue<PendingPacket> pending;
        // Unscheduled/ack lane: small packets (TAACKs, CNP echoes) bypass the data backlog in
        // pending. Under PFC backpressure, acks queued FIFO behind megabytes of data starve
        // the request pump and deadlock pull mode's request-driven response generation.
        std::queue<PendingPacket> pendingControl;
        // Pull mode doorbell: the NPU's READ/WRITE requests queue here (1825 request queue) and
        // are actively doorbell-delivered to the 1815e while the flow's in-flight data stays
        // below PullWindowBytes -- the 1825's pull speed, which bounds the union buffer.
        std::queue<PendingPacket> pendingRequests;
        uint64_t pullOutstandingBytes{0};
        // Response bytes already promised by doorbelled requests whose data has not arrived
        // yet. Without it, an emptied window dumps the whole request backlog in one burst and
        // the 4KB-per-request response flood bypasses the pull window.
        uint64_t pullDoorbellReserved{0};
        uint32_t pullRequestDrops{0};
    };

    DataRate DeriveRoceLineRate() const;
    DpuFlowState& GetOrCreateFlowState(const DpuFlowKey& key);
    void OnCnpSeen(const DpuFlowKey& key);
    void PushRateToAsu(const DpuFlowKey& key, DataRate rate, CtpOpcode opcode = CtpOpcode::CTP_CNP);
    void SendCutCnp(const DpuFlowKey& key);
    void TryDoorbell(const DpuFlowKey& key);
    /**
     * @brief Per-VL state of the KV-push protocol on the 1825 (the user-defined model).
     *
     * requests: the 1825's per-VL request queue (NPU read/write requests): one FIFO per QP,
     *           served round-robin, one WQE per QP per turn.
     * reserved: bytes of doorbelled-but-not-yet-forwarded WQEs. A request is doorbelled only
     *           when the receive buffer can absorb the WHOLE WQE (doorbell == permission to
     *           push the entire request; there is no mid-WQE pacing), so `reserved` is the
     *           only backlog bound and it never exceeds the buffer. The doorbelled data itself
     *           waits in the egress lanes (m_kvLanes) until it reaches the RoCE wire.
     */
    struct KvVlState
    {
        struct KvQpQueue
        {
            std::deque<PendingPacket> fifo; // {packet, UB egress port toward the ASU}
        };
        std::map<uint32_t, KvQpQueue> requests; // QPN -> its WQEs
        uint32_t queuedRequests{0};
        uint32_t lastServedQpn{0};
        uint64_t reservedBytes{0};
    };
    // KvWqeReserveBytes: what a flow (one 1815e pushing to one requester) still holds of the
    // receive buffer. The 1815e's in-flight cap bounds the flow, whatever its WQEs.
    struct KvFlowHold
    {
        uint64_t held{0};   // reserved: min(KvWqeReserveBytes, the flow's bytes not forwarded yet)
        uint64_t left{0};   // bytes of the flow's doorbelled WQEs not forwarded to the RoCE side yet
        uint8_t vl{0};
    };
    std::map<std::pair<uint32_t, uint32_t>, KvFlowHold> m_kvFlowHold; // (requester, ASU)
    std::map<uint8_t, KvVlState> m_kvVl;
    // RoCE egress lanes: (RoCE port, egress VL) -> doorbelled data that arrived, in push order.
    // The egress VL is the request's VL, or with KvEgressVlCount > 1 it is picked per QP (every
    // requester keeps sharing each egress VL with the others) or per requester node.
    std::map<std::pair<uint32_t, uint8_t>, std::deque<PendingPacket>> m_kvLanes;
    std::map<uint64_t, uint32_t> m_kvEgressIndex; // QP, or requester node -> index of its egress VL
    KvEgressVlMode m_kvEgressVlMode{KvEgressVlMode::KV_EGRESS_VL_QP};
    uint8_t KvEgressVl(uint32_t npu, uint32_t qpn, uint8_t vl);
    // Scheme 1: what the 1825 keeps per QP to size the QP's credit at the 1815e.
    struct KvQpCredit
    {
        bool known{false};               // a WQE of this QP was doorbelled
        uint64_t wqeLength{0};           // the QP's current WQE: the floor of the credit is so many of it
        std::array<uint64_t, 8> window{}; // bytes forwarded to the RoCE side per window slice
        Time windowStart{0};             // start of the oldest slice
        Time lastCnp{0};
        uint64_t credit{0};  // the QP's credit the 1825 computed (its current word to the 1815e)
        bool creditChanged{false}; // a new word not yet carried to the 1815e
        uint64_t recent{0};  // bytes forwarded in the window (active QPs of a lane are counted by it)
        uint32_t lanePort{0}; // the RoCE port this QP's data leaves on
        uint8_t laneVl{0};
        // A PFC pause of that (RoCE port, VL) presses the credit at once (KvPfcCreditFactor):
        // the credit then goes straight to the 1815e on these.
        uint32_t rocePort{0};
        uint32_t asuNode{0};
        uint32_t asuPort{0};
        uint8_t ubVl{0};
        uint32_t lastQpn{0};
        // Per-QP DCQCN (UB_KV_QP_DCQCN): the QP's rate the 1825 computes as DCQCN does, in bps;
        // it travels to the 1815e in the credit word (Mbps) and sizes the QP's chain there.
        double dcqcnAlpha{1.0 / 256.0};
        uint64_t bytesSinceCut{0};
        EventId rateEvent;
    };
    static constexpr size_t KV_WINDOW_SLICES = 8;
    std::map<uint64_t, KvQpCredit> m_kvQpCredit;        // (requester, QPN) -> scheme 1 state
    // Global big-IO credit the 1825 grants an 1815e: the bytes it recently forwarded for that
    // 1815e (what the RoCE side actually took) held for KvCreditTime.
    struct KvAsuCredit
    {
        std::array<uint64_t, 8> window{};
        Time windowStart{0};
        uint32_t asuPort{0};
        uint64_t credit{0};
    };
    std::map<uint32_t, KvAsuCredit> m_kvAsuCredit; // 1815e node -> state
    bool m_kvGlobalCreditDynamic{false};
    std::map<uint64_t, uint32_t> m_kvQpRocePort;        // (requester, QPN) -> RoCE egress port
    static uint64_t KvQpKey(uint32_t npu, uint32_t qpn);
    uint64_t KvCreditKey(uint32_t npu, uint32_t qpn);
    std::set<uint32_t> m_kvCompletedTasks;

    bool HandleKvCcFrame(Ptr<Packet> packet, uint32_t outPort);
    static bool KvQpDcqcnEnabled();
    // Per-QP DCQCN: the multiplicative decrease on the QP's CNP and one timer-driven increase.
    void KvQpDcqcnCut(uint64_t key, KvQpCredit& qp);
    void KvQpDcqcnIncrease(uint64_t key);
    static bool KvCcEnabled();
    static bool KvCtpCcEnabled();
    static bool KvPfcBpEnabled();
    void KvWqeRelease(uint64_t bytes, uint8_t vl);
    static bool KvAsuQueueEnabled();
    // RDMA-write hardware ack: the requester's NIC acknowledged one KV_DATA frame (KV_ACK from
    // the NPU). The 1825 acks the 1815e that pushed it with the same frame, and the 1815e frees
    // that frame's credit only then.
    bool HandleKvAck(Ptr<Packet> packet, uint32_t outPort);
    struct KvAckPending
    {
        uint32_t ubPort{0}; // 1825 port toward the 1815e
        uint8_t vl{0};
        uint32_t asu{0};    // the 1815e
        uint32_t taskId{0}; // of the acknowledged data frame
        uint32_t offset{0};
        uint32_t bytes{0};
        uint32_t requester{0}; // the NPU that acknowledged
        uint64_t word{0};      // what the 1825 reports about the requester in this ack
    };
    // Ack credit (UB_KV_ACK_CREDIT): the 1825 sends no signal of its own. Each ack carries what
    // the 1825 sees of the requester: the 1815es that sent to it in the last KvAckActiveHold, how
    // full its port ran over KvAckRateWindow (bytes forwarded at KvNpuLineRate, in sixteenths),
    // and whether the way to it is congested: the smoothed excess forward-to-ack delay of its
    // frames as bytes at KvNpuLineRate is above KvAckQueueBytes, or RoCE PFC holds frames of it.
    struct KvAckState
    {
        std::map<uint32_t, int64_t> senders; // 1815e -> when its last data frame went out (ns)
        std::array<uint64_t, KV_WINDOW_SLICES> window{}; // bytes forwarded to the requester
        Time windowStart{0};
        Time windowFrom{0};  // the window is whole from windowFrom + KvAckRateWindow on
        std::deque<int64_t> sentAt; // send time (ns) of the frames on their way to the requester
        int64_t baseNs{0};          // least forward-to-ack delay of the current KvRttBaseWindow
        int64_t prevBaseNs{0};      // ... and of the previous one
        int64_t baseStart{0};
        bool baseKnown{false};
        double smoothNs{0}; // smoothed excess of the delay over the least one (ns)
    };
    static bool KvAckCreditEnabled();
    uint64_t KvAckWord(uint32_t requester); // brought up to date by the ack just received
    std::map<uint32_t, KvAckState> m_kvAck; // requester -> what its acks carry
    std::set<std::pair<uint32_t, uint8_t>> m_kvAckPaused; // (RoCE port, VL) paused by RoCE PFC
    Time m_kvAckActiveHold{MicroSeconds(20)};
    Time m_kvAckRateWindow{MilliSeconds(1)};
    uint64_t m_kvAckQueueBytes{256 * 1024};
    bool SendKvAck(const KvAckPending& ack); // false: the UB egress had no room, the ack waits
    std::deque<KvAckPending> m_kvAckPending; // acks whose UB egress had no room, sent by FlushKvAcks
    EventId m_kvAckRetryEvent;
    void FlushKvAcks();
    std::map<uint64_t, std::pair<uint32_t, uint32_t>> m_kvQpAsu; // (requester, QPN) -> {1815e, its UB port}
    // Scheme 1 with a dynamic global credit: tells an 1815e the new size of its global big-IO
    // credit (KV_CREDIT, qpn = UB_KV_CREDIT_GLOBAL).
    bool SendKvCredit(uint32_t ubPort,
                      uint8_t vl,
                      uint32_t asuNode,
                      uint32_t requester,
                      uint32_t qpn,
                      bool withCredit,
                      uint64_t credit);
    // Credit words whose UB egress had no room: one per QP, replaced by a newer one.
    struct KvCreditPending
    {
        uint32_t ubPort{0};
        uint8_t vl{0};
        uint32_t asuNode{0};
        uint32_t requester{0};
        uint32_t qpn{0};
        uint64_t credit{0};
        bool withCredit{true}; // false: the frame only reports congestion (KvCnpSignalOnly)
    };
    std::map<uint64_t, KvCreditPending> m_kvCreditPending; // (1815e, requester, QPN) -> word
    void QueueKvCredit(uint32_t ubPort,
                       uint8_t vl,
                       uint32_t asuNode,
                       uint32_t requester,
                       uint32_t qpn,
                       uint64_t credit);
    void FlushKvCredits();
    bool m_kvFlushingCredits{false};
    void RecomputeKvQpCredit();
    static void KvWindowAdd(std::array<uint64_t, KV_WINDOW_SLICES>& window,
                           Time& windowStart,
                           uint64_t bytes,
                           Time windowLength);
    static uint64_t KvWindowSum(std::array<uint64_t, KV_WINDOW_SLICES>& window,
                               Time& windowStart,
                               Time windowLength);
    void RecomputeKvQpCreditIncast();
    void KvCountForwarded(KvQpCredit& qp, uint64_t bytes);
    uint64_t KvRecentForwarded(KvQpCredit& qp);
    uint32_t KvQpRocePort(uint32_t qpn,
                          uint32_t asuNode,
                          uint32_t npuNode,
                          uint8_t vl,
                          uint32_t ubPort);
    bool DirectForwardKvFrame(Ptr<Packet> packet, uint32_t inPort, uint32_t outPort) override;
    void TryKvDoorbell(uint8_t vl);
    void TryKvDoorbells();
    // RoCE egress: one lane per (RoCE port, egress VL), refilled one frame per lane per turn.
    void TrySendKv(uint8_t vl);
    void OnEgressQueueDrained(Ptr<UbPort> port) override;
    bool ForwardKvFrame(uint32_t portId, uint8_t vl);
    std::map<uint32_t, uint8_t> m_roceRrVl; // RoCE port -> last VL served by the egress round robin
    bool IsRoceVlPaused(uint32_t portId, uint8_t vl) const;
    void TrySendQp(const DpuFlowKey& key);
    void RetryHeldFlows();
    void RecomputeAllocation();

    CcRole m_ccRole{CcRole::TRANSPARENT};
    bool m_gradedBackpressureEnabled{false};
    Time m_gradedCnpInterval{MicroSeconds(50)};
    bool m_pullMode{false};
    uint64_t m_pullWindowBytes{1024 * 1024};
    uint64_t m_kvRxBuffersBytes{16 * 1024 * 1024};
    uint64_t m_kvWqeReserveBytes{0};
    uint32_t m_pullRequestQueueCap{4096};
    bool m_rpPushEnabled{false};
    bool m_rpPfcFeedbackEnabled{true};
    bool m_honorRocePfcPause{false};
    Time m_kvCnpWindow{MicroSeconds(400)};
    uint64_t m_roceEgressBytes{2 * 4140};
    double m_kvCnpFactor{1.0};
    double m_kvPfcCreditFactor{0.0}; // 0 = a PFC pause does not press the credit
    // IPQCN on the RoCE side (UB_KV_IPQCN): the 1825 paces its RoCE egress per destination
    // address (requester NPU). Every QP and egress VL toward one NPU shares one sending rate,
    // so the CNPs of any of its QPs slow all of its traffic together:
    //   decrease: at most one per KvIpqcnCnpPeriod however many CNPs arrive:
    //             target = current, current *= 1 - alpha / 2, alpha = (1 - g) alpha + g
    //   increase: per KvIpqcnTimer tick or per KvIpqcnByteThreshold bytes sent without a CNP;
    //             fast recovery (current + target) / 2 for the first KvIpqcnFastRecovery
    //             events of each kind, then target += KvIpqcnRateAi (KvIpqcnRateHai once both
    //             counters passed KvIpqcnFastRecovery) and current = (current + target) / 2;
    //             at most KvIpqcnLineRate.
    // A token bucket (burst KvIpqcnBurstBytes) enforces the rate on the frames toward that NPU.
    struct KvIpqcnState
    {
        uint64_t currentBps{0}; // 0 = this NPU had no traffic yet: starts at KvIpqcnInitialRate
        uint64_t targetBps{0};
        double alpha{1.0};
        Time lastCut{0};
        uint32_t timeEvents{0};
        uint32_t byteEvents{0};
        uint64_t bytesSinceEvent{0};
        EventId timerEvent;
        double tokens{0}; // the pacer's bucket
        Time last{0};
    };
    std::map<uint32_t, KvIpqcnState> m_kvIpqcn; // requester NPU -> its sending rate and pacer
    static bool KvIpqcnEnabled();
    void KvIpqcnOnCnp(uint32_t npu);
    void KvIpqcnIncrease(uint32_t npu);
    void KvIpqcnOnTimer(uint32_t npu);
    void KvIpqcnOnSent(uint32_t npu, uint32_t bytes);
    // Refill the NPU's bucket with the time passed; tell whether a frame of this size fits.
    bool KvIpqcnHasToken(uint32_t npu, uint32_t bytes);
    Time KvIpqcnWaitTime(uint32_t npu, uint32_t bytes) const;
    void KvIpqcnTakeToken(uint32_t npu, uint32_t bytes);
    Time m_kvIpqcnCnpPeriod{MicroSeconds(50)};
    double m_kvIpqcnAlphaGain{1.0 / 256.0};
    DataRate m_kvIpqcnLineRate{"400Gbps"};
    DataRate m_kvIpqcnInitialRate{"400Gbps"};
    DataRate m_kvIpqcnMinRate{"1Gbps"};
    DataRate m_kvIpqcnRateAi{"40Mbps"};
    DataRate m_kvIpqcnRateHai{"100Mbps"};
    Time m_kvIpqcnTimer{MicroSeconds(55)};
    uint64_t m_kvIpqcnByteThreshold{10 * 1024 * 1024};
    uint32_t m_kvIpqcnFastRecovery{5};
    uint64_t m_kvIpqcnBurstBytes{8 * 1024};
    // Fast detection (UB_KV_FAST_DETECT), used with the node credit: the 1825 judges the path to
    // each requester NPU itself, because the NPU's CNPs come tens of microseconds after the
    // switch queue starts to grow (the switch marks at most Pmax of the frames). Per NPU:
    //   rate:   bytes sent in the last KvRateWindow (8 slices); above KvNpuShareBps while the
    //           round trip grows is a sign that the NPU's port is about to queue.
    //   rtt:    every data frame is acknowledged; round trip = ack time - send time, minus the
    //           least round trip seen in this or the previous KvRttBaseWindow. The excess is the
    //           queueing on the way to the NPU: excess * KvNpuLineRate / 8 > KvQueueTargetBytes
    //           is a sign of congestion.
    //   pause:  a PFC pause of an egress VL is reported for every NPU with frames waiting on it.
    // A sign sends the 1815e the node credit's congestion word, at most one per
    // KvNpuSignalPeriod per NPU; the 1815e cuts the node's rate as on a CNP.
    struct KvFastState
    {
        std::array<uint64_t, KV_WINDOW_SLICES> window{}; // bytes sent to the NPU, KvRateWindow
        Time windowStart{0};
        std::deque<int64_t> sentAt; // send time (ns) of the frames on their way to the NPU
        int64_t baseNs{0};          // least round trip of the current KvRttBaseWindow
        int64_t prevBaseNs{0};      // ... and of the previous one
        int64_t baseStart{0};
        bool baseKnown{false};
        double smoothNs{0};         // smoothed excess round trip (ns)
        double prevSmoothNs{0};     // its value before the latest acknowledged frame
        uint8_t ubVl{0};            // VL of the latest data frame: the word to the 1815e uses it
        Time lastSignal{0};
    };
    std::map<uint32_t, KvFastState> m_kvFast; // requester NPU -> what the 1825 sees on its way
    static bool KvFastEnabled();
    void KvFastOnSent(uint32_t npu, uint32_t bytes, uint8_t ubVl);
    void KvFastOnAck(uint32_t npu);
    void KvFastOnPause(uint32_t portId, uint8_t vl);
    void KvFastSignal(uint32_t npu, uint8_t ubVl);
    void SendKvNodeSignal(uint32_t npu, uint8_t ubVl);
    DataRate m_kvNpuShareBps{"100Gbps"};
    Time m_kvRateWindow{MicroSeconds(10)};
    uint64_t m_kvQueueTargetBytes{32 * 1024};
    Time m_kvRttBaseWindow{MilliSeconds(1)};
    Time m_kvNpuSignalPeriod{MicroSeconds(5)};
    DataRate m_kvNpuLineRate{"200Gbps"};
    bool m_kvCnpSignalOnly{false};   // a CNP is only reported to the 1815e, no credit is computed here
    // KvCnpSignalOnly: tell the 1815e that the requester's QP met congestion (a KV_CREDIT frame
    // without a credit); at most one such word per requester node waits for the UB egress.
    void SendKvCnpSignal(Ptr<Packet> cnp, uint32_t outPort);
    // UB_KV_CTP_CC: a union switch marked a KV data frame of (1815e, VL) coming in on ubPort.
    // The 1825 sends that 1815e a KV_UB_CNP on the same VL, at most one per m_kvUbCnpInterval
    // (the CTP receiver's CNP interval); a frame the UB egress has no room for is dropped, the
    // next marked frame asks again.
    bool SendKvUbCnp(uint32_t ubPort, uint8_t vl, uint32_t asuNode);
    std::map<std::pair<uint32_t, uint8_t>, Time> m_kvUbCnpLast; // (1815e, VL) -> last CNP sent
    Time m_kvUbCnpInterval{MicroSeconds(50)};
    // Scheme 1: a PFC pause of (port, vl) presses the credits of the requesters it holds.
    void KvPressOnPfcPause(uint32_t portId, uint8_t vl);
    Time m_kvGrowQuiet{MicroSeconds(50)};
    uint32_t m_kvCnpFloorWqes{1};
    uint64_t m_kvCnpFloorUnitBytes{0}; // size of one floor step; 0 = the QP's WQE
    // Scheme 1: the least credit a QP may have after a CNP.
    uint64_t KvCnpFloorBytes(const KvQpCredit& qp) const;
    uint64_t m_kvQpCreditCapBytes{2 * 1024 * 1024};
    uint64_t m_kvCreditGrowBytes{128 * 1024};
    bool m_kvCreditPerQp{true};
    bool m_kvCreditIncast{false}; // credit = fair share of the sink rate x credit time
    // Dynamic lane pacing: each sink's cap is split over the lanes that have backlog, with the
    // port's rate as the budget; the cap halves on a PFC pause of that sink and grows back.
    bool m_kvLanePaceDynamic{false};
    std::map<uint8_t, uint64_t> m_kvSinkCapBps;              // VL (sink) -> current cap, bit/s
    std::map<uint8_t, Time> m_kvSinkLastPause;               // VL -> last PAUSE from the switch
    std::map<std::pair<uint32_t, uint8_t>, uint64_t> m_kvLaneRate; // (port, VL) -> current lane rate
    uint64_t m_kvSinkCapInitBps{100ull * 1000 * 1000 * 1000}; // sink rate / gateways
    uint64_t m_kvSinkCapMaxBps{200ull * 1000 * 1000 * 1000};  // sink rate
    uint64_t m_kvSinkCapStepBps{5ull * 1000 * 1000 * 1000};    // + per tick when quiet
    uint64_t m_kvLanePortBps{400ull * 1000 * 1000 * 1000};    // one 1825 RoCE port
    void RecomputeKvLaneRates();
    // RoCE egress pacing per (port, VL) lane: a token bucket refilled lazily by elapsed time.
    struct KvLanePacer
    {
        double tokens{0};
        Time last{0};
    };
    std::map<std::pair<uint32_t, uint8_t>, KvLanePacer> m_kvLanePacer;
    std::map<std::pair<uint32_t, uint8_t>, EventId> m_kvPaceEvent; // (port, VL) -> paced retry
    bool KvLaneToken(uint32_t port, uint8_t vl, uint32_t bytes);
    void ScheduleKvLaneRetry(uint32_t port, uint8_t vl, Time delay);
    uint32_t m_kvEgressVlCount{1};
    uint32_t m_kvEgressVlBase{1};
    uint64_t m_kvLaneRateBps{0};        // 0 = uncapped (work-conserving)
    uint64_t m_kvLaneBurstBytes{32 * 1024};
    uint64_t m_kvLaneShareBps{50ull * 1000 * 1000 * 1000}; // sink rate / lanes per sink (200G / 4)
    Time m_kvCreditTime{MicroSeconds(600)};
    bool m_rpCqeFallbackEnabled{false};
    DataRate m_rpLineRate{"400Gbps"};
    DataRate m_rpInitialRate{"400Gbps"};
    DataRate m_rpRateAi{"100Mbps"};
    Time m_rpUpdateInterval{MicroSeconds(55)};
    Time m_rpCqeFallbackInterval{MicroSeconds(250)};
    double m_rpAlphaGain{0.00390625};
    uint64_t m_rpBacklogThreshold{65536};

    std::map<DpuFlowKey, DpuFlowState> m_flowStates;
    EventId m_allocEvent;
    EventId m_retryEvent;

    FcType m_ubFlowControlType{FcType::CBFC};
    FcType m_roceFlowControlType{FcType::PFC_DYNAMIC_PAPER};
    std::vector<PortSide> m_portSides;
};

} // namespace ns3

#endif // UB_DPU_H
