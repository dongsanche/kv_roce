// SPDX-License-Identifier: GPL-2.0-only
#ifndef UB_APP_H
#define UB_APP_H

#include <vector>
#include <set>
#include <map>
#include <deque>
#include <tuple>
#include "ns3/application.h"
#include "ns3/event-id.h"
#include "ns3/ptr.h"
#include "ns3/ipv4-address.h"
#include "ns3/ub-datatype.h"
#include "ns3/ub-controller.h"
#include "ns3/ub-ldst-api.h"
#include "ub-tp-connection-manager.h"
#include "ub-network-address.h"
#include "ub-traffic-gen.h"

using namespace utils;
namespace ns3 {

/**
 * @brief 任务图应用,管理多个wqe任务及依赖关系
 */
class UbApp : public Application {
public:
    static TypeId GetTypeId(void);

    UbApp();
    virtual ~UbApp();

    void SendTraffic(TrafficRecord record);
    void SendTraffic(UbTrafficGen::RuntimeTask task);
    void SendTrafficForTest(TrafficRecord record);
    void SendCtpUrmaTraffic(TrafficRecord record);
    void SendCtpUrmaTraffic(UbTrafficGen::RuntimeTask task);

    /**
     * @brief KV-push protocol frame sink (called by the switch for locally-addressed frames).
     *
     * Roles are implicit: at the ASU a KV_READ_REQ triggers the SSD read and the active push;
     * at the NPU KV_DATA/KV_DONE complete the task (KV_CREDIT is consumed by the 1815e).
     */
    void HandleKvFrame(Ptr<Packet> frame,
                       uint32_t sourceNodeId,
                       uint32_t inPort,
                       bool fecn = false);
    Ptr<UbJetty> GetOrCreateCtpBoundJetty(uint32_t sourceNode,
                                          uint32_t destNode,
                                          uint32_t srcEntityId,
                                          uint32_t dstEntityId,
                                          uint8_t vl,
                                          uint32_t* jettyNum);
    Ptr<UbJetty> GetOrCreateCtpUnboundJetty(uint32_t sourceNode,
                                            uint32_t srcEntityId,
                                            uint8_t vl,
                                            uint32_t* jettyNum);

    void SetNode(Ptr<Node> node); // 设置当前节点

    void SetTransportMode(TransportMode mode);
    void SetLocalEntityId(uint32_t localEntityId);
    void SetPeerEntityId(uint32_t peerEntityId);

    /**
     * @brief Get the configured transport mode.
     * @return Transport mode used by this application.
     */
    TransportMode GetTransportMode() const
    {
        return m_transportMode;
    }

    RoutingType GetRoutingType() const
    {
        return m_routingType;
    }

    /**
     * @brief Return whether the standard driver should destroy its planned TP connections.
     * @return True when planned driver-owned connections are destroyed after their last use.
     */
    bool IsPlannedTpConnectionDestroyEnabled() const
    {
        return m_enablePlannedTpConnectionDestroy;
    }

    void SetGetTpnRule(GetTpnRuleT type)
    {
        m_getTpnRule = type;
    }

    void SetRoutingType(RoutingType routingType)
    {
        m_routingType = routingType;
    }

    /**
     * @brief 任务完成回调
     */
    void OnTaskCompleted(uint32_t taskId, uint32_t jettyNum);
    void OnTestTaskCompleted(uint32_t taskId, uint32_t jettyNum);
    void OnMemTaskCompleted(uint32_t taskId);
    void CompleteComputeTask(uint32_t taskId);

    // ========== 回调函数 ==========
    void SetFinishCallback(Callback<void, uint32_t, uint32_t> cb, Ptr<UbJetty> jetty);
    void SetFinishCallback(Callback<void, uint32_t> cb, Ptr<UbLdstInstance> ubLdstInstance);

protected:
    void DoDispose(void) override;

private:
    friend class UbTrafficGen;

    void CleanupCompletedTask(
        uint32_t taskId,
        uint32_t jettyNum,
        bool destroyTaskScopedJetty,
        bool releasePlannedTpBinding,
        const std::vector<UbLifecycleResourceIdentity>& plannedTpConnections);
    void OnTaskCompletedVisible(uint32_t taskId, uint32_t jettyNum);
    std::map<std::pair<uint32_t, uint32_t>, EventId> m_completionVisibilityEvents;

    TracedCallback<uint32_t, uint32_t> m_traceMemTaskStartsNotify;
    TracedCallback<uint32_t, uint32_t> m_traceMemTaskCompletesNotify;
    TracedCallback<uint32_t, uint32_t> m_traceComputeTaskQueuedNotify;
    TracedCallback<uint32_t, uint32_t> m_traceComputeTaskStartsNotify;
    TracedCallback<uint32_t, uint32_t> m_traceComputeTaskCompletesNotify;
    TracedCallback<uint32_t, uint32_t, uint32_t> m_traceWqeTaskStartsNotify;
    TracedCallback<uint32_t, uint32_t, uint32_t> m_traceWqeTaskCompletesNotify;
    TracedCallback<uint32_t, uint32_t, uint32_t, uint32_t, uint64_t, uint32_t>
        m_traceKvTaskCompletesNotify;
    TracedCallback<uint32_t, uint32_t, uint32_t, uint32_t, uint32_t> m_traceKvTaskRereadNotify;

    void MemTaskStartsNotify(uint32_t nodeId, uint32_t taskId);
    void MemTaskCompletesNotify(uint32_t nodeId, uint32_t taskId);
    void ComputeTaskQueuedNotify(uint32_t nodeId, uint32_t taskId);
    void ComputeTaskStartsNotify(uint32_t nodeId, uint32_t taskId);
    void ComputeTaskCompletesNotify(uint32_t nodeId, uint32_t taskId);
    void WqeTaskStartsNotify(uint32_t nodeId, uint32_t jettyNum, uint32_t taskId);
    void WqeTaskCompletesNotify(uint32_t nodeId, uint32_t jettyNum, uint32_t taskId);
    void KvTaskCompletesNotify(uint32_t nodeId,
                               uint32_t taskId,
                               uint32_t qpn,
                               uint32_t bytes,
                               uint64_t startPs,
                               uint32_t rereads);
    void KvTaskRereadNotify(uint32_t nodeId,
                            uint32_t taskId,
                            uint32_t qpn,
                            uint32_t fromSeq,
                            uint32_t endSeq);
    void WriteNotifyTaskStarts(uint32_t nodeId, uint32_t jettyNum, uint32_t baseTaskId);
    void WriteNotifyTaskCompletes(uint32_t nodeId, uint32_t jettyNum, uint32_t baseTaskId);

    // 控制器
    bool m_multiPathEnable = false;
    bool m_enableTaskScopedJettyDestroy = false;
    bool m_enablePlannedTpConnectionDestroy = false;

    struct ReadCompletionMeta
    {
        uint32_t dstNodeId{0};
        uint8_t vl{0};
    };

    GetTpnRuleT m_getTpnRule = GetTpnRuleT::BY_PEERNODE_PRIORITY;
    RoutingType m_routingType{RoutingType::PER_FLOW_SHORTEST_PATHS};
    bool m_ctpUseUnboundSourceJetty = false;
    bool m_cqeEnabled{false};
    std::map<uint32_t, ReadCompletionMeta> m_readCompletionMeta;
    std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t, uint8_t>, uint32_t>
        m_ctpBoundJettyByFullKey;
    std::map<std::tuple<uint32_t, uint32_t, uint8_t>, uint32_t> m_ctpUnboundJettyBySourceEntityVl;

    // ---- KV-push protocol (UB-top simple header, NLP=0x5) ----
    struct KvPushTask
    {
        uint32_t taskId{0};
        uint32_t dstNode{0};
        uint8_t vl{0};
        uint64_t remaining{0};
        uint32_t offset{0};
    };
    struct KvRxTask
    {
        uint64_t expected{0};
        uint32_t baseSeq{0};
        uint32_t destNode{0};
        uint8_t vl{0};
        uint32_t retries{0};
        EventId idleTimer;
        EventId holeTimer;
        std::set<uint32_t> outOfOrder;
        uint32_t qpn{0};
        Time lastCnpTime{0};
        uint64_t startPs{0};
        uint32_t rereads{0};
        uint16_t dstPort{0xFFFF};
    };
    static uint32_t KvTotalSeq(const KvRxTask& rx);
    static bool KvCcEnabled();
    // The 1825s run RoCE IPQCN on the pushed data: the requester echoes CNPs for marked data.
    static bool KvIpqcnEnabled();
    static bool KvNodeCreditEnabled(); // the base scheme: the 1815e needs the CNPs too
    uint32_t KvQpn(const UbTrafficGen::RuntimeTask& task);
    void SendKvCnp(uint32_t taskId);
    void SendKvAck(const UbKvHeader& data, uint32_t asuNode, uint16_t dstPort);
    void SendKvCqe(uint32_t taskId);
    void SendKvReadRequest(const UbTrafficGen::RuntimeTask& task);
    void QueueKvReadRequest(const UbTrafficGen::RuntimeTask& task);
    void PumpKvSendQueues();
    void SendKvReadRange(uint32_t taskId, uint32_t endSeq);
    void ArmKvIdleTimer(uint32_t taskId);
    void ArmKvHoleTimer(uint32_t taskId);
    void OnKvIdleTimeout(uint32_t taskId);
    void OnKvHoleTimeout(uint32_t taskId);
    void OnKvRequestTimeout(uint32_t taskId);
    void KvReread(uint32_t taskId);
    void StartKvPush(uint32_t taskId);
    void PumpKvPush(uint32_t taskId);
    bool EnqueueKvFrame(Ptr<UbPort> port, uint32_t dstNode, uint8_t vl, const UbKvHeader& kv,
                        uint32_t payloadBytes);
    Ptr<UbPort> FirstUbPort() const;
    std::map<uint32_t, KvPushTask> m_kvPushTasks;                          // ASU side
    std::map<std::pair<uint32_t, uint32_t>, int64_t> m_kvPushCredits;      // (peer, vl) -> bytes
    std::map<uint32_t, KvRxTask> m_kvRxTasks;
    std::set<uint32_t> m_kvCompleted;
    std::map<uint32_t, Time> m_kvQpLastData;
    // KV reads of one (destination ASU port, priority) group spread over KvQpsPerPort QPs; a
    // request goes to the QP of the group with the fewest bytes in flight, so small IOs end up
    // on QPs no big IO occupies.
    std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint8_t>, std::vector<uint32_t>> m_kvQpns;
    std::map<uint32_t, uint64_t> m_kvQpInflight; // QPN -> bytes in flight
    std::map<uint32_t, uint64_t> m_kvQpTaskBytes; // task -> bytes charged to its QP
    std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint8_t>, uint32_t> m_kvQpRr;
    // KV read requests are issued the way a NIC serves its send queues: one queue per QP group
    // (destination ASU port, priority); the groups of a VL are served round robin, one request
    // per group per turn, and the VLs in strict priority (lowest VL first).
    std::map<uint8_t, std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint8_t>,
                              std::deque<UbTrafficGen::RuntimeTask>>> m_kvSendQueues;
    std::map<uint8_t, std::tuple<uint32_t, uint32_t, uint32_t, uint8_t>> m_kvLastServedGroup;
    EventId m_kvSendEvent;
    uint32_t m_kvNextQpn{1};
    uint32_t m_kvQpsPerPort{1};
    uint32_t m_kvBatchCount{1};
    Time m_kvCnpInterval{MicroSeconds(50)};
    bool m_kvReReadEnabled{false};
    Time m_kvRetransmitTimeout{MilliSeconds(1)};
    Time m_kvRequestTimeout{MilliSeconds(5)};
    Time m_kvHoleTimeout{MicroSeconds(100)};
    bool m_kvRereadWholeTail{true};
    uint32_t m_kvMaxRetransmits{100};
    uint32_t m_kvRequestTimeouts{0}; // WQEs reported without any data (no re-read)

    Ptr<Node> m_node;              // 当前节点

    uint32_t m_jettyNum = 0;       // 当前节点维护的jettynum,不会重复
    TransportMode m_transportMode{TransportMode::RTP};
    uint32_t m_localEntityId{1};
    uint32_t m_peerEntityId{1};

};

} // namespace ns3

#endif // UB_APP_H
