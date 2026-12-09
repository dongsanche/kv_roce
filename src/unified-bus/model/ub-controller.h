// SPDX-License-Identifier: GPL-2.0-only
#ifndef UB_CONTROL_H
#define UB_CONTROL_H

#include <ns3/core-module.h>
#include <vector>
#include <deque>
#include <map>
#include <set>
#include <queue>
#include <tuple>
#include <limits>
#include <utility>
#include <unordered_map>
#include "ub-datatype.h"
#include "ns3/callback.h"
#include "ns3/ub-port.h"
#include "ns3/ub-switch-allocator.h"
#include "protocol/ub-function.h"
#include "protocol/ub-ctp.h"
#include "ns3/ub-tp-connection-manager.h"
#include "ns3/ub-transport-channel-manager.h"
#include "ns3/ub-ssd.h"

namespace utils
{
class UbUtils;
}

using namespace utils;
namespace ns3 {

class UbLdstApi;
class UbLdstEndpoint;
class UbFunction;
class UbTransaction;
class UbTransportChannel;
class UbTransportGroup;
class UbPort;

/**
 * @brief UB Management Unit
 */
class UbController : public Object {
public:
    /**
     * @brief KV-push protocol sink at the responder: READ request -> SSD read -> active push;
     * Frames are delivered by the switch when the node has
     * no application (e.g. an ASU, which only runs the controller).
     */
    void HandleKvFrame(Ptr<Packet> frame, uint32_t sourceNodeId, uint32_t inPort);
    struct KvPushTask
    {
        uint32_t taskId{0};
        uint32_t dstNode{0};
        uint8_t vl{0};
        uint64_t remaining{0};
        uint32_t offset{0};
        uint32_t ubPort{0}; // egress port the request arrived on: the push must use the same
                           // gateway path, or the 1825 flow state splits across gateways.
        std::queue<std::tuple<uint32_t, uint64_t, uint32_t>> rereads;
        uint32_t qpn{0};
        uint64_t wqeLength{0};
        uint32_t readsLeft{0}; // SSD read units of this IO still outstanding
        uint32_t nextRead{0};  // KvSsdReadAheadUnits: the next unit to hand to the SSD
        uint32_t ioIndex{0};  // this IO's index in the request's batch
        uint32_t ioCount{1};  // IOs in the request's batch
        // SSD units of this IO that are back but not pushed yet, in read-completion order:
        // {bytes from the read start, length}. Each unit leaves on its own, as soon as it is
        // back (the IO's units are not merged).
        std::deque<std::pair<uint64_t, uint64_t>> ready;
        bool unitCharged{false}; // KvChargePerUnit: the head ready unit holds its credit
        uint32_t unitsPrecharged{0}; // in-flight gate at the SSD: units handed to the SSD with
                                     // their credit taken, not pushed yet
        std::map<uint32_t, Time> unitTimes; // KvNodeCredit: unit start -> when its credit was taken
        uint32_t unitsTotal{0};  // SSD units of the current read of this IO
        uint32_t unitsPushed{0}; // units pushed to the fabric
        uint64_t seq{0};         // UB_KV_IO_FIFO: the IO's arrival order on this 1815e
    };
    // Credit an IO holds after it was read: it is given back unit by unit as the 1825
    // acknowledges the IO's data (the requester's NIC took it). A re-read of a task is charged
    // as its own IO, so each charge has its own record.
    struct KvAckRecord
    {
        uint32_t client{0};   // requester node (its chain holds the credit)
        uint32_t qpn{0};
        uint32_t offset{0};   // IO start within the request
        uint64_t length{0};
        bool big{false};      // also holds the global big-IO credit
        uint64_t pushKey{0};  // KvNodeCredit: the push task, for its round-trip samples
        std::set<uint32_t> released; // frame starts (bytes from the IO start) already acknowledged
        uint64_t releasedBytes{0};   // credit given back so far
    };
    struct KvReq
    {
        uint32_t taskId{0};
        uint32_t client{0}; // requester node
        uint32_t port{0};   // ASU port the request arrived on (its data leaves on it)
        uint8_t vl{0};
        uint64_t length{0};
        uint32_t offset{0};
        uint32_t qpn{0};
        bool nodeCharged{false}; // big IO on the global chain: it already holds its node credit
        uint32_t ioIndex{0};
        uint32_t ioCount{1};
    };
    // Request queue: where a request waits for credit.
    enum KvChainGranularity
    {
        KV_CHAIN_NODE = 0, // one chain per requester node
        KV_CHAIN_QP = 1,   // one chain per (requester, QPN)
    };
    // Request queue: one credit and one chain (first in, first out) per chain (node or QP). An
    // IO takes its whole length from the credit when it starts and holds it until the 1825 has
    // acknowledged its data to the requester (per 4KB unit); the 1825 may resize the credit.
    // With KvChargePerUnit the IO takes one unit when it starts and one more per unit as its
    // units leave, so the credit may be smaller than the IO, down to nothing.
    // With per-QP chains every IO also takes the requester node's credit (KvChainCreditBytes):
    // the node's total stays the limit, the QP chains only share it out.
    struct KvChain
    {
        int64_t total{-1};       // credit size (bytes); -1 = the configured default is not applied yet
        int64_t free{0};         // part of it no running IO holds
        // Node credit on a node chain: the size the 1815e computed (base), and scheme 1's credit as
        // an upper bound on it when both are on (-1 = none).
        int64_t base{-1};
        int64_t cap{-1};
        std::deque<KvReq> chain; // small IOs short of this credit; big IOs short of this or the global credit
    };
    // Node credit (KvNodeCredit): the 1825 only signals congestion, the 1815e sizes each
    // requester node's credit itself from a DCQCN sending rate kept as the CTP keeps its own:
    //   curcredit  = (tpgcwnd * readnandcycle / tpgrtt) / 2, at most KvCcMaxCreditBytes
    //   tpgcwnd    = sending rate * latest round trip
    //   largeioth  = curcredit / (beta + 1): from this size up an IO takes the global credit only
    //   total      = KvCcCreditBaseBytes + curcredit: the node's credit for smaller IOs
    struct KvNodeCc
    {
        uint64_t rateBps{0};           // sending rate, bits/s; 0 = not started (KvNodeInitialRate)
        double alpha{1.0 / 256.0};     // CTP alpha EWMA: the cut deepens while CNPs keep coming
        uint64_t bytesSinceCut{0};     // bytes pushed since the last CNP (hyper increase past a threshold)
        Time rtt{0};                   // latest push-to-ack round trip
        // In-flight cap: the unloaded round trip is the least of this and the previous
        // KvRttBaseWindow.
        Time rttWinStart{0};
        Time rttWinMin{0};
        Time rttPrevWinMin{0};
        Time lastCut{0};               // time of the last rate cut
        EventId increaseEvent;
        // Ack credit (UB_KV_ACK_CREDIT): rate = KvAckPortBps / senders, alpha and the late-ack
        // check of the requester.
        double ackAlpha{1.0 / 256.0};
        uint32_t ackSenders{0};        // 1815es sending to the requester, 0 = none reported yet
        uint64_t ackInflight{0};       // bytes pushed to the requester and not acknowledged
        Time ackLastAck{0};            // time of the last ack of the requester
        Time ackLastCut{0};
        EventId ackCheckEvent;         // late-ack check, runs while units are in flight
        EventId ackGrowEvent;          // alpha grows while no congestion is reported
    };
    static bool KvCcEnabled();
    static bool KvCtpCcEnabled();
    static bool KvAsuQueueEnabled();
    // Credit is taken per unit: KvChargePerUnit, or the node credit (its size may be any number of units).
    bool KvPerUnit() const;
    // An IO at least the big-IO threshold: KvBigIoThresholdBytes, or with the node credit the
    // requester's largeioth. It takes the global credit; only without the node credit its node's too.
    bool KvIsBig(uint32_t requester, uint64_t length) const;
    uint64_t KvCurCredit(uint32_t requester) const;
    // The requester's node credit: readcc_credit_base + curcredit, or with UB_KV_INFLIGHT_CAP
    // the in-flight cap KvInflightShareBps * unloaded round trip + KvInflightMarginBytes.
    uint64_t KvNodeCreditTotal(uint32_t requester) const;
    static bool KvInflightCapEnabled();
    // UB_KV_ACK_CREDIT with the in-flight cap: the cap is sized by the node credit formula.
    static bool KvAckCreditEnabled();
    static bool KvQpDcqcnEnabled();
    // An ack of the requester carried the 1825's word: senders and congestion.
    void KvAckInfo(uint32_t requester, uint64_t word);
    // Congestion reported for the requester: alpha is halved at most once per KvNodeCnpPeriod.
    void KvAckCongestion(uint32_t requester);
    void KvAckCheck(uint32_t requester);
    void KvAckGrow(uint32_t requester);
    void KvAckCreditLog(uint32_t requester, const char* event); // KvAckTrace
    static bool KvInflightGateSsd();
    // UB_KV_IO_FIFO with the in-flight cap: a requester's IOs are read and pushed in arrival order.
    static bool KvIoFifo();
    void KvRttSample(uint32_t requester, Time rtt);
    Time KvBaseRtt(const KvNodeCc& state) const;
    // In-flight cap with the SSD read inside the credit (UB_KV_INFLIGHT_SSD_TIME): the 1815e
    // times its SSD reads and the window statistic of the access time joins the round trip.
    static int KvInflightSsdTime(); // 0 off, 1 average, 2 maximum over the window
    void KvSsdTimeSample(Time sojourn);
    Time KvSsdTimeEstimate() const;
    DataRate m_kvInflightShareBps;      // in-flight cap: this 1815e's part of the NPU's port
    uint64_t m_kvInflightMarginBytes{0}; // in-flight cap: queued bytes the cap allows on top
    Time m_kvFlowCycle{0};               // time division of the egress: length of one round; 0 = off
    Time m_kvFlowCycleStart{NanoSeconds(-1)}; // start of the current round
    uint64_t m_kvFlowCycleNo{0};         // number of the current round
    std::map<uint32_t, std::pair<uint64_t, uint64_t>>
        m_kvFlowUsed;                    // per requester: (round number, bytes pushed in it)
    EventId m_kvFlowCycleEvent;          // pumps the pushes held back by the round's end
    Time m_kvSsdFlowCycle{0};            // time division of the SSD reads: length of one round; 0 = off
    Time m_kvSsdCycleStart{NanoSeconds(-1)}; // start of the current round
    uint64_t m_kvSsdCycleNo{0};          // number of the current round
    std::map<uint32_t, std::pair<uint64_t, uint64_t>>
        m_kvSsdUsed;                     // per requester: (round number, bytes handed to the SSD in it)
    std::map<uint32_t, uint32_t> m_kvSsdLastQpn; // per requester: the QP served last by the SSD pump
    EventId m_kvSsdCycleEvent;           // pumps the reads held back by the round's end
    bool KvSsdCycled() const;
    bool KvSsdCycleOpen(uint32_t requester, uint64_t bytes);
    void KvSsdCycleTick();
    uint64_t m_kvIoSlotMinBytes{128 * 1024}; // an IO at least this long is read whole, in its flow's slot
    Time m_kvIoSlotGap{0};               // large-IO slots: time between the slots of two flows; 0 = off
    std::map<uint32_t, std::deque<uint64_t>> m_kvBigIoWait; // per requester: large IOs waiting for a slot
    std::map<uint32_t, uint64_t> m_kvIoSlotUsed;            // per requester: the slot a large IO last started in
    std::map<uint32_t, EventId> m_kvIoSlotEvent;            // per requester: the event that opens its next slot
    void KvIoSlotStart(uint32_t requester);
    void KvFlowCycleSync();
    bool KvFlowSlotOpen(const KvPushTask& push, uint64_t bytes);
    void KvFlowCycleTick();
    Time m_kvRttBaseWindow;              // in-flight cap: window of the unloaded round trip
    std::map<std::pair<uint64_t, uint32_t>, Time> m_kvSsdIssued; // (task, unit) -> SSD submit time
    Time m_kvSsdWinStart{0};            // in-flight cap: start of the SSD access time window
    Time m_kvSsdWinMax{0};
    double m_kvSsdWinSum{0};            // seconds
    uint64_t m_kvSsdWinCount{0};
    Time m_kvSsdPrevMax{0};             // the previous window, kept until the next one closes
    double m_kvSsdPrevSum{0};
    uint64_t m_kvSsdPrevCount{0};
    Time m_kvSsdApplied{0};             // the estimate the credits were last sized with
    void KvResizeNode(uint32_t requester);
    void OnKvCongestion(uint32_t requester);
    void KvRateIncrease(uint32_t requester);
    static uint64_t KvQpKey(uint32_t requester, uint32_t qpn);
    uint64_t KvChainKey(uint32_t requester, uint32_t qpn);
    int64_t& KvBigFree();
    int64_t& KvChainFree(uint64_t key);
    // The requester node's free credit: with per-QP chains a separate pool of KvChainCreditBytes,
    // otherwise the node's own chain.
    int64_t& KvNodeFree(uint32_t requester);
    // Credit an IO needs before it starts: its whole length, or with KvChargePerUnit one 4KB unit
    // (every unit then takes its own credit from the chain when it leaves).
    uint64_t KvStartCredit(const KvReq& req) const;
    // KvChargePerUnit: take one unit's credit for a push; false = the credit is short right now.
    bool KvChargeUnit(const KvPushTask& push, uint64_t bytes);
    void KvUnchargeUnit(const KvPushTask& push, uint64_t bytes);
    void KvPumpStarved();
    void KvEnqueue(const KvReq& req);
    void KvStartRead(const KvReq& req);
    void KvReturnCredit(const KvAckRecord& record, uint64_t bytes);
    void KvDequeue();
    void OnKvCredit(uint32_t requester, uint32_t qpn, uint64_t total);
    void KvQueueCheck();
    void KvScheduleCheck();
    void SubmitKvRead(uint64_t taskKey);
    void KvSubmitReadUnit(uint64_t taskKey, uint32_t unitIndex);
    // Units go to the SSD through KvSsdPump: with the in-flight cap (bounded queue and read
    // ahead) or with per-QP DCQCN chains (unbounded, the chain's credit is the limit).
    bool KvSsdPaced() const;
    void KvSsdPump();
    void OnKvReadUnit(uint64_t taskKey, uint32_t unitIndex);
    void OnKvAck(uint32_t taskId, uint32_t offset, uint32_t bytes, uint64_t word = 0);
    void KvIoDone(uint64_t taskKey);
    void ApplyEgressIoBurst();
    void PumpKvPush(uint64_t taskKey);
    Ptr<UbPort> FirstKvUbPort() const;
    static uint64_t KvTaskKey(uint32_t taskId, uint32_t ioIndex);
    std::map<uint64_t, KvPushTask> m_kvPushTasks; // (taskId, IO index in its batch)
    std::map<uint32_t, uint32_t> m_kvBatchLeft;    // taskId -> IOs of the batch not yet pushed
    std::map<uint64_t, KvAckRecord> m_kvAckRecords; // IOs whose data is pushed but not acknowledged
    std::multimap<uint32_t, uint64_t> m_kvAckByTask; // taskId -> records of the request
    uint64_t m_kvAckNextId{0};                      // serial of the next KvAckRecord
    std::map<uint64_t, KvChain> m_kvChains; // requester node, or (requester, QPN) per QP
    // Per-QP chains: requester node -> free bytes and size of the node's pool (KvChainCreditBytes,
    // or the node credit when KvNodeCredit is on: the pool is what the base scheme resizes).
    std::map<uint32_t, int64_t> m_kvNodeFree;
    std::map<uint32_t, int64_t> m_kvNodeTotal;
    std::deque<uint64_t> m_kvWaiting;         // per-QP chains: keys with queued IOs, each once, oldest first
    // KvChargePerUnit: pushes with a unit waiting for credit. In task order, unless the in-flight
    // cap is on: then a push that has pushed a unit goes to the back, so the credit that comes
    // back goes to the next IO in line (the QPs take turns) instead of to the same IO.
    // An entry of that line. With the in-flight cap the line also keeps what a round needs to
    // step over an IO without pumping it: the size of its next unit and the chain that unit
    // takes its credit from.
    struct KvStarvedIo
    {
        uint64_t taskKey{0};
        uint32_t chain{0};    // index of the IO's credit chain in m_kvChainRefused
        uint32_t need{0};     // bytes of the IO's next unit; 0 when it has none ready
        uint32_t node{0};     // the requester
    };
    static constexpr uint32_t KV_NO_CHAIN = std::numeric_limits<uint32_t>::max(); // no chain to step over
    std::deque<KvStarvedIo> m_kvStarved;
    std::map<uint64_t, uint32_t> m_kvStarvedIn; // the keys in m_kvStarved, each once -> their requester
    std::map<uint64_t, uint32_t> m_kvChainIdx;  // chain key -> index in m_kvChainRefused
    std::vector<uint64_t> m_kvChainRefused;     // round: least unit size each chain has refused; 0 = none
    std::map<uint32_t, uint64_t> m_kvPoolRefused; // per-QP chains: the same for the requester's pool
    uint32_t KvChainRefusedIdx(uint64_t chainKey);
    bool KvSkipRefused();
    bool KvRefused(const KvStarvedIo& io) const;
    void KvNoteRefusal(const KvStarvedIo& io);
    std::map<uint32_t, uint32_t> m_kvStarvedPerNode; // UB_KV_IO_FIFO: waiting IOs of each requester
    bool m_kvUnitCharged{false};              // PumpKvPush: whether its last call took a unit's credit
    bool m_kvPumpFront{false};                // PumpKvPush: called for the front of m_kvStarved
    uint64_t m_kvIoSeq{0};                    // UB_KV_IO_FIFO: arrival counter of the push tasks
    void KvStarve(uint64_t taskKey);
    // UB_KV_IO_FIFO: the IO's arrival order (0 once it is gone, so it sorts first and is dropped).
    uint64_t KvIoSeq(uint64_t taskKey) const;
    // The IO leaves the starved line wherever it sits (the in-flight cap's rotation only ever
    // leaves it at the front).
    void KvStarvedRemove(uint64_t taskKey);
    std::deque<KvReq> m_kvBigQ;           // big IOs holding their node credit, waiting for the global credit
    int64_t m_kvBigTotal{-1};             // global big-IO credit size; -1 = the configured default is not applied yet
    int64_t m_kvBigFree{0};               // part of it no running big IO holds
    std::map<uint32_t, int64_t> m_kvBigPerGateway; // 1825 node -> the global credit it granted
    KvChainGranularity m_kvChainGranularity{KV_CHAIN_NODE};
    EventId m_kvQueueEvent;
    uint64_t m_kvBigIoThresholdBytes{32 * 1024};
    uint64_t m_kvChainCreditBytes{2 * 1024 * 1024};
    uint64_t m_kvBigCreditBytes{8 * 1024 * 1024};
    uint32_t m_kvSsdReadAheadUnits{0};
    uint64_t m_kvSsdQueueBytes{0};
    // KvSsdQueueBytes: IOs waiting for a place at the SSD, per requester; the requester after
    // m_kvSsdCursor is served first.
    std::map<uint32_t, std::deque<uint64_t>> m_kvSsdWait;
    uint32_t m_kvSsdCursor{0};
    uint64_t m_kvSsdInflight{0}; // bytes handed to the SSD or back, not pushed yet
    uint64_t m_kvSsdReadUnitBytes{4096};
    uint64_t m_kvEgressIoBurstBytes{2 * 1024 * 1024};
    bool m_kvEgressIoBurstApplied{false};
    bool m_kvChargePerUnit{false};
    Time m_kvQueueCheckInterval{MicroSeconds(10)};
    std::map<uint32_t, KvNodeCc> m_kvNodeCc; // requester node -> its sending rate and round trip
    bool m_kvNodeCredit{false};
    double m_kvNodeAlpha{1.0};
    double m_kvNodeBeta{1.0};
    uint64_t m_kvCcMaxCreditBytes{4 * 1024 * 1024};
    uint64_t m_kvCcCreditBaseBytes{16 * 1024};
    Time m_kvNandCycle{MicroSeconds(73)};
    Time m_kvNodeInitRtt{MicroSeconds(5)}; // round trip until the node's first sample
    DataRate m_kvNodeLineRate;
    DataRate m_kvNodeInitialRate;
    DataRate m_kvNodeRateAi;
    DataRate m_kvNodeRateHai;
    uint64_t m_kvNodeByteThreshold{10 * 1024 * 1024};
    double m_kvNodeAlphaGain{1.0 / 256.0};
    Time m_kvNodeRateTimer{MicroSeconds(55)};
    Time m_kvNodeCnpPeriod{MicroSeconds(50)}; // least time between two cuts of one node's rate
    // Ack credit (UB_KV_ACK_CREDIT).
    DataRate m_kvAckPortBps{"200Gbps"};
    double m_kvAckAlphaInit{1.0 / 256.0};
    double m_kvAckAlphaGrow{2.0};
    Time m_kvAckAlphaTimer{MilliSeconds(1)};
    Time m_kvAckTimeout{MicroSeconds(5)};
    uint64_t m_kvAckGrowUtilization{15}; // sixteenths of the requester's line rate

    static TypeId GetTypeId();

    UbController();
    ~UbController();

    Ptr<UbTransportChannelManager> GetTransportChannelManager() const;

    Ptr<UbTransportGroup> CreateRtpTpGroup(
        const std::vector<Ptr<UbTransportChannel>>& members,
        uint32_t initialSelectionCursor);
    Ptr<UbTransportGroup> ResolveRtpTpGroup(
        const UbLifecycleResourceIdentity& identity) const;
    Ptr<UbTransportGroup> ResolveRtpTpGroupForMember(
        const UbLifecycleResourceIdentity& tpIdentity) const;
    UbTpgMemberMutationStatus AddRtpTpGroupMember(
        const UbLifecycleResourceIdentity& groupIdentity,
        const UbLifecycleResourceIdentity& tpIdentity);
    UbTpgMemberMutationStatus RemoveRtpTpGroupMember(
        const UbLifecycleResourceIdentity& groupIdentity,
        const UbLifecycleResourceIdentity& tpIdentity,
        UbDestroyReason reason);
    UbDestroyStatus DestroyRtpTpGroup(
        const UbLifecycleResourceIdentity& groupIdentity,
        UbDestroyReason reason = UbDestroyReason::EXPLICIT);
    void NotifyRtpTpGroupWorkChanged(
        const UbLifecycleResourceIdentity& groupIdentity);

    // Port management
    /**
     * @brief Associates a port with a reachable destination.
     * @param port The source port.
     * @param destination The reachable destination address.
     */
    void AddPortDestination(Ptr<UbPort> port, uint32_t destination);

    /**
     * @brief Removes an association between a port and a destination.
     * @param port The source port.
     * @param destination The destination address to remove.
     */
    void RemovePortDestination(Ptr<UbPort> port, uint32_t destination);

    /**
     * @brief Gets all available ports for a given destination.
     * @param destination The destination address to look up.
     * @return A vector of ports that can reach the destination. Returns an empty vector if none found.
     */
    std::vector<Ptr<UbPort>> GetAvailablePorts(uint32_t destination) const;

    Ptr<UbFunction> GetUbFunction();

    Ptr<UbTransaction> GetUbTransaction();

    /**
     * @brief Submit a WQE to a prepared Jetty.
     *
     * The optional observer is installed only after all synchronous admission checks pass and
     * before the WQE is enqueued.  It observes the completed request ID without replacing the
     * Jetty's caller-facing completion callback.
     *
     * @param jettyNum Prepared Jetty receiving the WQE.
     * @param wqe WQE to submit.
     * @param completionObserver Optional internal completion observer.
     * @return True when the WQE was accepted for submission.
     */
    bool SubmitUrmaWqe(uint32_t jettyNum,
                       Ptr<UbWqe> wqe,
                       Callback<void, uint32_t, uint32_t> completionObserver =
                           Callback<void, uint32_t, uint32_t>());

    Ptr<UbLdstEndpoint> GetLdstEndpoint();

    Ptr<UbCtpTransportService> GetCtpTransportService();
    Ptr<UbCtpTransportService> PeekCtpTransportService() const;

    /**
     * @brief Create one CTP Entity from local UB port identifiers.
     * @param entityId Non-zero compact Entity identifier.
     * @param memberPorts Local CNA16-encodable UB port identifiers.
     */
    void CreateCtpEntity(uint32_t entityId, const std::vector<uint32_t>& memberPorts);

    /**
     * @brief Return whether the local registry contains an Entity.
     * @param entityId Entity identifier to look up.
     * @return True when the Entity exists.
     */
    bool HasCtpEntity(uint32_t entityId) const;

    /**
     * @brief Return whether a local port belongs to an Entity.
     * @param entityId Entity identifier to look up.
     * @param portId Local UB port identifier.
     * @return True when the port is a member.
     */
    bool IsCtpEntityPortMember(uint32_t entityId, uint32_t portId) const;

    /**
     * @brief Return the sorted, unique member ports for an Entity.
     * @param entityId Entity identifier to look up.
     * @return Immutable member-port collection.
     */
    const std::vector<uint16_t>& GetCtpEntityPorts(uint32_t entityId) const;

    /**
     * @brief Select a member port using the packet load-balance field.
     * @param entityId Entity identifier to select from.
     * @param loadBalanceField Packet load-balance field.
     * @return Selected local UB port identifier.
     */
    uint16_t SelectCtpEntityMemberPort(uint32_t entityId, uint8_t loadBalanceField) const;

    /**
     * @brief Create an Entity containing every local UB port.
     * @param entityId Non-zero compact Entity identifier.
     */
    void CreateDefaultCtpEntity(uint32_t entityId);

    /** @brief Make the CTP Entity registry read-only. */
    void FreezeCtpEntities();

    /**
     * @brief Return whether the CTP Entity registry is read-only.
     * @return True after the registry is frozen.
     */
    bool AreCtpEntitiesFrozen() const;
    using CtpPacketTimingCallback = Callback<void,
                                             uint32_t,
                                             uint32_t,
                                             uint32_t,
                                             uint32_t,
                                             uint32_t,
                                             uint32_t,
                                             uint32_t,
                                             uint32_t,
                                             uint32_t,
                                             uint32_t,
                                             uint32_t>;
    void SetCtpPacketTimingTraceCallbacks(CtpPacketTimingCallback firstPacketSendsCallback,
                                          CtpPacketTimingCallback lastPacketAcksCallback);

    /**
     * @brief 1.每个controller创建一个Function
     */
    void CreateUbFunction();

    /**
     * @brief 2.每个controller创建一个Transaction
     */
    void CreateUbTransaction();

    /** @brief 创建 ASU 侧 SSD 存储模型（按 Jetty 队列 + WRR + 延迟/带宽）。 */
    void CreateUbSsd();

    Ptr<UbSsd> GetUbSsd();

    void SetTpConnManager(Ptr<TpConnectionManager> conn)
    {
        m_tpConnectionManager = conn;
    }

    Ptr<TpConnectionManager> GetTpConnManager()
    {
        return m_tpConnectionManager;
    }

    uint32_t GetActiveSenderFlowCount() const
    {
        return m_activeSenderFlowCount;
    }

    bool IsDisposing() const
    {
        return m_disposing;
    }

    Time GetInitiatorProtocolDispatchDelay() const
    {
        return m_initiatorProtocolDispatchDelay;
    }

    Time GetInitiatorProtocolCompletionVisibilityDelay() const
    {
        return m_initiatorProtocolCompletionVisibilityDelay;
    }
    void IncrementActiveSenderFlowCount() { ++m_activeSenderFlowCount; }
    void DecrementActiveSenderFlowCount()
    {
        if (m_activeSenderFlowCount > 0)
        {
            --m_activeSenderFlowCount;
        }
    }

  private:
    friend class ::utils::UbUtils;

    void DoDispose() override;
    void FinalizeRtpTpGroupMemberRemoval(Ptr<UbTransportGroup> group, uint32_t index);
    void FinalizeRtpTpGroupDestroy(Ptr<UbTransportGroup> group);
    std::vector<uint16_t> ValidateCtpEntityDefinition(
        uint32_t entityId,
        const std::vector<uint32_t>& memberPorts) const;
    std::vector<uint32_t> CollectDefaultCtpEntityPorts() const;

    Ptr<UbFunction> m_function;       // 功能层
    Ptr<UbTransaction> m_transaction; // 事务层
    Ptr<UbLdstEndpoint> m_ldstEndpoint;
    Ptr<UbCtpTransportService> m_ctpTransportService;
    Ptr<UbSsd> m_ssd;                    // ASU 侧 SSD 存储模型
    CtpPacketTimingCallback m_ctpFirstPacketSendsCallback;
    CtpPacketTimingCallback m_ctpLastPacketAcksCallback;
    // Resource storage
    Ptr<UbTransportChannelManager> m_transportChannelManager;
    uint64_t m_nextRtpTpGroupId{0};
    std::map<uint64_t, Ptr<UbTransportGroup>> m_rtpTpGroups{};
    std::map<uint32_t, uint64_t> m_rtpTpGroupByTpn{};
    std::unordered_map<uint32_t, std::vector<Ptr<UbPort>>> m_portsByDestination{};
    std::map<uint32_t, std::vector<uint16_t>> m_ctpEntityPorts{};
    bool m_ctpEntitiesFrozen{false};

    Ptr<TpConnectionManager> m_tpConnectionManager;
    uint32_t m_activeSenderFlowCount{0};
    bool m_disposing{false};
    Time m_initiatorProtocolDispatchDelay{NanoSeconds(0)};
    Time m_initiatorProtocolCompletionVisibilityDelay{NanoSeconds(0)};
};

} // namespace ns3

#endif /* UB_CONTROL_H */
