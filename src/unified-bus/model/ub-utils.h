// SPDX-License-Identifier: GPL-2.0-only
#ifndef UTILS_H
#define UTILS_H

#include "ub-tp-connection-manager.h"

#include "ns3/config-store.h"
#include "ns3/core-module.h"
#include "ns3/enum.h"
#include "ns3/internet-module.h"
#include "ns3/ipv4-static-routing-helper.h"
#include "ns3/ub-reliable-rerouting.h"
#include "ns3/network-module.h"
#include "ns3/object-factory.h"
#include "ns3/point-to-point-module.h"
#include "ns3/ptr.h"
#include "ns3/random-variable-stream.h"
#include "ns3/singleton.h"
#include "ns3/ub-app.h"
#include "ns3/ub-caqm.h"
#include "ns3/ub-controller.h"
#include "ns3/ub-fault.h"
#include "ns3/ub-link.h"
#include "ns3/ub-network-address.h"
#include "ns3/ub-port.h"
#include "ns3/ub-rule-routing.h"
#include "ns3/ub-lifecycle-trace.h"
#include "ns3/ub-switch.h"
#include "ns3/ub-traffic-gen.h"
#include "ns3/ub-transaction.h"
#include "ns3/ub-transport.h"

#include <atomic>
#include <chrono>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <tuple>
#include <vector>

class UbLinkDelayOffsetTest;

namespace ns3
{
class UbNextHopIndex;
}

namespace utils {
class UbTraceFileConcurrencyTest;
class UbTraceWriterBoundedTest;
class UbTraceWriterDescriptorLruTest;
class UbQueueSamplerEventRetentionTest;

struct UbStructuredNodeConfig
{
    uint32_t nodeId;
    std::string nodeType;
    uint32_t portCount;
    std::string allocationDelay;
    std::string forwardDelay;
    uint32_t systemId{0};
    uint32_t rocePortCount{0};
    std::string flowControl;
};

struct UbStructuredLinkConfig
{
    uint32_t node1;
    uint32_t port1;
    uint32_t node2;
    uint32_t port2;
    std::string bandwidth;
    std::string delay;
};

struct UbStructuredTableRoute
{
    uint32_t currentNodeId;
    uint32_t destinationNodeId;
    uint32_t destinationPortId;
    std::vector<uint16_t> shortestPorts;
    std::vector<uint16_t> nonShortestPorts;
};

struct UbStructuredTopologyConfig
{
    std::vector<UbStructuredNodeConfig> nodes;
    std::vector<UbStructuredLinkConfig> links;
    std::vector<UbStructuredTableRoute> tableRoutes;
    uint64_t tableRouteCount{0};
    std::shared_ptr<const ns3::UbNextHopIndex> tableNextHopIndex;
    std::vector<ns3::UbPortGroup> portGroups;
    std::vector<ns3::UbRoutingRule> routingRules;
    std::vector<ns3::UbRoutingRangeRule> routingRangeRules;
    std::vector<ns3::UbTopologyRule> topologyRules;
    std::string routingFingerprint;
};

struct UbTraceWriterStorageSnapshot
{
    uint64_t ownerCount{0};
    uint64_t fileCount{0};
    uint64_t openFileCount{0};
    uint64_t currentBufferedBytes{0};
    uint64_t maxOwnerBufferedBytes{0};
    uint64_t openCount{0};
    uint64_t writeCount{0};
    uint64_t flushCount{0};
    uint64_t closeCount{0};
    uint64_t lruCloseCount{0};
    uint64_t pressureFlushCount{0};
    uint64_t peakOpenFiles{0};
    uint64_t peakBufferedBytes{0};
};

struct UbRuntimeStorageSnapshot
{
    static constexpr uint32_t SCHEMA_VERSION = 1;

    uint64_t nodeCount{0};
    uint64_t canonicalConnections{0};
    uint64_t authoritativeLocalConnectionViews{0};
    uint64_t secondaryConnectionIndexEntries{0};
    uint64_t residentTpEndpoints{0};
    uint64_t reservedEndpointSlots{0};
    uint64_t taskScopedJetties{0};
    uint64_t reusableJetties{0};
    uint64_t simulatorEventCount{0};
    uint64_t residentWqes{0};
    uint64_t residentOperations{0};
    uint64_t residentSegments{0};
    uint64_t activeLdstTasks{0};
    uint64_t activeLdstSegments{0};
    uint64_t storedTrafficTasks{0};
    uint64_t completedTrafficTasks{0};
    uint64_t trafficDependencyReferences{0};
    ns3::UbLifecycleStorageSnapshot lifecycle;
    UbTraceWriterStorageSnapshot traceWriter;
};
/**
 *  @brief UbUtils单例类
 */
class UbUtils : public ns3::Singleton<UbUtils> {
public:
  struct TraceSinkHandle
  {
      bool IsValid() const
      {
          return state != nullptr;
      }

    private:
      friend class UbUtils;
      void* state{nullptr};
      uint64_t epoch{0};
  };

    // Runtime / trace lifecycle helpers used by examples and tests.
    void PrintTimestamp(const std::string &message);

    void ParseTrace(bool isTest = false);

    void Destroy();

    void CreateTraceDir();

    static std::string PrepareTraceDir(const std::string &configPath);

    static void SetTracePathForTest(const std::string& tracePath);

    static TraceSinkHandle ResolveTraceSink(const std::string& fileName);

    static void AppendTraceInfoNoTs(const TraceSinkHandle& sink, const std::string& info);

    static UbTraceWriterStorageSnapshot GetTraceWriterStorageSnapshot();

    static UbRuntimeStorageSnapshot CaptureRuntimeStorageSnapshot();

    static void WriteRuntimeStorageSnapshot(const std::string& outputPath);

    // MPI locality helpers used by config-driven builder/tests.
    static uint32_t ExtractMpiRank(uint32_t systemId);

    static bool IsSameMpiRank(uint32_t lhsSystemId, uint32_t rhsSystemId);

    static bool IsSystemOwnedByRank(uint32_t systemId, uint32_t currentRank);

    // Config-driven builder surface used by ub-quick-example and white-box tests.
    void CreateNode(const std::string &filename);

    void CreateNode(const std::vector<UbStructuredNodeConfig>& nodes);
    void CreateNode(const std::vector<UbStructuredNodeConfig>& nodes,
                    const std::vector<UbStructuredLinkConfig>& links);

    // Loads traffic records and initializes phase-dependency state in UbTrafficGen.
    std::vector<TrafficRecord> LoadTrafficConfig(const std::string &filename);

    struct TrafficLoadStats
    {
        uint64_t recordCount{0};
        uint32_t maxTaskId{0};
    };

    // Streams traffic records without retaining a full vector in memory.
    void ForEachTrafficRecord(const std::string& filename,
                              const std::function<void(const TrafficRecord&)>& callback);

    // Callback-only row view; string_view fields must not be stored after callback return.
    void ForEachTrafficRecordView(const std::string& filename,
                                  const std::function<void(const TrafficRecordView&)>& callback);

    // Pre-registers phase membership before streaming AddTask calls.
    void RegisterTrafficPhaseDependencies(const std::string& filename);

    TrafficLoadStats RegisterTrafficPhaseDependenciesAndGetStats(const std::string& filename);

    struct LinkDelayOffsetStats
    {
        uint64_t positiveLinkCount{0};
        uint64_t zeroDelayLinkCount{0};
        uint64_t distinctOffsetCount{0};
        uint64_t offsetReuseCount{0};
        uint64_t maxLinksPerOffset{0};
    };

    void CreateTopo(const std::string& filename);

    LinkDelayOffsetStats CreateTopo(const std::string& filename,
                                    ns3::Time offsetWindow,
                                    uint32_t offsetSeed);

    LinkDelayOffsetStats CreateTopo(const std::vector<UbStructuredLinkConfig>& links,
                                    ns3::Time offsetWindow,
                                    uint32_t offsetSeed);

    void AddRoutingTable(const std::string &filename);

    void AddRoutingTable(const std::vector<UbStructuredTableRoute>& routes);

    void AddRuleRoutingTable(const std::string& portGroupFilename,
                             const std::string& ruleFilename,
                             const std::string& rangeRuleFilename = "");

    void AddRuleRoutingTable(const std::vector<ns3::UbPortGroup>& portGroups,
                             const std::vector<ns3::UbRoutingRule>& routingRules,
                             const std::vector<ns3::UbRoutingRangeRule>& routingRangeRules = {},
                             const std::vector<ns3::UbTopologyLink>& topologyLinks = {},
                             const std::vector<ns3::UbTopologyRule>& topologyRules = {});

    static UbStructuredTopologyConfig ReadStructuredTopologyConfig(std::istream& input);

    LinkDelayOffsetStats InstallStructuredTopology(const UbStructuredTopologyConfig& config,
                                                   ns3::Time offsetWindow,
                                                   uint32_t offsetSeed);

    void CreateTp(const std::string& filename);

    /**
     * @brief Provision and freeze the standard Host CTP Entity registries.
     *
     * The runner-only setup creates Entity 1 on each UB_DEVICE host and binds every local
     * CNA16-encodable UB port. Additional Entity definitions remain a controller API concern;
     * there is no case-file input for them.
     */
    void CreateDefaultCtpEntities();

    void SetComponentsAttribute(const std::string& filename);

    // Runtime trace wiring / attribute query / fault helpers.
    void TopoTraceConnect();

    void SingleTpTraceConnect(uint32_t nodeId, uint32_t tpn);

    void ClientTraceConnect(int srcNode);

    static void PfcStateNotify(uint32_t nodeId,
                               uint32_t portId,
                               const std::string& action,
                               uint32_t priority,
                               uint64_t ingressBytes);

    static void PfcDynamicStateNotify(uint32_t nodeId,
                                      uint32_t portId,
                                      uint32_t priority,
                                      uint64_t ingressTotalBytes,
                                      uint64_t sharedUsedBytes,
                                      uint64_t headroomUsedBytes,
                                      uint64_t xoffBytes,
                                      uint64_t xonBytes,
                                      bool pause);

    static void CbfcStateNotify(uint32_t nodeId,
                                uint32_t portId,
                                const std::string& action,
                                uint32_t vl,
                                int32_t availableCredits,
                                uint32_t nextPacketBytes,
                                uint32_t creditCellBytes);

    static void CbfcCreditRestoreTraceNotify(uint32_t nodeId,
                                             uint32_t portId,
                                             const std::vector<int32_t>& creditCells,
                                             uint32_t creditCellBytes);

    /** SSD model: one row per served request (sojourn time inside the SSD and the queue depth
     *  it arrived at) in runlog/SsdTrace_node_<id>.csv. */
    static void SsdServiceNotify(uint32_t nodeId,
                                 uint32_t ssd,
                                 uint64_t bytes,
                                 uint64_t sojournPs,
                                 uint32_t depth,
                                 uint32_t task);

    static void CbfcCreditLevelNotify(uint32_t nodeId,
                                      uint32_t portId,
                                      const std::string& reason,
                                      uint32_t vl,
                                      int32_t availableCredits,
                                      int32_t deltaCredits,
                                      uint32_t creditCellBytes);

    static void CbfcControlSendNotify(uint32_t nodeId,
                                      uint32_t portId,
                                      const std::string& reason,
                                      int32_t triggerThresholdCells,
                                      int32_t emitMinPendingCells,
                                      const std::vector<int32_t>& pendingCreditCells,
                                      const std::vector<int32_t>& sendCreditCells,
                                      uint32_t creditCellBytes);

    static void DcqcnMarkNotify(uint32_t nodeId,
                                uint32_t outPort,
                                uint64_t totalQueueBytes,
                                double markProbability,
                                uint32_t vl = std::numeric_limits<uint32_t>::max(),
                                const std::string& vlBacklog = "");

    static void DcqcnCnpNotify(uint32_t nodeId,
                               uint32_t tpn,
                               const std::string& action,
                               uint8_t ecn,
                               bool location);

    static void DcqcnSenderStateNotify(uint32_t nodeId,
                                       uint32_t tpn,
                                       const std::string& reason,
                                       double alpha,
                                       uint64_t currentRateBps,
                                       uint64_t targetRateBps,
                                       uint64_t bytesSinceLastIncrease,
                                       uint32_t timeRecoveryEvents,
                                       uint32_t byteRecoveryEvents);

    static void CtpCnpNotify(uint32_t nodeId,
                             uint32_t dstNodeId,
                             uint32_t dstEntityId,
                             uint8_t vl,
                             const std::string& action);

    static void CtpSenderStateNotify(uint32_t nodeId,
                                     uint32_t dstNodeId,
                                     uint32_t dstEntityId,
                                     uint8_t vl,
                                     const std::string& reason,
                                     double alpha,
                                     uint64_t currentRateBps);

    static void CaqmAckNotify(uint32_t nodeId,
                              uint32_t tpn,
                              uint32_t psnStart,
                              uint32_t psnEnd,
                              uint8_t cE,
                              uint8_t iE,
                              uint16_t hintE);

    static void CaqmSenderStateNotify(uint32_t nodeId,
                                      uint32_t tpn,
                                      uint32_t psn,
                                      uint32_t sequence,
                                      uint32_t inFlight,
                                      uint32_t cwnd,
                                      uint8_t cE,
                                      bool iE,
                                      uint16_t hint);

    static bool IsTraceEnabled();

    static bool IsFlowControlTraceEnabled();
    static bool IsSsdTraceEnabled();

    static bool IsCongestionControlTraceEnabled();

    static bool IsCcDisabledForNode(uint32_t nodeId);

    static bool IsQueueTraceEnabled();

    static bool IsTpDebugEnabledFor(uint32_t nodeId, uint32_t tpn);

    static void TpgPhaseCreateNotify(uint32_t srcNode,
                                     uint32_t dstNode,
                                     uint32_t taskId,
                                     uint32_t memberCount,
                                     uint32_t initialIndex,
                                     uint16_t initialPort,
                                     const std::vector<uint16_t>& memberPorts,
                                     const std::string& strategy);

    /**
     * @brief Trace sink for reliable-rerouting events.
     *
     * Writes `output/reliable_rerouting.csv` through the existing buffered trace writer when the
     * packet-trace category is enabled. Correctness and counters never depend on this sink.
     */
    static void ReliableReroutingNotify(const UbReliableReroutingEvent& record);
    static void ReliableReroutingOccupancyNotify(const UbRecoveryOccupancyEvent& record, bool summary);

    static void TpDebugStateNotify(uint32_t nodeId,
                                   uint32_t tpn,
                                   const std::string& reason,
                                   uint64_t psnSndNxt,
                                   uint64_t psnSndUna,
                                   uint64_t inflightPackets,
                                   uint64_t maxInflightPackets,
                                   bool inflightLimited,
                                   bool ccLimited,
                                   bool sendWindowLimited,
                                   uint32_t activeSegments,
                                   uint32_t totalSegments,
                                   uint32_t ackQueueLen,
                                   uint32_t cnpQueueLen);

    void StartQueueSampler();

    bool QueryAttributeInfo(int argc, char *argv[]);

    bool IsFaultEnabled() const;

    void InitFaultMoudle(const std::string &FaultConfigFile);

    static void ResetRuntimeDropDiagnostics();

    static void RecordRuntimePacketDrop(const std::string& reason);

    static uint64_t GetRuntimePacketDropCount();

    static std::string GetRuntimePacketDropReason();

private:
    friend class ::utils::UbTraceFileConcurrencyTest;
    friend class ::utils::UbTraceWriterBoundedTest;
    friend class ::utils::UbTraceWriterDescriptorLruTest;
    friend class ::utils::UbQueueSamplerEventRetentionTest;
    friend class ::UbLinkDelayOffsetTest;

    static ns3::Time ResolveLinkDelayWithOffset(ns3::Time baseDelay,
                                                ns3::Time offsetWindow,
                                                uint32_t offsetSeed,
                                                uint32_t node1,
                                                uint32_t port1,
                                                uint32_t node2,
                                                uint32_t port2);

    struct TraceFileState
    {
        std::string fileName;
        std::ofstream stream;
        std::mutex mutex;
        uint64_t lastUse{0};
        uint32_t activeWrites{0};
        bool headerWritten{false};
        bool headerCommitted{false};
        std::string csvHeader;
        bool open{false};
    };

    struct TraceOwnerState
    {
        std::mutex mutex;
        std::map<TraceFileState*, std::string> chunks;
        std::size_t bufferedBytes{0};
    };

    struct TraceWriterConfig
    {
        std::size_t chunkBytes;
        std::size_t highWaterBytes;
        std::size_t lowWaterBytes;
        std::size_t maxOpenFiles;
        std::size_t effectiveMaxOpenFiles;
    };

    struct TraceWriterStats
    {
        uint64_t openCount;
        uint64_t writeCount;
        uint64_t flushCount;
        uint64_t closeCount;
        uint64_t lruCloseCount;
        uint64_t pressureFlushCount;
        std::size_t peakOpenFiles;
        std::size_t peakBufferedBytes;
    };

    // Runtime trace state shared by current process.
    inline static std::string trace_path;

    inline static std::map<std::string, TraceFileState> files;
    inline static std::map<uint32_t, TraceOwnerState> trace_owners;
    inline static std::mutex files_mutex;
    inline static TraceWriterConfig trace_writer_config{64 * 1024,
                                                        1024 * 1024,
                                                        512 * 1024,
                                                        1024,
                                                        256};
    inline static TraceWriterStats trace_writer_stats{};
    inline static bool trace_writer_configured = false;
    inline static std::size_t trace_open_files = 0;
    inline static uint64_t trace_lru_clock = 0;
    inline static std::atomic<uint64_t> trace_writer_epoch{1};
    inline static std::mutex runtime_drop_mutex;
    inline static uint64_t runtime_packet_drop_count = 0;
    inline static std::string runtime_packet_drop_reason;
    inline static bool queue_sampler_started = false;
    inline static std::map<std::pair<uint32_t, uint32_t>, ns3::EventId> queue_sampler_events;

    ns3::GlobalValue g_fault_enable =
    ns3::GlobalValue("UB_FAULT_ENABLE", "Enable the fault injection module.", ns3::BooleanValue(false), ns3::MakeBooleanChecker());

    // 读取Traffic配置文件
    enum class FIELDCOUNT : int {
       TASKID = 0,
       SOURCENODE = 1,
       DESTNODE = 2,
       DATASIZE,
       OPTYPE,
       PRIORITY,
       DELAY,
       PHASEID,
       DEPENDONPHASES,
       SRCPORTID,
       DSTPORTID
    };

    struct NodeEle {
        std::string nodeIdStr;

        std::string nodeTypeStr;

        std::string portNumStr;

        std::string forwardDelay;

        std::string allocationDelay;

        std::string systemIdStr;

        std::string rocePortCountStr;

        std::string flowControlStr;
    };

    std::map<uint32_t, NodeEle> nodeEle_map;

    std::string g_config_path;

    bool TraceEnable = false;
    bool TaskTraceEnable = true;
    bool PacketTraceEnable = true;
    bool PortTraceEnable = true;
    bool RecordTraceEnabled = false;

    // 设置Trace全局变量
    ns3::GlobalValue g_trace_enable = ns3::GlobalValue("UB_TRACE_ENABLE",
                                                       "Master switch for all traces",
                                                       ns3::BooleanValue(true),
                                                       ns3::MakeBooleanChecker());

    // Union-only DCQCN thresholds: applied only to CBFC bus switches (the union on the UB side)
    // at creation time. RoCE (PFC) switches keep the ns3::UbSwitchDcqcn defaults.
    ns3::GlobalValue g_union_dcqcn_kmin_bytes =
        ns3::GlobalValue("UB_UNION_DCQCN_KMIN_BYTES",
                         "Union-only DCQCN Kmin in bytes (matches UbSwitchDcqcn::KminBytes default).",
                         ns3::UintegerValue(5120),
                         ns3::MakeUintegerChecker<uint32_t>());
    ns3::GlobalValue g_union_dcqcn_kmax_bytes =
        ns3::GlobalValue("UB_UNION_DCQCN_KMAX_BYTES",
                         "Union-only DCQCN Kmax in bytes (matches UbSwitchDcqcn::KmaxBytes default).",
                         ns3::UintegerValue(204800),
                         ns3::MakeUintegerChecker<uint32_t>());
    ns3::GlobalValue g_union_dcqcn_per_vl_mark =
        ns3::GlobalValue("UB_UNION_DCQCN_PER_VL_MARK",
                         "Union DCQCN marks a frame by its own VL's backlog only; when false the "
                         "NL of two VLs shares one marking decision (VlPerNl).",
                         ns3::BooleanValue(false),
                         ns3::MakeBooleanChecker());
    ns3::GlobalValue g_union_dcqcn_pmax =
        ns3::GlobalValue("UB_UNION_DCQCN_PMAX",
                         "Union-only DCQCN Pmax (marking probability at Kmax).",
                         ns3::DoubleValue(0.01),
                         ns3::MakeDoubleChecker<double>(0.0, 1.0));

    // Per-node CTP CC opt-out: comma-separated node IDs whose CTP senders ignore received
    // CNPs / external rates (CC-blind: never throttled, always line rate). Used to model
    // asymmetric CC responsiveness (e.g. heavy flows that do not react to congestion signals
    // while a victim flow does) without turning marking off system-wide.
    ns3::GlobalValue g_cc_disabled_nodes =
        ns3::GlobalValue("UB_CC_DISABLED_NODES",
                         "Comma-separated node IDs whose CTP senders ignore CNPs (CC-blind).",
                         ns3::StringValue(""),
                         ns3::MakeStringChecker());

    // Union-only channelized lane map ("inPort:outPort,...", e.g. "0:4,1:4,2:5,3:5").
    // Applied only to CBFC bus switches (the union) at creation time: fixed ASU-port ->
    // gateway-egress lanes replace per-flow ECMP spraying, matching the real bus union.
    // RoCE (PFC) switches keep per-flow multipath routing.
    ns3::GlobalValue g_union_static_ingress_map =
        ns3::GlobalValue("UB_UNION_STATIC_INGRESS_MAP",
                         "Union-only static ingress->egress lane map 'in:out,...' (empty = "
                         "per-flow ECMP).",
                         ns3::StringValue(""),
                         ns3::MakeStringChecker());

    // Per-WQE 1825 pull mode master switch. When true, DEVICE (1815e endpoint) ports get an
    // effectively unbounded CBFC transmit credit -- the 1815e side carries no credit in the
    // real architecture; the binding flow control is the 1825's per-WQE pull tokens. The
    // union->1825 credit return (forward-success-only) is kept as the 1825 pull speed at
    // packet granularity.
    // KV-push protocol master switch (UB-top simple header, NLP=0x5): the NPU sends one READ
    // request per WQE and the ASU actively pushes the data, paced by 1825 push credits.
    ns3::GlobalValue g_kv_push_mode =
        ns3::GlobalValue("UB_KV_PUSH_MODE",
                         "Enable the simulator-local KV-push protocol (UB-top simple header).",
                         ns3::BooleanValue(false),
                         ns3::MakeBooleanChecker());

    ns3::GlobalValue g_kv_cc =
        ns3::GlobalValue("UB_KV_CC",
                         "KV-push congestion scheme 1: the 1825 turns the CNPs it receives into a "
                         "per-QP byte credit, piggybacked on the CQE to the 1815e, which starts a "
                         "WQE only while that QP's outstanding WQEs fit in the credit.",
                         ns3::BooleanValue(false),
                         ns3::MakeBooleanChecker());

    ns3::GlobalValue g_kv_qp_dcqcn =
        ns3::GlobalValue("UB_KV_QP_DCQCN",
                         "1825 per-QP DCQCN rate: the 1825 keeps a DCQCN sending rate per QP "
                         "(cut on the QP's CNPs, raised by timer and byte counter, as the IPQCN "
                         "parameters give) and carries it to the 1815e on the QP's completions; "
                         "the 1815e sizes that QP's chain from it: rate x NAND cycle / 2. Needs "
                         "UB_KV_CC and per-QP chains (UbController::KvChainGranularity = QP).",
                         ns3::BooleanValue(false),
                         ns3::MakeBooleanChecker());

    ns3::GlobalValue g_kv_node_credit =
        ns3::GlobalValue("UB_KV_NODE_CREDIT",
                         "KV-push node credit (base scheme): the 1825 only reports a requester QP's "
                         "CNP to the 1815e, which keeps a sending rate per requester node and sizes "
                         "the node's credit itself.",
                         ns3::BooleanValue(false),
                         ns3::MakeBooleanChecker());

    ns3::GlobalValue g_kv_inflight_cap =
        ns3::GlobalValue("UB_KV_INFLIGHT_CAP",
                         "KV-push in-flight cap (with UB_KV_NODE_CREDIT): the 1815e bounds the bytes "
                         "it has pushed to a requester NPU and that are not acknowledged yet by "
                         "KvInflightShareBps * round trip + KvInflightMarginBytes, every IO per unit. "
                         "No rate is cut on congestion: the bound itself keeps the switch queue "
                         "below the PFC threshold.",
                         ns3::BooleanValue(false),
                         ns3::MakeBooleanChecker());

    ns3::GlobalValue g_kv_inflight_gate_ssd =
        ns3::GlobalValue("UB_KV_INFLIGHT_GATE_SSD",
                         "KV-push in-flight cap taken at the SSD: with UB_KV_INFLIGHT_CAP a unit "
                         "takes its in-flight credit when the 1815e hands it to the SSD, not when "
                         "it is read back and pushed, so the SSD reads a unit only when its flow "
                         "has room for it. The credit then covers the SSD access time too, so "
                         "KvInflightMarginBytes has to be sized for it. Needs the paced SSD queue.",
                         ns3::BooleanValue(false),
                         ns3::MakeBooleanChecker());

    ns3::GlobalValue g_kv_ssd_fifo =
        ns3::GlobalValue("UB_KV_IO_FIFO",
                         "KV-push IOs of a requester in arrival order (with UB_KV_INFLIGHT_CAP): "
                         "the 1815e reads a requester's IOs from the SSD in the order they arrived "
                         "and gives the requester's in-flight credit to its oldest waiting IO "
                         "first; an IO behind the oldest one only reads ahead "
                         "(KvSsdReadAheadUnits units). Off: every IO of the requester takes one "
                         "unit per round, so queued IOs all finish together.",
                         ns3::BooleanValue(false),
                         ns3::MakeBooleanChecker());

    ns3::GlobalValue g_kv_ack_credit =
        ns3::GlobalValue("UB_KV_ACK_CREDIT",
                         "KV-push in-flight cap sized by the node credit formula (with "
                         "UB_KV_INFLIGHT_CAP): the 1825 sends no signal of its own; every ack it "
                         "returns to a 1815e carries the number of 1815es that are sending to the "
                         "requester and whether the way to the requester is congested. The 1815e "
                         "takes rate = KvAckPortBps / that number, cuts alpha on a congested ack or "
                         "when an acknowledged unit is late (KvAckTimeout), doubles it after "
                         "KvAckAlphaTimer without congestion while the requester's port is not "
                         "full, and keeps at most "
                         "KvCcCreditBaseBytes + rate / 8 * KvNandCycle * alpha / 2 bytes in flight.",
                         ns3::BooleanValue(false),
                         ns3::MakeBooleanChecker());

    ns3::GlobalValue g_kv_fast_detect =
        ns3::GlobalValue("UB_KV_FAST_DETECT",
                         "KV-push fast congestion detection on the 1825: per destination NPU the 1825 "
                         "watches its sending rate, the round trip of its acknowledged frames and the "
                         "PFC pauses, and tells the 1815e (node credit) before a CNP would arrive.",
                         ns3::BooleanValue(false),
                         ns3::MakeBooleanChecker());

    ns3::GlobalValue g_kv_ipqcn =
        ns3::GlobalValue("UB_KV_IPQCN",
                         "KV-push RoCE IPQCN: the 1825 paces its RoCE egress per destination NPU "
                         "(all its QPs and VLs share one sending rate) and adjusts that rate as "
                         "DCQCN does on the CNPs the NPU sends for FECN-marked data.",
                         ns3::BooleanValue(false),
                         ns3::MakeBooleanChecker());

    ns3::GlobalValue g_kv_ctp_cc =
        ns3::GlobalValue("UB_KV_CTP_CC",
                         "KV-push over the UB transport's congestion control: the 1815e paces its "
                         "KV data frames per {requester, VL} with the CTP sender rate control, "
                         "and the 1825 answers a union FECN mark on a KV data frame with a CNP "
                         "to that 1815e that cuts its rate on that VL. The CTP rate control "
                         "itself is switched by UbCtpTransportService::CcEnabled.",
                         ns3::BooleanValue(false),
                         ns3::MakeBooleanChecker());
    ns3::GlobalValue g_kv_inflight_ssd_time =
        ns3::GlobalValue("UB_KV_INFLIGHT_SSD_TIME",
                         "In-flight cap with the SSD read inside the credit (UB_KV_INFLIGHT_GATE_SSD): "
                         "the 1815e times its SSD reads and the statistic of the access time over "
                         "the last round-trip base window joins the round trip that sizes the "
                         "credit. avg: the mean; max: the greatest; off: the round trip alone.",
                         ns3::StringValue("off"),
                         ns3::MakeStringChecker());

    ns3::GlobalValue g_kv_pfc_bp =
        ns3::GlobalValue("UB_KV_PFC_BP",
                         "KV-push: a PFC pause at the 1825 stops its RoCE egress for that VL and "
                         "the doorbells of the QPs it carries, and CBFC credit backpressures "
                         "1815e <-> union <-> 1825 (the union and the 1815e keep their credit).",
                         ns3::BooleanValue(false),
                         ns3::MakeBooleanChecker());

    ns3::GlobalValue g_kv_asu_queue =
        ns3::GlobalValue("UB_KV_ASU_QUEUE",
                         "KV-push 1815e request queue: the ASU holds doorbelled requests in a "
                         "per-client small-IO queue or the global big-IO queue, and reads a WQE "
                         "from the SSD only as the 1825 hands back credit for it (chunk by chunk).",
                         ns3::BooleanValue(false),
                         ns3::MakeBooleanChecker());

    ns3::GlobalValue g_pull_mode =
        ns3::GlobalValue("UB_PULL_MODE",
                         "Enable per-WQE 1825 pull (also unbounds 1815e-side CBFC credit).",
                         ns3::BooleanValue(false),
                         ns3::MakeBooleanChecker());

    ns3::GlobalValue g_tpg_phase_hash_enable =
        ns3::GlobalValue("UB_TPG_PHASE_HASH_ENABLE",
                         "Use a seeded hash for the initial RTP TPG TP cursor.",
                         ns3::BooleanValue(false),
                         ns3::MakeBooleanChecker());

    ns3::GlobalValue g_tpg_phase_seed =
        ns3::GlobalValue("UB_TPG_PHASE_SEED",
                         "Seed for the initial RTP TPG TP cursor hash.",
                         ns3::UintegerValue(0),
                         ns3::MakeUintegerChecker<uint32_t>());

    ns3::GlobalValue g_tpg_phase_trace_enable =
        ns3::GlobalValue("UB_TPG_PHASE_TRACE_ENABLE",
                         "Enable initialization-only RTP TPG phase traces.",
                         ns3::BooleanValue(false),
                         ns3::MakeBooleanChecker());

    ns3::GlobalValue g_routing_rr_phase_hash_enable =
        ns3::GlobalValue("UB_ROUTING_RR_PHASE_HASH_ENABLE",
                         "Use a seeded hash for the initial routing RR candidate index.",
                         ns3::BooleanValue(false),
                         ns3::MakeBooleanChecker());

    ns3::GlobalValue g_routing_rr_phase_seed =
        ns3::GlobalValue("UB_ROUTING_RR_PHASE_SEED",
                         "Seed for the initial routing RR candidate index hash.",
                         ns3::UintegerValue(0),
                         ns3::MakeUintegerChecker<uint32_t>());

    ns3::GlobalValue g_allocator_rr_phase_hash_enable =
        ns3::GlobalValue("UB_ALLOCATOR_RR_PHASE_HASH_ENABLE",
                         "Use a seeded hash for the initial allocator RR ingress index.",
                         ns3::BooleanValue(false),
                         ns3::MakeBooleanChecker());

    ns3::GlobalValue g_allocator_rr_phase_seed =
        ns3::GlobalValue("UB_ALLOCATOR_RR_PHASE_SEED",
                         "Seed for the initial allocator RR ingress index hash.",
                         ns3::UintegerValue(0),
                         ns3::MakeUintegerChecker<uint32_t>());

    ns3::GlobalValue g_task_trace_enable = ns3::GlobalValue("UB_TASK_TRACE_ENABLE",
                                                            "Enable task and WQE level traces",
                                                            ns3::BooleanValue(true),
                                                            ns3::MakeBooleanChecker());

    ns3::GlobalValue g_packet_trace_enable = ns3::GlobalValue("UB_PACKET_TRACE_ENABLE",
                                                              "Enable packet send/ack/receive traces",
                                                              ns3::BooleanValue(true),
                                                              ns3::MakeBooleanChecker());

    ns3::GlobalValue g_port_trace_enable = ns3::GlobalValue("UB_PORT_TRACE_ENABLE",
                                                            "Enable port-level Tx/Rx traces (very noisy)",
                                                            ns3::BooleanValue(true),
                                                            ns3::MakeBooleanChecker());

    ns3::GlobalValue g_parse_enable = ns3::GlobalValue("UB_PARSE_TRACE_ENABLE",
                                                       "Run the Python trace-parsing script after simulation ends.",
                                                       ns3::BooleanValue(true),
                                                       ns3::MakeBooleanChecker());

    ns3::GlobalValue g_record_pkt_trace_enable = ns3::GlobalValue("UB_RECORD_PKT_TRACE",
                                                                  "Record per-hop packet path traces (high overhead).",
                                                                  ns3::BooleanValue(false),
                                                                  ns3::MakeBooleanChecker());

    ns3::GlobalValue g_flow_control_trace_enable =
    ns3::GlobalValue("UB_FLOW_CONTROL_TRACE_ENABLE",
                     "Enable algorithm-emitted flow-control traces such as PFC/CBFC trace files.",
                     ns3::BooleanValue(false),
                     ns3::MakeBooleanChecker());

    ns3::GlobalValue g_congestion_control_trace_enable =
    ns3::GlobalValue("UB_CONGESTION_CONTROL_TRACE_ENABLE",
                     "Enable algorithm-emitted congestion-control traces such as DCQCN/CAQM trace files.",
                     ns3::BooleanValue(false),
                     ns3::MakeBooleanChecker());

    ns3::GlobalValue g_ssd_trace_enable =
    ns3::GlobalValue("UB_SSD_TRACE_ENABLE",
                     "Enable the ASU SSD model's per-request service trace (SsdTrace_* files).",
                     ns3::BooleanValue(false),
                     ns3::MakeBooleanChecker());

    ns3::GlobalValue g_queue_trace_enable =
    ns3::GlobalValue("UB_QUEUE_TRACE_ENABLE",
                     "Enable queue trace files such as QueueTrace_* from event-driven updates and sampling.",
                     ns3::BooleanValue(false),
                     ns3::MakeBooleanChecker());

    ns3::GlobalValue g_trace_preset =
    ns3::GlobalValue("UB_TRACE_PRESET",
                     "Trace category preset: minimal, balanced, detailed, or custom.",
                     ns3::StringValue("minimal"),
                     ns3::MakeStringChecker());

    ns3::GlobalValue g_lifecycle_trace_level =
    ns3::GlobalValue("UB_LIFECYCLE_TRACE_LEVEL",
                     "Lifecycle trace level override: OFF, SUMMARY, EVENT, or DETAIL.",
                     ns3::StringValue(""),
                     ns3::MakeStringChecker());

    ns3::GlobalValue g_lifecycle_detail_sample_stride =
    ns3::GlobalValue("UB_LIFECYCLE_DETAIL_SAMPLE_STRIDE",
                     "Retain one complete lifecycle identity chain per deterministic stride.",
                     ns3::UintegerValue(1),
                     ns3::MakeUintegerChecker<uint64_t>(1));

    ns3::GlobalValue g_lifecycle_detail_sample_offset =
    ns3::GlobalValue("UB_LIFECYCLE_DETAIL_SAMPLE_OFFSET",
                     "Selected identity remainder within the lifecycle detail sample stride.",
                     ns3::UintegerValue(0),
                     ns3::MakeUintegerChecker<uint64_t>());

    ns3::GlobalValue g_trace_chunk_bytes =
        ns3::GlobalValue("UB_TRACE_CHUNK_BYTES",
                         "Maximum unfinished trace bytes per execution owner and sink.",
                         ns3::UintegerValue(64 * 1024),
                         ns3::MakeUintegerChecker<uint64_t>(1024));

    ns3::GlobalValue g_trace_owner_high_water_bytes =
        ns3::GlobalValue("UB_TRACE_OWNER_HIGH_WATER_BYTES",
                         "Execution-owner trace buffer high-water mark.",
                         ns3::UintegerValue(1024 * 1024),
                         ns3::MakeUintegerChecker<uint64_t>(1024));

    ns3::GlobalValue g_trace_owner_low_water_bytes =
        ns3::GlobalValue("UB_TRACE_OWNER_LOW_WATER_BYTES",
                         "Execution-owner trace buffer pressure-flush target.",
                         ns3::UintegerValue(512 * 1024),
                         ns3::MakeUintegerChecker<uint64_t>());

    ns3::GlobalValue g_trace_max_open_files =
        ns3::GlobalValue("UB_TRACE_MAX_OPEN_FILES",
                         "Configured process-wide trace file descriptor maximum.",
                         ns3::UintegerValue(1024),
                         ns3::MakeUintegerChecker<uint64_t>(1));

    ns3::GlobalValue g_python_script_path =
    ns3::GlobalValue("UB_PYTHON_SCRIPT_PATH",
                     "Path to parse_trace.py script (REQUIRED - must be set by user)",
                     ns3::StringValue("/path/to/ns-3-ub-tools/trace_analysis/parse_trace.py"),
                     ns3::MakeStringChecker());

    ns3::GlobalValue g_queue_sample_interval =
    ns3::GlobalValue("UB_QUEUE_SAMPLE_INTERVAL_NS",
                     "Periodic queue sampling interval in ns. 0 disables periodic queue samples.",
                     ns3::UintegerValue(0),
                     ns3::MakeUintegerChecker<uint32_t>());

    ns3::GlobalValue g_tp_debug_enable =
    ns3::GlobalValue("UB_TP_DEBUG_ENABLE",
                     "Enable focused TP sender-state debug trace.",
                     ns3::BooleanValue(false),
                     ns3::MakeBooleanChecker());

    ns3::GlobalValue g_tp_debug_node_id =
    ns3::GlobalValue("UB_TP_DEBUG_NODE_ID",
                     "Focused TP debug trace source node id. UINT32_MAX matches none.",
                     ns3::UintegerValue(std::numeric_limits<uint32_t>::max()),
                     ns3::MakeUintegerChecker<uint32_t>());

    ns3::GlobalValue g_tp_debug_tpn =
    ns3::GlobalValue("UB_TP_DEBUG_TPN",
                     "Focused TP debug trace TP number. UINT32_MAX matches none.",
                     ns3::UintegerValue(std::numeric_limits<uint32_t>::max()),
                     ns3::MakeUintegerChecker<uint32_t>());

    ns3::GlobalValue g_tp_debug_start_ns =
    ns3::GlobalValue("UB_TP_DEBUG_START_NS",
                     "Focused TP debug trace start time in ns.",
                     ns3::UintegerValue(0),
                     ns3::MakeUintegerChecker<uint32_t>());

    ns3::GlobalValue g_tp_debug_end_ns =
    ns3::GlobalValue("UB_TP_DEBUG_END_NS",
                     "Focused TP debug trace end time in ns. 0 means no upper bound.",
                     ns3::UintegerValue(0),
                     ns3::MakeUintegerChecker<uint32_t>());

    static std::string Among(std::string s, std::string ts);

    void SetRecord(int fieldCount, std::string field, TrafficRecord &record);

    void ForEachTrafficRecordInternal(const std::string& filename,
                                      const std::string& action,
                                      const std::function<void(const TrafficRecord&)>& callback);

    void ForEachTrafficRecordViewInternal(
        const std::string& filename,
        const std::string& action,
        const std::function<void(const TrafficRecordView&)>& callback);

    void ForEachTrafficPhaseIndexRecord(const std::string& filename,
                                        const std::function<void(uint32_t, uint32_t)>& callback);

    static void PrintTraceInfo(const std::string& fileName, const std::string& info);

    static void PrintTraceInfoNoTs(const std::string& fileName, const std::string& info);

    static TraceFileState& GetTraceFile(const std::string& fileName);

    static TraceSinkHandle GetCachedTraceSink(const std::string& fileName);

    static TraceOwnerState& GetTraceOwner(uint32_t ownerId);

    static void AppendTraceLine(const TraceSinkHandle& sink, std::string line);

    static void AppendCsvRow(const std::string& fileName,
                             const std::string& header,
                             const std::string& row);

    static void CommitTraceChunk(TraceFileState& fileState, std::string& chunk);

    static void FlushTraceOwner(TraceOwnerState& owner);

    static void FlushTraceFile(TraceFileState& fileState);

    static void ConfigureTraceWriter();

    static void CloseTraceFile(TraceFileState& fileState, bool lruClose);

    static void QueueSampleNotify(uint32_t nodeId, uint32_t portId);
    static void QueueSampleTick(uint32_t nodeId, uint32_t portId, uint32_t intervalNs);

    static void TpFirstPacketSendsNotify(uint32_t nodeId, uint32_t taskId, uint32_t tpn, uint32_t dstTpn,
                                         uint32_t tpMsn, uint32_t psnSndNxt, uint32_t sPort);

    static void TpLastPacketSendsNotify(uint32_t nodeId, uint32_t taskId, uint32_t tpn, uint32_t dstTpn,
                                        uint32_t tpMsn, uint32_t psnSndNxt, uint32_t sPort);

    static void TpLastPacketACKsNotify(uint32_t nodeId, uint32_t taskId, uint32_t tpn, uint32_t dstTpn,
                                       uint32_t tpMsn, uint32_t psn, uint32_t sPort);

    static void TpLastPacketReceivesNotify(uint32_t nodeId, uint32_t srcTpn, uint32_t dstTpn,
                                           uint32_t tpMsn, uint32_t psn, uint32_t dPort);

    static void TpWqeSegmentSendsNotify(uint32_t nodeId, uint32_t taskId, uint32_t taSsn);

    static void TpWqeSegmentCompletesNotify(uint32_t nodeId, uint32_t taskId, uint32_t taSsn);

    static void TpRecvNotify(uint32_t packetUid, uint32_t psn, uint32_t src, uint32_t dst, uint32_t srcTpn,
                             uint32_t dstTpn, ns3::PacketType type, uint32_t size, uint32_t taskId,
                             std::string ackInfo, ns3::UbPacketTraceTag traceTag);

    static void CtpFirstPacketSendsNotify(uint32_t nodeId,
                                          uint32_t taskId,
                                          uint32_t srcNodeId,
                                          uint32_t dstNodeId,
                                          uint32_t srcEntityId,
                                          uint32_t dstEntityId,
                                          uint32_t vl,
                                          uint32_t taSsn,
                                          uint32_t outPort,
                                          uint32_t payloadBytes,
                                          uint32_t opcode);

    static void CtpLastPacketACKsNotify(uint32_t nodeId,
                                        uint32_t taskId,
                                        uint32_t srcNodeId,
                                        uint32_t dstNodeId,
                                        uint32_t srcEntityId,
                                        uint32_t dstEntityId,
                                        uint32_t vl,
                                        uint32_t taSsn,
                                        uint32_t outPort,
                                        uint32_t payloadBytes,
                                        uint32_t opcode);

    static void LdstRecvNotify(uint32_t packetUid,
                               uint32_t src,
                               uint32_t dst,
                               ns3::PacketType type,
                               uint32_t size,
                               uint32_t taskId,
                               ns3::UbPacketTraceTag traceTag);

    static void LdstFirstPacketSendsNotify(uint32_t nodeId, uint32_t taskId);

    static void DagMemTaskStartsNotify(uint32_t nodeId, uint32_t taskId);

    static void DagMemTaskCompletesNotify(uint32_t nodeId, uint32_t taskId);

    static void DagComputeTaskQueuedNotify(uint32_t nodeId, uint32_t taskId);

    static void DagComputeTaskStartsNotify(uint32_t nodeId, uint32_t taskId);

    static void DagComputeTaskCompletesNotify(uint32_t nodeId, uint32_t taskId);

    static void DagWqeTaskStartsNotify(uint32_t nodeId, uint32_t jettyNum, uint32_t taskId);

    static void DagWqeTaskCompletesNotify(uint32_t nodeId, uint32_t jettyNum, uint32_t taskId);
    static void KvTaskCompletesNotify(uint32_t nodeId,
                                      uint32_t taskId,
                                      uint32_t qpn,
                                      uint32_t bytes,
                                      uint64_t startPs,
                                      uint32_t rereads);
    static void KvTaskRereadNotify(uint32_t nodeId,
                                   uint32_t taskId,
                                   uint32_t qpn,
                                   uint32_t fromSeq,
                                   uint32_t endSeq);
    // Per-QP DCQCN (UB_KV_QP_DCQCN): the 1825's rate of a QP changed (CUT on its CNP, INC).
  public:
    static void KvQpRateNotify(uint32_t nodeId,
                               uint32_t requester,
                               uint32_t qpn,
                               const char* event,
                               uint64_t rateMbps);

  private:
    // Ack credit (UB_KV_ACK_CREDIT): the in-flight cap of a requester changed, or the 1825
    // reported congestion for it. alpha is logged as its inverse (256 = 1/256).
  public:
    static void KvAckCreditNotify(uint32_t nodeId,
                                  uint32_t requester,
                                  const char* event,
                                  uint32_t senders,
                                  uint32_t alphaInv,
                                  uint64_t inflight,
                                  uint64_t credit);

  private:

    static void PortTxNotify(uint32_t nodeId, uint32_t portId, uint32_t size);

    static void PortRxNotify(uint32_t nodeId, uint32_t portId, uint32_t size);

    static void QueueVoqNotify(uint32_t nodeId, uint32_t portId, uint64_t voqBytes);

    static void QueueIngressOccupancyNotify(uint32_t nodeId,
                                            uint32_t inPort,
                                            uint32_t priority,
                                            uint64_t bytes);

    static void QueueEgressEnqueueNotify(uint32_t nodeId,
                                         uint32_t portId,
                                         ns3::Ptr<const ns3::Packet> packet,
                                         uint32_t egressBytes);

    static void QueueEgressDequeueNotify(uint32_t nodeId,
                                         uint32_t portId,
                                         ns3::Ptr<const ns3::Packet> packet,
                                         uint32_t egressBytes);

    static void LdstThreadMemTaskStartsNotify(uint32_t nodeId, uint32_t memTaskId);

    static void LdstMemTaskCompletesNotify(uint32_t nodeId, uint32_t taskId);

    static void LdstThreadFirstPacketSendsNotify(uint32_t nodeId, uint32_t memTaskId);

    static void LdstThreadLastPacketSendsNotify(uint32_t nodeId, uint32_t memTaskId);

    static void LdstLastPacketACKsNotify(uint32_t nodeId, uint32_t taskId);

    static void LdstPeerSendFirstPacketACKsNotify(uint32_t nodeId, uint32_t taskId, uint32_t type);

    static void SwitchLastPacketTraversesNotify(uint32_t nodeId, ns3::UbTransportHeader ubTpHeader);

    // 解析节点范围（如 "1..4"）
    inline void ParseNodeRange(const std::string &rangeStr, NodeEle nodeEle);

    // 读取TP配置文件
    void ParseLine(const std::string &line, Connection &conn);
};

}  // namespace utils

#endif  // UTILS_H
